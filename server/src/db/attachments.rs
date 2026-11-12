use super::document_path::path_key;
use super::models::{Attachment, AttachmentUpload};
use super::repository::{
    Database, check_vault_permission_on, conflict, ensure_path_available, now_seconds,
};
use crate::error::ServerError;
use ring::digest::{Context, SHA256};
use rusqlite::{Connection, OptionalExtension, params};
use uuid::Uuid;

pub const ATTACHMENT_CHUNK_SIZE: u64 = 1024 * 1024;
pub const MAX_ATTACHMENT_SIZE: u64 = 256 * 1024 * 1024;
const SELECT: &str =
    "SELECT id,vault_id,path,total_size,sha256,next_offset,state,created_at FROM attachments";

fn from_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<Attachment> {
    Ok(Attachment {
        id: row.get::<_, String>(0)?.parse().map_err(|e| {
            rusqlite::Error::FromSqlConversionFailure(0, rusqlite::types::Type::Text, Box::new(e))
        })?,
        vault_id: row.get::<_, String>(1)?.parse().map_err(|e| {
            rusqlite::Error::FromSqlConversionFailure(1, rusqlite::types::Type::Text, Box::new(e))
        })?,
        path: row.get(2)?,
        total_size: row.get::<_, i64>(3)? as u64,
        sha256: row.get(4)?,
        next_offset: row.get::<_, i64>(5)? as u64,
        state: row.get(6)?,
        created_at: row.get::<_, i64>(7)? as u64,
    })
}

fn attachment_on(conn: &Connection, id: Uuid) -> Result<Option<Attachment>, ServerError> {
    Ok(conn
        .query_row(&format!("{SELECT} WHERE id=?1"), [id.to_string()], from_row)
        .optional()?)
}

fn uploader_on(conn: &Connection, id: Uuid, user: Uuid) -> Result<bool, ServerError> {
    Ok(conn.query_row(
        "SELECT user_id=?1 FROM attachments WHERE id=?2",
        params![user.to_string(), id.to_string()],
        |r| r.get(0),
    )?)
}

fn authorized_on(
    conn: &Connection,
    vault: Uuid,
    id: Uuid,
    user: Uuid,
    write: bool,
) -> Result<Attachment, ServerError> {
    check_vault_permission_on(conn, vault, user, write)?;
    let attachment = attachment_on(conn, id)?
        .filter(|a| a.vault_id == vault)
        .ok_or_else(|| ServerError::NotFound("Attachment not found in this vault".into()))?;
    if (write || attachment.state != "published") && !uploader_on(conn, id, user)? {
        return Err(ServerError::Unauthorized(
            "Only the uploader can access an incomplete transfer or upload chunks".into(),
        ));
    }
    Ok(attachment)
}

/// Cancelled identities remain bound, preventing delayed retries from resurrecting an upload.
pub(super) fn expire_uploads_on(conn: &Connection, now: u64) -> Result<(), ServerError> {
    let cutoff = now.saturating_sub(86400) as i64;
    conn.execute(
        "DELETE FROM attachment_chunks WHERE attachment_id IN (SELECT id FROM attachments WHERE state='uploading' AND updated_at < ?1)",
        [cutoff],
    )?;
    conn.execute(
        "UPDATE attachments SET state='cancelled' WHERE state='uploading' AND updated_at < ?1",
        [cutoff],
    )?;
    Ok(())
}

