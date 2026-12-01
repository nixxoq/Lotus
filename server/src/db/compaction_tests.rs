use super::*;
use crate::db::{Document, User, Vault};
use std::path::PathBuf;
use yrs::{GetString, Text};

struct Fixture {
    db: Database,
    owner: Uuid,
    vault: Uuid,
    doc: Uuid,
}

impl Fixture {
    fn create(path: &str) -> Self {
        let db = Database::open(path).unwrap();
        let owner = add_user(&db, "owner");
        let vault = Uuid::new_v4();
        db.create_vault(&Vault {
            id: vault,
            owner_id: owner,
            name: "Vault".into(),
            created_at: 1,
            updated_at: 1,
        })
        .unwrap();
        let doc = add_note(&db, vault, "Note.md");
        Self {
            db,
            owner,
            vault,
            doc,
        }
    }

    fn delta(&self, data: Vec<u8>, key: &str) -> CrdtDelta {
        CrdtDelta {
            id: 0,
            document_id: self.doc,
            client_id: 123,
            clock: 1,
            delta_data: data,
            created_at: 1,
            idempotency_key: Some(key.into()),
        }
    }

    fn append(&self, data: Vec<u8>, key: &str) -> i64 {
        self.db
            .append_crdt_delta_authorized(&self.delta(data, key), self.owner)
            .unwrap()
    }
}

fn add_user(db: &Database, username: &str) -> Uuid {
    let id = Uuid::new_v4();
    db.create_user(&User {
        id,
        username: username.into(),
        password_hash: "unused".into(),
        created_at: 1,
        updated_at: 1,
    })
    .unwrap();
    id
}

fn add_note(db: &Database, vault_id: Uuid, path: &str) -> Uuid {
    let id = Uuid::new_v4();
    db.upsert_document(&Document {
        id,
        vault_id,
        path: path.into(),
        clock_vector: None,
        created_at: 1,
        updated_at: 1,
        version: 1,
        deleted: false,
    })
    .unwrap();
    id
}

fn insert(doc: &Doc, value: &str) -> Vec<u8> {
    let text = doc.get_or_insert_text("default");
    let mut txn = doc.transact_mut();
    text.push(&mut txn, value);
    txn.encode_update_v1()
}

fn contents(doc: &Doc) -> String {
    let text = doc.get_or_insert_text("default");
    text.get_string(&doc.transact())
}

fn expect_conflict<T>(result: Result<T, ServerError>, expected: &str) {
    assert!(matches!(result, Err(ServerError::Conflict { code, .. }) if code == expected));
}

