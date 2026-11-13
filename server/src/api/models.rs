use serde::{Deserialize, Serialize};
use uuid::Uuid;

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct HealthResponse {
    pub status: String,
    pub version: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct RegisterRequest {
    pub username: String,
    pub password: String,
    pub device_name: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct LoginRequest {
    pub username: String,
    pub password: String,
    pub device_name: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct AuthResponse {
    pub user_id: Uuid,
    pub username: String,
    pub token: String,
    pub expires_at: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeviceChallengeResponse {
    pub challenge: String,
    pub expires_at: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct RegisterDeviceRequest {
    pub device_id: String,
    pub device_name: String,
    pub public_key: String, // 32-byte Ed25519 public key hex
    pub challenge: String,  // Message that was signed
    pub signature: String,  // 64-byte Ed25519 signature hex
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeviceResponse {
    pub id: String,
    pub device_name: String,
    pub public_key: String,
    pub created_at: u64,
    pub last_seen_at: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct CreateVaultRequest {
    pub name: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct VaultResponse {
    pub id: Uuid,
    pub name: String,
    pub owner_id: Uuid,
    pub created_at: u64,
    pub role: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct AddMemberRequest {
    pub user_id: Uuid,
    pub role: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct UpsertDocumentRequest {
    pub id: Option<Uuid>,
    pub path: String,
    pub clock_vector_base64: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DocumentResponse {
    pub id: Uuid,
    pub vault_id: Uuid,
    pub path: String,
    pub clock_vector_base64: Option<String>,
    pub created_at: u64,
    pub updated_at: u64,
    pub version: u64,
    pub deleted: bool,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct RenameDocumentRequest {
    pub path: String,
    pub expected_version: u64,
    pub idempotency_key: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeleteDocumentRequest {
    pub expected_version: u64,
    pub idempotency_key: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct SyncPushRequest {
    pub document_id: Uuid,
    pub client_id: u64,
    pub clock: u32,
    pub delta_base64: String,
    #[serde(default)]
    pub idempotency_key: Option<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeltaChunkRequest {
    pub document_id: Uuid,
    pub client_id: u64,
    pub clock: u32,
    pub idempotency_key: String,
    pub total_size: u64,
    pub sha256: String,
    pub offset: u64,
    pub chunk_base64: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct ChunkQuery {
    pub offset: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct PullQuery {
    pub after_id: Option<i64>,
    pub limit: Option<i64>,
    pub snapshot: Option<u8>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeltaResponse {
    pub id: i64,
    pub client_id: u64,
    pub clock: u32,
    pub delta_base64: String,
    #[serde(skip_serializing_if = "Option::is_none", default)]
    pub total_size: Option<usize>,
    #[serde(skip_serializing_if = "Option::is_none", default)]
    pub sha256: Option<String>,
    pub created_at: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct SnapshotResponse {
    pub id: i64,
    pub snapshot_base64: String,
    pub clock_vector_base64: String,
    pub created_at: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct SyncPullResponse {
    pub document_id: Uuid,
    pub deltas: Vec<DeltaResponse>,
    pub latest_snapshot: Option<SnapshotResponse>,
    #[serde(skip_serializing_if = "Option::is_none", default)]
    pub bootstrap_snapshot: Option<crate::db::SnapshotBootstrap>,
    pub has_more: bool,
}
