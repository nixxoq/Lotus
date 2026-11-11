use axum::Json;
use axum::http::StatusCode;
use axum::response::{IntoResponse, Response};
use serde_json::json;
use thiserror::Error;

/// Core error hierarchy for the KnowledgeBase synchronization server.
#[derive(Error, Debug)]
pub enum ServerError {
    #[error("Database error: {0}")]
    Database(#[from] rusqlite::Error),

    #[error("Cryptographic error: {0}")]
    Crypto(String),

    #[error("Invalid username or password")]
    InvalidCredentials,

    #[error("Invalid or malformed authentication token")]
    InvalidToken,

    #[error("Authentication token has expired")]
    TokenExpired,

    #[error("User already exists: {0}")]
    UserAlreadyExists(String),

    #[error("Device already registered: {0}")]
    DeviceAlreadyRegistered(String),

    #[error("Resource not found: {0}")]
    NotFound(String),

    #[error("Unauthorized: {0}")]
    Unauthorized(String),

    #[error("Bad request: {0}")]
    BadRequest(String),

    #[error("This invite is expired, revoked, already used, or invalid")]
    InviteUnavailable,

    #[error("This invite requires a password")]
    InvitePasswordRequired,

    #[error("Incorrect invite password")]
    InvitePasswordInvalid,

    #[error("Conflict: {message}")]
    Conflict { code: &'static str, message: String },

    #[error("Invalid cryptographic signature")]
    InvalidSignature,

    #[error("Configuration error: {0}")]
    Config(String),

    #[error("Too many requests: {0}")]
    RateLimited(String),

    #[error("Internal server error: {0}")]
    Internal(String),
}

impl IntoResponse for ServerError {
    fn into_response(self) -> Response {
        let (status, error_code, message) = match &self {
            Self::Database(err) => (
                StatusCode::INTERNAL_SERVER_ERROR,
                "DATABASE_ERROR",
                format!("Database error: {err}"),
            ),
            Self::Crypto(msg) => (
                StatusCode::INTERNAL_SERVER_ERROR,
                "CRYPTO_ERROR",
                msg.clone(),
            ),
            Self::InvalidCredentials => (
                StatusCode::UNAUTHORIZED,
                "INVALID_CREDENTIALS",
                self.to_string(),
            ),
            Self::InvalidToken => (StatusCode::UNAUTHORIZED, "INVALID_TOKEN", self.to_string()),
            Self::TokenExpired => (StatusCode::UNAUTHORIZED, "TOKEN_EXPIRED", self.to_string()),
            Self::UserAlreadyExists(msg) => (
                StatusCode::CONFLICT,
                "USER_EXISTS",
                format!("User '{msg}' already exists"),
            ),
            Self::DeviceAlreadyRegistered(msg) => (
                StatusCode::CONFLICT,
                "DEVICE_EXISTS",
                format!("Device '{msg}' is already registered"),
            ),
            Self::NotFound(msg) => (StatusCode::NOT_FOUND, "NOT_FOUND", msg.clone()),
            Self::Unauthorized(msg) => (StatusCode::UNAUTHORIZED, "UNAUTHORIZED", msg.clone()),
            Self::BadRequest(msg) => (StatusCode::BAD_REQUEST, "BAD_REQUEST", msg.clone()),
            Self::InviteUnavailable => (
                StatusCode::NOT_FOUND,
                "INVITE_UNAVAILABLE",
                self.to_string(),
            ),
            Self::InvitePasswordRequired => (
                StatusCode::FORBIDDEN,
                "INVITE_PASSWORD_REQUIRED",
                self.to_string(),
            ),
            Self::InvitePasswordInvalid => (
                StatusCode::FORBIDDEN,
                "INVITE_PASSWORD_INVALID",
                self.to_string(),
            ),
            Self::Conflict { code, message } => (StatusCode::CONFLICT, *code, message.clone()),
            Self::InvalidSignature => (
                StatusCode::BAD_REQUEST,
                "INVALID_SIGNATURE",
                self.to_string(),
            ),
            Self::Config(msg) => (
                StatusCode::INTERNAL_SERVER_ERROR,
                "CONFIG_ERROR",
                msg.clone(),
            ),
            Self::RateLimited(msg) => (StatusCode::TOO_MANY_REQUESTS, "RATE_LIMITED", msg.clone()),
            Self::Internal(msg) => (
                StatusCode::INTERNAL_SERVER_ERROR,
                "INTERNAL_ERROR",
                msg.clone(),
            ),
        };

        let body = Json(json!({
            "error": error_code,
            "message": message,
            "status": status.as_u16(),
        }));

        (status, body).into_response()
    }
}
