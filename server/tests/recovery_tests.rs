mod support;

use axum::{
    body::Body,
    http::{Request, StatusCode},
};
use http_body_util::BodyExt;
use lotus_server::{
    api::{AppState, create_router},
    db::Database,
};
use tower::ServiceExt;

#[tokio::test]
async fn generations_fence_requests_before_authentication_or_mutation() {
    let app = create_router(AppState::new(
        Database::open_in_memory().unwrap(),
        support::test_config(),
    ));
    let state = app
        .clone()
        .oneshot(
            Request::builder()
                .uri("/api/v1/server-state")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(state.status(), StatusCode::OK);
    let generation = state.headers()["x-lotus-generation"].clone();
    let body: serde_json::Value =
        serde_json::from_slice(&state.into_body().collect().await.unwrap().to_bytes()).unwrap();
    assert_eq!(body["generation"], generation.to_str().unwrap());
    assert_eq!(body["restore_protocol"], 1);
    let stale = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/vaults")
                .header("x-lotus-generation", "00000000-0000-0000-0000-000000000000")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(stale.status(), StatusCode::CONFLICT);
    assert_eq!(stale.headers()["x-lotus-generation"], generation);
    let body: serde_json::Value =
        serde_json::from_slice(&stale.into_body().collect().await.unwrap().to_bytes()).unwrap();
    assert_eq!(body["error"], "SERVER_RESTORED");
    let current = app
        .oneshot(
            Request::builder()
                .uri("/api/v1/vaults")
                .header("x-lotus-generation", generation)
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(current.status(), StatusCode::UNAUTHORIZED);
}

#[tokio::test]
async fn restored_servers_require_generation_even_for_reads_and_websocket_upgrade() {
    let root = std::env::temp_dir().join(format!("lotus-recovery-{}", uuid::Uuid::new_v4()));
    lotus_server::operator::initialize(&root).unwrap();
    let mut bytes = Vec::new();
    lotus_server::operator::backup(&root, &mut bytes, std::time::Duration::from_secs(5)).unwrap();
    lotus_server::operator::restore(&root, bytes.as_slice()).unwrap();
    let db = Database::open(root.join("instance/server.sqlite").to_str().unwrap()).unwrap();
    let app = create_router(AppState::new(db, support::test_config()));
    for uri in [
        "/api/v1/vaults",
        "/api/v1/vaults/00000000-0000-0000-0000-000000000000/live",
    ] {
        let response = app
            .clone()
            .oneshot(Request::builder().uri(uri).body(Body::empty()).unwrap())
            .await
            .unwrap();
        assert_eq!(response.status(), StatusCode::CONFLICT);
        let body: serde_json::Value =
            serde_json::from_slice(&response.into_body().collect().await.unwrap().to_bytes())
                .unwrap();
        assert_eq!(body["error"], "CLIENT_UPGRADE_REQUIRED");
    }
    let state = app
        .oneshot(
            Request::builder()
                .uri("/api/v1/server-state")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(state.status(), StatusCode::OK);
    assert_eq!(state.headers()["cache-control"], "no-store");
    std::fs::remove_dir_all(root).unwrap();
}
