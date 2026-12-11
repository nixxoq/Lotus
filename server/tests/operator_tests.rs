use lotus_server::{db::Database, operator};
use rusqlite::Connection;
use std::{fs, path::PathBuf, time::Duration};
use uuid::Uuid;

struct Root(PathBuf);
impl Root {
    fn new() -> Self {
        Self(std::env::temp_dir().join(format!("lotus-operator-{}", Uuid::new_v4())))
    }
}
impl Drop for Root {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

#[test]
fn backup_restores_data_key_and_a_new_generation_each_time() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    let key = fs::read(root.0.join("instance/jwt.key")).unwrap();
    let path = root.0.join("instance/server.sqlite");
    let db = Connection::open(&path).unwrap();
    db.execute_batch("CREATE TABLE probe(value TEXT); INSERT INTO probe VALUES ('before');")
        .unwrap();
    let original = Database::open(path.to_str().unwrap())
        .unwrap()
        .recovery_state()
        .generation
        .clone();
    let mut archive = Vec::new();
    operator::backup(&root.0, &mut archive, Duration::from_secs(10)).unwrap();
    db.execute("UPDATE probe SET value='after'", []).unwrap();
    drop(db);
    operator::restore(&root.0, archive.as_slice()).unwrap();
    let first = Database::open(path.to_str().unwrap())
        .unwrap()
        .recovery_state()
        .clone();
    assert!(first.restored);
    assert_ne!(first.generation, original);
    assert_eq!(fs::read(root.0.join("instance/jwt.key")).unwrap(), key);
    let restored = Connection::open(&path).unwrap();
    assert_eq!(
        restored
            .query_row("SELECT value FROM probe", [], |r| r.get::<_, String>(0))
            .unwrap(),
        "before"
    );
    drop(restored);
    operator::initialize(&root.0).unwrap();
    assert_eq!(
        Database::open(path.to_str().unwrap())
            .unwrap()
            .recovery_state()
            .generation,
        first.generation
    );
    operator::restore(&root.0, archive.as_slice()).unwrap();
    assert_ne!(
        Database::open(path.to_str().unwrap())
            .unwrap()
            .recovery_state()
            .generation,
        first.generation
    );
    assert_eq!(
        fs::read_dir(&root.0)
            .unwrap()
            .filter(|e| e
                .as_ref()
                .unwrap()
                .file_name()
                .to_string_lossy()
                .starts_with(".before-"))
            .count(),
        2
    );
}

#[test]
fn serving_lock_allows_backup_but_prevents_restore() {
    let root = Root::new();
    let serving = operator::serving_lock(&root.0).unwrap();
    let mut bytes = Vec::new();
    operator::backup(&root.0, &mut bytes, Duration::from_secs(5)).unwrap();
    operator::verify_archive(&root.0, bytes.as_slice()).unwrap();
    assert!(operator::restore(&root.0, bytes.as_slice()).is_err());
    drop(serving);
    operator::restore(&root.0, bytes.as_slice()).unwrap();
}

#[test]
fn backup_deadline_and_failed_output_leave_no_staging() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    assert!(operator::backup(&root.0, Vec::new(), Duration::ZERO).is_err());
    struct BrokenOutput;
    impl std::io::Write for BrokenOutput {
        fn write(&mut self, _: &[u8]) -> std::io::Result<usize> {
            Err(std::io::ErrorKind::BrokenPipe.into())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }
    assert!(operator::backup(&root.0, BrokenOutput, Duration::from_secs(5)).is_err());
    assert!(!fs::read_dir(&root.0).unwrap().any(|p| {
        p.unwrap()
            .file_name()
            .to_string_lossy()
            .starts_with(".backup-")
    }));
}

#[test]
fn backup_rejects_incomplete_migration_history_without_running_migrations() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    let conn = Connection::open(root.0.join("instance/server.sqlite")).unwrap();
    conn.execute("DELETE FROM _schema_migrations WHERE version=2", [])
        .unwrap();
    let mut bytes = Vec::new();
    assert!(operator::backup(&root.0, &mut bytes, Duration::from_secs(5)).is_err());
    assert!(bytes.is_empty());
    assert_eq!(
        conn.query_row(
            "SELECT count(*) FROM _schema_migrations WHERE version=2",
            [],
            |r| r.get::<_, i64>(0)
        )
        .unwrap(),
        0
    );
}

