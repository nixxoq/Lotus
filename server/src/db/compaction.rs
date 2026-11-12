use super::models::{CrdtDelta, DocumentSnapshot};
use super::repository::{
    Database, check_vault_permission_on, conflict, deltas_on, document_authorized_on, now_seconds,
};
use crate::error::ServerError;
use ring::digest::{SHA256, digest};
use rusqlite::{Connection, OptionalExtension, TransactionBehavior, params};
use serde::{Deserialize, Serialize};
use uuid::Uuid;
use yrs::updates::decoder::Decode;
use yrs::updates::encoder::Encode;
use yrs::{Doc, ReadTxn, StateVector, Transact, Update};

const CHUNK: usize = 1024 * 1024;
const MAX_SNAPSHOT: usize = 256 * CHUNK;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SnapshotBootstrap {
    pub id: i64,
    pub through_delta_id: i64,
    pub total_size: usize,
    pub sha256: String,
}

#[derive(Debug, Serialize)]
pub struct CompactionResult {
    pub snapshot: Option<SnapshotBootstrap>,
    pub through_delta_id: i64,
    pub pruned_through_delta_id: i64,
}

pub struct PullPage {
    pub deltas: Vec<CrdtDelta>,
    pub has_more: bool,
    pub bootstrap: Option<SnapshotBootstrap>,
    pub legacy_snapshot: Option<DocumentSnapshot>,
}

fn current_snapshot(
    conn: &Connection,
    document_id: Uuid,
) -> Result<Option<SnapshotBootstrap>, ServerError> {
    Ok(conn
        .query_row(
            "SELECT id, through_delta_id, length(snapshot_data), sha256 FROM document_snapshots
             WHERE document_id = ?1 AND through_delta_id IS NOT NULL
             ORDER BY through_delta_id DESC LIMIT 1",
            [document_id.to_string()],
            |row| {
                Ok(SnapshotBootstrap {
                    id: row.get(0)?,
                    through_delta_id: row.get(1)?,
                    total_size: row.get::<_, i64>(2)? as usize,
                    sha256: row.get(3)?,
                })
            },
        )
        .optional()?)
}

pub(super) fn prune_floor(conn: &Connection, document_id: Uuid) -> Result<i64, ServerError> {
    Ok(conn.query_row(
        "SELECT pruned_through_delta_id FROM documents WHERE id=?1",
        [document_id.to_string()],
        |row| row.get(0),
    )?)
}

pub(super) fn snapshot_required() -> ServerError {
    conflict(
        "SNAPSHOT_REQUIRED",
        "Snapshot or delta is no longer available. Restart the pull from the durable cursor.",
    )
}

fn require_owner(conn: &Connection, document_id: Uuid, user_id: Uuid) -> Result<(), ServerError> {
    let document = document_authorized_on(conn, document_id, user_id, true)?;
    if check_vault_permission_on(conn, document.vault_id, user_id, true)? != "owner" {
        return Err(ServerError::Unauthorized(
            "Only a vault owner can compact notes".into(),
        ));
    }
    if document.deleted {
        return Err(conflict(
            "DOCUMENT_DELETED",
            "Cannot compact a deleted note",
        ));
    }
    Ok(())
}

fn unchanged(
    conn: &Connection,
    document_id: Uuid,
    previous: Option<i64>,
) -> Result<(), ServerError> {
    if current_snapshot(conn, document_id)?.map(|s| s.id) != previous {
        return Err(conflict(
            "COMPACTION_RETRY",
            "The published snapshot changed while compacting. Retry compaction.",
        ));
    }
    Ok(())
}

fn apply_update(doc: &Doc, bytes: &[u8]) -> Result<(), ServerError> {
    let update = Update::decode_v1(bytes).map_err(|_| {
        conflict(
            "COMPACTION_INVALID_UPDATE",
            "A stored update cannot be decoded",
        )
    })?;
    doc.transact_mut().apply_update(update).map_err(|_| {
        conflict(
            "COMPACTION_INVALID_UPDATE",
            "A stored update could not be applied",
        )
    })?;
    Ok(())
}

