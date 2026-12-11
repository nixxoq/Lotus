//! Local operator commands. The serving process and online backup share a lock;
//! replacing an instance requires exclusive ownership and never touches an open DB.
use crate::{config::ServerConfig, db::Database};
use ring::{
    digest::{Context, SHA256},
    rand::{SecureRandom, SystemRandom},
};
use rusqlite::{
    Connection, OpenFlags,
    backup::{Backup, StepResult},
};
use serde::{Deserialize, Serialize};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
use std::sync::atomic::{AtomicBool, Ordering};
use std::{
    error::Error,
    fs::{self, File, OpenOptions},
    io::{self, Read, Write},
    path::{Path, PathBuf},
    time::{Duration, Instant},
};
use uuid::Uuid;

static BACKUP_CANCELLED: AtomicBool = AtomicBool::new(false);
pub fn cancel_backup() {
    BACKUP_CANCELLED.store(true, Ordering::Relaxed);
}

type Result<T> = std::result::Result<T, Box<dyn Error>>;
const MAGIC: &[u8; 12] = b"LOTUSBACKUP1";
const MAX_DATABASE: u64 = 1024 * 1024 * 1024 * 1024;

#[derive(Serialize, Deserialize)]
struct Manifest {
    format: u32,
    schema: i64,
    version: String,
    database_bytes: u64,
    sha256: String,
    key: String,
    config: serde_json::Value,
}

#[derive(Serialize, Deserialize)]
struct RestoreIntent {
    staged: String,
    retained: String,
    had_active: bool,
}

pub fn root() -> Option<PathBuf> {
    std::env::var_os("LOTUS_DATA_DIR").map(PathBuf::from)
}

fn directory(path: &Path) -> Result<()> {
    match fs::symlink_metadata(path) {
        Ok(meta)
            if meta.is_dir()
                && !meta.file_type().is_symlink()
                && meta.permissions().mode() & 0o077 == 0 =>
        {
            Ok(())
        }
        Ok(_) => Err(format!("Not a private directory: {}", path.display()).into()),
        Err(e) if e.kind() == io::ErrorKind::NotFound => {
            fs::DirBuilder::new().mode(0o700).create(path)?;
            sync_parent(path)
        }
        Err(e) => Err(e.into()),
    }
}

fn file(path: &Path, create: bool) -> Result<File> {
    // O_NOFOLLOW is part of the Linux-only server contract. Private directories
    // prevent replacement of ancestors by another user during the operation.
    let opened = OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(create)
        .mode(0o600)
        .custom_flags(libc::O_NOFOLLOW)
        .open(path)?;
    let metadata = opened.metadata()?;
    if !metadata.is_file() || metadata.permissions().mode() & 0o077 != 0 {
        return Err(format!("Expected private regular file: {}", path.display()).into());
    }
    Ok(opened)
}

fn sync_parent(path: &Path) -> Result<()> {
    File::open(path.parent().ok_or("Missing parent directory")?)?.sync_all()?;
    Ok(())
}

pub fn lock(root: &Path, exclusive: bool) -> Result<File> {
    directory(root)?;
    let lock_path = root.join("operator.lock");
    let handle = match file(&lock_path, true) {
        Ok(f) => {
            sync_parent(&lock_path)?;
            f
        }
        Err(_) => file(&lock_path, false)?,
    };
    let result = if exclusive {
        handle.try_lock()
    } else {
        handle.try_lock_shared()
    };
    result.map_err(|e| format!("Instance is busy; stop the server before restore/init: {e}"))?;
    Ok(handle)
}

fn atomic_write(path: &Path, bytes: &[u8]) -> Result<()> {
    let temporary = path.with_extension(format!("tmp-{}", Uuid::new_v4()));
    let mut output = file(&temporary, true)?;
    output.write_all(bytes)?;
    output.sync_all()?;
    fs::rename(&temporary, path)?;
    sync_parent(path)
}

fn initialize_locked(root: &Path) -> Result<()> {
    recover_restore(root)?;
    for entry in fs::read_dir(root)? {
        let entry = entry?;
        let name = entry.file_name();
        let name = name.to_string_lossy();
        if [".backup-", ".init-", ".restore-"].iter().any(|prefix| {
            name.strip_prefix(prefix)
                .is_some_and(|suffix| Uuid::parse_str(suffix).is_ok())
        }) {
            directory(&entry.path())?;
            fs::remove_dir_all(entry.path())?;
        }
    }
    let instance = root.join("instance");
    if instance.try_exists()? {
        directory(&instance)?;
        // A missing key must never generate a new signing identity for old data.
        let key = file(&instance.join("jwt.key"), false)?;
        if key.metadata()?.len() < 32 {
            return Err("Invalid existing signing key".into());
        }
        return Ok(());
    }
    let staging = root.join(format!(".init-{}", Uuid::new_v4()));
    directory(&staging)?;
    let mut entropy = [0u8; 32];
    SystemRandom::new()
        .fill(&mut entropy)
        .map_err(|_| "Cannot generate signing key")?;
    atomic_write(&staging.join("jwt.key"), hex::encode(entropy).as_bytes())?;
    atomic_write(&staging.join("config.json"), b"{}")?;
    drop(Database::open(
        staging
            .join("server.sqlite")
            .to_str()
            .ok_or("Non-UTF8 data path")?,
    )?);
    File::open(&staging)?.sync_all()?;
    fs::rename(&staging, &instance)?;
    sync_parent(&instance)
}

