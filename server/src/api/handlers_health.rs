use crate::api::models::HealthResponse;
use axum::{Json, extract::State};

pub async fn health_check(
    State(state): State<super::AppState>,
) -> Result<Json<HealthResponse>, crate::error::ServerError> {
    state.db.check_ready()?;
    Ok(Json(HealthResponse {
        status: "ok".to_string(),
        version: env!("CARGO_PKG_VERSION").to_string(),
    }))
}
