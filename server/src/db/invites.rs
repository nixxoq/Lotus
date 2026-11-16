use super::repository::{Database, check_vault_permission_on, conflict, now_seconds};
use crate::error::ServerError;
use rusqlite::{Connection, OptionalExtension, TransactionBehavior, params};
use serde::Serialize;
use uuid::Uuid;

const INVITE_LIFETIME: i64 = 24 * 60 * 60;
const MAX_PENDING_INVITES: u32 = 100;

#[derive(Serialize)]
pub(crate) struct InviteSummary {
    pub id: String,
    pub role: String,
    pub mode: String,
    pub expires_at: i64,
}

pub(crate) struct InviteDraft<'a> {
    pub role: &'a str,
    pub mode: &'a str,
    pub verifier: Option<&'a str>,
    pub token_hash: &'a [u8],
}

#[derive(Serialize)]
pub(crate) struct InviteAccess {
    pub vault_id: Uuid,
    pub vault_name: String,
    pub role: String,
    pub requires_password: bool,
}

#[derive(Serialize)]
pub(crate) struct VaultMember {
    pub user_id: String,
    pub username: String,
    pub role: String,
}

pub(crate) struct Redemption {
    pub access: InviteAccess,
    pub verifier: Option<String>,
    pub already_member: bool,
}

struct InviteRow {
    vault: String,
    vault_name: String,
    role: String,
    mode: String,
    custom_verifier: Option<String>,
    default_verifier: Option<String>,
    expires_at: i64,
    revoked: bool,
    redeemed_by: Option<String>,
    current_role: Option<String>,
}

fn require_owner(conn: &Connection, vault: Uuid, user: Uuid) -> Result<(), ServerError> {
    if check_vault_permission_on(conn, vault, user, false)? != "owner" {
        return Err(ServerError::Unauthorized(
            "Only vault owners can manage invites and members".into(),
        ));
    }
    Ok(())
}

fn password_on(conn: &Connection, vault: Uuid) -> Result<Option<String>, ServerError> {
    Ok(conn
        .query_row(
            "SELECT verifier FROM vault_invite_passwords WHERE vault_id = ?1",
            [vault.to_string()],
            |row| row.get(0),
        )
        .optional()?)
}

fn redemption_on(
    conn: &Connection,
    hash: &[u8],
    user: Uuid,
    now: i64,
) -> Result<Redemption, ServerError> {
    let account = user.to_string();
    let InviteRow {
        vault,
        vault_name,
        role,
        mode,
        custom_verifier,
        default_verifier,
        expires_at,
        revoked,
        redeemed_by,
        current_role,
    } = conn
        .query_row(
            r#"
            SELECT i.vault_id, v.name, i.role, i.mode, i.verifier, p.verifier, i.expires_at,
                i.revoked, i.redeemed_by, m.role
            FROM vault_invites i
            JOIN vaults v ON v.id = i.vault_id
            JOIN users recipient ON recipient.id = ?2
            LEFT JOIN vault_invite_passwords p ON p.vault_id = i.vault_id
            LEFT JOIN vault_members m ON m.vault_id = i.vault_id AND m.user_id = ?2
            WHERE i.token_hash = ?1
        "#,
            params![hash, account],
            |row| {
                Ok(InviteRow {
                    vault: row.get(0)?,
                    vault_name: row.get(1)?,
                    role: row.get(2)?,
                    mode: row.get(3)?,
                    custom_verifier: row.get(4)?,
                    default_verifier: row.get(5)?,
                    expires_at: row.get(6)?,
                    revoked: row.get(7)?,
                    redeemed_by: row.get(8)?,
                    current_role: row.get(9)?,
                })
            },
        )
        .optional()?
        .ok_or(ServerError::InviteUnavailable)?;
    if revoked {
        return Err(ServerError::InviteUnavailable);
    }
    if let Some(redeemer) = redeemed_by {
        if redeemer != account || current_role.is_none() {
            return Err(ServerError::InviteUnavailable);
        }
    } else if now >= expires_at {
        return Err(ServerError::InviteUnavailable);
    }
    let already_member = current_role.is_some();
    let verifier = if already_member {
        None
    } else {
        match mode.as_str() {
            "open" if default_verifier.is_none() => None,
            "default" => Some(default_verifier.ok_or(ServerError::InviteUnavailable)?),
            "custom" => Some(custom_verifier.ok_or(ServerError::InviteUnavailable)?),
            _ => return Err(ServerError::InviteUnavailable),
        }
    };
    Ok(Redemption {
        access: InviteAccess {
            vault_id: Uuid::parse_str(&vault).map_err(|_| rusqlite::Error::InvalidQuery)?,
            vault_name,
            role: current_role.unwrap_or(role),
            requires_password: verifier.is_some(),
        },
        verifier,
        already_member,
    })
}