impl Database {
    pub fn pull_page_authorized(
        &self,
        document_id: Uuid,
        after_id: i64,
        limit: i64,
        snapshots: bool,
        user_id: Uuid,
    ) -> Result<PullPage, ServerError> {
        if after_id < 0 || !(1..=1000).contains(&limit) {
            return Err(ServerError::BadRequest(
                "Invalid delta cursor or page size".into(),
            ));
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document_id, user_id, false)?;
        let floor = prune_floor(&tx, document_id)?;
        let page = if after_id < floor {
            if !snapshots {
                return Err(conflict(
                    "CLIENT_UPGRADE_REQUIRED",
                    "The note's journal has been compacted. Upgrade the client to load a snapshot.",
                ));
            }
            let snapshot = current_snapshot(&tx, document_id)?
                .filter(|s| s.through_delta_id >= floor)
                .ok_or_else(|| {
                    ServerError::Internal("No snapshot covers the pruned journal".into())
                })?;
            PullPage {
                deltas: Vec::new(),
                has_more: false,
                bootstrap: Some(snapshot),
                legacy_snapshot: None,
            }
        } else {
            let mut deltas = deltas_on(&tx, document_id, after_id, limit + 1)?;
            deltas.truncate(limit as usize);
            let has_more = if let Some(last) = deltas.last() {
                tx.query_row(
                    "SELECT EXISTS(SELECT 1 FROM crdt_deltas WHERE document_id=?1 AND id>?2)",
                    params![document_id.to_string(), last.id],
                    |row| row.get(0),
                )?
            } else {
                false
            };
            let legacy_snapshot = super::repository::legacy_snapshot_on(&tx, document_id)?;
            PullPage {
                deltas,
                has_more,
                bootstrap: None,
                legacy_snapshot,
            }
        };
        tx.commit()?;
        Ok(page)
    }

    pub fn snapshot_chunk_authorized(
        &self,
        document_id: Uuid,
        snapshot_id: i64,
        offset: u64,
        user_id: Uuid,
    ) -> Result<Vec<u8>, ServerError> {
        if snapshot_id <= 0 || !offset.is_multiple_of(CHUNK as u64) || offset >= MAX_SNAPSHOT as u64
        {
            return Err(ServerError::BadRequest(
                "Invalid snapshot download range".into(),
            ));
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document_id, user_id, false)?;
        let data = tx.query_row(
            "SELECT substr(snapshot_data, ?1, ?2) FROM document_snapshots
             WHERE id=?3 AND document_id=?4 AND through_delta_id IS NOT NULL AND length(snapshot_data)>?5",
            params![offset as i64 + 1, CHUNK as i64, snapshot_id, document_id.to_string(), offset as i64],
            |row| row.get(0),
        ).optional()?.ok_or_else(snapshot_required)?;
        tx.commit()?;
        Ok(data)
    }

