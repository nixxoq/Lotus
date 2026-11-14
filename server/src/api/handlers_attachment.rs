use crate::api::middleware::AuthenticatedUser;
use crate::api::state::AppState;
use crate::db::models::{Attachment, AttachmentUpload};
use crate::error::ServerError;
use axum::Json;
use axum::body::Bytes;
use axum::extract::{Path, Query, State};
use axum::http::{StatusCode, header};
use axum::response::{IntoResponse, Response};
use serde::Deserialize;
use serde_json::json;
use uuid::Uuid;

#[derive(Deserialize)]
pub struct Offset {
    pub offset: u64,
}
#[derive(Deserialize)]
pub struct Page {
    pub after_id: Option<Uuid>,
    pub limit: Option<u32>,
}

pub async fn start(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
    Json(request): Json<AttachmentUpload>,
) -> Result<(StatusCode, Json<Attachment>), ServerError> {
    let attachment = run(move || {
        state
            .db
            .start_attachment_authorized(vault, auth.user_id, &request)
    })
    .await?;
    Ok((
        if attachment.state == "published" {
            StatusCode::OK
        } else {
            StatusCode::ACCEPTED
        },
        Json(attachment),
    ))
}

pub async fn metadata(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault, id)): Path<(Uuid, Uuid)>,
) -> Result<Json<Attachment>, ServerError> {
    Ok(Json(
        run(move || state.db.attachment_authorized(vault, id, auth.user_id)).await?,
    ))
}

pub async fn list(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
    Query(page): Query<Page>,
) -> Result<Json<serde_json::Value>, ServerError> {
    let limit = page.limit.unwrap_or(100).clamp(1, 1000);
    let mut attachments = run(move || {
        state
            .db
            .list_attachments_authorized(vault, auth.user_id, page.after_id, limit + 1)
    })
    .await?;
    let has_more = attachments.len() > limit as usize;
    attachments.truncate(limit as usize);
    Ok(Json(json!({"attachments":attachments,"has_more":has_more})))
}

pub async fn upload(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault, id)): Path<(Uuid, Uuid)>,
    Query(query): Query<Offset>,
    data: Bytes,
) -> Result<(StatusCode, Json<Attachment>), ServerError> {
    let attachment = run(move || {
        state
            .db
            .append_attachment_chunk_authorized(vault, id, auth.user_id, query.offset, &data)
    })
    .await?;
    Ok((
        if attachment.state == "published" {
            StatusCode::OK
        } else {
            StatusCode::ACCEPTED
        },
        Json(attachment),
    ))
}

pub async fn download(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault, id)): Path<(Uuid, Uuid)>,
    Query(query): Query<Offset>,
) -> Result<Response, ServerError> {
    let (attachment, data) = run(move || {
        state
            .db
            .attachment_chunk_authorized(vault, id, auth.user_id, query.offset)
    })
    .await?;
    let next = query.offset + data.len() as u64;
    Ok((
        [
            (header::CONTENT_TYPE, "application/octet-stream".to_owned()),
            (
                header::HeaderName::from_static("x-attachment-offset"),
                query.offset.to_string(),
            ),
            (
                header::HeaderName::from_static("x-attachment-next-offset"),
                next.to_string(),
            ),
            (
                header::HeaderName::from_static("x-attachment-size"),
                attachment.total_size.to_string(),
            ),
            (
                header::HeaderName::from_static("x-attachment-sha256"),
                attachment.sha256,
            ),
            (header::CACHE_CONTROL, "no-store".to_owned()),
            (
                header::HeaderName::from_static("x-content-type-options"),
                "nosniff".to_owned(),
            ),
        ],
        data,
    )
        .into_response())
}

pub async fn cancel(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault, id)): Path<(Uuid, Uuid)>,
) -> Result<StatusCode, ServerError> {
    run(move || {
        state
            .db
            .cancel_attachment_authorized(vault, id, auth.user_id)
    })
    .await?;
    Ok(StatusCode::NO_CONTENT)
}

// SQLite and final streaming hash verification must not block Axum's async workers.
async fn run<T: Send + 'static>(
    operation: impl FnOnce() -> Result<T, ServerError> + Send + 'static,
) -> Result<T, ServerError> {
    tokio::task::spawn_blocking(operation)
        .await
        .map_err(|e| ServerError::Internal(format!("Attachment worker failed: {e}")))?
}