impl Database {
    pub(crate) fn require_invite_owner(&self, vault: Uuid, user: Uuid) -> Result<(), ServerError> {
        let conn = self.lock()?;
        require_owner(&conn, vault, user)
    }

    pub(crate) fn invite_password_enabled(
        &self,
        vault: Uuid,
        user: Uuid,
    ) -> Result<bool, ServerError> {
        let conn = self.lock()?;
        require_owner(&conn, vault, user)?;
        Ok(password_on(&conn, vault)?.is_some())
    }

    pub(crate) fn set_invite_password(
        &self,
        vault: Uuid,
        user: Uuid,
        verifier: Option<&str>,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        require_owner(&tx, vault, user)?;
        let was_enabled = password_on(&tx, vault)?.is_some();
        if let Some(verifier) = verifier {
            tx.execute(
                "INSERT INTO vault_invite_passwords (vault_id, verifier) VALUES (?1, ?2)
                 ON CONFLICT(vault_id) DO UPDATE SET verifier = excluded.verifier",
                params![vault.to_string(), verifier],
            )?;
        } else {
            tx.execute(
                "DELETE FROM vault_invite_passwords WHERE vault_id = ?1",
                [vault.to_string()],
            )?;
        }
        let invalidated = if was_enabled {
            Some("default")
        } else if verifier.is_some() {
            Some("open")
        } else {
            None
        };
        if let Some(mode) = invalidated {
            tx.execute(
                "UPDATE vault_invites SET revoked = 1
                 WHERE vault_id = ?1 AND mode = ?2 AND redeemed_by IS NULL",
                params![vault.to_string(), mode],
            )?;
        }
        tx.commit()?;
        Ok(())
    }