    pub fn compact_document(
        &self,
        document_id: Uuid,
        user_id: Uuid,
        prune: bool,
    ) -> Result<CompactionResult, ServerError> {
        let (previous, snapshot_bytes, cutoff) = {
            let mut conn = self.lock()?;
            let tx = conn.transaction()?;
            require_owner(&tx, document_id, user_id)?;
            let previous = current_snapshot(&tx, document_id)?;
            let previous_cutoff = previous.as_ref().map_or(0, |s| s.through_delta_id);
            if prune_floor(&tx, document_id)? > previous_cutoff {
                return Err(ServerError::Internal(
                    "Missing snapshot for pruned journal".into(),
                ));
            }
            let snapshot_bytes: Option<Vec<u8>> = if let Some(snapshot) = &previous {
                if snapshot.total_size == 0 || snapshot.total_size > MAX_SNAPSHOT {
                    return Err(conflict(
                        "COMPACTION_TOO_LARGE",
                        "Invalid stored snapshot size",
                    ));
                }
                Some(tx.query_row(
                    "SELECT snapshot_data FROM document_snapshots WHERE id=?1",
                    [snapshot.id],
                    |row| row.get(0),
                )?)
            } else {
                None
            };
            let latest: i64 = tx.query_row(
                "SELECT coalesce(max(id),0) FROM crdt_deltas WHERE document_id=?1",
                [document_id.to_string()],
                |row| row.get(0),
            )?;
            tx.commit()?;
            (previous, snapshot_bytes, latest.max(previous_cutoff))
        };
        if cutoff == 0 {
            return Ok(CompactionResult {
                snapshot: None,
                through_delta_id: 0,
                pruned_through_delta_id: 0,
            });
        }
        let doc = Doc::new();
        if let (Some(previous), Some(bytes)) = (&previous, snapshot_bytes) {
            if hex::encode(digest(&SHA256, &bytes)) != previous.sha256 {
                return Err(conflict(
                    "COMPACTION_INVALID_UPDATE",
                    "Stored snapshot hash mismatch",
                ));
            }
            apply_update(&doc, &bytes)?;
        }
        let previous_id = previous.as_ref().map(|s| s.id);
        let mut after = previous.as_ref().map_or(0, |s| s.through_delta_id);
        let has_new = after < cutoff;
        while after < cutoff {
            // Keep SQLite unlocked while Yrs decodes and merges each update.
            let (id, data) = {
                let mut conn = self.lock()?;
                let tx = conn.transaction()?;
                require_owner(&tx, document_id, user_id)?;
                unchanged(&tx, document_id, previous_id)?;
                let row: (i64, Vec<u8>) = tx
                    .query_row(
                        "SELECT id, delta_data FROM crdt_deltas
                     WHERE document_id=?1 AND id>?2 AND id<=?3 ORDER BY id LIMIT 1",
                        params![document_id.to_string(), after, cutoff],
                        |row| Ok((row.get(0)?, row.get(1)?)),
                    )
                    .optional()?
                    .ok_or_else(|| {
                        ServerError::Internal("Compaction journal changed before its cutoff".into())
                    })?;
                tx.commit()?;
                row
            };
            if data.len() > MAX_SNAPSHOT {
                return Err(conflict(
                    "COMPACTION_TOO_LARGE",
                    "Stored delta exceeds the snapshot limit",
                ));
            }
            apply_update(&doc, &data)?;
            after = id;
        }
        let txn = doc.transact();
        if txn.store().pending_update().is_some() || txn.store().pending_ds().is_some() {
            return Err(conflict(
                "COMPACTION_INCOMPLETE",
                "Journal has unresolved CRDT dependencies through the selected cutoff",
            ));
        }
        let snapshot = if has_new {
            let bytes = txn.encode_state_as_update_v1(&StateVector::default());
            if bytes.is_empty() || bytes.len() > MAX_SNAPSHOT {
                return Err(conflict(
                    "COMPACTION_TOO_LARGE",
                    "Compacted snapshot exceeds the transfer limit",
                ));
            }
            let sha256 = hex::encode(digest(&SHA256, &bytes));
            let total_size = bytes.len();
            let mut conn = self.lock()?;
            let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
            require_owner(&tx, document_id, user_id)?;
            unchanged(&tx, document_id, previous_id)?;
            tx.execute(
                "INSERT INTO document_snapshots
                 (document_id, snapshot_data, clock_vector, created_at, through_delta_id, sha256)
                 VALUES (?1,?2,?3,?4,?5,?6)",
                params![
                    document_id.to_string(),
                    bytes,
                    txn.state_vector().encode_v1(),
                    now_seconds()? as i64,
                    cutoff,
                    sha256
                ],
            )?;
            let id = tx.last_insert_rowid();
            tx.execute(
                "DELETE FROM document_snapshots
                 WHERE document_id=?1 AND through_delta_id IS NOT NULL AND id<>?2",
                params![document_id.to_string(), id],
            )?;
            tx.commit()?;
            SnapshotBootstrap {
                id,
                through_delta_id: cutoff,
                total_size,
                sha256,
            }
        } else {
            previous.ok_or_else(|| {
                ServerError::Internal("Compaction cutoff without a snapshot".into())
            })?
        };
        drop(txn);
        let pruned_through_delta_id = if prune {
            self.prune_snapshot(document_id, user_id, &snapshot)?
        } else {
            prune_floor(&*self.lock()?, document_id)?
        };
        Ok(CompactionResult {
            snapshot: Some(snapshot),
            through_delta_id: cutoff,
            pruned_through_delta_id,
        })
    }

