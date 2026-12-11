use crate::db::migration::{configure_pragmas, run_migrations};
use crate::db::models::{CrdtDelta, Device, Document, DocumentSnapshot, User, Vault};
use crate::error::ServerError;
use ring::rand::{SecureRandom, SystemRandom};
use rusqlite::{Connection, OptionalExtension, params};
use std::path::Path;
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};
use uuid::Uuid;

/// Thread-safe database access repository managing the SQLite connection.
pub struct Database {
    conn: Mutex<Connection>,
    recovery: RecoveryState,
}

#[derive(Clone, Debug, serde::Serialize)]
pub struct RecoveryState {
    pub generation: String,
    pub restored: bool,
    pub restore_protocol: u32,
}

impl Database {
    /// Opens or creates a SQLite database at the specified filesystem path and runs migrations.
    pub fn open(path: &str) -> Result<Self, ServerError> {
        let is_memory = path == ":memory:";
        if !is_memory
            && let Some(parent) = Path::new(path).parent()
            && !parent.as_os_str().is_empty()
        {
            std::fs::create_dir_all(parent).map_err(|e| {
                ServerError::Internal(format!("Failed to create db directory: {e}"))
            })?;
        }

        let mut conn = Connection::open(path)?;
        configure_pragmas(&conn, is_memory)?;
        run_migrations(&mut conn)?;

        conn.execute(
            "INSERT OR IGNORE INTO server_recovery VALUES (1, ?1, 0)",
            [Uuid::new_v4().to_string()],
        )?;
        let recovery = conn.query_row(
            "SELECT generation, restored FROM server_recovery WHERE singleton=1",
            [],
            |row| {
                Ok(RecoveryState {
                    generation: row.get(0)?,
                    restored: row.get(1)?,
                    restore_protocol: 1,
                })
            },
        )?;

        Ok(Self {
            conn: Mutex::new(conn),
            recovery,
        })
    }

    pub fn recovery_state(&self) -> &RecoveryState {
        &self.recovery
    }

    pub fn check_ready(&self) -> Result<(), ServerError> {
        self.lock()?.query_row(
            "SELECT generation FROM server_recovery WHERE singleton=1",
            [],
            |row| row.get::<_, String>(0),
        )?;
        Ok(())
    }

    /// Creates an isolated in-memory database for testing.
    pub fn open_in_memory() -> Result<Self, ServerError> {
        Self::open(":memory:")
    }

