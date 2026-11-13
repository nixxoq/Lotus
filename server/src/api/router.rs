use crate::api::handlers_auth::{login, register};
use crate::api::handlers_device::{create_device_challenge, list_devices, register_device};
use crate::api::handlers_health::health_check;
use crate::api::state::AppState;
use axum::Router;
use axum::extract::{DefaultBodyLimit, MatchedPath, Request};
use axum::routing::{get, post};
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

    Router::new()
        .route("/health", get(health_check))
        .merge(auth_routes)
        .merge(device_routes)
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
        .with_state(state)
}
