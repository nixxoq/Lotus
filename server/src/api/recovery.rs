use super::AppState;
use crate::error::ServerError;
use axum::{
    Json,
    extract::{Request, State},
    http::HeaderValue,
    middleware::Next,
    response::{IntoResponse, Response},
};

pub(super) async fn server_state(State(state): State<AppState>) -> impl IntoResponse {
    Json(state.db.recovery_state().clone())
}

pub(super) async fn fence(State(state): State<AppState>, request: Request, next: Next) -> Response {
    let recovery = state.db.recovery_state();
    let path = request.uri().path();
    let exempt = !path.starts_with("/api/")
        || path == "/api/v1/server-state"
        || path.starts_with("/api/v1/auth/");
    let provided = request.headers().get("x-lotus-generation");
    let error = if exempt {
        None
    } else if provided.is_some_and(|v| v.as_bytes() != recovery.generation.as_bytes()) {
        Some((
            "SERVER_RESTORED",
            "Server state was restored. Recover synchronization before retrying.",
        ))
    } else if recovery.restored && provided.is_none() {
        Some((
            "CLIENT_UPGRADE_REQUIRED",
            "This server was restored. Upgrade the client to recover synchronization.",
        ))
    } else {
        None
    };
    let mut response = match error {
        Some((code, message)) => ServerError::Conflict {
            code,
            message: message.into(),
        }
        .into_response(),
        None => next.run(request).await,
    };
    response.headers_mut().insert(
        "x-lotus-generation",
        HeaderValue::from_str(&recovery.generation).expect("stored UUID generation"),
    );
    response
        .headers_mut()
        .insert("cache-control", HeaderValue::from_static("no-store"));
    response
}
