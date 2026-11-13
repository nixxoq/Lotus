use crate::api::middleware::AuthenticatedUser;
use crate::api::models::{
    ChunkQuery, DeltaChunkRequest, DeltaResponse, PullQuery, SnapshotResponse, SyncPullResponse,
    SyncPushRequest,
};
use crate::api::state::AppState;
use crate::db::{CompactionResult, models::CrdtDelta};
use crate::error::ServerError;
use axum::Json;
use axum::extract::{Path, Query, State};
use axum::http::{StatusCode, header};
use base64::Engine;
use base64::engine::general_purpose::STANDARD as BASE64_STD;
use serde_json::json;
use std::time::{SystemTime, UNIX_EPOCH};
use tokio::sync::Semaphore;
use uuid::Uuid;

const MAX_DELTA_PAYLOAD_SIZE: usize = 5 * 1024 * 1024; // 5 MB per delta
const DEFAULT_DELTA_LIMIT: i64 = 100;
const MAX_DELTA_LIMIT: i64 = 1000;
static COMPACTION: Semaphore = Semaphore::const_new(1);

pub async fn push_delta(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Json(req): Json<SyncPushRequest>,
) -> Result<(StatusCode, Json<serde_json::Value>), ServerError> {
    if req.delta_base64.len() > MAX_DELTA_PAYLOAD_SIZE * 2 {
        return Err(ServerError::BadRequest(
            "Delta payload exceeds maximum allowed size".to_string(),
        ));
    }

    let delta_data = BASE64_STD.decode(&req.delta_base64).map_err(|e| {
        ServerError::BadRequest(format!("Invalid base64 encoding for delta_base64: {e}"))
    })?;

    if delta_data.is_empty() {
        return Err(ServerError::BadRequest(
            "CRDT delta payload cannot be empty".to_string(),
        ));
    }

    if delta_data.len() > MAX_DELTA_PAYLOAD_SIZE {
        return Err(ServerError::BadRequest(format!(
            "CRDT delta binary size ({} bytes) exceeds 5MB limit",
            delta_data.len()
        )));
    }

    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
        .as_secs();

    let delta = CrdtDelta {
        id: 0,
        document_id: req.document_id,
        client_id: req.client_id,
        clock: req.clock,
        delta_data,
        created_at: now,
        idempotency_key: req.idempotency_key,
    };

    // Performs database-level authorization check for the requesting user
    let delta_id = state
        .db
        .append_crdt_delta_authorized(&delta, auth.user_id)?;
    state.live.delta(req.document_id, delta_id);

    Ok((
        StatusCode::CREATED,
        Json(json!({
            "status": "ok",
            "delta_id": delta_id,
            "document_id": req.document_id,
        })),
    ))
}

pub async fn pull_deltas(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(document_id): Path<Uuid>,
    Query(query): Query<PullQuery>,
) -> Result<Json<SyncPullResponse>, ServerError> {
    let after_id = query.after_id.unwrap_or(0);
    let limit = query
        .limit
        .unwrap_or(DEFAULT_DELTA_LIMIT)
        .clamp(1, MAX_DELTA_LIMIT);

    let page = state.db.pull_page_authorized(
        document_id,
        after_id,
        limit,
        query.snapshot == Some(1),
        auth.user_id,
    )?;
    let delta_responses: Vec<DeltaResponse> = page
        .deltas
        .into_iter()
        .map(|d| DeltaResponse {
            id: d.id,
            client_id: d.client_id,
            clock: d.clock,
            delta_base64: if d.delta_data.len() <= MAX_DELTA_PAYLOAD_SIZE {
                BASE64_STD.encode(&d.delta_data)
            } else {
                String::new()
            },
            total_size: (d.delta_data.len() > MAX_DELTA_PAYLOAD_SIZE).then_some(d.delta_data.len()),
            sha256: (d.delta_data.len() > MAX_DELTA_PAYLOAD_SIZE).then(|| {
                hex::encode(ring::digest::digest(&ring::digest::SHA256, &d.delta_data).as_ref())
            }),
            created_at: d.created_at,
        })
        .collect();

    let latest_snapshot = page.legacy_snapshot.map(|s| SnapshotResponse {
        id: s.id,
        snapshot_base64: BASE64_STD.encode(&s.snapshot_data),
        clock_vector_base64: BASE64_STD.encode(&s.clock_vector),
        created_at: s.created_at,
    });

    Ok(Json(SyncPullResponse {
        document_id,
        deltas: delta_responses,
        latest_snapshot,
        bootstrap_snapshot: page.bootstrap,
        has_more: page.has_more,
    }))
}

pub async fn download_snapshot_chunk(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((document_id, snapshot_id)): Path<(Uuid, i64)>,
    Query(query): Query<ChunkQuery>,
) -> Result<([(header::HeaderName, &'static str); 1], Vec<u8>), ServerError> {
    let data =
        state
            .db
            .snapshot_chunk_authorized(document_id, snapshot_id, query.offset, auth.user_id)?;
    Ok(([(header::CONTENT_TYPE, "application/octet-stream")], data))
}

pub async fn compact_document(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(document_id): Path<Uuid>,
) -> Result<Json<CompactionResult>, ServerError> {
    let permit = COMPACTION
        .try_acquire()
        .map_err(|_| ServerError::RateLimited("Compaction already running".into()))?;
    let result = tokio::task::spawn_blocking(move || {
        let _permit = permit;
        state
            .db
            .compact_document(document_id, auth.user_id, state.config.sync_prune)
    })
    .await
    .map_err(|error| ServerError::Internal(format!("Compaction failed: {error}")))??;
    Ok(Json(result))
}

pub async fn push_delta_chunk(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Json(req): Json<DeltaChunkRequest>,
) -> Result<(StatusCode, Json<serde_json::Value>), ServerError> {
    if req.chunk_base64.len() > 1400000 {
        return Err(ServerError::BadRequest(
            "Encoded chunk exceeds 1MiB binary limit".into(),
        ));
    }
    let data = BASE64_STD
        .decode(&req.chunk_base64)
        .map_err(|_| ServerError::BadRequest("Invalid chunk base64".into()))?;
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(e.to_string()))?
        .as_secs();
    let chunk = CrdtDelta {
        id: 0,
        document_id: req.document_id,
        client_id: req.client_id,
        clock: req.clock,
        delta_data: data,
        created_at: now,
        idempotency_key: Some(req.idempotency_key),
    };
    let id = state.db.append_delta_chunk_authorized(
        &chunk,
        req.total_size,
        &req.sha256,
        req.offset,
        auth.user_id,
    )?;
    if let Some(delta_id) = id {
        state.live.delta(req.document_id, delta_id);
    }
    Ok((
        if id.is_some() {
            StatusCode::CREATED
        } else {
            StatusCode::ACCEPTED
        },
        Json(
            json!({"status": if id.is_some() {"ok"} else {"incomplete"}, "document_id":req.document_id, "delta_id":id}),
        ),
    ))
}

pub async fn download_delta_chunk(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((document_id, delta_id)): Path<(Uuid, i64)>,
    Query(query): Query<ChunkQuery>,
) -> Result<Json<serde_json::Value>, ServerError> {
    let (data, total) =
        state
            .db
            .delta_chunk_authorized(document_id, delta_id, query.offset, auth.user_id)?;
    Ok(Json(
        json!({"document_id":document_id, "delta_id":delta_id, "offset":query.offset, "total_size":total, "chunk_base64":BASE64_STD.encode(&data)}),
    ))
}
