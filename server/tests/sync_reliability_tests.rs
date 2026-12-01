use axum::{
    Router,
    body::Body,
    http::{Request, StatusCode},
};
use http_body_util::BodyExt;
use lotus_server::{
    api::{AppState, create_router},
    config::ServerConfig,
    crypto::token::{TokenClaims, create_session_token},
    db::{
        Database,
        models::{User, Vault},
    },
};
use serde_json::{Value, json};
use tower::ServiceExt;
use uuid::Uuid;

fn fixture() -> (Router, AppState, Uuid, Uuid, String) {
    fixture_database(Database::open_in_memory().unwrap())
}
fn fixture_database(db: Database) -> (Router, AppState, Uuid, Uuid, String) {
    let state = AppState::new(db, ServerConfig::for_testing());
    let owner = Uuid::new_v4();
    let vault = Uuid::new_v4();
    state
        .db
        .create_user(&User {
            id: owner,
            username: "owner".into(),
            password_hash: "hash".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    state
        .db
        .create_vault(&Vault {
            id: vault,
            owner_id: owner,
            name: "vault".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    let token = token(&state, owner);
    (create_router(state.clone()), state, owner, vault, token)
}
fn token(state: &AppState, user: Uuid) -> String {
    create_session_token(
        &TokenClaims::new(user, "test".into(), 3600).unwrap(),
        &state.config.jwt_secret,
    )
    .unwrap()
}
async fn call(
    app: &Router,
    token: &str,
    method: &str,
    path: &str,
    body: Value,
) -> (StatusCode, Value) {
    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .method(method)
                .uri(path)
                .header("Authorization", format!("Bearer {token}"))
                .header("Content-Type", "application/json")
                .body(Body::from(serde_json::to_vec(&body).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    let status = response.status();
    let bytes = response.into_body().collect().await.unwrap().to_bytes();
    (
        status,
        serde_json::from_slice(&bytes).unwrap_or(Value::Null),
    )
}
async fn create(app: &Router, token: &str, vault: Uuid, id: Uuid, path: &str) -> Value {
    let (status, doc) = call(
        app,
        token,
        "POST",
        &format!("/api/v1/vaults/{vault}/documents"),
        json!({"id":id,"path":path}),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED, "{doc}");
    doc
}
fn push(id: Uuid, key: &str) -> Value {
    json!({"document_id":id,"client_id":42,"clock":1,"delta_base64":"AQID","idempotency_key":key})
}

#[tokio::test]
async fn compacted_pull_requires_snapshot_capability_and_streams_verified_bytes() {
    use base64::Engine;
    use yrs::{Doc, ReadTxn, StateVector, Text, Transact};
    let (app, state, _, vault, token) = fixture();
    let id = Uuid::new_v4();
    create(&app, &token, vault, id, "compacted.md").await;
    let doc = Doc::new();
    let text = doc.get_or_insert_text("default");
    {
        text.push(&mut doc.transact_mut(), "snapshot 🧪");
    }
    let mut request = push(id, "compact");
    request["delta_base64"] = json!(
        base64::engine::general_purpose::STANDARD.encode(
            doc.transact()
                .encode_state_as_update_v1(&StateVector::default())
        )
    );
    let (status, committed) =
        call(&app, &token, "POST", "/api/v1/sync/deltas", request.clone()).await;
    assert_eq!(status, StatusCode::CREATED);
    let cutoff = committed["delta_id"].as_i64().unwrap();
    let compact = format!("/api/v1/sync/compact/{id}");
    let pull = format!("/api/v1/sync/deltas/{id}?after_id=0");
    let (status, publication) = call(&app, &token, "POST", &compact, Value::Null).await;
    assert_eq!(status, StatusCode::OK, "{publication}");
    assert_eq!(publication["through_delta_id"], cutoff);
    assert_eq!(publication["pruned_through_delta_id"], 0);
    let (status, old_page) = call(&app, &token, "GET", &pull, Value::Null).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(old_page["deltas"][0]["id"], cutoff);
    assert!(old_page.get("bootstrap_snapshot").is_none());

    let mut enabled = state.clone();
    std::sync::Arc::make_mut(&mut enabled.config).sync_prune = true;
    let app = create_router(enabled);
    let (status, prune) = call(&app, &token, "POST", &compact, Value::Null).await;
    assert_eq!(status, StatusCode::OK, "{prune}");
    assert_eq!(prune["snapshot"], publication["snapshot"]);
    assert_eq!(prune["pruned_through_delta_id"], cutoff);
    let (status, upgrade) = call(&app, &token, "GET", &pull, Value::Null).await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(upgrade["error"], "CLIENT_UPGRADE_REQUIRED");
    let (status, page) = call(&app, &token, "GET", &(pull + "&snapshot=1"), Value::Null).await;
    assert_eq!(status, StatusCode::OK, "{page}");
    assert_eq!(page["bootstrap_snapshot"], prune["snapshot"]);
    assert_eq!(page["deltas"], json!([]));
    let snapshot = &page["bootstrap_snapshot"];
    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .uri(format!(
                    "/api/v1/sync/snapshot-chunks/{id}/{}?offset=0",
                    snapshot["id"]
                ))
                .header("Authorization", format!("Bearer {token}"))
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(response.status(), StatusCode::OK);
    assert_eq!(
        response.headers()["Content-Type"],
        "application/octet-stream"
    );
    let payload = response.into_body().collect().await.unwrap().to_bytes();
    assert_eq!(
        payload.len(),
        snapshot["total_size"].as_u64().unwrap() as usize
    );
    assert_eq!(
        hex::encode(ring::digest::digest(&ring::digest::SHA256, &payload)),
        snapshot["sha256"]
    );
    let (status, stale) = call(
        &app,
        &token,
        "GET",
        &format!("/api/v1/sync/delta-chunks/{id}/{cutoff}?offset=0"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(stale["error"], "SNAPSHOT_REQUIRED");
    let (status, retry) = call(&app, &token, "POST", "/api/v1/sync/deltas", request).await;
    assert_eq!(status, StatusCode::CREATED);
    assert_eq!(retry, committed);
}

#[tokio::test]
async fn lost_response_retry_binds_key_to_exact_document_bytes_and_metadata() {
    let (app, _, _, vault, token) = fixture();
    let id = Uuid::new_v4();
    let other = Uuid::new_v4();
    create(&app, &token, vault, id, "one.md").await;
    create(&app, &token, vault, other, "two.md").await;
    let original = push(id, "lost-response");
    let (status, committed) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        original.clone(),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    let (status, replay) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        original.clone(),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    assert_eq!(committed, replay);
    for (field, value) in [
        ("document_id", json!(other)),
        ("delta_base64", json!("BAUG")),
        ("client_id", json!(43)),
        ("clock", json!(2)),
    ] {
        let mut changed = original.clone();
        changed[field] = value;
        let (status, error) = call(&app, &token, "POST", "/api/v1/sync/deltas", changed).await;
        assert_eq!(status, StatusCode::CONFLICT, "mismatch {field}: {error}");
        assert_eq!(error["error"], "IDEMPOTENCY_CONFLICT");
    }
}

#[tokio::test]
async fn document_paths_reject_escape_and_unicode_collisions() {
    let (app, _, _, vault, token) = fixture();
    let route = format!("/api/v1/vaults/{vault}/documents");
    for path in [
        "../escape.md",
        "a/../escape.md",
        "/absolute.md",
        "a\\b.md",
        "a//b.md",
        "./a.md",
        "C:/a.md",
        "a\0.md",
        ".kb/secret.md",
        ".lotus/secret.md",
        "notes/.LoTuS/secret.md",
        "notes/.KB/secret.md",
        "notes/.obsidian/secret.md",
    ] {
        let (status, error) = call(
            &app,
            &token,
            "POST",
            &route,
            json!({"id":Uuid::new_v4(),"path":path}),
        )
        .await;
        assert_eq!(status, StatusCode::BAD_REQUEST, "{path}: {error}");
    }
    for (first, collision) in [
        ("École.md", "E\u{301}COLE.md"),
        ("Straße.md", "STRASSE.md"),
        ("Київ.md", "КИЇВ.md"),
    ] {
        create(&app, &token, vault, Uuid::new_v4(), first).await;
        let (status, _) = call(
            &app,
            &token,
            "POST",
            &route,
            json!({"id":Uuid::new_v4(),"path":collision}),
        )
        .await;
        assert_eq!(status, StatusCode::CONFLICT, "{collision}");
    }
}

#[tokio::test]
async fn stable_ids_catalog_rename_and_tombstones_preserve_deleted_content() {
    let (app, _, _, vault, token) = fixture();
    let id = Uuid::new_v4();
    let original = create(&app, &token, vault, id, "old.md").await;
    assert_eq!(original["version"], 1);
    assert_eq!(original["deleted"], false);
    assert_eq!(create(&app, &token, vault, id, "old.md").await, original);
    let (status, _) = call(
        &app,
        &token,
        "POST",
        &format!("/api/v1/vaults/{vault}/documents"),
        json!({"id":Uuid::new_v4(),"path":"old.md"}),
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    let route = format!("/api/v1/documents/{id}");
    let rename = json!({"path":"new.md","expected_version":1,"idempotency_key":"rename"});
    let (status, renamed) = call(&app, &token, "PATCH", &route, rename.clone()).await;
    assert_eq!(status, StatusCode::OK, "{renamed}");
    assert_eq!(renamed["id"], json!(id));
    assert_eq!(renamed["version"], 2);
    assert_eq!(call(&app, &token, "PATCH", &route, rename).await.1, renamed);
    let (status, _) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        push(id, "edit"),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    let (status, error) = call(
        &app,
        &token,
        "DELETE",
        &route,
        json!({"expected_version":2,"idempotency_key":"stale-delete"}),
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(error["error"], "VERSION_CONFLICT");
    let delete = json!({"expected_version":3,"idempotency_key":"delete"});
    let (status, deleted) = call(&app, &token, "DELETE", &route, delete.clone()).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(deleted["deleted"], true);
    assert_eq!(deleted["version"], 4);
    assert_eq!(
        call(&app, &token, "DELETE", &route, delete).await.1,
        deleted
    );
    assert_eq!(
        call(
            &app,
            &token,
            "POST",
            "/api/v1/sync/deltas",
            push(id, "edit")
        )
        .await
        .0,
        StatusCode::CREATED
    );
    let (status, error) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        push(id, "late-edit"),
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    assert_eq!(error["error"], "DOCUMENT_DELETED");
    let (status, deltas) = call(
        &app,
        &token,
        "GET",
        &format!("/api/v1/sync/deltas/{id}"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(deltas["deltas"].as_array().unwrap().len(), 1);
    let (status, catalog) = call(
        &app,
        &token,
        "GET",
        &format!("/api/v1/vaults/{vault}/documents"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(catalog[0]["deleted"], true);
    create(&app, &token, vault, Uuid::new_v4(), "new.md").await;
}

#[tokio::test]
async fn viewer_cannot_mutate_metadata_or_content() {
    let (app, state, owner, vault, owner_token) = fixture();
    let id = Uuid::new_v4();
    create(&app, &owner_token, vault, id, "note.md").await;
    let viewer = Uuid::new_v4();
    state
        .db
        .create_user(&User {
            id: viewer,
            username: "viewer".into(),
            password_hash: "hash".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    state
        .db
        .add_vault_member(vault, viewer, "viewer", owner)
        .unwrap();
    let token = token(&state, viewer);
    for (method, route, body) in [
        (
            "POST",
            format!("/api/v1/vaults/{vault}/documents"),
            json!({"id":Uuid::new_v4(),"path":"forbidden.md"}),
        ),
        (
            "PATCH",
            format!("/api/v1/documents/{id}"),
            json!({"path":"renamed.md","expected_version":1,"idempotency_key":"rename"}),
        ),
        (
            "DELETE",
            format!("/api/v1/documents/{id}"),
            json!({"expected_version":1,"idempotency_key":"delete"}),
        ),
        ("POST", "/api/v1/sync/deltas".into(), push(id, "delta")),
    ] {
        assert_eq!(
            call(&app, &token, method, &route, body).await.0,
            StatusCode::UNAUTHORIZED
        );
    }
}

fn large_update() -> (Vec<u8>, String) {
    use yrs::{ReadTxn, StateVector, Text, Transact};
    let doc = yrs::Doc::new();
    let text = doc.get_or_insert_text("content");
    let source = "large 😀 Cyrillic Я\n".repeat(310_000);
    text.insert(&mut doc.transact_mut(), 0, &source);
    let bytes = doc
        .transact()
        .encode_state_as_update_v1(&StateVector::default());
    assert!(bytes.len() > 5 * 1024 * 1024);
    (bytes, source)
}
fn chunk_body(id: Uuid, key: &str, bytes: &[u8], offset: usize) -> Value {
    use base64::Engine;
    json!({"document_id": id, "client_id": 42, "clock": 1,
        "idempotency_key": key, "total_size": bytes.len(), "offset": offset,
        "sha256": hex::encode(ring::digest::digest(&ring::digest::SHA256, bytes).as_ref()),
        "chunk_base64": base64::engine::general_purpose::STANDARD.encode(&bytes[offset..(offset + 1024 * 1024).min(bytes.len())])})
}

#[tokio::test]
async fn chunked_large_update_is_atomic_and_retryable() {
    use yrs::{GetString, Transact, updates::decoder::Decode};
    let (app, state, _owner, vault, token) = fixture();
    let id = Uuid::new_v4();
    create(&app, &token, vault, id, "large.md").await;
    let (bytes, source) = large_update();
    // The existing endpoint keeps its per-request ceiling; large updates use assembly.
    use base64::Engine;
    let direct = json!({"document_id": id, "client_id":42, "clock":1,
        "idempotency_key":"large-key", "delta_base64":base64::engine::general_purpose::STANDARD.encode(&bytes)});
    assert_eq!(
        call(&app, &token, "POST", "/api/v1/sync/deltas", direct)
            .await
            .0,
        StatusCode::BAD_REQUEST
    );
    let mut committed_id = Value::Null;
    for offset in (0..bytes.len()).step_by(1024 * 1024) {
        // Rebuild the router between requests: all upload state must live in SQLite.
        let app = create_router(state.clone());
        let body = chunk_body(id, "large-key", &bytes, offset);
        let (status, response) = call(
            &app,
            &token,
            "POST",
            "/api/v1/sync/delta-chunks",
            body.clone(),
        )
        .await;
        assert!(status.is_success(), "{status}: {response}");
        let done = offset + 1024 * 1024 >= bytes.len();
        let records = state.db.get_crdt_deltas_since(id, 0).unwrap();
        assert_eq!(records.len(), usize::from(done));
        // Lost response retry, including final committed chunk.
        let (_, retried) = call(&app, &token, "POST", "/api/v1/sync/delta-chunks", body).await;
        assert_eq!(response, retried);
        if done {
            committed_id = response["delta_id"].clone();
        }
    }
    let (status, retried) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/delta-chunks",
        chunk_body(id, "large-key", &bytes, 0),
    )
    .await;
    assert!(status.is_success());
    assert_eq!(retried["delta_id"], committed_id);
    let records = state.db.get_crdt_deltas_since(id, 0).unwrap();
    assert_eq!(records.len(), 1);
    assert_eq!(records[0].delta_data, bytes);
    let reconstructed = yrs::Doc::new();
    reconstructed
        .transact_mut()
        .apply_update(yrs::Update::decode_v1(&records[0].delta_data).unwrap())
        .unwrap();
    assert_eq!(
        reconstructed
            .get_or_insert_text("content")
            .get_string(&reconstructed.transact()),
        source
    );
}

#[tokio::test]
async fn chunked_upload_rejects_changed_identity_bytes_and_invalid_ranges() {
    let (app, state, _owner, vault, token) = fixture();
    let id = Uuid::new_v4();
    create(&app, &token, vault, id, "large.md").await;
    let bytes = vec![42_u8; 5 * 1024 * 1024 + 2];
    let initial = chunk_body(id, "chunk-key", &bytes, 0);
    let (status, _) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/delta-chunks",
        initial.clone(),
    )
    .await;
    assert!(status.is_success());
    for (field, value) in [
        ("clock", json!(2)),
        ("sha256", json!("00".repeat(32))),
        ("chunk_base64", json!("AQID")),
        ("offset", json!(1)),
        ("total_size", json!(512 * 1024 * 1024)),
    ] {
        let mut wrong = initial.clone();
        wrong[field] = value;
        let (status, _) = call(&app, &token, "POST", "/api/v1/sync/delta-chunks", wrong).await;
        assert!(status.is_client_error(), "field {field}: {status}");
    }
    let other = Uuid::new_v4();
    create(&app, &token, vault, other, "other.md").await;
    let (status, _) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/delta-chunks",
        chunk_body(other, "chunk-key", &bytes, 0),
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    let (status, _) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        push(id, "chunk-key"),
    )
    .await;
    assert_eq!(status, StatusCode::CONFLICT);
    // Authorization is rechecked after the upload starts.
    let denied = token_for_unknown(&state);
    let (status, _) = call(&app, &denied, "POST", "/api/v1/sync/delta-chunks", initial).await;
    assert_eq!(status, StatusCode::UNAUTHORIZED);
    assert!(state.db.get_crdt_deltas_since(id, 0).unwrap().is_empty());
}
fn token_for_unknown(state: &AppState) -> String {
    token(state, Uuid::new_v4())
}

#[tokio::test]
async fn chunked_transfer_survives_database_reopen_and_download_is_bounded() {
    use base64::Engine;
    let path = std::env::temp_dir().join(format!("lotus-upload-{}.db", Uuid::new_v4()));
    let (app, state, _, vault, token) =
        fixture_database(Database::open(path.to_str().unwrap()).unwrap());
    let id = Uuid::new_v4();
    create(&app, &token, vault, id, "large.md").await;
    let bytes = vec![37_u8; 5 * 1024 * 1024 + 2];
    let first = chunk_body(id, "disk-key", &bytes, 0);
    assert_eq!(
        call(
            &app,
            &token,
            "POST",
            "/api/v1/sync/delta-chunks",
            first.clone()
        )
        .await
        .0,
        StatusCode::ACCEPTED
    );
    drop(app);
    drop(state);
    let state = AppState::new(
        Database::open(path.to_str().unwrap()).unwrap(),
        ServerConfig::for_testing(),
    );
    let app = create_router(state.clone());
    assert_eq!(
        call(&app, &token, "POST", "/api/v1/sync/delta-chunks", first)
            .await
            .0,
        StatusCode::ACCEPTED
    );
    for offset in (1024 * 1024..bytes.len()).step_by(1024 * 1024) {
        if offset + 1024 * 1024 >= bytes.len() {
            let fault = rusqlite::Connection::open(&path).unwrap();
            fault.execute_batch("CREATE TRIGGER fail_chunk_publish BEFORE INSERT ON crdt_deltas BEGIN SELECT RAISE(ABORT, 'injected publish failure'); END;").unwrap();
            let (status, _) = call(
                &app,
                &token,
                "POST",
                "/api/v1/sync/delta-chunks",
                chunk_body(id, "disk-key", &bytes, offset),
            )
            .await;
            assert_eq!(status, StatusCode::INTERNAL_SERVER_ERROR);
            assert!(state.db.get_crdt_deltas_since(id, 0).unwrap().is_empty());
            let count: i64 = fault
                .query_row(
                    "SELECT count(*) FROM delta_upload_chunks WHERE idempotency_key='disk-key'",
                    [],
                    |r| r.get(0),
                )
                .unwrap();
            assert_eq!(count, (offset / (1024 * 1024)) as i64);
            fault
                .execute_batch("DROP TRIGGER fail_chunk_publish")
                .unwrap();
        }
        let (status, _) = call(
            &app,
            &token,
            "POST",
            "/api/v1/sync/delta-chunks",
            chunk_body(id, "disk-key", &bytes, offset),
        )
        .await;
        assert!(status.is_success());
    }
    let (status, _) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/deltas",
        push(id, "after-large"),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    let (status, page) = call(
        &app,
        &token,
        "GET",
        &format!("/api/v1/sync/deltas/{id}"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(page["deltas"][0]["delta_base64"], "");
    assert_eq!(page["deltas"][0]["total_size"], bytes.len());
    assert_eq!(page["deltas"].as_array().unwrap().len(), 1);
    assert_eq!(page["has_more"], true);
    let delta_id = page["deltas"][0]["id"].as_i64().unwrap();
    let mut assembled = Vec::new();
    for offset in (0..bytes.len()).step_by(1024 * 1024) {
        let (status, chunk) = call(
            &app,
            &token,
            "GET",
            &format!("/api/v1/sync/delta-chunks/{id}/{delta_id}?offset={offset}"),
            Value::Null,
        )
        .await;
        assert_eq!(status, StatusCode::OK);
        let decoded = base64::engine::general_purpose::STANDARD
            .decode(chunk["chunk_base64"].as_str().unwrap())
            .unwrap();
        assert!(decoded.len() <= 1024 * 1024);
        assembled.extend(decoded);
    }
    assert_eq!(assembled, bytes);
    let (status, _) = call(
        &app,
        &token,
        "GET",
        &format!("/api/v1/sync/delta-chunks/{id}/{delta_id}?offset=1"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::BAD_REQUEST);
    let denied = token_for_unknown(&state);
    let (status, _) = call(
        &app,
        &denied,
        "GET",
        &format!("/api/v1/sync/delta-chunks/{id}/{delta_id}?offset=0"),
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::UNAUTHORIZED);
    let mut wrong = chunk_body(id, "disk-key", &bytes, 0);
    wrong["clock"] = json!(2);
    assert_eq!(
        call(&app, &token, "POST", "/api/v1/sync/delta-chunks", wrong)
            .await
            .0,
        StatusCode::CONFLICT
    );
    drop(app);
    drop(state);
    let state = AppState::new(
        Database::open(path.to_str().unwrap()).unwrap(),
        ServerConfig::for_testing(),
    );
    let app = create_router(state.clone());
    let (status, retry) = call(
        &app,
        &token,
        "POST",
        "/api/v1/sync/delta-chunks",
        chunk_body(id, "disk-key", &bytes, 0),
    )
    .await;
    assert_eq!(status, StatusCode::CREATED);
    assert_eq!(retry["delta_id"], delta_id);
    assert_eq!(
        state.db.get_crdt_deltas_since(id, delta_id).unwrap().len(),
        1
    );
    drop(app);
    drop(state);
    std::fs::remove_file(path).unwrap();
}

#[tokio::test]
async fn chunked_transfer_rechecks_access_and_full_hash() {
    let (app, state, owner, vault, owner_token) = fixture();
    let user = Uuid::new_v4();
    state
        .db
        .create_user(&User {
            id: user,
            username: "editor".into(),
            password_hash: "hash".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
    state
        .db
        .add_vault_member(vault, user, "editor", owner)
        .unwrap();
    let editor_token = token(&state, user);
    let id = Uuid::new_v4();
    create(&app, &owner_token, vault, id, "large.md").await;
    let bytes = vec![42_u8; 5 * 1024 * 1024 + 2];
    assert_eq!(
        call(
            &app,
            &editor_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            chunk_body(id, "revoked-key", &bytes, 0)
        )
        .await
        .0,
        StatusCode::ACCEPTED
    );
    state
        .db
        .add_vault_member(vault, user, "viewer", owner)
        .unwrap();
    assert_eq!(
        call(
            &app,
            &editor_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            chunk_body(id, "revoked-key", &bytes, 1024 * 1024)
        )
        .await
        .0,
        StatusCode::UNAUTHORIZED
    );
    let mut changed = bytes.clone();
    changed[0] = 43;
    let mut wrong_chunk = chunk_body(id, "revoked-key", &changed, 0);
    wrong_chunk["sha256"] = chunk_body(id, "revoked-key", &bytes, 0)["sha256"].clone();
    // Even another authorized user cannot take over an in-progress upload key.
    assert_eq!(
        call(
            &app,
            &owner_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            wrong_chunk.clone()
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    state
        .db
        .add_vault_member(vault, user, "editor", owner)
        .unwrap();
    assert_eq!(
        call(
            &app,
            &editor_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            wrong_chunk
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
    for offset in (0..bytes.len()).step_by(1024 * 1024) {
        let mut bad_hash = chunk_body(id, "bad-hash", &bytes, offset);
        bad_hash["sha256"] = json!("00".repeat(32));
        let (status, _) = call(
            &app,
            &owner_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            bad_hash,
        )
        .await;
        assert_eq!(
            status,
            if offset + 1024 * 1024 < bytes.len() {
                StatusCode::ACCEPTED
            } else {
                StatusCode::BAD_REQUEST
            }
        );
    }
    assert!(state.db.get_crdt_deltas_since(id, 0).unwrap().is_empty());
    let version = state.db.get_document_by_id(id).unwrap().unwrap().version;
    state
        .db
        .delete_document_authorized(id, version, "delete-key", owner)
        .unwrap();
    assert_eq!(
        call(
            &app,
            &editor_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            chunk_body(id, "revoked-key", &bytes, 1024 * 1024)
        )
        .await
        .0,
        StatusCode::CONFLICT
    );
}

#[tokio::test]
async fn chunk_upload_reserves_per_user_and_global_disk_budgets() {
    let (app, state, owner, vault, owner_token) = fixture();
    let id = Uuid::new_v4();
    create(&app, &owner_token, vault, id, "large.md").await;
    let bytes = vec![42_u8; 1024 * 1024];
    let reserve = |key: &str| {
        let mut body = chunk_body(id, key, &bytes, 0);
        body["total_size"] = json!(256 * 1024 * 1024);
        body
    };
    assert_eq!(
        call(
            &app,
            &owner_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            reserve("reserved-owner")
        )
        .await
        .0,
        StatusCode::ACCEPTED
    );
    assert_eq!(
        call(
            &app,
            &owner_token,
            "POST",
            "/api/v1/sync/delta-chunks",
            reserve("owner-overflow")
        )
        .await
        .0,
        StatusCode::TOO_MANY_REQUESTS
    );
    for n in 0..2 {
        let user = Uuid::new_v4();
        state
            .db
            .create_user(&User {
                id: user,
                username: format!("editor-{n}"),
                password_hash: "hash".into(),
                created_at: 1,
                updated_at: 1,
            })
            .unwrap();
        state
            .db
            .add_vault_member(vault, user, "editor", owner)
            .unwrap();
        let status = call(
            &app,
            &token(&state, user),
            "POST",
            "/api/v1/sync/delta-chunks",
            reserve(&format!("reserved-editor-{n}")),
        )
        .await
        .0;
        assert_eq!(
            status,
            if n == 0 {
                StatusCode::ACCEPTED
            } else {
                StatusCode::TOO_MANY_REQUESTS
            }
        );
    }
}

mod live {
    use super::*;
    use futures_util::{SinkExt, StreamExt};
    use std::time::Duration;
    use tokio::{net::TcpStream, time::timeout};
    use tokio_tungstenite::{
        MaybeTlsStream, WebSocketStream, connect_async,
        tungstenite::{
            Error, Message, client::IntoClientRequest, protocol::frame::coding::CloseCode,
        },
    };

    type Socket = WebSocketStream<MaybeTlsStream<TcpStream>>;

    async fn listen(app: &Router) -> (std::net::SocketAddr, tokio::task::JoinHandle<()>) {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = listener.local_addr().unwrap();
        let app = app.clone();
        let task = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
        (address, task)
    }

    async fn connect(
        address: std::net::SocketAddr,
        vault: Uuid,
        token: &str,
    ) -> Result<Socket, Error> {
        let mut request = format!("ws://{address}/api/v1/vaults/{vault}/live")
            .into_client_request()
            .unwrap();
        request
            .headers_mut()
            .insert("authorization", format!("Bearer {token}").parse().unwrap());
        connect_async(request).await.map(|(socket, _)| socket)
    }

    async fn send(socket: &mut Socket, value: Value) {
        socket
            .send(Message::Text(value.to_string().into()))
            .await
            .unwrap();
    }

    async fn receive(socket: &mut Socket) -> Message {
        loop {
            match socket.next().await.unwrap().unwrap() {
                Message::Ping(data) => socket.send(Message::Pong(data)).await.unwrap(),
                other => return other,
            }
        }
    }

    async fn event(socket: &mut Socket) -> Value {
        let message = timeout(Duration::from_secs(3), receive(socket))
            .await
            .expect("live event timed out");
        serde_json::from_str(message.to_text().unwrap()).unwrap()
    }

    async fn quiet(socket: &mut Socket) {
        assert!(
            timeout(Duration::from_millis(125), receive(socket))
                .await
                .is_err(),
            "unsubscribed room or uncommitted data produced an event"
        );
    }

    async fn subscribe(socket: &mut Socket, documents: &[Uuid]) {
        send(socket, json!({"type":"subscribe","document_ids":documents})).await;
        assert_eq!(
            event(socket).await,
            json!({"type":"subscribed","document_ids":documents})
        );
    }

    fn add_user(state: &AppState, username: &str) -> (Uuid, String) {
        let id = Uuid::new_v4();
        state
            .db
            .create_user(&User {
                id,
                username: username.into(),
                password_hash: "test".into(),
                created_at: 1,
                updated_at: 1,
            })
            .unwrap();
        (id, token(state, id))
    }

    #[tokio::test]
    async fn live_events_reference_only_committed_deltas_in_subscribed_rooms() {
        let (app, state, owner, vault, owner_token) = fixture();
        let (editor, editor_token) = add_user(&state, "editor");
        state
            .db
            .add_vault_member(vault, editor, "editor", owner)
            .unwrap();
        let note = Uuid::new_v4();
        let other_note = Uuid::new_v4();
        create(&app, &owner_token, vault, note, "one.md").await;
        create(&app, &owner_token, vault, other_note, "two.md").await;
        let (address, server) = listen(&app).await;
        let mut bob = connect(address, vault, &editor_token).await.unwrap();
        let mut other = connect(address, vault, &owner_token).await.unwrap();
        subscribe(&mut bob, &[note]).await;
        subscribe(&mut other, &[other_note]).await;

        let (status, committed) = call(
            &app,
            &owner_token,
            "POST",
            "/api/v1/sync/deltas",
            push(note, "live-small"),
        )
        .await;
        assert_eq!(status, StatusCode::CREATED);
        assert_eq!(
            event(&mut bob).await,
            json!({
                "type":"delta","document_id":note,"delta_id":committed["delta_id"]
            })
        );
        let (status, read_back) = call(
            &app,
            &editor_token,
            "GET",
            &format!("/api/v1/sync/deltas/{note}"),
            Value::Null,
        )
        .await;
        assert_eq!(status, StatusCode::OK);
        assert_eq!(read_back["deltas"][0]["id"], committed["delta_id"]);
        quiet(&mut other).await;

        let bytes = vec![29_u8; 1024 * 1024 + 5];
        let route = "/api/v1/sync/delta-chunks";
        let (status, _) = call(
            &app,
            &owner_token,
            "POST",
            route,
            chunk_body(note, "live-chunk", &bytes, 0),
        )
        .await;
        assert_eq!(status, StatusCode::ACCEPTED);
        quiet(&mut bob).await;
        let (status, complete) = call(
            &app,
            &owner_token,
            "POST",
            route,
            chunk_body(note, "live-chunk", &bytes, 1024 * 1024),
        )
        .await;
        assert_eq!(status, StatusCode::CREATED);
        assert_eq!(
            event(&mut bob).await,
            json!({
                "type":"delta","document_id":note,"delta_id":complete["delta_id"]
            })
        );
        quiet(&mut other).await;
        server.abort();
    }

    #[tokio::test]
    async fn live_presence_binds_identity_and_access_revocation_closes_socket() {
        let (app, state, owner, vault, owner_token) = fixture();
        let (editor, editor_token) = add_user(&state, "Bob");
        let (outsider, outsider_token) = add_user(&state, "Charlie");
        state
            .db
            .add_vault_member(vault, editor, "editor", owner)
            .unwrap();
        let other_vault = Uuid::new_v4();
        state
            .db
            .create_vault(&Vault {
                id: other_vault,
                owner_id: outsider,
                name: "other vault".into(),
                created_at: 1,
                updated_at: 1,
            })
            .unwrap();
        state
            .db
            .add_vault_member(other_vault, editor, "viewer", outsider)
            .unwrap();
        let note = Uuid::new_v4();
        let other_note = Uuid::new_v4();
        create(&app, &owner_token, vault, note, "one.md").await;
        create(&app, &outsider_token, other_vault, other_note, "other.md").await;
        let (address, server) = listen(&app).await;
        assert!(matches!(
            connect(address, vault, &outsider_token).await,
            Err(Error::Http(response)) if response.status() == StatusCode::UNAUTHORIZED
        ));
        let mut wrong_room = connect(address, vault, &editor_token).await.unwrap();
        send(
            &mut wrong_room,
            json!({"type":"subscribe","document_ids":[other_note]}),
        )
        .await;
        assert!(matches!(
            timeout(Duration::from_secs(3), receive(&mut wrong_room)).await.unwrap(),
            Message::Close(Some(frame)) if frame.code == CloseCode::Policy && frame.reason == "Live session closed"
        ));

        let mut alice = connect(address, vault, &owner_token).await.unwrap();
        let mut bob = connect(address, vault, &editor_token).await.unwrap();
        subscribe(&mut alice, &[note]).await;
        subscribe(&mut bob, &[note]).await;
        let update = json!({"type":"presence","document_id":note,"anchor":"AQI=","head":"AwQ="});
        send(&mut bob, update.clone()).await;
        let peer = event(&mut alice).await;
        assert_eq!(peer["type"], "presence");
        assert_eq!(peer["name"], "Bob");
        assert_eq!(peer["anchor"], "AQI=");
        assert_eq!(peer["head"], "AwQ=");
        assert!(Uuid::parse_str(peer["participant_id"].as_str().unwrap()).is_ok());
        quiet(&mut bob).await;

        send(&mut bob, json!({"type":"presence_leave"})).await;
        assert_eq!(
            event(&mut alice).await,
            json!({
                "type":"presence_left","document_id":note,"participant_id":peer["participant_id"]
            })
        );
        send(&mut bob, update).await;
        assert_eq!(event(&mut alice).await, peer);

        let revoke = format!("/api/v1/vaults/{vault}/members/{editor}");
        assert_eq!(
            call(&app, &editor_token, "DELETE", &revoke, Value::Null)
                .await
                .0,
            StatusCode::UNAUTHORIZED
        );
        assert_eq!(
            call(&app, &owner_token, "DELETE", &revoke, Value::Null)
                .await
                .0,
            StatusCode::NO_CONTENT
        );
        assert_eq!(
            event(&mut alice).await,
            json!({
                "type":"presence_left","document_id":note,"participant_id":peer["participant_id"]
            })
        );
        assert!(matches!(
            timeout(Duration::from_secs(3), receive(&mut bob)).await.unwrap(),
            Message::Close(Some(frame)) if frame.code == CloseCode::Policy && frame.reason == "vault_access_revoked"
        ));
        assert!(matches!(
            connect(address, vault, &editor_token).await,
            Err(Error::Http(response)) if response.status() == StatusCode::UNAUTHORIZED
        ));
        assert_eq!(
            call(
                &app,
                &editor_token,
                "GET",
                &format!("/api/v1/sync/deltas/{note}"),
                Value::Null
            )
            .await
            .0,
            StatusCode::UNAUTHORIZED
        );
        server.abort();
    }
}
