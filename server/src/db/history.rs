use super::repository::{Database, conflict, document_authorized_on, now_seconds};
use crate::error::ServerError;
use ring::digest::{Context, SHA256, digest};
use rusqlite::{Connection, OptionalExtension, Row, TransactionBehavior, params};
use serde::{Deserialize, Serialize};
use uuid::Uuid;

pub const REVISION_CHUNK_SIZE: i64 = 1_048_576;
const MAX_REVISION_SIZE: i64 = 256 * REVISION_CHUNK_SIZE;
const MAX_INCOMPLETE_BYTES: i64 = 512 * REVISION_CHUNK_SIZE;
const MAX_INCOMPLETE_REVISIONS: i64 = 512;
const UPLOAD_EXPIRY_SECONDS: i64 = 24 * 60 * 60;

#[derive(Clone, Copy, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum RevisionKind {
    Save,
    Autosave,
    Restore,
}

impl RevisionKind {
    fn as_str(self) -> &'static str {
        match self {
            Self::Save => "save",
            Self::Autosave => "autosave",
            Self::Restore => "restore",
        }
    }
}

#[derive(Deserialize)]
pub struct RevisionUpload {
    pub id: Uuid,
    pub kind: RevisionKind,
    pub created_at: i64,
    pub total_size: i64,
    pub sha256: String,
}

#[derive(Serialize)]
pub struct Revision {
    pub id: Uuid,
    pub document_id: Uuid,
    pub author: String,
    pub kind: RevisionKind,
    pub created_at: i64,
    pub total_size: i64,
    pub sha256: String,
    pub next_offset: i64,
    pub state: &'static str,
    pub sequence: i64,
}

struct RevisionRow {
    revision: Revision,
    author_id: String,
}

const SELECT_REVISION_FIELDS: &str = "SELECT id, document_id, author, kind, created_at, total_size, sha256, next_offset, published, sequence, author_id FROM note_revisions";

fn revision_row(row: &Row<'_>) -> rusqlite::Result<RevisionRow> {
    let uuid = |column| {
        Uuid::parse_str(&row.get::<_, String>(column)?).map_err(|_| rusqlite::Error::InvalidQuery)
    };
    let kind = match row.get::<_, String>(3)?.as_str() {
        "save" => RevisionKind::Save,
        "autosave" => RevisionKind::Autosave,
        "restore" => RevisionKind::Restore,
        _ => return Err(rusqlite::Error::InvalidQuery),
    };
    Ok(RevisionRow {
        revision: Revision {
            id: uuid(0)?,
            document_id: uuid(1)?,
            author: row.get(2)?,
            kind,
            created_at: row.get(4)?,
            total_size: row.get(5)?,
            sha256: row.get(6)?,
            next_offset: row.get(7)?,
            state: if row.get::<_, bool>(8)? {
                "published"
            } else {
                "uploading"
            },
            sequence: row.get(9)?,
        },
        author_id: row.get(10)?,
    })
}

fn revision_by_id(conn: &Connection, id: Uuid) -> Result<Option<RevisionRow>, ServerError> {
    Ok(conn
        .query_row(
            &format!("{SELECT_REVISION_FIELDS} WHERE id = ?1"),
            [id.to_string()],
            revision_row,
        )
        .optional()?)
}

fn not_found() -> ServerError {
    ServerError::NotFound("Revision not found".into())
}

fn published_revision(
    conn: &Connection,
    document: Uuid,
    id: Uuid,
) -> Result<Revision, ServerError> {
    revision_by_id(conn, id)?
        .map(|row| row.revision)
        .filter(|row| row.document_id == document && row.state == "published")
        .ok_or_else(not_found)
}

fn different_revision() -> ServerError {
    conflict(
        "IDEMPOTENCY_CONFLICT",
        "Revision ID belongs to a different save",
    )
}

fn validate_upload(upload: &RevisionUpload) -> Result<(), ServerError> {
    if upload.id.is_nil()
        || upload.created_at < 0
        || !(0..=MAX_REVISION_SIZE).contains(&upload.total_size)
        || upload.sha256.len() != 64
        || !upload
            .sha256
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    {
        return Err(ServerError::BadRequest("Invalid revision metadata".into()));
    }
    if upload.total_size == 0 && upload.sha256 != hex::encode(digest(&SHA256, &[]).as_ref()) {
        return Err(conflict(
            "REVISION_DIGEST",
            "Empty revision has a different SHA-256",
        ));
    }
    Ok(())
}