impl Database {
    pub fn start_attachment_authorized(
        &self,
        vault: Uuid,
        user: Uuid,
        request: &AttachmentUpload,
    ) -> Result<Attachment, ServerError> {
        let key = path_key(&request.path)?;
        if request.total_size > MAX_ATTACHMENT_SIZE
            || request.sha256.len() != 64
            || !request
                .sha256
                .bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
        {
            return Err(ServerError::BadRequest(
                "Invalid attachment size or SHA256".into(),
            ));
        }
        if request.total_size == 0
            && request.sha256 != hex::encode(ring::digest::digest(&SHA256, &[]).as_ref())
        {
            return Err(ServerError::BadRequest(
                "Empty attachment SHA256 mismatch".into(),
            ));
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        check_vault_permission_on(&tx, vault, user, true)?;
        let now = now_seconds()?;
        expire_uploads_on(&tx, now)?;
        tx.execute(
            "DELETE FROM delta_uploads WHERE updated_at < ?1",
            [now.saturating_sub(86400) as i64],
        )?;
        if let Some(existing) = attachment_on(&tx, request.id)? {
            if existing.vault_id != vault
                || existing.path != request.path
                || existing.total_size != request.total_size
                || existing.sha256 != request.sha256
                || !uploader_on(&tx, request.id, user)?
            {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Attachment UUID belongs to another upload",
                ));
            }
            if existing.state == "cancelled" {
                tx.commit()?;
                return Err(conflict(
                    "UPLOAD_CANCELLED",
                    "Use a new UUID for a cancelled upload",
                ));
            }
            tx.commit()?;
            return Ok(existing);
        }
        // The document catalog and attachments materialize into one vault namespace.
        ensure_path_available(&tx, vault, None, &request.path, &key)?;
        let (global, own, count): (i64,i64,i64) = tx.query_row(
            "SELECT coalesce(sum(total_size),0),coalesce(sum(CASE WHEN user_id=?1 THEN total_size ELSE 0 END),0),count(*) FROM (SELECT total_size,user_id FROM delta_uploads UNION ALL SELECT total_size,user_id FROM attachments WHERE state='uploading')",
            [user.to_string()], |r| Ok((r.get(0)?,r.get(1)?,r.get(2)?)))?;
        if request.total_size != 0
            && (global + request.total_size as i64 > 512 * 1024 * 1024
                || own + request.total_size as i64 > MAX_ATTACHMENT_SIZE as i64
                || count >= 512)
        {
            return Err(ServerError::RateLimited(
                "Incomplete upload budget exhausted".into(),
            ));
        }
        tx.execute("INSERT INTO attachments(id,vault_id,user_id,path,path_key,total_size,sha256,state,created_at,updated_at) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?9)",
            params![request.id.to_string(), vault.to_string(),user.to_string(),request.path,key,request.total_size as i64,request.sha256,if request.total_size==0 {"published"} else {"uploading"},now as i64])?;
        let result = attachment_on(&tx, request.id)?
            .ok_or_else(|| ServerError::Internal("Inserted attachment disappeared".into()))?;
        tx.commit()?;
        Ok(result)
    }

    pub fn attachment_authorized(
        &self,
        vault: Uuid,
        id: Uuid,
        user: Uuid,
    ) -> Result<Attachment, ServerError> {
        authorized_on(&*self.lock()?, vault, id, user, false)
    }

    pub fn list_attachments_authorized(
        &self,
        vault: Uuid,
        user: Uuid,
        after: Option<Uuid>,
        limit: u32,
    ) -> Result<Vec<Attachment>, ServerError> {
        let conn = self.lock()?;
        check_vault_permission_on(&conn, vault, user, false)?;
        let mut stmt = conn.prepare(&format!(
            "{SELECT} WHERE vault_id=?1 AND state='published' AND id>?2 ORDER BY id LIMIT ?3"
        ))?;
        Ok(stmt
            .query_map(
                params![
                    vault.to_string(),
                    after.map(|id| id.to_string()).unwrap_or_default(),
                    limit.clamp(1, 1001)
                ],
                from_row,
            )?
            .collect::<Result<Vec<_>, _>>()?)
    }

    pub fn append_attachment_chunk_authorized(
        &self,
        vault: Uuid,
        id: Uuid,
        user: Uuid,
        offset: u64,
        data: &[u8],
    ) -> Result<Attachment, ServerError> {
        if !offset.is_multiple_of(ATTACHMENT_CHUNK_SIZE)
            || data.is_empty()
            || data.len() as u64 > ATTACHMENT_CHUNK_SIZE
        {
            return Err(ServerError::BadRequest(
                "Invalid attachment chunk size or offset".into(),
            ));
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let now = now_seconds()?;
        expire_uploads_on(&tx, now)?;
        let attachment = authorized_on(&tx, vault, id, user, true)?;
        if attachment.state == "cancelled" {
            tx.commit()?;
            return Err(conflict(
                "UPLOAD_CANCELLED",
                "Attachment upload was cancelled",
            ));
        }
        if offset >= attachment.total_size
            || data.len() as u64 != ATTACHMENT_CHUNK_SIZE.min(attachment.total_size - offset)
        {
            return Err(ServerError::BadRequest(
                "Chunk does not match declared attachment size".into(),
            ));
        }
        if offset < attachment.next_offset {
            let existing: Option<Vec<u8>> = tx
                .query_row(
                    "SELECT data FROM attachment_chunks WHERE attachment_id=?1 AND offset=?2",
                    params![id.to_string(), offset as i64],
                    |r| r.get(0),
                )
                .optional()?;
            if existing.as_deref() != Some(data) {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Chunk differs from durable retry",
                ));
            }
            tx.execute(
                "UPDATE attachments SET updated_at=?1 WHERE id=?2",
                params![now as i64, id.to_string()],
            )?;
            tx.commit()?;
            return Ok(attachment);
        }
        if offset != attachment.next_offset {
            return Err(conflict(
                "OFFSET_CONFLICT",
                "Resume at the acknowledged next_offset",
            ));
        }
        tx.execute(
            "INSERT INTO attachment_chunks(attachment_id,offset,data) VALUES (?1,?2,?3)",
            params![id.to_string(), offset as i64, data],
        )?;
        let next = offset + data.len() as u64;
        let complete = next == attachment.total_size;
        if complete {
            // Hash one bounded chunk at a time. Publication and final offset share the commit.
            let mut hash = Context::new(&SHA256);
            let mut position = 0u64;
            let mut stmt = tx.prepare(
                "SELECT offset,data FROM attachment_chunks WHERE attachment_id=?1 ORDER BY offset",
            )?;
            let mut rows = stmt.query([id.to_string()])?;
            while let Some(row) = rows.next()? {
                let start = row.get::<_, i64>(0)? as u64;
                let chunk: Vec<u8> = row.get(1)?;
                if start != position
                    || position >= attachment.total_size
                    || chunk.len() as u64
                        != ATTACHMENT_CHUNK_SIZE.min(attachment.total_size - position)
                {
                    return Err(ServerError::Internal(
                        "Staged attachment has a missing or invalid chunk".into(),
                    ));
                }
                position += chunk.len() as u64;
                hash.update(&chunk);
            }
            if position != attachment.total_size
                || hex::encode(hash.finish().as_ref()) != attachment.sha256
            {
                return Err(ServerError::BadRequest("Attachment SHA256 mismatch; cancel and restart if earlier chunks were corrupted".into()));
            }
        }
        tx.execute(
            "UPDATE attachments SET next_offset=?1,state=?2,updated_at=?3 WHERE id=?4",
            params![
                next as i64,
                if complete { "published" } else { "uploading" },
                now as i64,
                id.to_string()
            ],
        )?;
        let result = Attachment {
            next_offset: next,
            state: if complete {
                "published".into()
            } else {
                "uploading".into()
            },
            ..attachment
        };
        tx.commit()?;
        Ok(result)
    }

    pub fn attachment_chunk_authorized(
        &self,
        vault: Uuid,
        id: Uuid,
        user: Uuid,
        offset: u64,
    ) -> Result<(Attachment, Vec<u8>), ServerError> {
        if !offset.is_multiple_of(ATTACHMENT_CHUNK_SIZE) || offset > MAX_ATTACHMENT_SIZE {
            return Err(ServerError::BadRequest(
                "Invalid attachment download offset".into(),
            ));
        }
        let conn = self.lock()?;
        let attachment = authorized_on(&conn, vault, id, user, false)?;
        if attachment.state != "published" {
            return Err(conflict(
                "UPLOAD_INCOMPLETE",
                "Only published attachments can be downloaded",
            ));
        }
        let data = conn
            .query_row(
                "SELECT data FROM attachment_chunks WHERE attachment_id=?1 AND offset=?2",
                params![id.to_string(), offset as i64],
                |r| r.get(0),
            )
            .optional()?
            .ok_or_else(|| ServerError::NotFound("Attachment chunk not found".into()))?;
        Ok((attachment, data))
    }

    pub fn cancel_attachment_authorized(
        &self,
        vault: Uuid,
        id: Uuid,
        user: Uuid,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let attachment = authorized_on(&tx, vault, id, user, true)?;
        if attachment.state == "published" {
            return Err(conflict(
                "ATTACHMENT_PUBLISHED",
                "Cancellation cannot delete a published attachment",
            ));
        }
        tx.execute(
            "UPDATE attachments SET state='cancelled' WHERE id=?1",
            [id.to_string()],
        )?;
        tx.execute(
            "DELETE FROM attachment_chunks WHERE attachment_id=?1",
            [id.to_string()],
        )?;
        tx.commit()?;
        Ok(())
    }
}
