use super::{middleware::AuthenticatedUser, state::AppState};
use crate::db::history::{REVISION_CHUNK_SIZE, Revision, RevisionUpload};
use crate::error::ServerError;
use axum::body::Bytes;
use axum::extract::{DefaultBodyLimit, Path, Query, State};
use axum::http::{StatusCode, header};
use axum::response::{IntoResponse, Response};
use axum::{
    Json, Router,
    routing::{get, post},
};
use serde::{Deserialize, Serialize};
use uuid::Uuid;

pub(super) fn routes() -> Router<AppState> {
    Router::new()
        .route(
            "/api/v1/documents/{document_id}/revisions",
            post(start).get(list).layer(DefaultBodyLimit::max(4096)),
        )
        .route(
            "/api/v1/documents/{document_id}/revisions/{id}",
            get(metadata),
        )
        .route(
            "/api/v1/documents/{document_id}/revisions/{id}/chunks",
            get(download)
                .put(upload)
                .layer(DefaultBodyLimit::max(REVISION_CHUNK_SIZE as usize)),
        )
}

#[derive(Deserialize)]
struct Offset {
    offset: i64,
}

#[derive(Deserialize)]
struct Page {
    before: Option<i64>,
    limit: Option<u32>,
}

#[derive(Serialize)]
struct RevisionPage {
    revisions: Vec<Revision>,
    next_before: Option<i64>,
}

fn response(revision: Revision) -> (StatusCode, Json<Revision>) {
    let status = if revision.state == "published" {
        StatusCode::OK
    } else {
        StatusCode::ACCEPTED
    };
    (status, Json(revision))
}

async fn start(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(doc): Path<Uuid>,
    Json(request): Json<RevisionUpload>,
) -> Result<(StatusCode, Json<Revision>), ServerError> {
    Ok(response(
        run(move || state.db.start_revision(doc, auth.user_id, &request)).await?,
    ))
}

async fn metadata(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((doc, id)): Path<(Uuid, Uuid)>,
) -> Result<Json<Revision>, ServerError> {
    Ok(Json(
        run(move || state.db.revision(doc, id, auth.user_id)).await?,
    ))
}

async fn list(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(doc): Path<Uuid>,
    Query(page): Query<Page>,
) -> Result<Json<RevisionPage>, ServerError> {
    let limit = page.limit.unwrap_or(50).clamp(1, 100);
    let mut revisions = run(move || {
        state
            .db
            .list_revisions(doc, auth.user_id, page.before, limit + 1)
    })
    .await?;
    let has_more = revisions.len() > limit as usize;
    revisions.truncate(limit as usize);
    let next_before = revisions
        .last()
        .filter(|_| has_more)
        .map(|last| last.sequence);
    Ok(Json(RevisionPage {
        revisions,
        next_before,
    }))
}

async fn upload(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((doc, id)): Path<(Uuid, Uuid)>,
    Query(query): Query<Offset>,
    data: Bytes,
) -> Result<(StatusCode, Json<Revision>), ServerError> {
    Ok(response(
        run(move || {
            state
                .db
                .append_revision_chunk(doc, id, auth.user_id, query.offset, &data)
        })
        .await?,
    ))
}

async fn download(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((doc, id)): Path<(Uuid, Uuid)>,
    Query(query): Query<Offset>,
) -> Result<Response, ServerError> {
    let offset = query.offset;
    let (revision, bytes) =
        run(move || state.db.revision_chunk(doc, id, auth.user_id, offset)).await?;
    Ok((
        [
            (header::CONTENT_TYPE, "application/octet-stream".into()),
            (header::CACHE_CONTROL, "no-store".into()),
            (header::X_CONTENT_TYPE_OPTIONS, "nosniff".into()),
            (
                header::HeaderName::from_static("x-revision-offset"),
                offset.to_string(),
            ),
            (
                header::HeaderName::from_static("x-revision-next-offset"),
                (offset + bytes.len() as i64).to_string(),
            ),
            (
                header::HeaderName::from_static("x-revision-size"),
                revision.total_size.to_string(),
            ),
            (
                header::HeaderName::from_static("x-revision-sha256"),
                revision.sha256,
            ),
        ],
        bytes,
    )
        .into_response())
}

async fn run<T: Send + 'static>(
    work: impl FnOnce() -> Result<T, ServerError> + Send + 'static,
) -> Result<T, ServerError> {
    tokio::task::spawn_blocking(work)
        .await
        .map_err(|error| ServerError::Internal(format!("Revision worker failed: {error}")))?
}
