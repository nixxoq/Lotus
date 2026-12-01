use axum::{
    Router,
    body::Body,
    http::{HeaderMap, Request, StatusCode},
};
use base64::{Engine, engine::general_purpose::STANDARD};
use http_body_util::BodyExt;
use lotus_server::{
    api::{AppState, create_router},
    config::ServerConfig,
    crypto::token::{TokenClaims, create_session_token},
    db::{
        Database,
        history::REVISION_CHUNK_SIZE,
        models::{User, Vault},
    },
};
use ring::digest::{SHA256, digest};
use serde_json::{Value, json};
use std::path::PathBuf;
use tower::ServiceExt;
use uuid::Uuid;
use yrs::{Doc, ReadTxn, StateVector, Text, Transact};

struct TestPath(PathBuf);

impl TestPath {
    fn new() -> Self {
        let path = std::env::temp_dir().join(format!("lotus-revision-test-{}", Uuid::new_v4()));
        std::fs::create_dir(&path).unwrap();
        Self(path)
    }
    fn open(&self) -> Database {
        Database::open(self.0.join("db.sqlite").to_str().unwrap()).unwrap()
    }
}

impl Drop for TestPath {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn actor(state: &AppState, username: &str) -> (Uuid, String) {
    let id = Uuid::new_v4();
    state
        .db
        .create_user(&User {
            id,
            username: username.into(),
            password_hash: "unused".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    let claims = TokenClaims::new(id, "not the database username".into(), 3600).unwrap();
    (
        id,
        create_session_token(&claims, &state.config.jwt_secret).unwrap(),
    )
}

fn fixture(db: Database) -> (Router, AppState, Uuid, Uuid, String) {
    let state = AppState::new(db, ServerConfig::for_testing());
    let (owner, token) = actor(&state, "owner");
    let vault = Uuid::new_v4();
    state
        .db
        .create_vault(&Vault {
            id: vault,
            owner_id: owner,
            name: "history vault".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    (create_router(state.clone()), state, owner, vault, token)
}

async fn request(
    app: &Router,
    token: &str,
    method: &str,
    url: &str,
    content_type: &str,
    payload: Vec<u8>,
) -> (StatusCode, HeaderMap, Vec<u8>) {
    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .method(method)
                .uri(url)
                .header("Authorization", format!("Bearer {token}"))
                .header("Content-Type", content_type)
                .body(Body::from(payload))
                .unwrap(),
        )
        .await
        .unwrap();
    let (parts, body) = response.into_parts();
    (
        parts.status,
        parts.headers,
        body.collect().await.unwrap().to_bytes().to_vec(),
    )
}

async fn json_request(
    app: &Router,
    token: &str,
    method: &str,
    url: &str,
    body: Value,
) -> (StatusCode, Value) {
    let (status, _, bytes) = request(
        app,
        token,
        method,
        url,
        "application/json",
        serde_json::to_vec(&body).unwrap(),
    )
    .await;
    (
        status,
        serde_json::from_slice(&bytes).unwrap_or(Value::Null),
    )
}

async fn create_note(app: &Router, token: &str, vault: Uuid, filename: &str) -> Uuid {
    let id = Uuid::new_v4();
    let (status, _) = json_request(
        app,
        token,
        "POST",
        &format!("/api/v1/vaults/{vault}/documents"),
        json!({"id":id,"path":filename}),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    id
}

fn revisions(doc: Uuid) -> String {
    format!("/api/v1/documents/{doc}/revisions")
}

fn chunk_url(doc: Uuid, id: Uuid, offset: i64) -> String {
    format!("{}/{id}/chunks?offset={offset}", revisions(doc))
}

fn metadata(id: Uuid, kind: &str, bytes: &[u8]) -> Value {
    json!({
        "id": id, "kind": kind, "created_at": 1795123000000i64,
        "total_size": bytes.len(), "sha256": hex::encode(digest(&SHA256, bytes))
    })
}

async fn upload(
    app: &Router,
    token: &str,
    doc: Uuid,
    id: Uuid,
    offset: i64,
    bytes: &[u8],
) -> (StatusCode, Value) {
    let (status, _, data) = request(
        app,
        token,
        "PUT",
        &chunk_url(doc, id, offset),
        "application/octet-stream",
        bytes.to_vec(),
    )
    .await;
    (status, serde_json::from_slice(&data).unwrap())
}

#[tokio::test]
async fn resumes_exact_markdown_after_restart_and_ack_loss() {
    let path = TestPath::new();
    let id = Uuid::new_v4();
    let mut bytes = b"\xef\xbb\xbf# Revision\r\n".to_vec();
    bytes.resize(REVISION_CHUNK_SIZE as usize - 1, b'x');
    bytes.extend_from_slice("🚀\r\n".as_bytes());
    let (first, last) = bytes.split_at(REVISION_CHUNK_SIZE as usize);
    let start = metadata(id, "autosave", &bytes);
    let (document, token) = {
        let (app, _, _, vault, token) = fixture(path.open());
        let doc = create_note(&app, &token, vault, "draft.md").await;
        let (status, revision) =
            json_request(&app, &token, "POST", &revisions(doc), start.clone()).await;
        assert_eq!(status, StatusCode::ACCEPTED);
        assert_eq!(revision["author"], "owner");
        assert_eq!(revision["next_offset"], 0);
        assert_eq!(revision["state"], "uploading");
        let (status, error) = upload(&app, &token, doc, id, REVISION_CHUNK_SIZE, last).await;
        assert_eq!(status, StatusCode::CONFLICT);
        assert_eq!(error["error"], "REVISION_OFFSET");
        let (status, saved) = upload(&app, &token, doc, id, 0, first).await;
        assert_eq!(status, StatusCode::ACCEPTED);
        assert_eq!(saved["next_offset"], REVISION_CHUNK_SIZE);
        let (status, list) = json_request(&app, &token, "GET", &revisions(doc), Value::Null).await;
        assert_eq!(status, StatusCode::OK);
        assert_eq!(list["revisions"], json!([]));
        assert_eq!(
            json_request(
                &app,
                &token,
                "GET",
                &format!("{}/{id}", revisions(doc)),
                Value::Null
            )
            .await
            .0,
            StatusCode::NOT_FOUND
        );
        (doc, token)
    };
    let app = create_router(AppState::new(path.open(), ServerConfig::for_testing()));
    let (status, resume) =
        json_request(&app, &token, "POST", &revisions(document), start.clone()).await;
    assert_eq!(status, StatusCode::ACCEPTED);
    assert_eq!(resume["next_offset"], REVISION_CHUNK_SIZE);
    assert_eq!(
        upload(&app, &token, document, id, 0, first).await,
        (status, resume)
    );
    let (status, published) = upload(&app, &token, document, id, REVISION_CHUNK_SIZE, last).await;
    assert_eq!(status, StatusCode::OK, "{published}");
    assert_eq!(published["state"], "published");
    assert_eq!(published["created_at"], start["created_at"]);
    assert_eq!(
        upload(&app, &token, document, id, REVISION_CHUNK_SIZE, last).await,
        (status, published.clone())
    );
    assert_eq!(
        json_request(&app, &token, "POST", &revisions(document), start.clone()).await,
        (status, published)
    );

    let mut changed = last.to_vec();
    changed[0] ^= 1;
    let (status, error) = upload(&app, &token, document, id, REVISION_CHUNK_SIZE, &changed).await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(error["error"], "IDEMPOTENCY_CONFLICT");
    let mut different = start.clone();
    different["kind"] = json!("save");
    assert_eq!(
        json_request(&app, &token, "POST", &revisions(document), different)
            .await
            .0,
        StatusCode::CONFLICT
    );

    let mut downloaded = Vec::new();
    for offset in [0, REVISION_CHUNK_SIZE] {
        let (status, headers, chunk) = request(
            &app,
            &token,
            "GET",
            &chunk_url(document, id, offset),
            "application/octet-stream",
            Vec::new(),
        )
        .await;
        assert_eq!(status, StatusCode::OK);
        assert_eq!(headers["content-type"], "application/octet-stream");
        assert_eq!(headers["x-revision-offset"], offset.to_string());
        assert_eq!(
            headers["x-revision-next-offset"],
            (offset + chunk.len() as i64).to_string()
        );
        assert_eq!(headers["x-revision-size"], bytes.len().to_string());
        assert_eq!(
            headers["x-revision-sha256"],
            start["sha256"].as_str().unwrap()
        );
        downloaded.extend(chunk);
    }
    assert!(
        downloaded == bytes,
        "Expected exact BOM, CRLF and split Unicode"
    );
}

#[tokio::test]
async fn revisions_are_role_scoped_and_bound_to_stable_document_ids() {
    let (app, state, owner, vault, owner_token) = fixture(Database::open_in_memory().unwrap());
    let (viewer, viewer_token) = actor(&state, "reader");
    let (editor, editor_token) = actor(&state, "writer");
    let (_, outsider_token) = actor(&state, "outsider");
    state
        .db
        .add_vault_member(vault, viewer, "viewer", owner)
        .unwrap();
    state
        .db
        .add_vault_member(vault, editor, "editor", owner)
        .unwrap();
    let doc = create_note(&app, &owner_token, vault, "original.md").await;
    let other = create_note(&app, &owner_token, vault, "other.md").await;
    let id = Uuid::new_v4();
    let empty_id = Uuid::new_v4();
    let bytes = b"# Editor draft";
    let start = metadata(id, "restore", bytes);
    assert_eq!(
        json_request(&app, &viewer_token, "POST", &revisions(doc), start.clone())
            .await
            .0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        json_request(&app, &editor_token, "POST", &revisions(doc), start.clone())
            .await
            .0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        upload(&app, &viewer_token, doc, id, 0, bytes).await.0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        upload(&app, &owner_token, doc, id, 0, bytes).await.0,
        StatusCode::UNAUTHORIZED
    );
    let (status, revision) = upload(&app, &editor_token, doc, id, 0, bytes).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(revision["author"], "writer");
    assert_eq!(revision["kind"], "restore");
    assert_eq!(
        json_request(
            &app,
            &editor_token,
            "POST",
            &revisions(other),
            start.clone()
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    assert_eq!(
        json_request(
            &app,
            &editor_token,
            "GET",
            &format!("{}/{id}", revisions(other)),
            Value::Null
        )
        .await
        .0,
        StatusCode::NOT_FOUND
    );

    // Renaming the note must not move or re-key its history.
    state
        .db
        .rename_document_authorized(doc, "renamed.md", 1, "rename-history-fixture", owner)
        .unwrap();
    let (status, body) = json_request(
        &app,
        &viewer_token,
        "GET",
        &format!("{}/{id}", revisions(doc)),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(body, revision);
    assert_eq!(
        json_request(&app, &outsider_token, "GET", &revisions(doc), Value::Null)
            .await
            .0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        request(
            &app,
            &viewer_token,
            "GET",
            &chunk_url(doc, id, 0),
            "application/octet-stream",
            Vec::new()
        )
        .await
        .2,
        bytes
    );

    // A published empty note and a nonempty note paginate without staged uploads.
    let (status, empty) = json_request(
        &app,
        &owner_token,
        "POST",
        &revisions(doc),
        metadata(empty_id, "save", &[]),
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(empty["state"], "published");
    let (_, headers, data) = request(
        &app,
        &viewer_token,
        "GET",
        &chunk_url(doc, empty_id, 0),
        "application/octet-stream",
        Vec::new(),
    )
    .await;
    assert!(data.is_empty());
    assert_eq!(headers["x-revision-size"], "0");
    let (_, first) = json_request(
        &app,
        &viewer_token,
        "GET",
        &format!("{}?limit=1", revisions(doc)),
        Value::Null,
    )
    .await;
    assert_eq!(first["revisions"], json!([empty]));
    let before = first["next_before"].as_i64().unwrap();
    let (_, second) = json_request(
        &app,
        &viewer_token,
        "GET",
        &format!("{}?limit=1&before={before}", revisions(doc)),
        Value::Null,
    )
    .await;
    assert_eq!(second["revisions"], json!([revision]));
    assert!(second["next_before"].is_null());

    state.db.remove_vault_member(vault, editor, owner).unwrap();
    state.db.remove_vault_member(vault, viewer, owner).unwrap();
    assert_eq!(
        upload(&app, &editor_token, doc, id, 0, bytes).await.0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        request(
            &app,
            &viewer_token,
            "GET",
            &chunk_url(doc, id, 0),
            "application/octet-stream",
            Vec::new()
        )
        .await
        .0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        json_request(&app, &owner_token, "GET", &revisions(doc), Value::Null)
            .await
            .1["revisions"]
            .as_array()
            .unwrap()
            .len(),
        2
    );
}

#[tokio::test]
async fn invalid_final_bytes_never_publish_and_can_be_retried_with_the_right_bytes() {
    let (app, _, _, vault, token) = fixture(Database::open_in_memory().unwrap());
    let doc = create_note(&app, &token, vault, "original.md").await;
    let id = Uuid::new_v4();
    let good = b"valid text";
    let start = metadata(id, "save", good);
    assert_eq!(
        json_request(&app, &token, "POST", &revisions(doc), start.clone())
            .await
            .0,
        StatusCode::ACCEPTED
    );
    let (status, error) = upload(&app, &token, doc, id, 0, b"wrong text").await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(error["error"], "REVISION_DIGEST");
    assert_eq!(
        json_request(&app, &token, "POST", &revisions(doc), start)
            .await
            .1["next_offset"],
        0
    );
    assert_eq!(
        upload(&app, &token, doc, id, 0, good).await.0,
        StatusCode::OK
    );

    let invalid_id = Uuid::new_v4();
    let invalid = [0xff];
    assert_eq!(
        json_request(
            &app,
            &token,
            "POST",
            &revisions(doc),
            metadata(invalid_id, "save", &invalid)
        )
        .await
        .0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        upload(&app, &token, doc, invalid_id, 0, &invalid).await.0,
        StatusCode::BAD_REQUEST
    );
    assert_eq!(
        json_request(&app, &token, "GET", &revisions(doc), Value::Null)
            .await
            .1["revisions"]
            .as_array()
            .unwrap()
            .len(),
        1
    );
}

#[tokio::test]
async fn compacting_the_sync_log_does_not_touch_published_history() {
    let (_, mut state, _, vault, token) = fixture(Database::open_in_memory().unwrap());
    let mut config = ServerConfig::for_testing();
    config.sync_prune = true;
    state.config = std::sync::Arc::new(config);
    let app = create_router(state);
    let doc = create_note(&app, &token, vault, "topic.md").await;
    let id = Uuid::new_v4();
    let saved = b"Before the latest edits\r\n";
    assert_eq!(
        json_request(
            &app,
            &token,
            "POST",
            &revisions(doc),
            metadata(id, "save", saved)
        )
        .await
        .0,
        StatusCode::ACCEPTED
    );
    let (status, version) = upload(&app, &token, doc, id, 0, saved).await;
    assert_eq!(status, StatusCode::OK);

    let leading = Doc::with_client_id(21);
    let text = leading.get_or_insert_text("content");
    text.insert(&mut leading.transact_mut(), 0, "After the latest edits.");
    let delta = leading
        .transact()
        .encode_state_as_update_v1(&StateVector::default());
    let (status, pushed) = json_request(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        json!({
            "document_id": doc, "client_id": 21, "clock": 1, "idempotency_key": "revision-log-item",
            "delta_base64": STANDARD.encode(delta)
        }),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED, "{pushed}");
    let (status, compacted) = json_request(
        &app,
        &token,
        "POST",
        &format!("/api/v1/sync/compact/{doc}"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK, "{compacted}");
    assert_eq!(compacted["pruned_through_delta_id"], pushed["delta_id"]);
    let (_, list) = json_request(&app, &token, "GET", &revisions(doc), Value::Null).await;
    assert_eq!(list["revisions"], json!([version]));
    let (status, _, bytes) = request(
        &app,
        &token,
        "GET",
        &chunk_url(doc, id, 0),
        "application/octet-stream",
        Vec::new(),
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(bytes, saved);
}
