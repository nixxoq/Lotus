use crate::api::middleware::AuthenticatedUser;
use crate::api::models::{
    AddMemberRequest, CreateVaultRequest, DeleteDocumentRequest, DocumentResponse,
    RenameDocumentRequest, UpsertDocumentRequest, VaultResponse,
};
use crate::api::state::AppState;
use crate::db::models::{Document, Vault};
use crate::error::ServerError;
use axum::Json;
use axum::extract::{Path, State};
use axum::http::StatusCode;
use base64::Engine;
use std::time::{SystemTime, UNIX_EPOCH};
use uuid::Uuid;

pub async fn create_vault(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Json(req): Json<CreateVaultRequest>,
) -> Result<(StatusCode, Json<VaultResponse>), ServerError> {
    let trimmed = req.name.trim();
    if trimmed.is_empty() || trimmed.len() > 128 {
        return Err(ServerError::BadRequest(
            "Vault name must be between 1 and 128 characters".to_string(),
        ));
    }

    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
        .as_secs();

    let vault_id = Uuid::new_v4();
    let vault = Vault {
        id: vault_id,
        owner_id: auth.user_id,
        name: trimmed.to_string(),
        created_at: now,
        updated_at: now,
    };

    state.db.create_vault(&vault)?;

    Ok((
        StatusCode::CREATED,
        Json(VaultResponse {
            id: vault.id,
            name: vault.name,
            owner_id: vault.owner_id,
            created_at: vault.created_at,
            role: "owner".into(),
        }),
    ))
}

pub async fn list_vaults(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
) -> Result<Json<Vec<VaultResponse>>, ServerError> {
    let vaults = state.db.list_vault_memberships(auth.user_id)?;
    let res: Vec<VaultResponse> = vaults
        .into_iter()
        .map(|(v, role)| VaultResponse {
            id: v.id,
            name: v.name,
            owner_id: v.owner_id,
            created_at: v.created_at,
            role,
        })
        .collect();

    Ok(Json(res))
}

pub async fn add_member(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault_id): Path<Uuid>,
    Json(req): Json<AddMemberRequest>,
) -> Result<StatusCode, ServerError> {
    state
        .db
        .add_vault_member(vault_id, req.user_id, &req.role, auth.user_id)?;
    Ok(StatusCode::NO_CONTENT)
}

pub async fn remove_member(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault_id, user_id)): Path<(Uuid, Uuid)>,
) -> Result<StatusCode, ServerError> {
    state
        .db
        .remove_vault_member(vault_id, user_id, auth.user_id)?;
    state.live.revoke(vault_id, user_id);
    Ok(StatusCode::NO_CONTENT)
}

pub async fn upsert_document(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault_id): Path<Uuid>,
    Json(req): Json<UpsertDocumentRequest>,
) -> Result<(StatusCode, Json<DocumentResponse>), ServerError> {
    let clock_vector = match req.clock_vector_base64.as_deref() {
        Some(b64) => {
            if b64.len() > 65536 {
                return Err(ServerError::BadRequest(
                    "Clock vector exceeds maximum allowed size".to_string(),
                ));
            }
            Some(
                base64::engine::general_purpose::STANDARD
                    .decode(b64)
                    .map_err(|e| {
                        ServerError::BadRequest(format!("Invalid clock vector base64: {e}"))
                    })?,
            )
        }
        None => None,
    };

    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
        .as_secs();

    let allow_path_lookup = req.id.is_none();
    let doc_id = req.id.unwrap_or_else(Uuid::new_v4);
    let doc = Document {
        id: doc_id,
        vault_id,
        path: req.path,
        clock_vector,
        created_at: now,
        updated_at: now,
        version: 1,
        deleted: false,
    };

    // Performs database-level vault membership check and returns true persisted document ID
    let persisted = state
        .db
        .register_document_authorized(&doc, auth.user_id, allow_path_lookup)?;

    Ok((StatusCode::CREATED, Json(document_response(persisted))))
}

pub async fn list_documents(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault_id): Path<Uuid>,
) -> Result<Json<Vec<DocumentResponse>>, ServerError> {
    let docs = state
        .db
        .list_documents_in_vault_authorized(vault_id, auth.user_id)?;
    let res = docs.into_iter().map(document_response).collect();

    Ok(Json(res))
}

fn document_response(doc: Document) -> DocumentResponse {
    DocumentResponse {
        id: doc.id,
        vault_id: doc.vault_id,
        path: doc.path,
        clock_vector_base64: doc
            .clock_vector
            .map(|v| base64::engine::general_purpose::STANDARD.encode(v)),
        created_at: doc.created_at,
        updated_at: doc.updated_at,
        version: doc.version,
        deleted: doc.deleted,
    }
}

pub async fn rename_document(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(document_id): Path<Uuid>,
    Json(req): Json<RenameDocumentRequest>,
) -> Result<Json<DocumentResponse>, ServerError> {
    let doc = state.db.rename_document_authorized(
        document_id,
        &req.path,
        req.expected_version,
        &req.idempotency_key,
        auth.user_id,
    )?;
    Ok(Json(document_response(doc)))
}

pub async fn delete_document(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(document_id): Path<Uuid>,
    Json(req): Json<DeleteDocumentRequest>,
) -> Result<Json<DocumentResponse>, ServerError> {
    let doc = state.db.delete_document_authorized(
        document_id,
        req.expected_version,
        &req.idempotency_key,
        auth.user_id,
    )?;
    Ok(Json(document_response(doc)))
}