    pub(super) fn lock(&self) -> Result<std::sync::MutexGuard<'_, Connection>, ServerError> {
        self.conn
            .lock()
            .map_err(|_| ServerError::Internal("Database mutex poisoned".to_string()))
    }

    // -------------------------------------------------------------------------
    // User operations
    // -------------------------------------------------------------------------

    pub fn create_user(&self, user: &User) -> Result<(), ServerError> {
        let conn = self.lock()?;
        let res = conn.execute(
            "INSERT INTO users (id, username, password_hash, created_at, updated_at) VALUES (?1, ?2, ?3, ?4, ?5)",
            params![
                user.id.to_string(),
                user.username,
                user.password_hash,
                user.created_at as i64,
                user.updated_at as i64,
            ],
        );

        match res {
            Ok(_) => Ok(()),
            Err(rusqlite::Error::SqliteFailure(ref f, _))
                if f.code == rusqlite::ErrorCode::ConstraintViolation =>
            {
                Err(ServerError::UserAlreadyExists(user.username.clone()))
            }
            Err(e) => Err(ServerError::Database(e)),
        }
    }

    pub fn get_user_by_username(&self, username: &str) -> Result<Option<User>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            "SELECT id, username, password_hash, created_at, updated_at FROM users WHERE username = ?1",
        )?;

        let user = stmt
            .query_row(params![username], |row| {
                let id_str: String = row.get(0)?;
                let id = Uuid::parse_str(&id_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
                let created: i64 = row.get(3)?;
                let updated: i64 = row.get(4)?;
                Ok(User {
                    id,
                    username: row.get(1)?,
                    password_hash: row.get(2)?,
                    created_at: created as u64,
                    updated_at: updated as u64,
                })
            })
            .optional()?;

        Ok(user)
    }

    pub fn get_user_by_id(&self, user_id: Uuid) -> Result<Option<User>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            "SELECT id, username, password_hash, created_at, updated_at FROM users WHERE id = ?1",
        )?;

        let user = stmt
            .query_row(params![user_id.to_string()], |row| {
                let id_str: String = row.get(0)?;
                let id = Uuid::parse_str(&id_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
                let created: i64 = row.get(3)?;
                let updated: i64 = row.get(4)?;
                Ok(User {
                    id,
                    username: row.get(1)?,
                    password_hash: row.get(2)?,
                    created_at: created as u64,
                    updated_at: updated as u64,
                })
            })
            .optional()?;

        Ok(user)
    }

    // -------------------------------------------------------------------------
    // Device and Challenge operations
    // -------------------------------------------------------------------------

    pub fn create_device_challenge(
        &self,
        user_id: Uuid,
        duration_secs: u64,
    ) -> Result<(String, u64), ServerError> {
        let rng = SystemRandom::new();
        let mut bytes = [0u8; 32];
        rng.fill(&mut bytes)
            .map_err(|_| ServerError::Crypto("Failed to generate challenge entropy".to_string()))?;
        let challenge = hex::encode(bytes);

        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
            .as_secs();
        let expires_at = now.saturating_add(duration_secs);

        let conn = self.lock()?;
        conn.execute(
            "INSERT INTO device_challenges (challenge, user_id, expires_at, used) VALUES (?1, ?2, ?3, 0)",
            params![challenge, user_id.to_string(), expires_at as i64],
        )?;

        Ok((challenge, expires_at))
    }

    pub fn consume_device_challenge(
        &self,
        challenge: &str,
        user_id: Uuid,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;

        let (challenge_uid_str, expires_at, used): (String, i64, i64) = tx
            .query_row(
                "SELECT user_id, expires_at, used FROM device_challenges WHERE challenge = ?1",
                params![challenge],
                |row| Ok((row.get(0)?, row.get(1)?, row.get(2)?)),
            )
            .optional()?
            .ok_or_else(|| {
                ServerError::BadRequest(
                    "Invalid or unrecognized device challenge nonce".to_string(),
                )
            })?;

        let challenge_user_id = Uuid::parse_str(&challenge_uid_str).map_err(|_| {
            ServerError::Internal("Corrupted user ID in challenge record".to_string())
        })?;

        if challenge_user_id != user_id {
            return Err(ServerError::Unauthorized(
                "Device challenge was issued for a different user".to_string(),
            ));
        }

        if used != 0 {
            return Err(ServerError::BadRequest(
                "Device challenge has already been used (replay detected)".to_string(),
            ));
        }

        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
            .as_secs();

        if now > expires_at as u64 {
            return Err(ServerError::BadRequest(
                "Device challenge nonce has expired".to_string(),
            ));
        }

        tx.execute(
            "UPDATE device_challenges SET used = 1 WHERE challenge = ?1",
            params![challenge],
        )?;

        tx.commit()?;
        Ok(())
    }

    pub fn register_device(&self, device: &Device) -> Result<(), ServerError> {
        let conn = self.lock()?;
        let res = conn.execute(
            "INSERT INTO devices (id, user_id, device_name, public_key, created_at, last_seen_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
            params![
                device.id,
                device.user_id.to_string(),
                device.device_name,
                device.public_key,
                device.created_at as i64,
                device.last_seen_at as i64,
            ],
        );

        match res {
            Ok(_) => Ok(()),
            Err(rusqlite::Error::SqliteFailure(ref f, _))
                if f.code == rusqlite::ErrorCode::ConstraintViolation =>
            {
                Err(ServerError::DeviceAlreadyRegistered(device.id.clone()))
            }
            Err(e) => Err(ServerError::Database(e)),
        }
    }

    pub fn get_device(&self, device_id: &str) -> Result<Option<Device>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            "SELECT id, user_id, device_name, public_key, created_at, last_seen_at FROM devices WHERE id = ?1",
        )?;

        let device = stmt
            .query_row(params![device_id], |row| {
                let user_id_str: String = row.get(1)?;
                let user_id =
                    Uuid::parse_str(&user_id_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
                let created: i64 = row.get(4)?;
                let last_seen: i64 = row.get(5)?;
                Ok(Device {
                    id: row.get(0)?,
                    user_id,
                    device_name: row.get(2)?,
                    public_key: row.get(3)?,
                    created_at: created as u64,
                    last_seen_at: last_seen as u64,
                })
            })
            .optional()?;

        Ok(device)
    }

    pub fn list_devices_for_user(&self, user_id: Uuid) -> Result<Vec<Device>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            "SELECT id, user_id, device_name, public_key, created_at, last_seen_at FROM devices WHERE user_id = ?1 ORDER BY created_at ASC",
        )?;

        let rows = stmt.query_map(params![user_id.to_string()], |row| {
            let uid_str: String = row.get(1)?;
            let uid = Uuid::parse_str(&uid_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
            let created: i64 = row.get(4)?;
            let last_seen: i64 = row.get(5)?;
            Ok(Device {
                id: row.get(0)?,
                user_id: uid,
                device_name: row.get(2)?,
                public_key: row.get(3)?,
                created_at: created as u64,
                last_seen_at: last_seen as u64,
            })
        })?;

        let mut devices = Vec::new();
        for r in rows {
            devices.push(r?);
        }
        Ok(devices)
    }

    // -------------------------------------------------------------------------
    // Vault & Membership operations
    // -------------------------------------------------------------------------

    pub fn create_vault(&self, vault: &Vault) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;

        tx.execute(
            "INSERT INTO vaults (id, owner_id, name, created_at, updated_at) VALUES (?1, ?2, ?3, ?4, ?5)",
            params![
                vault.id.to_string(),
                vault.owner_id.to_string(),
                vault.name,
                vault.created_at as i64,
                vault.updated_at as i64,
            ],
        )?;

        tx.execute(
            "INSERT INTO vault_members (vault_id, user_id, role, created_at) VALUES (?1, ?2, 'owner', ?3)",
            params![
                vault.id.to_string(),
                vault.owner_id.to_string(),
                vault.created_at as i64,
            ],
        )?;

        tx.commit()?;
        Ok(())
    }

    pub fn get_user_vault_role(
        &self,
        vault_id: Uuid,
        user_id: Uuid,
    ) -> Result<Option<String>, ServerError> {
        let conn = self.lock()?;
        let mut stmt =
            conn.prepare("SELECT role FROM vault_members WHERE vault_id = ?1 AND user_id = ?2")?;

        let role = stmt
            .query_row(params![vault_id.to_string(), user_id.to_string()], |row| {
                row.get(0)
            })
            .optional()?;

        Ok(role)
    }

    pub fn check_vault_permission(
        &self,
        vault_id: Uuid,
        user_id: Uuid,
        require_write: bool,
    ) -> Result<String, ServerError> {
        let role = self
            .get_user_vault_role(vault_id, user_id)?
            .ok_or_else(|| {
                ServerError::Unauthorized(format!(
                    "User '{}' is not a member of vault '{}'",
                    user_id, vault_id
                ))
            })?;

        if require_write && role == "viewer" {
            return Err(ServerError::Unauthorized(format!(
                "User '{}' has read-only viewer role in vault '{}'",
                user_id, vault_id
            )));
        }

        Ok(role)
    }

    pub fn add_vault_member(
        &self,
        vault_id: Uuid,
        user_id: Uuid,
        role: &str,
        requested_by: Uuid,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let requester_role = check_vault_permission_on(&tx, vault_id, requested_by, true)?;
        if requester_role != "owner" {
            return Err(ServerError::Unauthorized(
                "Only vault owners can manage vault members".to_string(),
            ));
        }

        if role != "owner" && role != "editor" && role != "viewer" {
            return Err(ServerError::BadRequest(format!(
                "Invalid vault role '{role}'. Must be 'owner', 'editor', or 'viewer'"
            )));
        }

        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
            .as_secs();

        tx.execute(
            r#"
            INSERT INTO vault_members (vault_id, user_id, role, created_at)
            VALUES (?1, ?2, ?3, ?4)
            ON CONFLICT (vault_id, user_id) DO UPDATE SET
                role = excluded.role
            "#,
            params![vault_id.to_string(), user_id.to_string(), role, now as i64,],
        )?;
        tx.commit()?;

        Ok(())
    }

    pub fn get_vault(&self, vault_id: Uuid) -> Result<Option<Vault>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            "SELECT id, owner_id, name, created_at, updated_at FROM vaults WHERE id = ?1",
        )?;

        let vault = stmt
            .query_row(params![vault_id.to_string()], |row| {
                let id_str: String = row.get(0)?;
                let owner_str: String = row.get(1)?;
                let id = Uuid::parse_str(&id_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
                let owner_id =
                    Uuid::parse_str(&owner_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
                let created: i64 = row.get(3)?;
                let updated: i64 = row.get(4)?;
                Ok(Vault {
                    id,
                    owner_id,
                    name: row.get(2)?,
                    created_at: created as u64,
                    updated_at: updated as u64,
                })
            })
            .optional()?;

        Ok(vault)
    }

    pub fn remove_vault_member(
        &self,
        vault_id: Uuid,
        user_id: Uuid,
        requested_by: Uuid,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        if check_vault_permission_on(&tx, vault_id, requested_by, true)? != "owner" {
            return Err(ServerError::Unauthorized(
                "Only vault owners can manage vault members".into(),
            ));
        }
        let owner: String = tx.query_row(
            "SELECT owner_id FROM vaults WHERE id = ?1",
            [vault_id.to_string()],
            |row| row.get(0),
        )?;
        if owner == user_id.to_string() {
            return Err(ServerError::BadRequest(
                "Cannot remove the vault owner".into(),
            ));
        }
        tx.execute(
            "DELETE FROM vault_members WHERE vault_id = ?1 AND user_id = ?2",
            params![vault_id.to_string(), user_id.to_string()],
        )?;
        tx.commit()?;
        Ok(())
    }

    pub fn list_vaults_for_user(&self, user_id: Uuid) -> Result<Vec<Vault>, ServerError> {
        Ok(self
            .list_vault_memberships(user_id)?
            .into_iter()
            .map(|(vault, _)| vault)
            .collect())
    }

    pub(crate) fn list_vault_memberships(
        &self,
        user_id: Uuid,
    ) -> Result<Vec<(Vault, String)>, ServerError> {
        let conn = self.lock()?;
        let mut stmt = conn.prepare(
            r#"
            SELECT v.id, v.owner_id, v.name, v.created_at, v.updated_at, vm.role
            FROM vaults v
            JOIN vault_members vm ON v.id = vm.vault_id
            WHERE vm.user_id = ?1
            ORDER BY v.name ASC, v.id
            "#,
        )?;

        let rows = stmt.query_map(params![user_id.to_string()], |row| {
            let id_str: String = row.get(0)?;
            let owner_str: String = row.get(1)?;
            let id = Uuid::parse_str(&id_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
            let owner_id =
                Uuid::parse_str(&owner_str).map_err(|_| rusqlite::Error::InvalidQuery)?;
            let created: i64 = row.get(3)?;
            let updated: i64 = row.get(4)?;
            Ok((
                Vault {
                    id,
                    owner_id,
                    name: row.get(2)?,
                    created_at: created as u64,
                    updated_at: updated as u64,
                },
                row.get(5)?,
            ))
        })?;

        let mut vaults = Vec::new();
        for r in rows {
            vaults.push(r?);
        }
        Ok(vaults)
    }

    // -------------------------------------------------------------------------
    // Document and CRDT Delta operations
    // -------------------------------------------------------------------------

    pub fn check_document_permission(
        &self,
        document_id: Uuid,
        user_id: Uuid,
        require_write: bool,
    ) -> Result<Uuid, ServerError> {
        let vault_id = {
            let conn = self.lock()?;
            let mut stmt = conn.prepare("SELECT vault_id FROM documents WHERE id = ?1")?;
            let vault_id_str: String = stmt
                .query_row(params![document_id.to_string()], |row| row.get(0))
                .optional()?
                .ok_or_else(|| {
                    ServerError::NotFound(format!("Document '{document_id}' does not exist"))
                })?;
            Uuid::parse_str(&vault_id_str).map_err(|_| {
                ServerError::Internal("Corrupted vault ID in document record".to_string())
            })?
        };

        self.check_vault_permission(vault_id, user_id, require_write)?;
        Ok(vault_id)
    }

    /// Legacy path lookup/upsert used by trusted repository callers.
    /// Offline clients use register_document_authorized to bind their stable UUID.
    pub fn upsert_document(&self, doc: &Document) -> Result<Document, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let persisted = register_document_on(&tx, doc, true, true)?;
        tx.commit()?;
        Ok(persisted)
    }

    pub fn upsert_document_authorized(
        &self,
        doc: &Document,
        user_id: Uuid,
    ) -> Result<Document, ServerError> {
        self.register_document_authorized(doc, user_id, true)
    }

    pub fn register_document_authorized(
        &self,
        doc: &Document,
        user_id: Uuid,
        allow_path_lookup: bool,
    ) -> Result<Document, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        check_vault_permission_on(&tx, doc.vault_id, user_id, true)?;
        let persisted = register_document_on(&tx, doc, allow_path_lookup, false)?;
        tx.commit()?;
        Ok(persisted)
    }

    pub fn get_document_by_path(
        &self,
        vault_id: Uuid,
        path: &str,
    ) -> Result<Option<Document>, ServerError> {
        let conn = self.lock()?;
        Ok(conn
            .query_row(
                &format!("{DOCUMENT_SELECT} WHERE vault_id = ?1 AND path_key = ?2 AND deleted = 0"),
                params![vault_id.to_string(), super::document_path::path_key(path)?],
                document_from_row,
            )
            .optional()?)
    }

    pub fn get_document_by_id(&self, document_id: Uuid) -> Result<Option<Document>, ServerError> {
        document_on(&*self.lock()?, document_id)
    }

    pub fn get_document_by_id_authorized(
        &self,
        document_id: Uuid,
        user_id: Uuid,
    ) -> Result<Option<Document>, ServerError> {
        let conn = self.lock()?;
        Ok(Some(document_authorized_on(
            &conn,
            document_id,
            user_id,
            false,
        )?))
    }

    pub fn list_documents_in_vault(&self, vault_id: Uuid) -> Result<Vec<Document>, ServerError> {
        list_documents_on(&*self.lock()?, vault_id)
    }

    pub fn list_documents_in_vault_authorized(
        &self,
        vault_id: Uuid,
        user_id: Uuid,
    ) -> Result<Vec<Document>, ServerError> {
        let conn = self.lock()?;
        check_vault_permission_on(&conn, vault_id, user_id, false)?;
        list_documents_on(&conn, vault_id)
    }

    pub fn rename_document_authorized(
        &self,
        document_id: Uuid,
        path: &str,
        expected_version: u64,
        idempotency_key: &str,
        user_id: Uuid,
    ) -> Result<Document, ServerError> {
        self.mutate_document(
            document_id,
            Some(path),
            expected_version,
            idempotency_key,
            user_id,
        )
    }

    pub fn delete_document_authorized(
        &self,
        document_id: Uuid,
        expected_version: u64,
        idempotency_key: &str,
        user_id: Uuid,
    ) -> Result<Document, ServerError> {
        self.mutate_document(
            document_id,
            None,
            expected_version,
            idempotency_key,
            user_id,
        )
    }

    fn mutate_document(
        &self,
        document_id: Uuid,
        path: Option<&str>,
        expected_version: u64,
        idempotency_key: &str,
        user_id: Uuid,
    ) -> Result<Document, ServerError> {
        validate_idempotency_key(idempotency_key)?;
        let request_json = serde_json::to_string(&(document_id, path, expected_version))
            .map_err(|e| ServerError::Internal(e.to_string()))?;
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let doc = document_authorized_on(&tx, document_id, user_id, true)?;
        let existing: Option<(String, String)> = tx.query_row("SELECT request_json, response_json FROM document_operations WHERE idempotency_key = ?1", [idempotency_key], |row| Ok((row.get(0)?, row.get(1)?))).optional()?;
        if let Some((request, response)) = existing {
            if request != request_json {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Idempotency key belongs to another document operation",
                ));
            }
            return serde_json::from_str(&response)
                .map_err(|e| ServerError::Internal(e.to_string()));
        }
        if doc.deleted {
            return Err(conflict(
                "DOCUMENT_DELETED",
                "Document was deleted; retain unsynced edits as a recovery copy",
            ));
        }
        if doc.version != expected_version {
            return Err(conflict(
                "VERSION_CONFLICT",
                "Document changed since the requested metadata version",
            ));
        }
        ensure_version_available(doc.version)?;
        let now = now_seconds()?;
        if let Some(path) = path {
            let key = super::document_path::path_key(path)?;
            ensure_path_available(&tx, doc.vault_id, Some(document_id), path, &key)?;
            let changed = tx.execute("UPDATE documents SET path = ?1, path_key = ?2, version = version + 1, updated_at = ?3 WHERE id = ?4", params![path, key, now as i64, document_id.to_string()])?;
            require_one_row(changed)?;
        } else {
            let changed = tx.execute("UPDATE documents SET deleted = 1, version = version + 1, updated_at = ?1 WHERE id = ?2", params![now as i64, document_id.to_string()])?;
            require_one_row(changed)?;
        }
        let persisted = document_on(&tx, document_id)?.ok_or_else(|| {
            ServerError::Internal("Document disappeared during transaction".into())
        })?;
        let response_json =
            serde_json::to_string(&persisted).map_err(|e| ServerError::Internal(e.to_string()))?;
        tx.execute("INSERT INTO document_operations(idempotency_key, request_json, response_json) VALUES (?1, ?2, ?3)", params![idempotency_key, request_json, response_json])?;
        tx.commit()?;
        Ok(persisted)
    }

    pub fn append_crdt_delta(&self, delta: &CrdtDelta) -> Result<i64, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let id = append_delta_on(&tx, delta)?;
        tx.commit()?;
        Ok(id)
    }

    pub fn append_crdt_delta_authorized(
        &self,
        delta: &CrdtDelta,
        user_id: Uuid,
    ) -> Result<i64, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, delta.document_id, user_id, true)?;
        let id = append_delta_on(&tx, delta)?;
        tx.commit()?;
        Ok(id)
    }

    pub fn append_delta_chunk_authorized(
        &self,
        chunk: &CrdtDelta,
        total_size: u64,
        sha256: &str,
        offset: u64,
        user_id: Uuid,
    ) -> Result<Option<i64>, ServerError> {
        const CHUNK: u64 = 1024 * 1024;
        const MAX_TOTAL: u64 = 256 * 1024 * 1024;
        let invalid =
            || ServerError::BadRequest("Invalid delta chunk size, offset, or SHA256".into());
        let key = chunk.idempotency_key.as_deref().ok_or_else(invalid)?;
        validate_idempotency_key(key)?;
        if !(1..=MAX_TOTAL).contains(&total_size)
            || offset >= total_size
            || !offset.is_multiple_of(CHUNK)
            || chunk.delta_data.len() as u64 != CHUNK.min(total_size - offset)
            || sha256.len() != 64
            || !sha256
                .bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
            || chunk.client_id > i64::MAX as u64
        {
            return Err(invalid());
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        let document = document_authorized_on(&tx, chunk.document_id, user_id, true)?;
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(e.to_string()))?
            .as_secs();
        tx.execute(
            "DELETE FROM delta_uploads WHERE updated_at < ?1",
            [now.saturating_sub(86400) as i64],
        )?;
        super::attachments::expire_uploads_on(&tx, now)?;
        if let Some(id) =
            super::compaction::receipt_id(&tx, key, chunk, Some((total_size, sha256, offset)))?
        {
            tx.commit()?;
            return Ok(Some(id));
        }
        let committed = tx.query_row("SELECT id, document_id, client_id, clock, length(delta_data), delta_data FROM crdt_deltas WHERE idempotency_key = ?1", [key], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?, r.get::<_, i64>(2)? as u64, r.get::<_, u32>(3)?, r.get::<_, i64>(4)? as u64, r.get::<_, Vec<u8>>(5)?))).optional()?;
        if let Some((id, doc, client, clock, size, data)) = committed {
            if doc != chunk.document_id.to_string()
                || client != chunk.client_id
                || clock != chunk.clock
                || size != total_size
                || hex::encode(ring::digest::digest(&ring::digest::SHA256, &data).as_ref())
                    != sha256
                || data.get(offset as usize..offset as usize + chunk.delta_data.len())
                    != Some(chunk.delta_data.as_slice())
            {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Key belongs to a different delta",
                ));
            }
            tx.commit()?;
            return Ok(Some(id));
        }
        if document.deleted {
            return Err(conflict(
                "DOCUMENT_DELETED",
                "Document was deleted; retain unsynced edits as a recovery copy",
            ));
        }
        ensure_version_available(document.version)?;
        let upload = tx.query_row("SELECT document_id, user_id, client_id, clock, total_size, sha256, next_offset FROM delta_uploads WHERE idempotency_key = ?1", [key], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?, r.get::<_, i64>(2)? as u64, r.get::<_, u32>(3)?, r.get::<_, i64>(4)? as u64, r.get::<_, String>(5)?, r.get::<_, i64>(6)? as u64))).optional()?;
        let next = if let Some((doc, owner, client, clock, size, hash, next)) = upload {
            if doc != chunk.document_id.to_string()
                || owner != user_id.to_string()
                || client != chunk.client_id
                || clock != chunk.clock
                || size != total_size
                || hash != sha256
            {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Key belongs to a different upload",
                ));
            }
            next
        } else {
            if offset != 0 {
                return Err(invalid());
            }
            // Reserve total declared bytes, not just received bytes, to bound abandoned uploads.
            let (global, own, count): (i64, i64, i64) = tx.query_row("SELECT coalesce(sum(total_size),0), coalesce(sum(CASE WHEN user_id = ?1 THEN total_size ELSE 0 END),0), count(*) FROM (SELECT total_size,user_id FROM delta_uploads UNION ALL SELECT total_size,user_id FROM attachments WHERE state='uploading')", [user_id.to_string()], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)))?;
            if global + total_size as i64 > 512 * 1024 * 1024
                || own + total_size as i64 > MAX_TOTAL as i64
                || count >= 512
            {
                return Err(ServerError::RateLimited(
                    "Incomplete delta upload budget exhausted".into(),
                ));
            }
            tx.execute("INSERT INTO delta_uploads(idempotency_key,document_id,user_id,client_id,clock,total_size,sha256,updated_at) VALUES (?1,?2,?3,?4,?5,?6,?7,?8)", params![key, chunk.document_id.to_string(), user_id.to_string(), chunk.client_id as i64, chunk.clock, total_size as i64, sha256, now as i64])?;
            0
        };
        if offset < next {
            let data: Option<Vec<u8>> = tx.query_row("SELECT data FROM delta_upload_chunks WHERE idempotency_key = ?1 AND offset = ?2", params![key, offset as i64], |r| r.get(0)).optional()?;
            if data.as_deref() != Some(chunk.delta_data.as_slice()) {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Chunk bytes differ from durable retry",
                ));
            }
            tx.commit()?;
            return Ok(None);
        }
        if offset != next {
            return Err(invalid());
        }
        tx.execute(
            "INSERT INTO delta_upload_chunks(idempotency_key,offset,data) VALUES (?1,?2,?3)",
            params![key, offset as i64, chunk.delta_data],
        )?;
        let next = offset + chunk.delta_data.len() as u64;
        tx.execute(
            "UPDATE delta_uploads SET next_offset=?1, updated_at=?2 WHERE idempotency_key=?3",
            params![next as i64, now as i64, key],
        )?;
        let result = if next == total_size {
            let mut data = Vec::with_capacity(total_size as usize);
            {
                let mut statement = tx.prepare(
                    "SELECT data FROM delta_upload_chunks WHERE idempotency_key=?1 ORDER BY offset",
                )?;
                let mut rows = statement.query([key])?;
                while let Some(row) = rows.next()? {
                    data.extend(row.get::<_, Vec<u8>>(0)?);
                }
            }
            if data.len() as u64 != total_size
                || hex::encode(ring::digest::digest(&ring::digest::SHA256, &data).as_ref())
                    != sha256
            {
                return Err(ServerError::BadRequest(
                    "Assembled delta SHA256 mismatch".into(),
                ));
            }
            // Removing the reservation and publishing the complete update are one commit.
            tx.execute("DELETE FROM delta_uploads WHERE idempotency_key=?1", [key])?;
            let complete = CrdtDelta {
                delta_data: data,
                ..chunk.clone()
            };
            Some(append_delta_on(&tx, &complete)?)
        } else {
            None
        };
        tx.commit()?;
        Ok(result)
    }

    pub fn delta_chunk_authorized(
        &self,
        document_id: Uuid,
        delta_id: i64,
        offset: u64,
        user_id: Uuid,
    ) -> Result<(Vec<u8>, u64), ServerError> {
        if delta_id < 1 || !offset.is_multiple_of(1024 * 1024) || offset > 256 * 1024 * 1024 {
            return Err(ServerError::BadRequest(
                "Invalid delta download range".into(),
            ));
        }
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document_id, user_id, false)?;
        if delta_id <= super::compaction::prune_floor(&tx, document_id)? {
            return Err(super::compaction::snapshot_required());
        }
        let value = tx.query_row("SELECT substr(delta_data, ?1, 1048576), length(delta_data) FROM crdt_deltas WHERE id=?2 AND document_id=?3 AND length(delta_data)>?4", params![offset as i64 + 1, delta_id, document_id.to_string(), offset as i64], |r| Ok((r.get::<_, Vec<u8>>(0)?, r.get::<_, i64>(1)? as u64))).optional()?;
        tx.commit()?;
        value.ok_or_else(|| ServerError::NotFound("Delta or chunk not found".into()))
    }

    pub fn get_crdt_deltas_since(
        &self,
        document_id: Uuid,
        after_id: i64,
    ) -> Result<Vec<CrdtDelta>, ServerError> {
        self.get_crdt_deltas_since_with_limit(document_id, after_id, 1000)
    }

    pub fn get_crdt_deltas_since_with_limit(
        &self,
        document_id: Uuid,
        after_id: i64,
        limit: i64,
    ) -> Result<Vec<CrdtDelta>, ServerError> {
        deltas_on(&*self.lock()?, document_id, after_id, limit)
    }

    pub fn get_crdt_deltas_since_authorized(
        &self,
        document_id: Uuid,
        after_id: i64,
        limit: i64,
        user_id: Uuid,
    ) -> Result<Vec<CrdtDelta>, ServerError> {
        let conn = self.lock()?;
        document_authorized_on(&conn, document_id, user_id, false)?;
        deltas_on(&conn, document_id, after_id, limit)
    }

    pub fn has_crdt_deltas_after_authorized(
        &self,
        document_id: Uuid,
        after_id: i64,
        user_id: Uuid,
    ) -> Result<bool, ServerError> {
        let conn = self.lock()?;
        document_authorized_on(&conn, document_id, user_id, false)?;
        Ok(conn.query_row(
            "SELECT EXISTS(SELECT 1 FROM crdt_deltas WHERE document_id=?1 AND id>?2)",
            params![document_id.to_string(), after_id],
            |r| r.get(0),
        )?)
    }

    pub fn save_snapshot(&self, snapshot: &DocumentSnapshot) -> Result<i64, ServerError> {
        let conn = self.lock()?;
        conn.execute(
            "INSERT INTO document_snapshots (document_id, snapshot_data, clock_vector, created_at) VALUES (?1, ?2, ?3, ?4)",
            params![
                snapshot.document_id.to_string(),
                snapshot.snapshot_data,
                snapshot.clock_vector,
                snapshot.created_at as i64,
            ],
        )?;
        Ok(conn.last_insert_rowid())
    }

    pub fn get_latest_snapshot(
        &self,
        document_id: Uuid,
    ) -> Result<Option<DocumentSnapshot>, ServerError> {
        legacy_snapshot_on(&*self.lock()?, document_id)
    }

    pub fn get_latest_snapshot_authorized(
        &self,
        document_id: Uuid,
        user_id: Uuid,
    ) -> Result<Option<DocumentSnapshot>, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction()?;
        document_authorized_on(&tx, document_id, user_id, false)?;
        let snapshot = legacy_snapshot_on(&tx, document_id)?;
        tx.commit()?;
        Ok(snapshot)
    }
}

