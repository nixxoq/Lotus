use crate::error::ServerError;
use base64::Engine;
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use ring::hmac;
use serde::{Deserialize, Serialize};
use std::time::{SystemTime, UNIX_EPOCH};
use uuid::Uuid;

/// Claims contained in an authenticated session token.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TokenClaims {
    /// Unique user identifier.
    pub user_id: Uuid,
    /// Associated device identifier or client session string.
    pub device_id: String,
    /// Unix timestamp (seconds) when token was issued.
    pub issued_at: u64,
    /// Unix timestamp (seconds) after which token is expired.
    pub expires_at: u64,
    /// Random UUIDv4 providing entropy and uniqueness for tokens issued within the same second.
    pub nonce: String,
}

impl TokenClaims {
    /// Constructs a new TokenClaims for the specified user and device.
    pub fn new(user_id: Uuid, device_id: String, duration_secs: u64) -> Result<Self, ServerError> {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("System clock error: {e}")))?
            .as_secs();

        Ok(Self {
            user_id,
            device_id,
            issued_at: now,
            expires_at: now.saturating_add(duration_secs),
            nonce: Uuid::new_v4().to_string(),
        })
    }

    /// Checks if the token has expired relative to current system time.
    pub fn is_expired(&self) -> Result<bool, ServerError> {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("System clock error: {e}")))?
            .as_secs();
        Ok(now > self.expires_at)
    }
}

/// Generates a signed session token: `<base64url_claims>.<base64url_hmac_sha256>`.
pub fn create_session_token(claims: &TokenClaims, secret: &[u8]) -> Result<String, ServerError> {
    if secret.len() < 32 {
        return Err(ServerError::Crypto(
            "HMAC secret must be at least 32 bytes".to_string(),
        ));
    }

    let claims_json = serde_json::to_vec(claims)
        .map_err(|e| ServerError::Internal(format!("Failed to serialize claims: {e}")))?;
    let claims_b64 = URL_SAFE_NO_PAD.encode(&claims_json);

    let key = hmac::Key::new(hmac::HMAC_SHA256, secret);
    let tag = hmac::sign(&key, claims_b64.as_bytes());
    let sig_b64 = URL_SAFE_NO_PAD.encode(tag.as_ref());

    Ok(format!("{claims_b64}.{sig_b64}"))
}

/// Verifies a signed session token and returns the decoded TokenClaims if valid and not expired.
pub fn verify_session_token(token: &str, secret: &[u8]) -> Result<TokenClaims, ServerError> {
    if secret.len() < 32 {
        return Err(ServerError::Crypto(
            "HMAC secret must be at least 32 bytes".to_string(),
        ));
    }

    let mut parts = token.split('.');
    let claims_b64 = parts.next().ok_or(ServerError::InvalidToken)?;
    let sig_b64 = parts.next().ok_or(ServerError::InvalidToken)?;

    if parts.next().is_some() {
        // Token must have exactly two segments: payload and signature
        return Err(ServerError::InvalidToken);
    }

    let sig_bytes = URL_SAFE_NO_PAD
        .decode(sig_b64)
        .map_err(|_| ServerError::InvalidToken)?;

    let key = hmac::Key::new(hmac::HMAC_SHA256, secret);
    hmac::verify(&key, claims_b64.as_bytes(), &sig_bytes).map_err(|_| ServerError::InvalidToken)?;

    let claims_json = URL_SAFE_NO_PAD
        .decode(claims_b64)
        .map_err(|_| ServerError::InvalidToken)?;

    let claims: TokenClaims =
        serde_json::from_slice(&claims_json).map_err(|_| ServerError::InvalidToken)?;

    if claims.is_expired()? {
        return Err(ServerError::TokenExpired);
    }

    Ok(claims)
}
