use serde::{Deserialize, Serialize};
use uuid::Uuid;

/// User account entity.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct User {
    pub id: Uuid,
    pub username: String,
    pub password_hash: String,
    pub created_at: u64,
    pub updated_at: u64,
}

/// Registered user device entity with its Ed25519 identity public key.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Device {
    pub id: String,
    pub user_id: Uuid,
    pub device_name: String,
    pub public_key: String, // Hex-encoded 32-byte Ed25519 public key
    pub created_at: u64,
    pub last_seen_at: u64,
}

/// Vault entity representing an isolated knowledge base.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Vault {
    pub id: Uuid,
    pub owner_id: Uuid,
    pub name: String,
    pub created_at: u64,
    pub updated_at: u64,
}

/// Membership in a vault for collaboration.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct VaultMember {
    pub vault_id: Uuid,
    pub user_id: Uuid,
    pub role: String,
    pub created_at: u64,
}

/// Document entity tracked inside a vault.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Document {
    pub id: Uuid,
    pub vault_id: Uuid,
    pub path: String,
    pub clock_vector: Option<Vec<u8>>,
    pub created_at: u64,
    pub updated_at: u64,
    pub version: u64,
    pub deleted: bool,
}

/// Append-only CRDT update/delta chunk.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct CrdtDelta {
    pub id: i64,
    pub document_id: Uuid,
    pub client_id: u64,
    pub clock: u32,
    pub delta_data: Vec<u8>,
    pub created_at: u64,
    pub idempotency_key: Option<String>,
}

/// Merged document snapshot.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DocumentSnapshot {
    pub id: i64,
    pub document_id: Uuid,
    pub snapshot_data: Vec<u8>,
    pub clock_vector: Vec<u8>,
    pub created_at: u64,
}

/// Immutable transfer identity; only published attachments are visible to other readers.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Attachment {
    pub id: Uuid,
    pub vault_id: Uuid,
    pub path: String,
    pub total_size: u64,
    pub sha256: String,
    pub next_offset: u64,
    pub state: String,
    pub created_at: u64,
}

#[derive(Clone, Debug, Deserialize)]
pub struct AttachmentUpload {
    pub id: Uuid,
    pub path: String,
    pub total_size: u64,
    pub sha256: String,
}