fn reserve_upload(conn: &Connection, user: &str, size: i64) -> Result<(), ServerError> {
    let (total, own, count) = conn.query_row(
        "SELECT coalesce(sum(total_size), 0),
                coalesce(sum(CASE WHEN author_id = ?1 THEN total_size ELSE 0 END), 0),
                count(*) FROM note_revisions WHERE published = 0",
        [user],
        |r| {
            Ok((
                r.get::<_, i64>(0)?,
                r.get::<_, i64>(1)?,
                r.get::<_, i64>(2)?,
            ))
        },
    )?;
    if total + size > MAX_INCOMPLETE_BYTES
        || own + size > MAX_REVISION_SIZE
        || count >= MAX_INCOMPLETE_REVISIONS
    {
        return Err(ServerError::RateLimited(
            "Incomplete revision upload limit reached".into(),
        ));
    }
    Ok(())
}

fn chunk_at(conn: &Connection, id: Uuid, offset: i64) -> Result<Option<Vec<u8>>, ServerError> {
    Ok(conn
        .query_row(
            "SELECT data FROM note_revision_chunks WHERE revision_id = ?1 AND offset = ?2",
            params![id.to_string(), offset],
            |row| row.get(0),
        )
        .optional()?)
}

fn invalid_markdown() -> ServerError {
    ServerError::BadRequest("Revision bytes are not valid UTF-8".into())
}

fn validate_revision_body(conn: &Connection, revision: &Revision) -> Result<(), ServerError> {
    let mut hash = Context::new(&SHA256);
    let mut stmt = conn
        .prepare("SELECT data FROM note_revision_chunks WHERE revision_id = ?1 ORDER BY offset")?;
    let mut chunks = stmt.query([revision.id.to_string()])?;
    let mut tail = Vec::with_capacity(4);
    let mut length = 0;
    while let Some(row) = chunks.next()? {
        let data = row.get::<_, Vec<u8>>(0)?;
        hash.update(&data);
        length += data.len() as i64;
        let mut slice = data.as_slice();
        // A UTF-8 scalar may start in one transfer chunk and finish in the next.
        if !tail.is_empty() {
            let width = match tail[0] {
                0xc2..=0xdf => 2,
                0xe0..=0xef => 3,
                0xf0..=0xf4 => 4,
                _ => return Err(invalid_markdown()),
            };
            let count = width - tail.len();
            let (part, rest) = slice.split_at_checked(count).ok_or_else(invalid_markdown)?;
            tail.extend_from_slice(part);
            std::str::from_utf8(&tail).map_err(|_| invalid_markdown())?;
            tail.clear();
            slice = rest;
        }
        if let Err(error) = std::str::from_utf8(slice) {
            if error.error_len().is_some() {
                return Err(invalid_markdown());
            }
            tail.extend_from_slice(&slice[error.valid_up_to()..]);
        }
    }
    if !tail.is_empty() {
        return Err(invalid_markdown());
    }
    if length != revision.total_size || hex::encode(hash.finish().as_ref()) != revision.sha256 {
        return Err(conflict(
            "REVISION_DIGEST",
            "Uploaded revision differs from SHA-256 metadata",
        ));
    }
    Ok(())
}

impl Database {
    pub fn start_revision(
        &self,
        document: Uuid,
        user: Uuid,
        upload: &RevisionUpload,
    ) -> Result<Revision, ServerError> {
        validate_upload(upload)?;
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        let doc = document_authorized_on(&tx, document, user, true)?;
        let now = now_seconds()? as i64;
        tx.execute(
            "DELETE FROM note_revisions WHERE published = 0 AND updated_at < ?1",
            [now.saturating_sub(UPLOAD_EXPIRY_SECONDS)],
        )?;
        let user_id = user.to_string();
        if let Some(row) = revision_by_id(&tx, upload.id)? {
            let revision = row.revision;
            if revision.document_id != document
                || row.author_id != user_id
                || revision.created_at != upload.created_at
                || revision.kind != upload.kind
                || revision.total_size != upload.total_size
                || revision.sha256 != upload.sha256
            {
                return Err(different_revision());
            }
            if revision.state == "uploading" {
                tx.execute(
                    "UPDATE note_revisions SET updated_at = ?2 WHERE id = ?1",
                    params![upload.id.to_string(), now],
                )?;
            }
            tx.commit()?;
            return Ok(revision);
        }
        if doc.deleted {
            return Err(conflict(
                "DOCUMENT_DELETED",
                "Cannot create a revision for a deleted note",
            ));
        }
        if upload.total_size > 0 {
            reserve_upload(&tx, &user_id, upload.total_size)?;
        }
        let author: String = tx.query_row(
            "SELECT username FROM users WHERE id = ?1",
            [&user_id],
            |row| row.get(0),
        )?;
        tx.execute(
            "INSERT INTO note_revisions(id, document_id, author_id, author, kind, created_at, total_size, sha256, published, updated_at)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
            params![upload.id.to_string(), document.to_string(), user_id, author, upload.kind.as_str(),
                    upload.created_at, upload.total_size, upload.sha256, upload.total_size == 0, now],
        )?;
        let revision = revision_by_id(&tx, upload.id)?
            .ok_or_else(not_found)?
            .revision;
        tx.commit()?;
        Ok(revision)
    }