    fn prune_snapshot(
        &self,
        document_id: Uuid,
        user_id: Uuid,
        snapshot: &SnapshotBootstrap,
    ) -> Result<i64, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        require_owner(&tx, document_id, user_id)?;
        unchanged(&tx, document_id, Some(snapshot.id))?;
        let floor = prune_floor(&tx, document_id)?;
        if snapshot.through_delta_id <= floor {
            return Ok(floor);
        }
        {
            let mut stmt = tx.prepare(
                "SELECT idempotency_key, id, client_id, clock, delta_data FROM crdt_deltas
                 WHERE document_id=?1 AND id<=?2 AND idempotency_key IS NOT NULL",
            )?;
            let mut rows =
                stmt.query(params![document_id.to_string(), snapshot.through_delta_id])?;
            while let Some(row) = rows.next()? {
                let data: Vec<u8> = row.get(4)?;
                let mut chunk_hashes = Vec::new();
                for chunk in data.chunks(CHUNK) {
                    chunk_hashes.extend_from_slice(digest(&SHA256, chunk).as_ref());
                }
                tx.execute(
                    "INSERT INTO delta_receipts
                     (idempotency_key,delta_id,document_id,client_id,clock,total_size,sha256,chunk_hashes)
                     VALUES (?1,?2,?3,?4,?5,?6,?7,?8)",
                    params![row.get::<_, String>(0)?, row.get::<_, i64>(1)?, document_id.to_string(),
                            row.get::<_, i64>(2)?, row.get::<_, u32>(3)?, data.len() as i64,
                            hex::encode(digest(&SHA256, &data)), chunk_hashes],
                )?;
            }
        }
        tx.execute(
            "DELETE FROM crdt_deltas WHERE document_id=?1 AND id<=?2",
            params![document_id.to_string(), snapshot.through_delta_id],
        )?;
        tx.execute(
            "UPDATE documents SET pruned_through_delta_id=?2 WHERE id=?1",
            params![document_id.to_string(), snapshot.through_delta_id],
        )?;
        tx.commit()?;
        Ok(snapshot.through_delta_id)
    }
}

pub(super) fn receipt_id(
    conn: &Connection,
    key: &str,
    payload: &CrdtDelta,
    framed: Option<(u64, &str, u64)>,
) -> Result<Option<i64>, ServerError> {
    let receipt = conn
        .query_row(
            "SELECT delta_id,document_id,client_id,clock,total_size,sha256,chunk_hashes
         FROM delta_receipts WHERE idempotency_key=?1",
            [key],
            |row| {
                Ok((
                    row.get::<_, i64>(0)?,
                    row.get::<_, String>(1)?,
                    row.get::<_, i64>(2)?,
                    row.get::<_, u32>(3)?,
                    row.get::<_, i64>(4)? as u64,
                    row.get::<_, String>(5)?,
                    row.get::<_, Vec<u8>>(6)?,
                ))
            },
        )
        .optional()?;
    let Some((id, doc, client, clock, total, hash, chunks)) = receipt else {
        return Ok(None);
    };
    let payload_hash = digest(&SHA256, &payload.delta_data);
    let same_payload = if let Some((size, sha256, offset)) = framed {
        let start = offset as usize / CHUNK * 32;
        total == size
            && hash == sha256
            && chunks.get(start..start + 32) == Some(payload_hash.as_ref())
    } else {
        total == payload.delta_data.len() as u64 && hash == hex::encode(payload_hash.as_ref())
    };
    if doc != payload.document_id.to_string()
        || client as u64 != payload.client_id
        || clock != payload.clock
        || !same_payload
    {
        return Err(conflict(
            "IDEMPOTENCY_CONFLICT",
            "Key belongs to a different pruned delta",
        ));
    }
    Ok(Some(id))
}

#[cfg(test)]
#[path = "compaction_tests.rs"]
mod tests;