#[test]
fn restore_replays_each_persisted_publication_boundary() {
    use std::io::Write;
    use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
    for phase in 0..3 {
        let root = Root::new();
        operator::initialize(&root.0).unwrap();
        let staged = format!(".restore-{}", Uuid::new_v4());
        let retained = format!(".before-{}", Uuid::new_v4());
        fs::DirBuilder::new()
            .mode(0o700)
            .create(root.0.join(&staged))
            .unwrap();
        for name in ["server.sqlite", "jwt.key", "config.json"] {
            fs::copy(
                root.0.join("instance").join(name),
                root.0.join(&staged).join(name),
            )
            .unwrap();
        }
        let conn = Connection::open(root.0.join(&staged).join("server.sqlite")).unwrap();
        let recovered_generation = Uuid::new_v4().to_string();
        conn.execute(
            "UPDATE server_recovery SET generation=?1, restored=1",
            [&recovered_generation],
        )
        .unwrap();
        drop(conn);
        let mut journal = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(root.0.join("restore.json"))
            .unwrap();
        journal
            .write_all(
                serde_json::json!({"staged":staged,"retained":retained,"had_active":true})
                    .to_string()
                    .as_bytes(),
            )
            .unwrap();
        journal.sync_all().unwrap();
        if phase >= 1 {
            fs::rename(root.0.join("instance"), root.0.join(&retained)).unwrap();
        }
        if phase == 2 {
            fs::rename(root.0.join(&staged), root.0.join("instance")).unwrap();
        }
        operator::initialize(&root.0).unwrap();
        let state = Database::open(root.0.join("instance/server.sqlite").to_str().unwrap())
            .unwrap()
            .recovery_state()
            .clone();
        assert_eq!(state.generation, recovered_generation);
        assert!(root.0.join(&retained).is_dir());
        assert!(!root.0.join("restore.json").exists());
    }
}

#[test]
fn missing_key_and_symlink_roots_never_create_a_new_identity() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    fs::remove_file(root.0.join("instance/jwt.key")).unwrap();
    assert!(operator::initialize(&root.0).is_err());
    assert!(!root.0.join("instance/jwt.key").exists());
    let link = Root::new();
    std::os::unix::fs::symlink(&root.0, &link.0).unwrap();
    assert!(operator::initialize(&link.0).is_err());
    fs::remove_file(&link.0).unwrap();
}

#[test]
fn truncated_or_corrupt_backup_preserves_active_instance() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    let key = fs::read(root.0.join("instance/jwt.key")).unwrap();
    let original = Database::open(root.0.join("instance/server.sqlite").to_str().unwrap())
        .unwrap()
        .recovery_state()
        .generation
        .clone();
    let mut bytes = Vec::new();
    operator::backup(&root.0, &mut bytes, Duration::from_secs(5)).unwrap();
    assert!(operator::restore(&root.0, &bytes[..bytes.len() - 1]).is_err());
    *bytes.last_mut().unwrap() ^= 1;
    assert!(operator::restore(&root.0, bytes.as_slice()).is_err());
    assert_eq!(fs::read(root.0.join("instance/jwt.key")).unwrap(), key);
    assert_eq!(
        Database::open(root.0.join("instance/server.sqlite").to_str().unwrap())
            .unwrap()
            .recovery_state()
            .generation,
        original
    );
    assert!(!root.0.join("restore.json").exists());
}

#[test]
fn backup_does_not_hold_the_serving_database_mutex() {
    let root = Root::new();
    operator::initialize(&root.0).unwrap();
    let path = root.0.join("instance/server.sqlite");
    let conn = Connection::open(&path).unwrap();
    conn.execute_batch(
        "CREATE TABLE pairs(a INTEGER, b INTEGER CHECK(a=b)); INSERT INTO pairs VALUES(0,0);",
    )
    .unwrap();
    drop(conn);
    let writer = std::thread::spawn(move || {
        let conn = Connection::open(path).unwrap();
        conn.busy_timeout(Duration::from_secs(5)).unwrap();
        for i in 1..200 {
            conn.execute("UPDATE pairs SET a=?1,b=?1", [i]).unwrap();
        }
    });
    let mut bytes = Vec::new();
    operator::backup(&root.0, &mut bytes, Duration::from_secs(5)).unwrap();
    writer.join().unwrap();
    operator::restore(&root.0, bytes.as_slice()).unwrap();
}