    pub fn append_revision_chunk(
        &self,
        document: Uuid,
        id: Uuid,
        user: Uuid,
        offset: i64,
        data: &[u8],
    ) -> Result<Revision, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        let doc = document_authorized_on(&tx, document, user, true)?;
        let row = revision_by_id(&tx, id)?
            .filter(|row| row.revision.document_id == document)
            .ok_or_else(not_found)?;
        if row.author_id != user.to_string() {
            return Err(ServerError::Unauthorized(
                "Only the revision author can upload chunks".into(),
            ));
        }
        let mut revision = row.revision;
        if offset >= revision.total_size
            || (offset < 0 || offset % REVISION_CHUNK_SIZE != 0)
            || data.len() as i64 != REVISION_CHUNK_SIZE.min(revision.total_size - offset)
        {
            return Err(ServerError::BadRequest(
                "Invalid revision chunk range".into(),
            ));
        }
        if offset < revision.next_offset {
            if chunk_at(&tx, id, offset)?.as_deref() != Some(data) {
                return Err(different_revision());
            }
            return Ok(revision);
        }
        if doc.deleted {
            return Err(conflict(
                "DOCUMENT_DELETED",
                "Cannot create a revision for a deleted note",
            ));
        }
        if offset != revision.next_offset {
            return Err(conflict(
                "REVISION_OFFSET",
                "Revision upload has a different expected offset",
            ));
        }
        tx.execute(
            "INSERT INTO note_revision_chunks(revision_id, offset, data) VALUES (?1, ?2, ?3)",
            params![id.to_string(), offset, data],
        )?;
        revision.next_offset += data.len() as i64;
        let publish = revision.next_offset == revision.total_size;
        if publish {
            validate_revision_body(&tx, &revision)?;
            revision.state = "published";
        }
        tx.execute("UPDATE note_revisions SET next_offset = ?2, published = ?3, updated_at = ?4 WHERE id = ?1",
                   params![id.to_string(), revision.next_offset, publish, now_seconds()? as i64])?;
        tx.commit()?;
        Ok(revision)
    }

    pub fn list_revisions(
        &self,
        document: Uuid,
        user: Uuid,
        before: Option<i64>,
        limit: u32,
    ) -> Result<Vec<Revision>, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document, user, false)?;
        let entries = {
            let mut stmt = tx.prepare(&format!(
                "{SELECT_REVISION_FIELDS} WHERE document_id = ?1 AND published = 1
                 AND sequence <= ?2 ORDER BY sequence DESC LIMIT ?3"
            ))?;
            stmt.query_map(
                params![
                    document.to_string(),
                    before.map_or(i64::MAX, |n| n.saturating_sub(1)),
                    limit
                ],
                |row| Ok(revision_row(row)?.revision),
            )?
            .collect::<Result<_, _>>()?
        };
        tx.commit()?;
        Ok(entries)
    }

    pub fn revision(&self, document: Uuid, id: Uuid, user: Uuid) -> Result<Revision, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document, user, false)?;
        let revision = published_revision(&tx, document, id)?;
        tx.commit()?;
        Ok(revision)
    }

    pub fn revision_chunk(
        &self,
        document: Uuid,
        id: Uuid,
        user: Uuid,
        offset: i64,
    ) -> Result<(Revision, Vec<u8>), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document, user, false)?;
        let revision = published_revision(&tx, document, id)?;
        if revision.total_size == 0 && offset == 0 {
            tx.commit()?;
            return Ok((revision, Vec::new()));
        }
        if offset >= revision.total_size || (offset < 0 || offset % REVISION_CHUNK_SIZE != 0) {
            return Err(ServerError::BadRequest(
                "Invalid revision chunk offset".into(),
            ));
        }
        let data = chunk_at(&tx, id, offset)?
            .ok_or_else(|| ServerError::Internal("Published revision chunk is missing".into()))?;
        tx.commit()?;
        Ok((revision, data))
    }
}