pub(super) fn legacy_snapshot_on(
    conn: &Connection,
    document_id: Uuid,
) -> Result<Option<DocumentSnapshot>, ServerError> {
    Ok(conn
        .query_row(
            "SELECT id, snapshot_data, clock_vector, created_at FROM document_snapshots
         WHERE document_id=?1 AND through_delta_id IS NULL ORDER BY id DESC LIMIT 1",
            [document_id.to_string()],
            |row| {
                Ok(DocumentSnapshot {
                    id: row.get(0)?,
                    document_id,
                    snapshot_data: row.get(1)?,
                    clock_vector: row.get(2)?,
                    created_at: row.get::<_, i64>(3)? as u64,
                })
            },
        )
        .optional()?)
}

const DOCUMENT_SELECT: &str = "SELECT id, vault_id, path, clock_vector, created_at, updated_at, version, deleted FROM documents";

fn document_from_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<Document> {
    let id: String = row.get(0)?;
    let vault_id: String = row.get(1)?;
    Ok(Document {
        id: Uuid::parse_str(&id).map_err(|_| rusqlite::Error::InvalidQuery)?,
        vault_id: Uuid::parse_str(&vault_id).map_err(|_| rusqlite::Error::InvalidQuery)?,
        path: row.get(2)?,
        clock_vector: row.get(3)?,
        created_at: row.get::<_, i64>(4)? as u64,
        updated_at: row.get::<_, i64>(5)? as u64,
        version: row.get::<_, i64>(6)? as u64,
        deleted: row.get(7)?,
    })
}
fn document_on(conn: &Connection, id: Uuid) -> Result<Option<Document>, ServerError> {
    Ok(conn
        .query_row(
            &format!("{DOCUMENT_SELECT} WHERE id = ?1"),
            [id.to_string()],
            document_from_row,
        )
        .optional()?)
}
fn list_documents_on(conn: &Connection, vault_id: Uuid) -> Result<Vec<Document>, ServerError> {
    let mut stmt = conn.prepare(&format!(
        "{DOCUMENT_SELECT} WHERE vault_id = ?1 ORDER BY path ASC, id ASC"
    ))?;
    Ok(stmt
        .query_map([vault_id.to_string()], document_from_row)?
        .collect::<Result<Vec<_>, _>>()?)
}
pub(super) fn check_vault_permission_on(
    conn: &Connection,
    vault_id: Uuid,
    user_id: Uuid,
    write: bool,
) -> Result<String, ServerError> {
    let role: Option<String> = conn
        .query_row(
            "SELECT role FROM vault_members WHERE vault_id = ?1 AND user_id = ?2",
            params![vault_id.to_string(), user_id.to_string()],
            |row| row.get(0),
        )
        .optional()?;
    match role {
        Some(role) if !write || role == "owner" || role == "editor" => Ok(role),
        _ => Err(ServerError::Unauthorized(
            "Vault membership does not permit this operation".into(),
        )),
    }
}
pub(super) fn document_authorized_on(
    conn: &Connection,
    id: Uuid,
    user_id: Uuid,
    write: bool,
) -> Result<Document, ServerError> {
    let doc = document_on(conn, id)?
        .ok_or_else(|| ServerError::NotFound(format!("Document '{id}' does not exist")))?;
    check_vault_permission_on(conn, doc.vault_id, user_id, write)?;
    Ok(doc)
}
pub(super) fn conflict(code: &'static str, message: &str) -> ServerError {
    ServerError::Conflict {
        code,
        message: message.into(),
    }
}
pub(super) fn now_seconds() -> Result<u64, ServerError> {
    Ok(SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| ServerError::Internal(e.to_string()))?
        .as_secs())
}
fn require_one_row(changed: usize) -> Result<(), ServerError> {
    if changed != 1 {
        return Err(ServerError::Internal(
            "Expected exactly one document row to change".into(),
        ));
    }
    Ok(())
}
fn ensure_version_available(version: u64) -> Result<(), ServerError> {
    if version >= i64::MAX as u64 {
        return Err(conflict("VERSION_EXHAUSTED", "Document version exhausted"));
    }
    Ok(())
}
fn validate_idempotency_key(key: &str) -> Result<(), ServerError> {
    if key.is_empty() || key.len() > 256 || key.chars().any(char::is_control) {
        return Err(ServerError::BadRequest(
            "Idempotency key must contain 1 to 256 bytes without control characters".into(),
        ));
    }
    Ok(())
}
pub(super) fn ensure_path_available(
    conn: &Connection,
    vault: Uuid,
    id: Option<Uuid>,
    path: &str,
    key: &str,
) -> Result<(), ServerError> {
    let mut stmt = conn.prepare(
        "SELECT id, path, path_key FROM documents WHERE vault_id = ?1 AND deleted = 0 AND (?2 IS NULL OR id != ?2) UNION ALL SELECT id, path, path_key FROM attachments WHERE vault_id = ?1 AND state != 'cancelled'",
    )?;
    let rows = stmt.query_map(
        params![vault.to_string(), id.map(|id| id.to_string())],
        |row| Ok((row.get::<_, String>(1)?, row.get::<_, String>(2)?)),
    )?;
    for row in rows {
        let (other_path, other_key) = row?;
        if key == other_key
            || key.starts_with(&format!("{other_key}/"))
            || other_key.starts_with(&format!("{key}/"))
        {
            return Err(conflict(
                "PATH_CONFLICT",
                "Document path is already occupied",
            ));
        }
        // A directory alias can collide even when leaf filenames differ.
        for ((segment, folded), (other_segment, other_folded)) in path
            .split('/')
            .zip(key.split('/'))
            .zip(other_path.split('/').zip(other_key.split('/')))
        {
            if folded != other_folded {
                break;
            }
            if segment != other_segment {
                return Err(conflict(
                    "PATH_CONFLICT",
                    "Document directory spelling collides with an existing path",
                ));
            }
        }
    }
    Ok(())
}
fn register_document_on(
    conn: &Connection,
    doc: &Document,
    allow_path_lookup: bool,
    update_legacy_clock: bool,
) -> Result<Document, ServerError> {
    let key = super::document_path::path_key(&doc.path)?;
    if let Some(existing) = document_on(conn, doc.id)? {
        if existing.vault_id != doc.vault_id || existing.path != doc.path {
            return Err(conflict(
                "DOCUMENT_ID_CONFLICT",
                "Document UUID is already bound to another vault or path",
            ));
        }
        if existing.deleted {
            return Err(conflict(
                "DOCUMENT_DELETED",
                "Document UUID belongs to a tombstone",
            ));
        }
        return Ok(existing);
    }
    let existing = conn
        .query_row(
            &format!("{DOCUMENT_SELECT} WHERE vault_id = ?1 AND path_key = ?2 AND deleted = 0"),
            params![doc.vault_id.to_string(), key],
            document_from_row,
        )
        .optional()?;
    if let Some(existing) = existing {
        if !allow_path_lookup || existing.path != doc.path {
            return Err(conflict(
                "PATH_CONFLICT",
                "Document path belongs to another stable UUID",
            ));
        }
        if update_legacy_clock {
            conn.execute("UPDATE documents SET clock_vector = coalesce(?1, clock_vector), updated_at = ?2 WHERE id = ?3", params![doc.clock_vector, doc.updated_at as i64, existing.id.to_string()])?;
            return document_on(conn, existing.id)?
                .ok_or_else(|| ServerError::Internal("Document disappeared".into()));
        }
        return Ok(existing);
    }
    ensure_path_available(conn, doc.vault_id, Some(doc.id), &doc.path, &key)?;
    conn.execute("INSERT INTO documents(id, vault_id, path, path_key, clock_vector, created_at, updated_at, version, deleted) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 1, 0)", params![doc.id.to_string(), doc.vault_id.to_string(), doc.path, key, doc.clock_vector, doc.created_at as i64, doc.updated_at as i64])?;
    document_on(conn, doc.id)?
        .ok_or_else(|| ServerError::Internal("Inserted document disappeared".into()))
}
fn append_delta_on(conn: &Connection, delta: &CrdtDelta) -> Result<i64, ServerError> {
    if delta.client_id > i64::MAX as u64 {
        return Err(ServerError::BadRequest(
            "client_id exceeds signed 64-bit range".into(),
        ));
    }
    if let Some(key) = &delta.idempotency_key {
        validate_idempotency_key(key)?;
        if let Some(id) = super::compaction::receipt_id(conn, key, delta, None)? {
            return Ok(id);
        }
        if conn.query_row(
            "SELECT count(*) FROM delta_uploads WHERE idempotency_key=?1",
            [key],
            |r| r.get::<_, i64>(0),
        )? != 0
        {
            return Err(conflict(
                "IDEMPOTENCY_CONFLICT",
                "Key belongs to an incomplete upload",
            ));
        }
        let existing = conn.query_row("SELECT id, document_id, client_id, clock, delta_data FROM crdt_deltas WHERE idempotency_key = ?1", [key], |row| Ok((row.get::<_, i64>(0)?, row.get::<_, String>(1)?, row.get::<_, i64>(2)?, row.get::<_, u32>(3)?, row.get::<_, Vec<u8>>(4)?))).optional()?;
        if let Some((id, document_id, client_id, clock, data)) = existing {
            if document_id != delta.document_id.to_string()
                || client_id as u64 != delta.client_id
                || clock != delta.clock
                || data != delta.delta_data
            {
                return Err(conflict(
                    "IDEMPOTENCY_CONFLICT",
                    "Idempotency key belongs to a different document, delta, or client clock",
                ));
            }
            return Ok(id);
        }
    }
    let doc = document_on(conn, delta.document_id)?
        .ok_or_else(|| ServerError::NotFound("Document does not exist".into()))?;
    if doc.deleted {
        return Err(conflict(
            "DOCUMENT_DELETED",
            "Document was deleted; retain unsynced edits as a recovery copy",
        ));
    }
    ensure_version_available(doc.version)?;
    conn.execute("INSERT INTO crdt_deltas(document_id, client_id, clock, delta_data, created_at, idempotency_key) VALUES (?1, ?2, ?3, ?4, ?5, ?6)", params![delta.document_id.to_string(), delta.client_id as i64, delta.clock, delta.delta_data, delta.created_at as i64, delta.idempotency_key])?;
    let id = conn.last_insert_rowid();
    require_one_row(conn.execute(
        "UPDATE documents SET version = version + 1, updated_at = ?1 WHERE id = ?2",
        params![delta.created_at as i64, delta.document_id.to_string()],
    )?)?;
    Ok(id)
}
pub(super) fn deltas_on(
    conn: &Connection,
    document_id: Uuid,
    after_id: i64,
    limit: i64,
) -> Result<Vec<CrdtDelta>, ServerError> {
    if after_id < 0 || !(1..=1001).contains(&limit) {
        return Err(ServerError::BadRequest(
            "Invalid delta cursor or page size".into(),
        ));
    }
    let mut stmt = conn.prepare("SELECT id, document_id, client_id, clock, delta_data, created_at, idempotency_key FROM crdt_deltas WHERE document_id = ?1 AND id > ?2 AND (SELECT coalesce(sum(length(p.delta_data)),0) FROM crdt_deltas p WHERE p.document_id=?1 AND p.id>?2 AND p.id<crdt_deltas.id) < 5242880 ORDER BY id ASC LIMIT ?3")?;
    let rows = stmt.query_map(params![document_id.to_string(), after_id, limit], |row| {
        let document_id: String = row.get(1)?;
        Ok(CrdtDelta {
            id: row.get(0)?,
            document_id: Uuid::parse_str(&document_id)
                .map_err(|_| rusqlite::Error::InvalidQuery)?,
            client_id: row.get::<_, i64>(2)? as u64,
            clock: row.get(3)?,
            delta_data: row.get(4)?,
            created_at: row.get::<_, i64>(5)? as u64,
            idempotency_key: row.get(6)?,
        })
    })?;
    Ok(rows.collect::<Result<Vec<_>, _>>()?)
}