#[test]
fn published_prefix_prunes_without_losing_the_concurrent_tail() {
    let f = Fixture::create(":memory:");
    let author = Doc::new();
    let first = insert(&author, "prefix 🧪");
    let first_id = f.append(first.clone(), "first");
    let other = add_note(&f.db, f.vault, "Other.md");
    let mut other_delta = f.delta(insert(&Doc::new(), "other"), "other");
    other_delta.document_id = other;
    let other_id =
        f.db.append_crdt_delta_authorized(&other_delta, f.owner)
            .unwrap();

    let published = f.db.compact_document(f.doc, f.owner, false).unwrap();
    assert_eq!(published.through_delta_id, first_id);
    assert_eq!(published.pruned_through_delta_id, 0);
    let snapshot = published.snapshot.unwrap();
    let before =
        f.db.pull_page_authorized(f.doc, 0, 10, false, f.owner)
            .unwrap();
    assert_eq!(before.deltas.len(), 1);
    assert!(before.bootstrap.is_none());

    let tail = insert(&author, " concurrent");
    let tail_id = f.append(tail.clone(), "tail");
    assert!(tail_id > other_id);
    f.db.prune_snapshot(f.doc, f.owner, &snapshot).unwrap();
    expect_conflict(
        f.db.pull_page_authorized(f.doc, 0, 10, false, f.owner),
        "CLIENT_UPGRADE_REQUIRED",
    );
    expect_conflict(
        f.db.delta_chunk_authorized(f.doc, first_id, 0, f.owner),
        "SNAPSHOT_REQUIRED",
    );
    let boot =
        f.db.pull_page_authorized(f.doc, 0, 10, true, f.owner)
            .unwrap();
    assert!(boot.deltas.is_empty());
    assert!(!boot.has_more);
    assert_eq!(boot.bootstrap.unwrap().id, snapshot.id);
    let bytes =
        f.db.snapshot_chunk_authorized(f.doc, snapshot.id, 0, f.owner)
            .unwrap();
    assert_eq!(bytes.len(), snapshot.total_size);
    assert_eq!(hex::encode(digest(&SHA256, &bytes)), snapshot.sha256);
    let remote_tail =
        f.db.pull_page_authorized(f.doc, snapshot.through_delta_id, 10, true, f.owner)
            .unwrap();
    assert!(remote_tail.bootstrap.is_none());
    assert_eq!(
        remote_tail.deltas.iter().map(|d| d.id).collect::<Vec<_>>(),
        [tail_id]
    );
    let reconstructed = Doc::new();
    apply_update(&reconstructed, &bytes).unwrap();
    apply_update(&reconstructed, &remote_tail.deltas[0].delta_data).unwrap();
    let full = Doc::new();
    apply_update(&full, &first).unwrap();
    apply_update(&full, &tail).unwrap();
    assert_eq!(contents(&full), contents(&reconstructed));
    assert_eq!(
        full.transact().state_vector(),
        reconstructed.transact().state_vector()
    );
    assert_eq!(
        f.db.get_crdt_deltas_since(other, 0).unwrap()[0].id,
        other_id
    );

    assert_eq!(f.append(first, "first"), first_id);
    expect_conflict(
        f.db.append_crdt_delta_authorized(&f.delta(tail, "first"), f.owner),
        "IDEMPOTENCY_CONFLICT",
    );
    let outsider = add_user(&f.db, "outsider");
    assert!(
        f.db.snapshot_chunk_authorized(f.doc, snapshot.id, 0, outsider)
            .is_err()
    );
    assert!(
        f.db.pull_page_authorized(f.doc, 0, 10, true, outsider)
            .is_err()
    );
    f.db.add_vault_member(f.vault, outsider, "editor", f.owner)
        .unwrap();
    assert!(f.db.compact_document(f.doc, outsider, true).is_err());
}

#[test]
fn chunk_retry_matches_exact_bytes_after_payload_is_pruned() {
    let f = Fixture::create(":memory:");
    let bytes = insert(&Doc::new(), &"x".repeat(CHUNK + 128));
    let digest = hex::encode(digest(&SHA256, &bytes));
    let first = f.delta(bytes[..CHUNK].to_vec(), "upload");
    let second = f.delta(bytes[CHUNK..].to_vec(), "upload");
    let size = bytes.len() as u64;
    assert_eq!(
        f.db.append_delta_chunk_authorized(&first, size, &digest, 0, f.owner)
            .unwrap(),
        None
    );
    let committed =
        f.db.append_delta_chunk_authorized(&second, size, &digest, CHUNK as u64, f.owner)
            .unwrap()
            .unwrap();
    let snapshot =
        f.db.compact_document(f.doc, f.owner, true)
            .unwrap()
            .snapshot
            .unwrap();
    assert_eq!(snapshot.through_delta_id, committed);
    assert_eq!(
        f.db.append_delta_chunk_authorized(&first, size, &digest, 0, f.owner)
            .unwrap(),
        Some(committed)
    );
    assert_eq!(
        f.db.append_delta_chunk_authorized(&second, size, &digest, CHUNK as u64, f.owner)
            .unwrap(),
        Some(committed)
    );
    assert_eq!(f.append(bytes, "upload"), committed);
    let mut changed = second;
    changed.delta_data[0] ^= 1;
    expect_conflict(
        f.db.append_delta_chunk_authorized(&changed, size, &digest, CHUNK as u64, f.owner),
        "IDEMPOTENCY_CONFLICT",
    );
    let first_chunk =
        f.db.snapshot_chunk_authorized(f.doc, snapshot.id, 0, f.owner)
            .unwrap();
    let tail_chunk =
        f.db.snapshot_chunk_authorized(f.doc, snapshot.id, CHUNK as u64, f.owner)
            .unwrap();
    assert_eq!(first_chunk.len(), CHUNK);
    assert_eq!(first_chunk.len() + tail_chunk.len(), snapshot.total_size);
}

