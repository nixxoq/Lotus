use crate::api::models::{AuthResponse, LoginRequest, RegisterRequest};
use crate::api::state::AppState;
use crate::crypto::password::{hash_password, verify_password};
use crate::crypto::token::{TokenClaims, create_session_token};
use crate::db::models::User;
use crate::error::ServerError;
use axum::Json;
use axum::extract::{ConnectInfo, FromRequestParts, State};
use axum::http::request::Parts;
use axum::http::{HeaderMap, StatusCode};
use std::convert::Infallible;
use std::net::{IpAddr, SocketAddr};
use std::time::{SystemTime, UNIX_EPOCH};
use uuid::Uuid;

/// Extractor for connection peer socket address, with fallback for unit tests.
#[derive(Clone, Copy, Debug)]
pub struct ClientPeerAddr(pub SocketAddr);

impl<S> FromRequestParts<S> for ClientPeerAddr
where
    S: Send + Sync,
{
    type Rejection = Infallible;

    async fn from_request_parts(parts: &mut Parts, _state: &S) -> Result<Self, Self::Rejection> {
        if let Some(connect_info) = parts.extensions.get::<ConnectInfo<SocketAddr>>() {
            return Ok(ClientPeerAddr(connect_info.0));
        }
        Ok(ClientPeerAddr(SocketAddr::from(([127, 0, 0, 1], 0))))
    }
}

/// Resolves client IP. If peer_ip is untrusted, proxy headers are ignored to prevent spoofing.
/// If trusted, X-Forwarded-For is parsed right-to-left skipping intermediate trusted proxies.
pub fn resolve_client_ip(
    peer_ip: IpAddr,
    headers: &HeaderMap,
    trusted_proxies: &[IpAddr],
) -> IpAddr {
    if trusted_proxies.is_empty() || !trusted_proxies.contains(&peer_ip) {
        return peer_ip;
    }

    if let Some(xff) = headers.get("x-forwarded-for")
        && let Ok(xff_str) = xff.to_str()
    {
        let parts: Vec<&str> = xff_str.split(',').map(|s| s.trim()).collect();
        for part in parts.iter().rev() {
            if let Ok(ip) = part.parse::<IpAddr>()
                && !trusted_proxies.contains(&ip)
            {
                return ip;
            }
        }
    }

    if let Some(xri) = headers.get("x-real-ip")
        && let Ok(xri_str) = xri.to_str()
        && let Ok(ip) = xri_str.trim().parse::<IpAddr>()
    {
        return ip;
    }

    peer_ip
}

/// Backward-compatible string extraction helper.
pub fn extract_client_ip(
    peer_ip: IpAddr,
    headers: &HeaderMap,
    trusted_proxies: &[IpAddr],
) -> String {
    resolve_client_ip(peer_ip, headers, trusted_proxies).to_string()
}

pub async fn register(
    State(state): State<AppState>,
    ClientPeerAddr(peer_addr): ClientPeerAddr,
    headers: HeaderMap,
    Json(req): Json<RegisterRequest>,
) -> Result<(StatusCode, Json<AuthResponse>), ServerError> {
    let trimmed_username = req.username.trim();
    if trimmed_username.len() < 3 || trimmed_username.len() > 64 {
        return Err(ServerError::BadRequest(
            "Username must be between 3 and 64 characters".to_string(),
        ));
    }
    if req.password.len() < 8 || req.password.len() > 256 {
        return Err(ServerError::BadRequest(
            "Password must be between 8 and 256 characters long".to_string(),
        ));
    }

    let peer_ip = peer_addr.ip();
    let client_ip = resolve_client_ip(peer_ip, &headers, &state.config.trusted_proxies);

    state
        .rate_limiter
        .check_and_record_auth(trimmed_username, Some(&client_ip.to_string()))?;

    let password_hash = hash_password(&req.password, state.config.pbkdf2_iterations)?;

    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
        .as_secs();

    let user_id = Uuid::new_v4();
    let user = User {
        id: user_id,
        username: trimmed_username.to_string(),
        password_hash,
        created_at: now,
        updated_at: now,
    };

    state.db.create_user(&user)?;

    let device_id = req
        .device_name
        .unwrap_or_else(|| "default_device".to_string());
    let claims = TokenClaims::new(user_id, device_id, state.config.token_duration_secs)?;
    let token = create_session_token(&claims, &state.config.jwt_secret)?;

    Ok((
        StatusCode::CREATED,
        Json(AuthResponse {
            user_id,
            username: user.username,
            token,
            expires_at: claims.expires_at,
        }),
    ))
}

pub async fn login(
    State(state): State<AppState>,
    ClientPeerAddr(peer_addr): ClientPeerAddr,
    headers: HeaderMap,
    Json(req): Json<LoginRequest>,
) -> Result<Json<AuthResponse>, ServerError> {
    let trimmed_username = req.username.trim();
    if trimmed_username.is_empty() || trimmed_username.len() > 64 {
        return Err(ServerError::InvalidCredentials);
    }

    let peer_ip = peer_addr.ip();
    let client_ip = resolve_client_ip(peer_ip, &headers, &state.config.trusted_proxies);

    state
        .rate_limiter
        .check_and_record_auth(trimmed_username, Some(&client_ip.to_string()))?;

    let user = state
        .db
        .get_user_by_username(trimmed_username)?
        .ok_or(ServerError::InvalidCredentials)?;

    let valid = verify_password(&req.password, &user.password_hash)?;
    if !valid {
        return Err(ServerError::InvalidCredentials);
    }

    let device_id = req
        .device_name
        .unwrap_or_else(|| "default_device".to_string());
    let claims = TokenClaims::new(user.id, device_id, state.config.token_duration_secs)?;
    let token = create_session_token(&claims, &state.config.jwt_secret)?;

    Ok(Json(AuthResponse {
        user_id: user.id,
        username: user.username,
        token,
        expires_at: claims.expires_at,
    }))
}
