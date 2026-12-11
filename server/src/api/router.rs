use crate::api::handlers_attachment;
use crate::api::handlers_auth::{login, register};
use crate::api::handlers_device::{create_device_challenge, list_devices, register_device};
use crate::api::handlers_health::health_check;
use crate::api::handlers_sync::{
    compact_document, download_delta_chunk, download_snapshot_chunk, pull_deltas, push_delta,
    push_delta_chunk,
};
use crate::api::handlers_vault::{
    add_member, create_vault, delete_document, list_documents, list_vaults, remove_member,
    rename_document, upsert_document,
};
use crate::api::live;
use crate::api::state::AppState;
use axum::Router;
use axum::extract::{DefaultBodyLimit, MatchedPath, Request};
use axum::routing::{get, patch, post};
use tower_http::cors::{Any, CorsLayer};
use tower_http::trace::TraceLayer;

pub fn create_router(state: AppState) -> Router {
    let cors = CorsLayer::new()
        .allow_origin(Any)
        .allow_methods(Any)
        .allow_headers(Any);

    let auth_routes: Router<AppState> = Router::new()
        .route("/api/v1/auth/register", post(register))
        .route("/api/v1/auth/login", post(login))
        .layer(DefaultBodyLimit::max(32 * 1024)); // 32 KB payload limit for auth endpoints

    let device_routes: Router<AppState> = Router::new()
        .route("/api/v1/devices/challenge", post(create_device_challenge))
        .route("/api/v1/devices/register", post(register_device))
        .route("/api/v1/devices", get(list_devices))
        .layer(DefaultBodyLimit::max(64 * 1024)); // 64 KB limit for device endpoints

    let sync_routes: Router<AppState> = Router::new()
        .route("/api/v1/vaults", post(create_vault).get(list_vaults))
        .route(
            "/api/v1/vaults/{vault_id}/members",
            post(add_member).get(super::invites::list_members),
        )
        .route(
            "/api/v1/vaults/{vault_id}/members/{user_id}",
            axum::routing::delete(remove_member),
        )
        .route("/api/v1/vaults/{vault_id}/live", get(live::upgrade))
        .route(
            "/api/v1/vaults/{vault_id}/documents",
            post(upsert_document).get(list_documents),
        )
        .route(
            "/api/v1/documents/{document_id}",
            patch(rename_document).delete(delete_document),
        )
        .route(
            "/api/v1/sync/delta-chunks",
            post(push_delta_chunk).layer(DefaultBodyLimit::max(1500000)),
        )
        .route(
            "/api/v1/sync/delta-chunks/{document_id}/{delta_id}",
            get(download_delta_chunk),
        )
        .route("/api/v1/sync/deltas", post(push_delta))
        .route("/api/v1/sync/deltas/{document_id}", get(pull_deltas))
        .route("/api/v1/sync/compact/{document_id}", post(compact_document))
        .route(
            "/api/v1/sync/snapshot-chunks/{document_id}/{snapshot_id}",
            get(download_snapshot_chunk),
        )
        .layer(DefaultBodyLimit::max(10 * 1024 * 1024)); // 10 MB payload ceiling for sync

    let attachment_routes: Router<AppState> = Router::new()
        .route(
            "/api/v1/vaults/{vault_id}/attachments",
            post(handlers_attachment::start).get(handlers_attachment::list),
        )
        .route(
            "/api/v1/vaults/{vault_id}/attachments/{attachment_id}",
            get(handlers_attachment::metadata).delete(handlers_attachment::cancel),
        )
        .route(
            "/api/v1/vaults/{vault_id}/attachments/{attachment_id}/chunks",
            axum::routing::put(handlers_attachment::upload)
                .get(handlers_attachment::download)
                .layer(DefaultBodyLimit::max(1024 * 1024)),
        )
        .layer(DefaultBodyLimit::max(16 * 1024));

    Router::new()
        .route("/health", get(health_check))
        .route("/api/v1/server-state", get(super::recovery::server_state))
        .merge(auth_routes)
        .merge(device_routes)
        .merge(sync_routes)
        .merge(attachment_routes)
        .merge(super::history::routes())
        .merge(super::invites::routes())
        .layer(cors)
        .layer(
            TraceLayer::new_for_http().make_span_with(|request: &Request| {
                let route = request
                    .extensions()
                    .get::<MatchedPath>()
                    .map_or("<unmatched>", MatchedPath::as_str);
                tracing::debug_span!("http_request", method = %request.method(), route)
            }),
        )
        .layer(axum::middleware::from_fn_with_state(
            state.clone(),
            super::recovery::fence,
        ))
        .with_state(state)
}
