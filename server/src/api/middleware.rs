use crate::api::state::AppState;
use crate::crypto::token::verify_session_token;
use crate::error::ServerError;
use axum::extract::FromRequestParts;
use axum::http::header::AUTHORIZATION;
use axum::http::request::Parts;
use uuid::Uuid;

/// Extracted authenticated user claims from the HTTP Authorization header.
#[derive(Clone, Debug)]
pub struct AuthenticatedUser {
    pub user_id: Uuid,
    pub device_id: String,
    pub expires_at: u64,
}

impl FromRequestParts<AppState> for AuthenticatedUser {
    type Rejection = ServerError;

    async fn from_request_parts(
        parts: &mut Parts,
        state: &AppState,
    ) -> Result<Self, Self::Rejection> {
        let auth_header = parts
            .headers
            .get(AUTHORIZATION)
            .ok_or_else(|| ServerError::Unauthorized("Missing Authorization header".to_string()))?
            .to_str()
            .map_err(|_| {
                ServerError::Unauthorized("Invalid Authorization header characters".to_string())
            })?;

        let token = auth_header
            .strip_prefix("Bearer ")
            .ok_or_else(|| {
                ServerError::Unauthorized(
                    "Authorization header must begin with 'Bearer '".to_string(),
                )
            })?
            .trim();

        let claims = verify_session_token(token, &state.config.jwt_secret)?;

        Ok(AuthenticatedUser {
            user_id: claims.user_id,
            device_id: claims.device_id,
            expires_at: claims.expires_at,
        })
    }
}
