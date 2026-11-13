use crate::api::middleware::AuthenticatedUser;
use crate::api::models::{DeviceChallengeResponse, DeviceResponse, RegisterDeviceRequest};
use crate::api::state::AppState;
use crate::crypto::device::verify_device_signature_hex;
use crate::db::models::Device;
use crate::error::ServerError;
use axum::Json;
use axum::extract::State;
use axum::http::StatusCode;
use std::time::{SystemTime, UNIX_EPOCH};

pub async fn create_device_challenge(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
) -> Result<(StatusCode, Json<DeviceChallengeResponse>), ServerError> {
    // Issue a 5-minute (300 seconds) single-use challenge nonce for the user
    let (challenge, expires_at) = state.db.create_device_challenge(auth.user_id, 300)?;

    Ok((
        StatusCode::CREATED,
        Json(DeviceChallengeResponse {
            challenge,
            expires_at,
        }),
    ))
}

pub async fn register_device(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Json(req): Json<RegisterDeviceRequest>,
) -> Result<(StatusCode, Json<DeviceResponse>), ServerError> {
    if req.device_id.trim().is_empty() {
        return Err(ServerError::BadRequest(
            "Device ID must not be empty".to_string(),
        ));
    }
    if req.device_name.trim().is_empty() {
        return Err(ServerError::BadRequest(
            "Device name must not be empty".to_string(),
        ));
    }

    // 1. Consume server-issued, unexpired, single-use challenge nonce
    state
        .db
        .consume_device_challenge(&req.challenge, auth.user_id)?;

    // 2. Verify cryptographic challenge signature with device public key
    verify_device_signature_hex(&req.public_key, req.challenge.as_bytes(), &req.signature)?;

    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
        .as_secs();

    let device = Device {
        id: req.device_id.clone(),
        user_id: auth.user_id,
        device_name: req.device_name.clone(),
        public_key: req.public_key.clone(),
        created_at: now,
        last_seen_at: now,
    };

    state.db.register_device(&device)?;

    Ok((
        StatusCode::CREATED,
        Json(DeviceResponse {
            id: device.id,
            device_name: device.device_name,
            public_key: device.public_key,
            created_at: device.created_at,
            last_seen_at: device.last_seen_at,
        }),
    ))
}

pub async fn list_devices(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
) -> Result<Json<Vec<DeviceResponse>>, ServerError> {
    let devices = state.db.list_devices_for_user(auth.user_id)?;
    let res: Vec<DeviceResponse> = devices
        .into_iter()
        .map(|d| DeviceResponse {
            id: d.id,
            device_name: d.device_name,
            public_key: d.public_key,
            created_at: d.created_at,
            last_seen_at: d.last_seen_at,
        })
        .collect();

    Ok(Json(res))
}