    pub(crate) fn create_invite(
        &self,
        vault: Uuid,
        user: Uuid,
        draft: InviteDraft<'_>,
    ) -> Result<InviteSummary, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        require_owner(&tx, vault, user)?;
        let InviteDraft {
            role,
            mode,
            verifier,
            token_hash,
        } = draft;
        let default_enabled = password_on(&tx, vault)?.is_some();
        if !matches!(role, "editor" | "viewer") {
            return Err(ServerError::BadRequest(
                "Choose viewer or editor for the invitation".into(),
            ));
        }
        match mode {
            "open" if !default_enabled && verifier.is_none() => (),
            "default" if default_enabled && verifier.is_none() => (),
            "custom" if verifier.is_some() => (),
            "open" | "default" | "custom" => {
                return Err(conflict(
                    "INVITE_MODE_CHANGED",
                    "The selected invite password mode is unavailable",
                ));
            }
            _ => {
                return Err(ServerError::BadRequest(
                    "Unknown invite password mode".into(),
                ));
            }
        }
        let now = now_seconds()? as i64;
        let vault = vault.to_string();
        // Expired pending links and revoked receipts cannot ever be used again.
        tx.execute(
            "DELETE FROM vault_invites WHERE vault_id = ?1
             AND (revoked = 1 OR (redeemed_by IS NULL AND expires_at <= ?2))",
            params![vault, now],
        )?;
        let pending = tx.query_row(
            "SELECT COUNT(*) FROM vault_invites WHERE vault_id = ?1 AND redeemed_by IS NULL",
            [&vault],
            |row| row.get::<_, u32>(0),
        )?;
        if pending >= MAX_PENDING_INVITES {
            return Err(conflict(
                "INVITE_LIMIT",
                "Revoke a pending invitation before creating another",
            ));
        }
        let id = Uuid::new_v4().to_string();
        let expires_at = now + INVITE_LIFETIME;
        tx.execute(
            "INSERT INTO vault_invites (id, vault_id, role, mode, verifier, token_hash, expires_at)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            params![id, vault, role, mode, verifier, token_hash, expires_at],
        )?;
        tx.commit()?;
        Ok(InviteSummary {
            id,
            role: role.into(),
            mode: mode.into(),
            expires_at,
        })
    }

    pub(crate) fn list_invites(
        &self,
        vault: Uuid,
        user: Uuid,
    ) -> Result<Vec<InviteSummary>, ServerError> {
        let conn = self.lock()?;
        require_owner(&conn, vault, user)?;
        let mut statement = conn.prepare(
            "SELECT id, role, mode, expires_at FROM vault_invites
             WHERE vault_id = ?1 AND revoked = 0 AND redeemed_by IS NULL AND expires_at > ?2
             ORDER BY expires_at DESC, id",
        )?;
        Ok(statement
            .query_map(params![vault.to_string(), now_seconds()? as i64], |row| {
                Ok(InviteSummary {
                    id: row.get(0)?,
                    role: row.get(1)?,
                    mode: row.get(2)?,
                    expires_at: row.get(3)?,
                })
            })?
            .collect::<Result<_, _>>()?)
    }

    pub(crate) fn revoke_invite(
        &self,
        vault: Uuid,
        user: Uuid,
        invite: Uuid,
    ) -> Result<(), ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        require_owner(&tx, vault, user)?;
        if tx.execute(
            "UPDATE vault_invites SET revoked = 1
             WHERE vault_id = ?1 AND id = ?2 AND redeemed_by IS NULL",
            params![vault.to_string(), invite.to_string()],
        )? == 0
        {
            return Err(ServerError::InviteUnavailable);
        }
        tx.commit()?;
        Ok(())
    }

    pub(crate) fn list_vault_members(
        &self,
        vault: Uuid,
        user: Uuid,
    ) -> Result<Vec<VaultMember>, ServerError> {
        let conn = self.lock()?;
        require_owner(&conn, vault, user)?;
        let mut statement = conn.prepare(
            "SELECT u.id, u.username, m.role FROM vault_members m JOIN users u ON u.id = m.user_id
             WHERE m.vault_id = ?1 ORDER BY m.role = 'owner' DESC, u.username COLLATE NOCASE, u.id",
        )?;
        Ok(statement
            .query_map([vault.to_string()], |row| {
                Ok(VaultMember {
                    user_id: row.get(0)?,
                    username: row.get(1)?,
                    role: row.get(2)?,
                })
            })?
            .collect::<Result<_, _>>()?)
    }

    pub(crate) fn inspect_invite(
        &self,
        hash: &[u8],
        user: Uuid,
    ) -> Result<Redemption, ServerError> {
        let conn = self.lock()?;
        redemption_on(&conn, hash, user, now_seconds()? as i64)
    }

    pub(crate) fn redeem_invite(
        &self,
        hash: &[u8],
        user: Uuid,
        verified: Option<&str>,
    ) -> Result<InviteAccess, ServerError> {
        let mut conn = self.lock()?;
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        let now = now_seconds()? as i64;
        let mut candidate = redemption_on(&tx, hash, user, now)?;
        if candidate.already_member {
            return Ok(candidate.access);
        }
        if candidate.verifier.as_deref() != verified {
            return Err(ServerError::InviteUnavailable);
        }
        tx.execute(
            "INSERT INTO vault_members (vault_id, user_id, role, created_at) VALUES (?1, ?2, ?3, ?4)",
            params![candidate.access.vault_id.to_string(), user.to_string(), candidate.access.role, now],
        )?;
        let changed = tx.execute(
            "UPDATE vault_invites SET redeemed_by = ?1 WHERE token_hash = ?2 AND redeemed_by IS NULL",
            params![user.to_string(), hash],
        )?;
        if changed != 1 {
            return Err(ServerError::InviteUnavailable);
        }
        tx.commit()?;
        candidate.access.requires_password = false;
        Ok(candidate.access)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::db::{User, Vault};

    fn fixture() -> (Database, Uuid, Uuid, Uuid) {
        let db = Database::open_in_memory().unwrap();
        let owner = Uuid::new_v4();
        let recipient = Uuid::new_v4();
        let vault = Uuid::new_v4();
        for (id, username) in [(owner, "Owner"), (recipient, "Recipient")] {
            db.create_user(&User {
                id,
                username: username.into(),
                password_hash: "unused".into(),
                created_at: 0,
                updated_at: 0,
            })
            .unwrap();
        }
        db.create_vault(&Vault {
            id: vault,
            owner_id: owner,
            name: "Notes".into(),
            created_at: 0,
            updated_at: 0,
        })
        .unwrap();
        (db, vault, owner, recipient)
    }

    #[test]
    fn commit_rechecks_expiration_and_default_password_rotation() {
        let (db, vault, owner, recipient) = fixture();
        db.set_invite_password(vault, owner, Some("first verifier"))
            .unwrap();
        let original = [7_u8; 32];
        let expired = [8_u8; 32];
        for token_hash in [&original, &expired] {
            db.create_invite(
                vault,
                owner,
                InviteDraft {
                    role: "viewer",
                    mode: "default",
                    verifier: None,
                    token_hash,
                },
            )
            .unwrap();
        }
        let verified = db
            .inspect_invite(&original, recipient)
            .unwrap()
            .verifier
            .unwrap();
        db.lock()
            .unwrap()
            .execute(
                "UPDATE vault_invites SET expires_at = 0 WHERE token_hash = ?1",
                [&expired[..]],
            )
            .unwrap();
        assert!(matches!(
            db.redeem_invite(&expired, recipient, Some(&verified)),
            Err(ServerError::InviteUnavailable)
        ));
        db.set_invite_password(vault, owner, Some("rotated verifier"))
            .unwrap();
        assert!(matches!(
            db.redeem_invite(&original, recipient, Some(&verified)),
            Err(ServerError::InviteUnavailable)
        ));
        assert_eq!(db.get_user_vault_role(vault, recipient).unwrap(), None);
    }

    #[test]
    fn failed_invite_commit_rolls_back_membership() {
        let (db, vault, owner, recipient) = fixture();
        let hash = [9_u8; 32];
        db.create_invite(
            vault,
            owner,
            InviteDraft {
                role: "editor",
                mode: "open",
                verifier: None,
                token_hash: &hash,
            },
        )
        .unwrap();
        db.lock()
            .unwrap()
            .execute_batch(
                "CREATE TEMP TRIGGER reject_redeem BEFORE UPDATE OF redeemed_by ON vault_invites
             BEGIN SELECT RAISE(ABORT, 'injected write failure'); END;",
            )
            .unwrap();
        assert!(db.redeem_invite(&hash, recipient, None).is_err());
        assert_eq!(db.get_user_vault_role(vault, recipient).unwrap(), None);
        assert_eq!(db.list_invites(vault, owner).unwrap().len(), 1);
        db.lock()
            .unwrap()
            .execute_batch("DROP TRIGGER reject_redeem")
            .unwrap();
        assert_eq!(
            db.redeem_invite(&hash, recipient, None).unwrap().role,
            "editor"
        );
    }
}