pub fn initialize(root: &Path) -> Result<()> {
    let _lock = lock(root, true)?;
    initialize_locked(root)
}

pub fn serving_lock(root: &Path) -> Result<File> {
    initialize(root)?;
    let guard = lock(root, false)?;
    if root.join("restore.json").try_exists()? {
        return Err("Incomplete restore; restart the server to recover".into());
    }
    Ok(guard)
}

pub fn save_config(root: &Path, config: &ServerConfig) -> Result<()> {
    atomic_write(
        &root.join("instance/config.json"),
        &serde_json::to_vec(&serde_json::json!({
            "public_url": config.public_url, "pbkdf2_iterations": config.pbkdf2_iterations,
            "token_duration_secs": config.token_duration_secs, "trusted_proxies": config.trusted_proxies,
            "sync_prune": config.sync_prune
        }))?,
    )
}

struct Temporary(PathBuf);
impl Drop for Temporary {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn sha(path: &Path) -> Result<String> {
    let mut source = File::open(path)?;
    let mut hash = Context::new(&SHA256);
    let mut buffer = [0; 64 * 1024];
    loop {
        let size = source.read(&mut buffer)?;
        if size == 0 {
            break;
        }
        hash.update(&buffer[..size]);
    }
    Ok(hex::encode(hash.finish()))
}

fn validate_database(path: &Path, expected_schema: Option<i64>) -> Result<i64> {
    let db = Connection::open_with_flags(path, OpenFlags::SQLITE_OPEN_READ_ONLY)?;
    let integrity: String = db.query_row("PRAGMA integrity_check", [], |r| r.get(0))?;
    if integrity != "ok" {
        return Err("Backup SQLite integrity check failed".into());
    }
    let violations: i64 =
        db.query_row("SELECT count(*) FROM pragma_foreign_key_check", [], |r| {
            r.get(0)
        })?;
    if violations != 0 {
        return Err("Backup foreign key check failed".into());
    }
    let schema: i64 = db.query_row("SELECT max(version) FROM _schema_migrations", [], |r| {
        r.get(0)
    })?;
    if expected_schema.is_some_and(|s| s != schema) || schema != 10 {
        return Err("Unsupported backup schema; use the matching Lotus server version".into());
    }
    let mut migrations = db.prepare("SELECT version FROM _schema_migrations ORDER BY version")?;
    let versions = migrations
        .query_map([], |row| row.get::<_, i64>(0))?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    if versions != (1..=schema).collect::<Vec<_>>() {
        return Err("Backup migration history is incomplete".into());
    }
    let generation: String = db.query_row(
        "SELECT generation FROM server_recovery WHERE singleton=1",
        [],
        |r| r.get(0),
    )?;
    Uuid::parse_str(&generation)?;
    Ok(schema)
}

pub fn backup(root: &Path, mut output: impl Write, timeout: Duration) -> Result<()> {
    BACKUP_CANCELLED.store(false, Ordering::Relaxed);
    let _guard = lock(root, false)?;
    if root.join("restore.json").try_exists()? {
        return Err("Restore is incomplete".into());
    }
    let instance = root.join("instance");
    let staging = Temporary(root.join(format!(".backup-{}", Uuid::new_v4())));
    directory(&staging.0)?;
    let path = staging.0.join("snapshot.sqlite");
    drop(file(&path, true)?);
    let start = Instant::now();
    {
        let source = Connection::open_with_flags(
            instance.join("server.sqlite"),
            OpenFlags::SQLITE_OPEN_READ_ONLY,
        )?;
        source.busy_timeout(Duration::from_millis(100))?;
        // Pin one WAL snapshot while stepping. Release it before hashing/output,
        // bounding checkpoint pressure even with a slow archive destination.
        source.execute_batch("BEGIN; SELECT count(*) FROM _schema_migrations;")?;
        let mut destination = Connection::open(&path)?;
        let backup = Backup::new(&source, &mut destination)?;
        loop {
            if start.elapsed() > timeout || BACKUP_CANCELLED.load(Ordering::Relaxed) {
                return Err("Backup cancelled or deadline exceeded".into());
            }
            let step = backup.step(128)?;
            let progress = backup.progress();
            eprintln!(
                "Backup pages: {}/{}",
                progress.pagecount - progress.remaining,
                progress.pagecount
            );
            if step == StepResult::Done {
                break;
            }
            if matches!(step, StepResult::Busy | StepResult::Locked) {
                std::thread::sleep(Duration::from_millis(10));
            }
        }
        drop(backup);
        source.execute_batch("ROLLBACK")?;
    }
    let schema = validate_database(&path, None)?;
    let mut key = String::new();
    file(&instance.join("jwt.key"), false)?.read_to_string(&mut key)?;
    if key.len() < 32 || key.len() > 4096 {
        return Err("Invalid signing key".into());
    }
    let manifest = Manifest {
        format: 1,
        schema,
        version: env!("CARGO_PKG_VERSION").into(),
        database_bytes: fs::metadata(&path)?.len(),
        sha256: sha(&path)?,
        key,
        config: serde_json::from_slice(&fs::read(instance.join("config.json"))?)?,
    };
    let header = serde_json::to_vec(&manifest)?;
    if header.len() > 65536 {
        return Err("Backup manifest exceeds limit".into());
    }
    output.write_all(MAGIC)?;
    output.write_all(&(header.len() as u32).to_le_bytes())?;
    output.write_all(ring::digest::digest(&SHA256, &header).as_ref())?;
    output.write_all(&header)?;
    let mut source = File::open(&path)?;
    let mut buffer = [0u8; 65536];
    loop {
        if BACKUP_CANCELLED.load(Ordering::Relaxed) {
            return Err("Backup cancelled".into());
        }
        let size = source.read(&mut buffer)?;
        if size == 0 {
            break;
        }
        output.write_all(&buffer[..size])?;
    }
    output.flush()?;
    Ok(())
}

pub fn restore(root: &Path, input: impl Read) -> Result<()> {
    restore_archive(root, input, true)
}

pub fn verify_archive(root: &Path, input: impl Read) -> Result<()> {
    restore_archive(root, input, false)
}

fn restore_archive(root: &Path, mut input: impl Read, publish: bool) -> Result<()> {
    let _guard = lock(root, publish)?;
    if publish {
        recover_restore(root)?;
    }
    let staged = format!(".restore-{}", Uuid::new_v4());
    let staging = Temporary(root.join(&staged));
    directory(&staging.0)?;
    let mut magic = [0u8; 12];
    input.read_exact(&mut magic)?;
    if &magic != MAGIC {
        return Err("Not a Lotus backup".into());
    }
    let mut length = [0u8; 4];
    input.read_exact(&mut length)?;
    let length = u32::from_le_bytes(length) as usize;
    if length > 65536 {
        return Err("Backup manifest exceeds limit".into());
    }
    let mut header = vec![0; length];
    let mut header_hash = [0u8; 32];
    input.read_exact(&mut header_hash)?;
    input.read_exact(&mut header)?;
    if ring::digest::digest(&SHA256, &header).as_ref() != header_hash {
        return Err("Backup manifest checksum mismatch".into());
    }
    let manifest: Manifest = serde_json::from_slice(&header)?;
    if manifest.format != 1
        || manifest.version != env!("CARGO_PKG_VERSION")
        || manifest.database_bytes > MAX_DATABASE
        || manifest.key.len() < 32
        || manifest.key.len() > 4096
    {
        return Err("Unsupported or invalid backup manifest".into());
    }
    let path = staging.0.join("server.sqlite");
    crate::config::validate_signing_key(manifest.key.as_bytes())?;
    if !manifest.config.is_object() {
        return Err("Invalid backup configuration".into());
    }
    if let Some(url) = manifest.config.get("public_url").filter(|v| !v.is_null()) {
        crate::config::validate_public_origin(url.as_str().ok_or("Invalid public URL")?)?;
    }
    for (field, minimum) in [("pbkdf2_iterations", 1000), ("token_duration_secs", 1)] {
        if let Some(value) = manifest.config.get(field)
            && !value
                .as_u64()
                .is_some_and(|n| n >= minimum && n <= u32::MAX as u64)
        {
            return Err(format!("Invalid {field} in backup").into());
        }
    }
    if let Some(proxies) = manifest.config.get("trusted_proxies") {
        serde_json::from_value::<Vec<std::net::IpAddr>>(proxies.clone())?;
    }
    if let Some(prune) = manifest.config.get("sync_prune")
        && !prune.is_boolean()
    {
        return Err("Invalid sync_prune in backup".into());
    }
    let mut database = file(&path, true)?;
    let size = io::copy(
        &mut (&mut input).take(manifest.database_bytes),
        &mut database,
    )?;
    database.sync_all()?;
    drop(database);
    if size != manifest.database_bytes
        || input.read(&mut [0u8; 1])? != 0
        || sha(&path)? != manifest.sha256
    {
        return Err("Backup length or checksum mismatch".into());
    }
    validate_database(&path, Some(manifest.schema))?;
    if !publish {
        return Ok(());
    }
    {
        let db = Connection::open(&path)?;
        db.execute(
            "UPDATE server_recovery SET generation=?1, restored=1 WHERE singleton=1",
            [Uuid::new_v4().to_string()],
        )?;
        db.execute_batch("PRAGMA wal_checkpoint(TRUNCATE); PRAGMA journal_mode=DELETE;")?;
    }
    File::open(&path)?.sync_all()?;
    atomic_write(&staging.0.join("jwt.key"), manifest.key.as_bytes())?;
    atomic_write(
        &staging.0.join("config.json"),
        &serde_json::to_vec(&manifest.config)?,
    )?;
    let intent = RestoreIntent {
        staged,
        retained: format!(".before-{}", Uuid::new_v4()),
        had_active: root.join("instance").try_exists()?,
    };
    atomic_write(&root.join("restore.json"), &serde_json::to_vec(&intent)?)?;
    // The durable intent now owns the candidate; failure must leave it for replay.
    std::mem::forget(staging);
    recover_restore(root)
}

fn recover_restore(root: &Path) -> Result<()> {
    let journal = root.join("restore.json");
    if !journal.try_exists()? {
        return Ok(());
    }
    let intent: RestoreIntent = serde_json::from_reader(file(&journal, false)?)?;
    for (name, prefix) in [
        (&intent.staged, ".restore-"),
        (&intent.retained, ".before-"),
    ] {
        Uuid::parse_str(name.strip_prefix(prefix).ok_or("Invalid restore journal")?)?;
    }
    let staged = root.join(&intent.staged);
    let retained = root.join(&intent.retained);
    let active = root.join("instance");
    if staged.try_exists()? {
        directory(&staged)?;
        if active.try_exists()? {
            directory(&active)?;
            if retained.try_exists()? {
                return Err("Ambiguous restore journal; retained instance already exists".into());
            }
            fs::rename(&active, &retained)?;
            sync_parent(&active)?;
        }
        fs::rename(&staged, &active)?;
        sync_parent(&active)?;
    } else if !active.try_exists()? || (intent.had_active && !retained.try_exists()?) {
        return Err("Restore candidate and active instance are missing".into());
    }
    fs::remove_file(&journal)?;
    sync_parent(&journal)
}

pub fn command(args: &[String]) -> Result<bool> {
    if args.is_empty() {
        return Ok(false);
    }
    if args == ["--version"] {
        println!("Lotus server {}", env!("CARGO_PKG_VERSION"));
        return Ok(true);
    }
    if args == ["--help"] {
        println!("lotus-server [init | health | backup | verify | restore --confirm]");
        return Ok(true);
    }
    if args == ["health"] {
        use std::net::TcpStream;
        let addr = std::env::var("LOTUS_BIND_ADDRESS").unwrap_or_else(|_| "127.0.0.1:8080".into());
        let address: std::net::SocketAddr = addr.parse()?;
        let mut address = address;
        if address.ip().is_unspecified() {
            address.set_ip("127.0.0.1".parse()?);
        }
        let mut socket = TcpStream::connect_timeout(&address, Duration::from_secs(2))?;
        socket.set_read_timeout(Some(Duration::from_secs(2)))?;
        socket.write_all(b"GET /health HTTP/1.0\r\nHost: localhost\r\n\r\n")?;
        let mut response = String::new();
        socket.take(4096).read_to_string(&mut response)?;
        if !response.starts_with("HTTP/1.0 200") && !response.starts_with("HTTP/1.1 200") {
            return Err("Server is not ready".into());
        }
        return Ok(true);
    }
    let root = root().ok_or("Set LOTUS_DATA_DIR for operator commands")?;
    match args
        .iter()
        .map(String::as_str)
        .collect::<Vec<_>>()
        .as_slice()
    {
        ["init"] => initialize(&root)?,
        ["backup"] => backup(&root, io::stdout().lock(), Duration::from_secs(120))?,
        ["verify"] => verify_archive(&root, io::stdin().lock())?,
        ["restore", "--confirm"] => restore(&root, io::stdin().lock())?,
        _ => {
            return Err(
                "Usage: lotus-server [init | health | backup | verify | restore --confirm]".into(),
            );
        }
    }
    Ok(true)
}