#[test]
fn invalid_pending_and_corrupt_snapshots_leave_the_journal_intact() {
    let f = Fixture::create(":memory:");
    f.append(vec![0xff], "invalid");
    expect_conflict(
        f.db.compact_document(f.doc, f.owner, true),
        "COMPACTION_INVALID_UPDATE",
    );
    assert_eq!(f.db.get_crdt_deltas_since(f.doc, 0).unwrap().len(), 1);

    let f = Fixture::create(":memory:");
    let document = Doc::new();
    let dependency = insert(&document, "initial");
    let dependent = insert(&document, " missing");
    f.append(dependent, "dependent");
    expect_conflict(
        f.db.compact_document(f.doc, f.owner, true),
        "COMPACTION_INCOMPLETE",
    );
    assert_eq!(f.db.get_crdt_deltas_since(f.doc, 0).unwrap().len(), 1);

    f.append(dependency, "dependency");
    let snapshot =
        f.db.compact_document(f.doc, f.owner, false)
            .unwrap()
            .snapshot
            .unwrap();
    f.db.lock()
        .unwrap()
        .execute(
            "UPDATE document_snapshots SET snapshot_data=x'00' WHERE id=?1",
            [snapshot.id],
        )
        .unwrap();
    expect_conflict(
        f.db.compact_document(f.doc, f.owner, true),
        "COMPACTION_INVALID_UPDATE",
    );
    assert_eq!(f.db.get_crdt_deltas_since(f.doc, 0).unwrap().len(), 2);
}

struct TemporaryDb(PathBuf);
impl Drop for TemporaryDb {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

#[test]
fn interrupted_prune_reuses_durable_snapshot_and_rolls_back_receipts() {
    let dir =
        TemporaryDb(std::env::temp_dir().join(format!("lotus-compaction-test-{}", Uuid::new_v4())));
    let path = dir.0.join("repo.sqlite");
    let f = Fixture::create(path.to_str().unwrap());
    let delta = f.delta(insert(&Doc::new(), "saved"), "saved");
    let id = f.db.append_crdt_delta_authorized(&delta, f.owner).unwrap();
    f.db.lock()
        .unwrap()
        .execute_batch(
            "CREATE TRIGGER interrupt_prune BEFORE DELETE ON crdt_deltas
         BEGIN SELECT RAISE(ABORT, 'interrupt prune'); END;",
        )
        .unwrap();
    assert!(f.db.compact_document(f.doc, f.owner, true).is_err());
    let (owner, doc) = (f.owner, f.doc);
    drop(f);

    let db = Database::open(path.to_str().unwrap()).unwrap();
    let snapshot = current_snapshot(&db.lock().unwrap(), doc).unwrap().unwrap();
    assert_eq!(snapshot.through_delta_id, id);
    assert_eq!(db.get_crdt_deltas_since(doc, 0).unwrap().len(), 1);
    assert_eq!(prune_floor(&db.lock().unwrap(), doc).unwrap(), 0);
    assert_eq!(
        receipt_id(&db.lock().unwrap(), "saved", &delta, None).unwrap(),
        None
    );
    db.lock()
        .unwrap()
        .execute_batch("DROP TRIGGER interrupt_prune")
        .unwrap();
    let completed = db.compact_document(doc, owner, true).unwrap();
    assert_eq!(completed.snapshot.unwrap().id, snapshot.id);
    assert_eq!(completed.pruned_through_delta_id, id);
    assert!(db.get_crdt_deltas_since(doc, 0).unwrap().is_empty());
    assert_eq!(db.append_crdt_delta_authorized(&delta, owner).unwrap(), id);
}
