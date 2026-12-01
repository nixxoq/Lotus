use axum::{
    Router,
    body::Body,
    http::{HeaderMap, Request, StatusCode},
};
use http_body_util::BodyExt;
use lotus_server::{
    api::{AppState, create_router},
    config::ServerConfig,
    crypto::token::{TokenClaims, create_session_token},
    db::{Database, User, Vault},
};
use serde_json::{Value, json};
use tower::ServiceExt;
use uuid::Uuid;

const CHUNK: usize = 1024 * 1024;
const MAX: u64 = 256 * 1024 * 1024;
fn owner() -> Uuid {
    Uuid::from_u128(1)
}
fn vault() -> Uuid {
    Uuid::from_u128(2)
}
fn attachment() -> Uuid {
    Uuid::from_u128(3)
}
fn token(state: &AppState, user: Uuid) -> String {
    create_session_token(
        &TokenClaims::new(user, "test".into(), 3600).unwrap(),
        &state.config.jwt_secret,
    )
    .unwrap()
}
fn state(db: Database) -> AppState {
    AppState::new(db, ServerConfig::for_testing())
}
fn fixture(db: Database) -> (Router, AppState, String) {
    let state = state(db);
    state
        .db
        .create_user(&User {
            id: owner(),
            username: "owner".into(),
            password_hash: "hash".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    state
        .db
        .create_vault(&Vault {
            id: vault(),
            owner_id: owner(),
            name: "vault".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    let token = token(&state, owner());
    (create_router(state.clone()), state, token)
}
fn digest(data: &[u8]) -> String {
    hex::encode(ring::digest::digest(&ring::digest::SHA256, data).as_ref())
}
fn route(id: Uuid) -> String {
    format!("/api/v1/vaults/{}/attachments/{id}", vault())
}
fn collection() -> String {
    format!("/api/v1/vaults/{}/attachments", vault())
}
fn request(id: Uuid, path: &str, data: &[u8]) -> Value {
    json!({"id":id,"path":path,"total_size":data.len(),"sha256":digest(data)})
}
async fn raw(
    app: &Router,
    token: &str,
    method: &str,
    path: &str,
    data: Vec<u8>,
    content: &str,
) -> (StatusCode, HeaderMap, Vec<u8>) {
    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .method(method)
                .uri(path)
                .header("Authorization", format!("Bearer {token}"))
                .header("Content-Type", content)
                .body(Body::from(data))
                .unwrap(),
        )
        .await
        .unwrap();
    let status = response.status();
    let headers = response.headers().clone();
    (
        status,
        headers,
        response
            .into_body()
            .collect()
            .await
            .unwrap()
            .to_bytes()
            .to_vec(),
    )
}
async fn json_call(
    app: &Router,
    token: &str,
    method: &str,
    path: &str,
    data: Value,
) -> (StatusCode, Value) {
    let (status, _, bytes) = raw(
        app,
        token,
        method,
        path,
        serde_json::to_vec(&data).unwrap(),
        "application/json",
    )
    .await;
    (
        status,
        serde_json::from_slice(&bytes).unwrap_or(Value::Null),
    )
}
async fn upload(
    app: &Router,
    token: &str,
    id: Uuid,
    offset: u64,
    data: &[u8],
) -> (StatusCode, Value) {
    let (status, _, bytes) = raw(
        app,
        token,
        "PUT",
        &format!("{}/chunks?offset={offset}", route(id)),
        data.to_vec(),
        "application/octet-stream",
    )
    .await;
    (
        status,
        serde_json::from_slice(&bytes).unwrap_or(Value::Null),
    )
}
async fn metadata(app: &Router, token: &str, id: Uuid) -> (StatusCode, Value) {
    json_call(app, token, "GET", &route(id), Value::Null).await
}
async fn list(app: &Router, token: &str) -> Value {
    let (status, value) = json_call(app, token, "GET", &collection(), Value::Null).await;
    assert_eq!(status, StatusCode::OK, "{value}");
    value
}
async fn start(app: &Router, token: &str, id: Uuid, path: &str, data: &[u8]) -> Value {
    let (status, value) =
        json_call(app, token, "POST", &collection(), request(id, path, data)).await;
    assert_eq!(
        status,
        if data.is_empty() {
            StatusCode::OK
        } else {
            StatusCode::ACCEPTED
        },
        "{value}"
    );
    value
}
struct Disk(std::path::PathBuf);
impl Disk {
    fn new() -> Self {
        let path = std::env::temp_dir().join(format!("lotus-attachments-{}", Uuid::new_v4()));
        std::fs::create_dir(&path).unwrap();
        Self(path)
    }
    fn db(&self) -> String {
        self.0.join("server.sqlite").to_str().unwrap().to_owned()
    }
}
impl Drop for Disk {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}
fn member(state: &AppState, role: &str) -> (Uuid, String) {
    let user = Uuid::new_v4();
    state
        .db
        .create_user(&User {
            id: user,
            username: user.to_string(),
            password_hash: "hash".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    state
        .db
        .add_vault_member(vault(), user, role, owner())
        .unwrap();
    (user, token(state, user))
}

#[tokio::test]
async fn binary_chunks_round_trip_with_durable_offsets_and_exact_retry_binding() {
    let (app, state, token) = fixture(Database::open_in_memory().unwrap());
    let (_, viewer) = member(&state, "viewer");
    let id = attachment();
    let data: Vec<u8> = (0..2 * CHUNK + 713).map(|i| (i % 256) as u8).collect();
    assert_eq!(
        start(&app, &token, id, "assets/画像 😀.bin", &data).await["next_offset"],
        0
    );
    assert!(
        list(&app, &token).await["attachments"]
            .as_array()
            .unwrap()
            .is_empty()
    );
    assert_eq!(
        metadata(&app, &viewer, id).await.0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        raw(
            &app,
            &token,
            "GET",
            &format!("{}/chunks?offset=0", route(id)),
            vec![],
            "application/octet-stream"
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    assert_eq!(
        upload(&app, &token, id, CHUNK as u64, &data[CHUNK..2 * CHUNK])
            .await
            .0,
        StatusCode::CONFLICT
    );
    let (status, ack) = upload(&app, &token, id, 0, &data[..CHUNK]).await;
    assert_eq!(status, StatusCode::ACCEPTED);
    assert_eq!(ack["next_offset"], CHUNK);
    assert_eq!(upload(&app, &token, id, 0, &data[..CHUNK]).await.1, ack);
    let mut altered = data[..CHUNK].to_vec();
    altered[1] ^= 1;
    assert_eq!(
        upload(&app, &token, id, 0, &altered).await.0,
        StatusCode::CONFLICT
    );
    for (field, value) in [
        ("path", json!("other.bin")),
        ("total_size", json!(data.len() + 1)),
        ("sha256", json!("0".repeat(64))),
    ] {
        let mut changed = request(id, "assets/画像 😀.bin", &data);
        changed[field] = value;
        assert_eq!(
            json_call(&app, &token, "POST", &collection(), changed)
                .await
                .0,
            StatusCode::CONFLICT
        );
    }
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(id, "assets/画像 😀.bin", &data)
        )
        .await
        .1["next_offset"],
        CHUNK
    );
    assert_eq!(
        upload(&app, &token, id, CHUNK as u64, &data[CHUNK..2 * CHUNK])
            .await
            .0,
        StatusCode::ACCEPTED
    );
    let (status, published) =
        upload(&app, &token, id, (2 * CHUNK) as u64, &data[2 * CHUNK..]).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(published["state"], "published");
    assert_eq!(
        upload(&app, &token, id, (2 * CHUNK) as u64, &data[2 * CHUNK..])
            .await
            .1,
        published
    );
    assert_eq!(
        upload(&app, &token, id, 0, &data[..CHUNK]).await.1,
        published
    );
    assert_eq!(metadata(&app, &viewer, id).await.1, published);
    assert_eq!(list(&app, &viewer).await["attachments"], json!([published]));
    let mut downloaded = Vec::new();
    for offset in [0, CHUNK, 2 * CHUNK] {
        let (status, headers, chunk) = raw(
            &app,
            &viewer,
            "GET",
            &format!("{}/chunks?offset={offset}", route(id)),
            vec![],
            "application/octet-stream",
        )
        .await;
        assert_eq!(status, StatusCode::OK);
        assert!(chunk.len() <= CHUNK);
        assert_eq!(headers["x-attachment-offset"], offset.to_string());
        assert_eq!(
            headers["x-attachment-next-offset"],
            (offset + chunk.len()).to_string()
        );
        assert_eq!(headers["x-attachment-size"], data.len().to_string());
        assert_eq!(headers["x-attachment-sha256"], digest(&data));
        assert_eq!(headers["content-type"], "application/octet-stream");
        assert_eq!(headers["x-content-type-options"], "nosniff");
        downloaded.extend(chunk);
    }
    assert_eq!(downloaded, data);
    assert_eq!(
        raw(
            &app,
            &viewer,
            "GET",
            &format!("{}/chunks?offset={}", route(id), 3 * CHUNK),
            vec![],
            "application/octet-stream"
        )
        .await
        .0,
        StatusCode::NOT_FOUND
    );
}

#[test]
fn attachment_crash_writer() {
    let Ok(path) = std::env::var("LOTUS_ATTACHMENT_CRASH_DB") else {
        return;
    };
    let runtime = tokio::runtime::Runtime::new().unwrap();
    runtime.block_on(async {
        let (app, _, token) = fixture(Database::open(&path).unwrap());
        let data = vec![0x91; CHUNK + 11];
        start(&app, &token, attachment(), "crash.bin", &data).await;
        let (status, ack) = upload(&app, &token, attachment(), 0, &data[..CHUNK]).await;
        assert_eq!(status, StatusCode::ACCEPTED);
        assert_eq!(ack["next_offset"], CHUNK);
        // Exit without running connection/runtime destructors after the HTTP acknowledgement.
        std::process::exit(0);
    });
}

#[tokio::test]
async fn abrupt_process_exit_and_lost_publication_reply_resume_from_sqlite() {
    let disk = Disk::new();
    assert!(
        std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", "attachment_crash_writer", "--nocapture"])
            .env("LOTUS_ATTACHMENT_CRASH_DB", disk.db())
            .status()
            .unwrap()
            .success()
    );
    let data = vec![0x91; CHUNK + 11];
    {
        let state = state(Database::open(&disk.db()).unwrap());
        let token = token(&state, owner());
        let app = create_router(state);
        let (_, ack) = metadata(&app, &token, attachment()).await;
        assert_eq!(ack["next_offset"], CHUNK);
        assert_eq!(ack["state"], "uploading");
        assert_eq!(
            upload(&app, &token, attachment(), 0, &data[..CHUNK])
                .await
                .0,
            StatusCode::ACCEPTED
        );
        assert_eq!(
            upload(&app, &token, attachment(), CHUNK as u64, &data[CHUNK..])
                .await
                .0,
            StatusCode::OK
        );
    }
    let state = state(Database::open(&disk.db()).unwrap());
    let token = token(&state, owner());
    let app = create_router(state);
    let (status, ack) = upload(&app, &token, attachment(), CHUNK as u64, &data[CHUNK..]).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(ack["next_offset"], data.len());
    assert_eq!(
        list(&app, &token).await["attachments"]
            .as_array()
            .unwrap()
            .len(),
        1
    );
    let (_, _, prefix) = raw(
        &app,
        &token,
        "GET",
        &format!("{}/chunks?offset=0", route(attachment())),
        vec![],
        "application/octet-stream",
    )
    .await;
    assert_eq!(prefix, &data[..CHUNK]);
    let conn = rusqlite::Connection::open(disk.db()).unwrap();
    assert_eq!(
        conn.query_row("SELECT count(*) FROM attachment_chunks", [], |r| r
            .get::<_, i64>(0))
            .unwrap(),
        2
    );
}

#[tokio::test]
async fn hash_failure_rolls_back_final_chunk_and_never_publishes_partial_bytes() {
    let (app, _, token) = fixture(Database::open_in_memory().unwrap());
    let data = vec![0x45; CHUNK + 17];
    start(&app, &token, attachment(), "verified.bin", &data).await;
    upload(&app, &token, attachment(), 0, &data[..CHUNK]).await;
    let mut corrupt = data[CHUNK..].to_vec();
    corrupt[0] ^= 1;
    assert_eq!(
        upload(&app, &token, attachment(), CHUNK as u64, &corrupt)
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    assert_eq!(
        metadata(&app, &token, attachment()).await.1["next_offset"],
        CHUNK
    );
    assert!(
        list(&app, &token).await["attachments"]
            .as_array()
            .unwrap()
            .is_empty()
    );
    assert_eq!(
        upload(&app, &token, attachment(), CHUNK as u64, &data[CHUNK..])
            .await
            .0,
        StatusCode::OK
    );
    let id = Uuid::new_v4();
    start(&app, &token, id, "bad-prefix.bin", &data).await;
    let mut corrupt = data[..CHUNK].to_vec();
    corrupt[0] ^= 1;
    assert_eq!(
        upload(&app, &token, id, 0, &corrupt).await.0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        upload(&app, &token, id, CHUNK as u64, &data[CHUNK..])
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    assert_eq!(metadata(&app, &token, id).await.1["state"], "uploading");
    assert_eq!(
        json_call(&app, &token, "DELETE", &route(id), Value::Null)
            .await
            .0,
        StatusCode::NO_CONTENT
    );
    assert_eq!(
        upload(&app, &token, id, 0, &data[..CHUNK]).await.0,
        StatusCode::CONFLICT
    );
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(id, "bad-prefix.bin", &data)
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    assert_eq!(
        json_call(&app, &token, "DELETE", &route(attachment()), Value::Null)
            .await
            .0,
        StatusCode::CONFLICT
    );
    start(&app, &token, Uuid::new_v4(), "bad-prefix.bin", &data).await;
}

#[tokio::test]
async fn all_attachment_routes_enforce_vault_membership_role_and_uploader_identity() {
    let disk = Disk::new();
    let (app, state, token) = fixture(Database::open(&disk.db()).unwrap());
    let (editor, editor_token) = member(&state, "editor");
    let (_, viewer) = member(&state, "viewer");
    let data = b"binary attachment";
    start(&app, &editor_token, attachment(), "member.bin", data).await;
    let other_vault = Uuid::new_v4();
    state
        .db
        .create_vault(&Vault {
            id: other_vault,
            owner_id: owner(),
            name: "other".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    let other = format!("/api/v1/vaults/{other_vault}/attachments/{}", attachment());
    assert_eq!(
        json_call(&app, &token, "GET", &other, Value::Null).await.0,
        StatusCode::NOT_FOUND
    );
    assert_eq!(
        raw(
            &app,
            &token,
            "PUT",
            &format!("{other}/chunks?offset=0"),
            data.to_vec(),
            "application/octet-stream"
        )
        .await
        .0,
        StatusCode::NOT_FOUND
    );
    assert_eq!(
        json_call(
            &app,
            &viewer,
            "POST",
            &collection(),
            request(Uuid::new_v4(), "viewer.bin", data)
        )
        .await
        .0,
        StatusCode::UNAUTHORIZED
    );
    for denied in [&viewer, &token] {
        assert_eq!(
            upload(&app, denied, attachment(), 0, data).await.0,
            StatusCode::UNAUTHORIZED
        );
        assert_eq!(
            json_call(&app, denied, "DELETE", &route(attachment()), Value::Null)
                .await
                .0,
            StatusCode::UNAUTHORIZED
        );
    }
    state
        .db
        .add_vault_member(vault(), editor, "viewer", owner())
        .unwrap();
    assert_eq!(
        upload(&app, &editor_token, attachment(), 0, data).await.0,
        StatusCode::UNAUTHORIZED
    );
    state
        .db
        .add_vault_member(vault(), editor, "editor", owner())
        .unwrap();
    assert_eq!(
        upload(&app, &editor_token, attachment(), 0, data).await.0,
        StatusCode::OK
    );
    assert_eq!(
        metadata(&app, &viewer, attachment()).await.0,
        StatusCode::OK
    );
    assert_eq!(
        raw(
            &app,
            &viewer,
            "GET",
            &format!("{}/chunks?offset=0", route(attachment())),
            vec![],
            "application/octet-stream"
        )
        .await
        .0,
        StatusCode::OK
    );
    rusqlite::Connection::open(disk.db())
        .unwrap()
        .execute(
            "DELETE FROM vault_members WHERE vault_id=?1 AND user_id=?2",
            rusqlite::params![vault().to_string(), editor.to_string()],
        )
        .unwrap();
    assert_eq!(
        metadata(&app, &editor_token, attachment()).await.0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        json_call(&app, &editor_token, "GET", &collection(), Value::Null)
            .await
            .0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        upload(&app, &editor_token, attachment(), 0, data).await.0,
        StatusCode::UNAUTHORIZED
    );
    assert_eq!(
        raw(
            &app,
            &editor_token,
            "GET",
            &format!("{}/chunks?offset=0", route(attachment())),
            vec![],
            "application/octet-stream"
        )
        .await
        .0,
        StatusCode::UNAUTHORIZED
    );
    let hash_url = format!(
        "/api/v1/vaults/{other_vault}/attachments/{}/chunks?offset=0",
        digest(data)
    );
    assert!(
        !raw(
            &app,
            &token,
            "GET",
            &hash_url,
            vec![],
            "application/octet-stream"
        )
        .await
        .0
        .is_success()
    );
}

#[tokio::test]
async fn attachment_paths_share_document_namespace_and_reject_traversal_and_aliases() {
    let (app, _, token) = fixture(Database::open_in_memory().unwrap());
    for path in [
        "../escape",
        "/absolute",
        "a/../escape",
        "a\\b",
        "a//b",
        ".kb/sync.sqlite",
        ".lotus/sync.sqlite",
        "notes/.LoTuS/recovery/data",
        "notes/.KB/recovery/data",
        ".OBSIDIAN/a",
        "notes/.obsidian/private.png",
        "CON.png",
        "a/aux",
        "nul.bin",
        "a. /b",
        "a\u{0}b",
        "a\nb",
        "https://evil/b",
        "name.",
    ] {
        assert_eq!(
            json_call(
                &app,
                &token,
                "POST",
                &collection(),
                request(Uuid::new_v4(), path, b"x")
            )
            .await
            .0,
            StatusCode::BAD_REQUEST,
            "{path}"
        );
    }
    start(&app, &token, attachment(), "Assets/画像.bin", b"x").await;
    for path in [
        "assets/画像.bin",
        "Assets/画像.bin/child",
        "Assets",
        "assets/other.bin",
    ] {
        assert_eq!(
            json_call(
                &app,
                &token,
                "POST",
                &collection(),
                request(Uuid::new_v4(), path, b"x")
            )
            .await
            .0,
            StatusCode::CONFLICT,
            "{path}"
        );
        assert_eq!(
            json_call(
                &app,
                &token,
                "POST",
                &format!("/api/v1/vaults/{}/documents", vault()),
                json!({"id":Uuid::new_v4(),"path":path})
            )
            .await
            .0,
            StatusCode::CONFLICT,
            "{path}"
        );
    }
    let doc = Uuid::new_v4();
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &format!("/api/v1/vaults/{}/documents", vault()),
            json!({"id":doc,"path":"note.md"})
        )
        .await
        .0,
        StatusCode::CREATED
    );
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(doc, "note.md", b"x")
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    assert_eq!(json_call(&app,&token,"PATCH",&format!("/api/v1/documents/{doc}"),json!({"path":"Assets/画像.bin","expected_version":1,"idempotency_key":"attachment-conflict"})).await.0,StatusCode::CONFLICT);
    start(&app, &token, Uuid::new_v4(), "unicode/é.png", b"x").await;
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(Uuid::new_v4(), "unicode/e\u{301}.png", b"x")
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
}

#[tokio::test]
async fn bounds_empty_files_and_published_catalog_pagination_are_explicit() {
    let (app, _, token) = fixture(Database::open_in_memory().unwrap());
    start(&app, &token, attachment(), "empty.bin", b"").await;
    assert_eq!(
        metadata(&app, &token, attachment()).await.1["state"],
        "published"
    );
    assert_eq!(
        upload(&app, &token, attachment(), 0, b"").await.0,
        StatusCode::BAD_REQUEST
    );
    let id = Uuid::new_v4();
    start(&app, &token, id, "sized.bin", &vec![1; CHUNK + 1]).await;
    for (offset, data) in [
        (0, vec![]),
        (1, vec![1; CHUNK]),
        (0, vec![1; CHUNK - 1]),
        (u64::MAX, vec![1; 1]),
        (MAX, vec![1; 1]),
    ] {
        assert_eq!(
            upload(&app, &token, id, offset, &data).await.0,
            StatusCode::BAD_REQUEST
        );
    }
    assert_eq!(
        upload(&app, &token, id, 0, &vec![1; CHUNK + 1]).await.0,
        StatusCode::PAYLOAD_TOO_LARGE
    );
    assert_eq!(metadata(&app, &token, id).await.1["next_offset"], 0);
    let mut too_large = request(Uuid::new_v4(), "large.bin", b"x");
    too_large["total_size"] = json!(MAX + 1);
    assert_eq!(
        json_call(&app, &token, "POST", &collection(), too_large)
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    let mut invalid = request(Uuid::new_v4(), "hash.bin", b"x");
    invalid["sha256"] = json!("A".repeat(64));
    assert_eq!(
        json_call(&app, &token, "POST", &collection(), invalid)
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    let mut invalid = request(Uuid::new_v4(), "empty-hash.bin", b"");
    invalid["sha256"] = json!(digest(b"other"));
    assert_eq!(
        json_call(&app, &token, "POST", &collection(), invalid)
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    let second = Uuid::from_u128(4);
    start(&app, &token, second, "second-empty.bin", b"").await;
    let (_, page) = json_call(
        &app,
        &token,
        "GET",
        &format!("{}?limit=1", collection()),
        Value::Null,
    )
    .await;
    assert_eq!(page["has_more"], true);
    assert_eq!(page["attachments"][0]["id"], attachment().to_string());
    let (_, last) = json_call(
        &app,
        &token,
        "GET",
        &format!("{}?limit=1&after_id={}", collection(), attachment()),
        Value::Null,
    )
    .await;
    assert_eq!(last["has_more"], false);
    assert_eq!(last["attachments"][0]["id"], second.to_string());
    assert_eq!(
        json_call(&app, "invalid", "GET", &collection(), Value::Null)
            .await
            .0,
        StatusCode::UNAUTHORIZED
    );
}

#[tokio::test]
async fn reservations_are_shared_with_deltas_and_cancel_or_expire_without_resurrection() {
    let disk = Disk::new();
    let (app, state, token) = fixture(Database::open(&disk.db()).unwrap());
    let mut reservation = request(attachment(), "reserved.bin", b"x");
    reservation["total_size"] = json!(MAX);
    assert_eq!(
        json_call(&app, &token, "POST", &collection(), reservation.clone())
            .await
            .0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(Uuid::new_v4(), "over.bin", b"x")
        )
        .await
        .0,
        StatusCode::TOO_MANY_REQUESTS
    );
    let doc = Uuid::new_v4();
    json_call(
        &app,
        &token,
        "POST",
        &format!("/api/v1/vaults/{}/documents", vault()),
        json!({"id":doc,"path":"note.md"}),
    )
    .await;
    use base64::Engine;
    let delta = json!({"document_id":doc,"idempotency_key":"shared-budget","client_id":42,"clock":1,"total_size":MAX,"sha256":"0".repeat(64),"offset":0,"chunk_base64":base64::engine::general_purpose::STANDARD.encode(vec![1;CHUNK])});
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            "/api/v1/sync/delta-chunks",
            delta.clone()
        )
        .await
        .0,
        StatusCode::TOO_MANY_REQUESTS
    );
    assert_eq!(
        json_call(&app, &token, "DELETE", &route(attachment()), Value::Null)
            .await
            .0,
        StatusCode::NO_CONTENT
    );
    assert_eq!(
        json_call(&app, &token, "DELETE", &route(attachment()), Value::Null)
            .await
            .0,
        StatusCode::NO_CONTENT
    );
    assert_eq!(
        json_call(&app, &token, "POST", "/api/v1/sync/delta-chunks", delta)
            .await
            .0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(Uuid::new_v4(), "over.bin", b"x")
        )
        .await
        .0,
        StatusCode::TOO_MANY_REQUESTS
    );
    let conn = rusqlite::Connection::open(disk.db()).unwrap();
    conn.execute("UPDATE delta_uploads SET updated_at=0", [])
        .unwrap();
    let id = Uuid::new_v4();
    let data = vec![1; CHUNK + 1];
    start(&app, &token, id, "expiry.bin", &data).await;
    upload(&app, &token, id, 0, &data[..CHUNK]).await;
    conn.execute(
        "UPDATE attachments SET updated_at=0 WHERE id=?1",
        [id.to_string()],
    )
    .unwrap();
    assert_eq!(
        upload(&app, &token, id, CHUNK as u64, &data[CHUNK..])
            .await
            .0,
        StatusCode::CONFLICT
    );
    assert_eq!(metadata(&app, &token, id).await.1["state"], "cancelled");
    assert_eq!(
        conn.query_row(
            "SELECT count(*) FROM attachment_chunks WHERE attachment_id=?1",
            [id.to_string()],
            |r| r.get::<_, i64>(0)
        )
        .unwrap(),
        0
    );
    assert_eq!(
        json_call(
            &app,
            &token,
            "POST",
            &collection(),
            request(id, "expiry.bin", &data)
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    assert_eq!(
        state
            .db
            .list_attachments_authorized(vault(), owner(), None, 100)
            .unwrap()
            .len(),
        0
    );
}

#[tokio::test]
async fn concurrent_final_retries_publish_once_and_cancellation_cannot_remove_publication() {
    let (app, _, token) = fixture(Database::open_in_memory().unwrap());
    let data = b"concurrent binary publication";
    start(&app, &token, attachment(), "concurrent.bin", data).await;
    let (first, second) = tokio::join!(
        upload(&app, &token, attachment(), 0, data),
        upload(&app, &token, attachment(), 0, data)
    );
    assert_eq!(first.0, StatusCode::OK);
    assert_eq!(first, second);
    let path = route(attachment());
    let (cancelled, retried) = tokio::join!(
        json_call(&app, &token, "DELETE", &path, Value::Null),
        upload(&app, &token, attachment(), 0, data)
    );
    assert_eq!(cancelled.0, StatusCode::CONFLICT);
    assert_eq!(retried, first);
    let (_, _, downloaded) = raw(
        &app,
        &token,
        "GET",
        &format!("{}/chunks?offset=0", route(attachment())),
        vec![],
        "application/octet-stream",
    )
    .await;
    assert_eq!(downloaded, data);
    assert_eq!(
        list(&app, &token).await["attachments"]
            .as_array()
            .unwrap()
            .len(),
        1
    );
}

#[tokio::test]
async fn global_reservation_limit_bounds_multiple_authorized_uploaders() {
    let (app, state, token) = fixture(Database::open_in_memory().unwrap());
    let (_, second) = member(&state, "editor");
    let (_, third) = member(&state, "editor");
    for (id, uploader, path) in [
        (attachment(), &token, "first.bin"),
        (Uuid::new_v4(), &second, "second.bin"),
    ] {
        let mut body = request(id, path, b"x");
        body["total_size"] = json!(MAX);
        assert_eq!(
            json_call(&app, uploader, "POST", &collection(), body)
                .await
                .0,
            StatusCode::ACCEPTED
        );
    }
    let next = request(Uuid::new_v4(), "third.bin", b"x");
    assert_eq!(
        json_call(&app, &third, "POST", &collection(), next.clone())
            .await
            .0,
        StatusCode::TOO_MANY_REQUESTS
    );
    assert_eq!(
        json_call(&app, &token, "DELETE", &route(attachment()), Value::Null)
            .await
            .0,
        StatusCode::NO_CONTENT
    );
    assert_eq!(
        json_call(&app, &third, "POST", &collection(), next).await.0,
        StatusCode::ACCEPTED
    );
}
