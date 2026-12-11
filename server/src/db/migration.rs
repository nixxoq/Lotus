use crate::error::ServerError;
use rusqlite::Connection;
use std::time::{SystemTime, UNIX_EPOCH};

struct Migration {
    version: i64,
    description: &'static str,
    sql: &'static str,
}

const MIGRATIONS: &[Migration] = &[
    Migration {
        version: 1,
        description: "Initial schema: users, devices, vaults, documents, crdt_deltas, snapshots",
        sql: r#"
        CREATE TABLE IF NOT EXISTS users (
            id TEXT PRIMARY KEY,
            username TEXT UNIQUE NOT NULL COLLATE NOCASE,
            password_hash TEXT NOT NULL,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_users_username ON users(username);

        CREATE TABLE IF NOT EXISTS devices (
            id TEXT PRIMARY KEY,
            user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            device_name TEXT NOT NULL,
            public_key TEXT NOT NULL,
            created_at INTEGER NOT NULL,
            last_seen_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_devices_user_id ON devices(user_id);

        CREATE TABLE IF NOT EXISTS vaults (
            id TEXT PRIMARY KEY,
            owner_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            name TEXT NOT NULL,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_vaults_owner_id ON vaults(owner_id);

        CREATE TABLE IF NOT EXISTS vault_members (
            vault_id TEXT NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
            user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            role TEXT NOT NULL CHECK(role IN ('owner', 'editor', 'viewer')),
            created_at INTEGER NOT NULL,
            PRIMARY KEY (vault_id, user_id)
        );

        CREATE TABLE IF NOT EXISTS documents (
            id TEXT PRIMARY KEY,
            vault_id TEXT NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
            path TEXT NOT NULL,
            clock_vector BLOB,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL,
            UNIQUE (vault_id, path)
        );
        CREATE INDEX IF NOT EXISTS idx_documents_vault_path ON documents(vault_id, path);

        CREATE TABLE IF NOT EXISTS crdt_deltas (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            document_id TEXT NOT NULL REFERENCES documents(id) ON DELETE CASCADE,
            client_id INTEGER NOT NULL,
            clock INTEGER NOT NULL,
            delta_data BLOB NOT NULL,
            created_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_crdt_deltas_doc_id ON crdt_deltas(document_id);

        CREATE TABLE IF NOT EXISTS document_snapshots (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            document_id TEXT NOT NULL REFERENCES documents(id) ON DELETE CASCADE,
            snapshot_data BLOB NOT NULL,
            clock_vector BLOB NOT NULL,
            created_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_snapshots_doc_id ON document_snapshots(document_id);
    "#,
    },
    Migration {
        version: 2,
        description: "Device challenges table for single-use expiring challenge-response authentication",
        sql: r#"
        CREATE TABLE IF NOT EXISTS device_challenges (
            challenge TEXT PRIMARY KEY,
            user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            expires_at INTEGER NOT NULL,
            used INTEGER NOT NULL DEFAULT 0
        );
        CREATE INDEX IF NOT EXISTS idx_challenges_user ON device_challenges(user_id);
    "#,
    },
    Migration {
        version: 3,
        description: "Idempotency key column and unique index on crdt_deltas to deduplicate retried pushes",
        sql: r#"
        ALTER TABLE crdt_deltas ADD COLUMN idempotency_key TEXT;
        CREATE UNIQUE INDEX IF NOT EXISTS idx_crdt_deltas_idempotency ON crdt_deltas(idempotency_key) WHERE idempotency_key IS NOT NULL;
    "#,
    },
    Migration {
        version: 4,
        description: "Stable document metadata, portable path uniqueness, and retained deletion tombstones",
        sql: r#"
        CREATE TABLE documents_new (
            id TEXT PRIMARY KEY,
            vault_id TEXT NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
            path TEXT NOT NULL,
            path_key TEXT,
            clock_vector BLOB,
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL,
            version INTEGER NOT NULL DEFAULT 1 CHECK(version > 0),
            deleted INTEGER NOT NULL DEFAULT 0 CHECK(deleted IN (0, 1))
        );
        INSERT INTO documents_new(id, vault_id, path, clock_vector, created_at, updated_at)
            SELECT id, vault_id, path, clock_vector, created_at, updated_at FROM documents;
        DROP TABLE documents;
        ALTER TABLE documents_new RENAME TO documents;
        CREATE UNIQUE INDEX idx_documents_live_path ON documents(vault_id, path_key) WHERE deleted = 0;
        CREATE INDEX idx_documents_vault_path ON documents(vault_id, path);
        CREATE TABLE document_operations (
            idempotency_key TEXT PRIMARY KEY,
            request_json TEXT NOT NULL,
            response_json TEXT NOT NULL
        );
        "#,
    },
    Migration {
        version: 5,
        description: "Durable bounded upload assembly for large CRDT deltas",
        sql: r#"
        CREATE TABLE delta_uploads (
            idempotency_key TEXT PRIMARY KEY,
            document_id TEXT NOT NULL REFERENCES documents(id) ON DELETE CASCADE,
            user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            client_id INTEGER NOT NULL,
            clock INTEGER NOT NULL,
            total_size INTEGER NOT NULL,
            sha256 TEXT NOT NULL,
            next_offset INTEGER NOT NULL DEFAULT 0,
            updated_at INTEGER NOT NULL
        );
        CREATE TABLE delta_upload_chunks (
            idempotency_key TEXT NOT NULL REFERENCES delta_uploads(idempotency_key) ON DELETE CASCADE,
            offset INTEGER NOT NULL,
            data BLOB NOT NULL,
            PRIMARY KEY(idempotency_key, offset)
        );
        "#,
    },
    Migration {
        version: 6,
        description: "Vault-scoped attachments with durable bounded staged chunks",
        sql: r#"
        CREATE TABLE attachments (
            id TEXT PRIMARY KEY,
            vault_id TEXT NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
            user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            path TEXT NOT NULL,
            path_key TEXT NOT NULL,
            total_size INTEGER NOT NULL CHECK(total_size >= 0 AND total_size <= 268435456),
            sha256 TEXT NOT NULL,
            next_offset INTEGER NOT NULL DEFAULT 0 CHECK(next_offset >= 0 AND next_offset <= total_size),
            state TEXT NOT NULL CHECK(state IN ('uploading', 'published', 'cancelled')),
            created_at INTEGER NOT NULL,
            updated_at INTEGER NOT NULL,
            CHECK(state != 'published' OR next_offset = total_size),
            CHECK(state != 'uploading' OR next_offset < total_size)
        );
        CREATE UNIQUE INDEX idx_attachments_live_path ON attachments(vault_id, path_key)
            WHERE state != 'cancelled';
        CREATE INDEX idx_attachments_expiry ON attachments(updated_at) WHERE state = 'uploading';
        CREATE INDEX idx_attachments_catalog ON attachments(vault_id, id) WHERE state = 'published';
        CREATE TABLE attachment_chunks (
            attachment_id TEXT NOT NULL REFERENCES attachments(id) ON DELETE CASCADE,
            offset INTEGER NOT NULL CHECK(offset >= 0 AND offset % 1048576 = 0),
            data BLOB NOT NULL CHECK(length(data) > 0 AND length(data) <= 1048576),
            PRIMARY KEY(attachment_id, offset)
        );
        "#,
    },
    Migration {
        version: 7,
        description: "Confirmed CRDT snapshots, prune floors, and durable delta receipts",
        sql: r#"
        ALTER TABLE document_snapshots ADD COLUMN through_delta_id INTEGER CHECK(through_delta_id > 0);
        ALTER TABLE document_snapshots ADD COLUMN sha256 TEXT CHECK(length(sha256) = 64);
        CREATE UNIQUE INDEX idx_snapshot_boundary ON document_snapshots(document_id, through_delta_id)
            WHERE through_delta_id IS NOT NULL;
        ALTER TABLE documents ADD COLUMN pruned_through_delta_id INTEGER NOT NULL DEFAULT 0
            CHECK(pruned_through_delta_id >= 0);
        CREATE TABLE delta_receipts (
            idempotency_key TEXT PRIMARY KEY,
            delta_id INTEGER NOT NULL UNIQUE,
            document_id TEXT NOT NULL REFERENCES documents(id) ON DELETE CASCADE,
            client_id INTEGER NOT NULL,
            clock INTEGER NOT NULL,
            total_size INTEGER NOT NULL,
            sha256 TEXT NOT NULL CHECK(length(sha256) = 64),
            chunk_hashes BLOB NOT NULL
        );
        "#,
    },
    Migration {
        version: 8,
        description: "Immutable note revisions with resumable bounded uploads",
        sql: r#"
        CREATE TABLE note_revisions (
            sequence INTEGER PRIMARY KEY AUTOINCREMENT,
            id TEXT NOT NULL UNIQUE,
            document_id TEXT NOT NULL REFERENCES documents(id) ON DELETE CASCADE,
            author_id TEXT NOT NULL,
            author TEXT NOT NULL,
            kind TEXT NOT NULL CHECK(kind IN ('save', 'autosave', 'restore')),
            created_at INTEGER NOT NULL,
            total_size INTEGER NOT NULL CHECK(total_size BETWEEN 0 AND 268435456),
            sha256 TEXT NOT NULL,
            next_offset INTEGER NOT NULL DEFAULT 0 CHECK(next_offset >= 0 AND next_offset <= total_size),
            published INTEGER NOT NULL CHECK(published IN (0, 1) AND published = (next_offset = total_size)),
            updated_at INTEGER NOT NULL
        );
        CREATE INDEX idx_note_revisions_history ON note_revisions(document_id, sequence) WHERE published = 1;
        CREATE INDEX idx_note_revisions_expiry ON note_revisions(updated_at) WHERE published = 0;

        CREATE TABLE note_revision_chunks (
            revision_id TEXT NOT NULL REFERENCES note_revisions(id) ON DELETE CASCADE,
            offset INTEGER NOT NULL CHECK(offset >= 0 AND offset % 1048576 = 0),
            data BLOB NOT NULL CHECK(length(data) BETWEEN 1 AND 1048576),
            PRIMARY KEY(revision_id, offset)
        );
        "#,
    },
    Migration {
        version: 9,
        description: "Single-use vault invitations and optional password verifiers",
        sql: r#"
        CREATE TABLE vault_invite_passwords (
            vault_id TEXT PRIMARY KEY REFERENCES vaults(id) ON DELETE CASCADE,
            verifier TEXT NOT NULL
        );
        CREATE TABLE vault_invites (
            id TEXT PRIMARY KEY,
            vault_id TEXT NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
            token_hash BLOB NOT NULL UNIQUE CHECK(length(token_hash) = 32),
            role TEXT NOT NULL CHECK(role IN ('viewer', 'editor')),
            mode TEXT NOT NULL CHECK(mode IN ('open', 'default', 'custom')),
            verifier TEXT CHECK((mode = 'custom') = (verifier IS NOT NULL)),
            expires_at INTEGER NOT NULL,
            revoked INTEGER NOT NULL DEFAULT 0 CHECK(revoked IN (0, 1)),
            redeemed_by TEXT
        );
        CREATE INDEX idx_vault_invites_vault ON vault_invites(vault_id, expires_at);

        CREATE TRIGGER invalidate_invite_receipts_after_member_removal
        AFTER DELETE ON vault_members
        BEGIN
            UPDATE vault_invites SET revoked = 1
            WHERE vault_id = OLD.vault_id AND redeemed_by = OLD.user_id;
        END;
        "#,
    },
    Migration {
        version: 10,
        description: "Fence synchronization across server restores",
        sql: "CREATE TABLE server_recovery (singleton INTEGER PRIMARY KEY CHECK(singleton=1), generation TEXT NOT NULL, restored INTEGER NOT NULL CHECK(restored IN (0,1)));",
    },
];

/// Configures SQLite pragmas for concurrency, safety, and durability.
pub fn configure_pragmas(conn: &Connection, is_memory: bool) -> Result<(), ServerError> {
    conn.execute_batch("PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000;")?;

    if !is_memory {
        // Acknowledged upload offsets must include their chunk bytes after WAL recovery.
        conn.execute_batch("PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL;")?;
    }

    Ok(())
}

/// Applies all pending database migrations in chronological order.
pub fn run_migrations(conn: &mut Connection) -> Result<(), ServerError> {
    conn.execute_batch(
        r#"
        CREATE TABLE IF NOT EXISTS _schema_migrations (
            version INTEGER PRIMARY KEY,
            applied_at INTEGER NOT NULL,
            description TEXT NOT NULL
        );
        "#,
    )?;

    for migration in MIGRATIONS {
        let count: i64 = conn.query_row(
            "SELECT COUNT(*) FROM _schema_migrations WHERE version = ?1",
            [migration.version],
            |row| row.get(0),
        )?;

        if count == 0 {
            // Rebuilding the parent table must not cascade-delete its durable delta journal.
            // SQLite requires changing foreign_keys outside the migration transaction.
            if migration.version == 4 {
                conn.pragma_update(None, "foreign_keys", false)?;
            }
            let result = (|| -> Result<(), ServerError> {
                let tx = conn.transaction()?;
                tx.execute_batch(migration.sql)?;
                if migration.version == 4 {
                    let paths = {
                        let mut stmt = tx.prepare("SELECT id, path FROM documents")?;
                        stmt.query_map([], |row| {
                            Ok((row.get::<_, String>(0)?, row.get::<_, String>(1)?))
                        })?
                        .collect::<Result<Vec<_>, _>>()?
                    };
                    for (id, path) in paths {
                        let key = super::document_path::path_key(&path)?;
                        tx.execute(
                            "UPDATE documents SET path_key = ?1 WHERE id = ?2",
                            rusqlite::params![key, id],
                        )?;
                    }
                    let invalid: bool = tx
                        .prepare("PRAGMA foreign_key_check")?
                        .query([])?
                        .next()?
                        .is_some();
                    if invalid {
                        return Err(ServerError::Internal(
                            "Foreign key check failed during document migration".into(),
                        ));
                    }
                }
                let now = SystemTime::now()
                    .duration_since(UNIX_EPOCH)
                    .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
                    .as_secs();
                tx.execute("INSERT INTO _schema_migrations (version, applied_at, description) VALUES (?1, ?2, ?3)", rusqlite::params![migration.version, now as i64, migration.description])?;
                tx.commit()?;
                Ok(())
            })();
            if migration.version == 4 {
                conn.pragma_update(None, "foreign_keys", true)?;
            }
            result?;
            tracing::info!(
                version = migration.version,
                description = migration.description,
                "Applied schema migration"
            );
        }
    }

    Ok(())
}
