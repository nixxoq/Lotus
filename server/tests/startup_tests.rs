use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use uuid::Uuid;

struct TestDirectory(PathBuf);

impl TestDirectory {
    fn new() -> Self {
        let path = std::env::temp_dir().join(format!("lotus-startup-{}", Uuid::new_v4()));
        fs::create_dir(&path).unwrap();
        Self(path)
    }
}

impl Drop for TestDirectory {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn server(directory: &Path) -> Command {
    let mut command = Command::new(env!("CARGO_BIN_EXE_lotus-server"));
    command
        .current_dir(directory)
        .env_clear()
        .env(
            "LOTUS_JWT_SECRET",
            "8f49a2c3b8e7104d5e9a2f6b3c1d8e7a0f4b8c2e6d1a9f3b5c7e0d2a4f8b6c1e",
        )
        // Stop before binding, even if configuration and database initialization succeed.
        .env("LOTUS_BIND_ADDRESS", "invalid socket address");
    command
}

#[test]
fn old_settings_do_not_silently_fall_back_to_lotus_defaults() {
    let root = TestDirectory::new();
    let output = server(&root.0)
        .env("KB_STORAGE_PATH", "private-legacy-location")
        .output()
        .unwrap();
    assert!(!output.status.success());
    let error = String::from_utf8_lossy(&output.stderr);
    assert!(error.contains("KB_STORAGE_PATH"), "{error}");
    assert!(error.contains("LOTUS_STORAGE_PATH"), "{error}");
    assert!(!error.contains("private-legacy-location"), "{error}");
    assert!(!root.0.join("data").exists());
}

#[test]
fn legacy_database_requires_an_explicit_database_path() {
    let root = TestDirectory::new();
    let data = root.0.join("data");
    fs::create_dir(&data).unwrap();
    let legacy = data.join("kb_server.db");
    fs::write(&legacy, b"retained legacy bytes").unwrap();

    let output = server(&root.0).output().unwrap();
    assert!(!output.status.success());
    let error = String::from_utf8_lossy(&output.stderr);
    assert!(error.contains("data/kb_server.db"), "{error}");
    assert!(error.contains("LOTUS_DATABASE_PATH"), "{error}");
    assert!(!data.join("lotus-server.db").exists());

    let output = server(&root.0)
        .env("LOTUS_DATABASE_PATH", "data/selected.db")
        .output()
        .unwrap();
    assert!(!output.status.success());
    assert!(
        data.join("selected.db").exists(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    assert_eq!(fs::read(&legacy).unwrap(), b"retained legacy bytes");
    assert!(!data.join("lotus-server.db").exists());
}

#[test]
fn default_database_path_distinguishes_fresh_and_legacy_state() {
    let root = TestDirectory::new();
    let data = root.0.join("data");
    fs::create_dir(&data).unwrap();
    let wal = data.join("kb_server.db-wal");
    fs::write(&wal, b"legacy sidecar").unwrap();
    let output = server(&root.0).output().unwrap();
    let error = String::from_utf8_lossy(&output.stderr);
    assert!(error.contains("data/kb_server.db-wal"), "{error}");
    assert!(!data.join("lotus-server.db").exists());
    assert_eq!(fs::read(&wal).unwrap(), b"legacy sidecar");

    fs::remove_file(wal).unwrap();
    let output = server(&root.0).output().unwrap();
    assert!(
        data.join("lotus-server.db").exists(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
}
