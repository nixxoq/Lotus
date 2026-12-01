use crate::error::ServerError;
use axum::http::Uri;
use std::fs;
use std::io::ErrorKind;
use std::net::{IpAddr, SocketAddr};
use std::path::PathBuf;

const LEGACY_SETTINGS: &[(&str, &str)] = &[
    ("KB_JWT_SECRET", "LOTUS_JWT_SECRET"),
    ("KB_BIND_ADDRESS", "LOTUS_BIND_ADDRESS"),
    ("KB_PUBLIC_URL", "LOTUS_PUBLIC_URL"),
    ("KB_DATABASE_PATH", "LOTUS_DATABASE_PATH"),
    ("KB_STORAGE_PATH", "LOTUS_STORAGE_PATH"),
    ("KB_PBKDF2_ITERATIONS", "LOTUS_PBKDF2_ITERATIONS"),
    ("KB_TOKEN_DURATION_SECS", "LOTUS_TOKEN_DURATION_SECS"),
    ("KB_TRUSTED_PROXIES", "LOTUS_TRUSTED_PROXIES"),
    ("KB_SYNC_PRUNE", "LOTUS_SYNC_PRUNE"),
];

/// Global runtime configuration for the synchronization server.
#[derive(Clone, Debug)]
pub struct ServerConfig {
    /// Network bind address (e.g. 127.0.0.1:8080).
    pub bind_address: String,
    /// Public HTTP origin used to build invite links.
    pub public_url: Option<String>,
    /// Filesystem path to SQLite database. ":memory:" for in-memory testing.
    pub database_path: String,
    /// Storage root for vault attachments and raw files.
    pub storage_path: PathBuf,
    /// HMAC secret key used to sign and verify session tokens (minimum 32 bytes).
    pub jwt_secret: Vec<u8>,
    /// Number of iterations for PBKDF2 password derivation (default 100,000).
    pub pbkdf2_iterations: u32,
    /// Session token validity duration in seconds (default 86,400 = 24h).
    pub token_duration_secs: u64,
    /// List of trusted reverse proxy IP addresses. If empty, proxy headers are ignored.
    pub trusted_proxies: Vec<IpAddr>,
    /// Permit vault owners to delete entries covered by a confirmed snapshot.
    pub sync_prune: bool,
}

impl ServerConfig {
    /// Loads configuration from environment variables.
    ///
    /// Requires `LOTUS_JWT_SECRET` (at least 32 bytes with non-trivial entropy).
    /// Proxy headers are only trusted if `LOTUS_TRUSTED_PROXIES` is explicitly set.
    pub fn from_env() -> Result<Self, ServerError> {
        let legacy = LEGACY_SETTINGS
            .iter()
            .filter(|(name, _)| std::env::var_os(name).is_some())
            .map(|(name, replacement)| format!("{name} → {replacement}"))
            .collect::<Vec<_>>();
        if !legacy.is_empty() {
            return Err(ServerError::Config(format!(
                "Remove the legacy settings after transferring their values to the Lotus names: {}",
                legacy.join(", ")
            )));
        }

        let jwt_secret_raw = std::env::var("LOTUS_JWT_SECRET").map_err(|_| {
            ServerError::Config(
                "Missing required environment variable LOTUS_JWT_SECRET. Production deployment requires an explicit, cryptographically secure secret (e.g. generated via 'openssl rand -hex 32'). No insecure default is provided."
                    .to_string(),
            )
        })?;

        let jwt_secret = jwt_secret_raw.into_bytes();
        if jwt_secret.len() < 32 {
            return Err(ServerError::Config(format!(
                "LOTUS_JWT_SECRET must be at least 32 bytes for HMAC-SHA256, got {}. Note: length validation enforces a structural minimum and does not prove entropy; use a CSPRNG-generated secret.",
                jwt_secret.len()
            )));
        }

        // Reject trivial byte repetitions and obvious placeholder phrases
        if let Some(&first) = jwt_secret.first()
            && jwt_secret.iter().all(|&b| b == first)
        {
            return Err(ServerError::Config(
                "LOTUS_JWT_SECRET contains identical repeated bytes. Length validation does not prove entropy; generate a cryptographically random secret with high entropy."
                    .to_string(),
            ));
        }

        let lower = String::from_utf8_lossy(&jwt_secret).to_lowercase();
        if lower.contains("changeme")
            || lower.contains("replace_this")
            || lower.contains("placeholder")
            || lower.contains("example_secret")
        {
            return Err(ServerError::Config(
                "LOTUS_JWT_SECRET contains an insecure placeholder phrase. Generate a fresh random secret with CSPRNG."
                    .to_string(),
            ));
        }

        let bind_address =
            std::env::var("LOTUS_BIND_ADDRESS").unwrap_or_else(|_| "127.0.0.1:8080".to_string());
        let public_url = match std::env::var("LOTUS_PUBLIC_URL") {
            Ok(value) => Some(validate_public_origin(&value)?),
            Err(std::env::VarError::NotPresent) => None,
            Err(_) => return Err(invalid_public_url()),
        };
        let database_path = match std::env::var("LOTUS_DATABASE_PATH") {
            Ok(path) if !path.is_empty() => path,
            Ok(_) => {
                return Err(ServerError::Config(
                    "LOTUS_DATABASE_PATH must not be empty".into(),
                ));
            }
            Err(std::env::VarError::NotPresent) => default_database_path()?,
            Err(error) => {
                return Err(ServerError::Config(format!(
                    "Invalid LOTUS_DATABASE_PATH: {error}"
                )));
            }
        };
        let storage_path = PathBuf::from(
            std::env::var("LOTUS_STORAGE_PATH").unwrap_or_else(|_| "data/storage".to_string()),
        );

        let pbkdf2_iterations = match std::env::var("LOTUS_PBKDF2_ITERATIONS") {
            Ok(val) => val.parse::<u32>().map_err(|e| {
                ServerError::Config(format!("Invalid integer for LOTUS_PBKDF2_ITERATIONS: {e}"))
            })?,
            Err(_) => 100_000,
        };

        if pbkdf2_iterations < 1_000 {
            return Err(ServerError::Config(
                "LOTUS_PBKDF2_ITERATIONS must be at least 1,000".to_string(),
            ));
        }

        let token_duration_secs = match std::env::var("LOTUS_TOKEN_DURATION_SECS") {
            Ok(val) => val.parse::<u64>().map_err(|e| {
                ServerError::Config(format!(
                    "Invalid integer for LOTUS_TOKEN_DURATION_SECS: {e}"
                ))
            })?,
            Err(_) => 86_400,
        };

        let trusted_proxies = match std::env::var("LOTUS_TRUSTED_PROXIES") {
            Ok(val) => {
                let mut ips = Vec::new();
                for part in val.split(',') {
                    let trimmed = part.trim();
                    if !trimmed.is_empty() {
                        let ip = trimmed.parse::<IpAddr>().map_err(|e| {
                            ServerError::Config(format!(
                                "Invalid IP address '{trimmed}' in LOTUS_TRUSTED_PROXIES: {e}"
                            ))
                        })?;
                        ips.push(ip);
                    }
                }
                ips
            }
            Err(_) => Vec::new(),
        };

        Ok(Self {
            bind_address,
            public_url,
            database_path,
            storage_path,
            jwt_secret,
            pbkdf2_iterations,
            token_duration_secs,
            trusted_proxies,
            sync_prune: match std::env::var("LOTUS_SYNC_PRUNE") {
                Ok(value) if value == "1" => true,
                Ok(value) if value == "0" => false,
                Ok(_) => {
                    return Err(ServerError::Config(
                        "LOTUS_SYNC_PRUNE must be 0 or 1".into(),
                    ));
                }
                Err(std::env::VarError::NotPresent) => false,
                Err(error) => return Err(ServerError::Config(error.to_string())),
            },
        })
    }

    /// In-memory testing configuration with fast PBKDF2 iterations and fixed test secret.
    pub fn for_testing() -> Self {
        Self {
            bind_address: "127.0.0.1:0".to_string(),
            public_url: None,
            database_path: ":memory:".to_string(),
            storage_path: PathBuf::from("/tmp/lotus_test_storage"),
            jwt_secret: vec![
                0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54,
                0x32, 0x10, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
                0x77, 0x88, 0x99, 0x00,
            ],
            pbkdf2_iterations: 1_000, // Fast iterations for tests
            token_duration_secs: 3600,
            trusted_proxies: Vec::new(),
            sync_prune: false,
        }
    }

    pub(crate) fn invite_origin(&self) -> Result<String, ServerError> {
        if let Some(url) = &self.public_url {
            return validate_public_origin(url);
        }
        if let Ok(bind) = self.bind_address.parse::<SocketAddr>()
            && bind.ip().is_loopback()
            && bind.port() != 0
        {
            return Ok(format!("http://{bind}"));
        }
        Err(ServerError::Config(
            "Set LOTUS_PUBLIC_URL before creating invite links for this server".into(),
        ))
    }
}

fn default_database_path() -> Result<String, ServerError> {
    for legacy_path in [
        "data/kb_server.db",
        "data/kb_server.db-wal",
        "data/kb_server.db-shm",
        "data/kb_server.db-journal",
    ] {
        match fs::symlink_metadata(legacy_path) {
            Ok(_) => {
                return Err(ServerError::Config(format!(
                    "Found legacy database state at {legacy_path}. Set LOTUS_DATABASE_PATH to the database you intend to open."
                )));
            }
            Err(error) if error.kind() == ErrorKind::NotFound => {}
            Err(error) => {
                return Err(ServerError::Config(format!(
                    "Cannot check legacy database path {legacy_path}: {error}. Set LOTUS_DATABASE_PATH explicitly."
                )));
            }
        }
    }
    Ok("data/lotus-server.db".into())
}

fn invalid_public_url() -> ServerError {
    ServerError::Config(
        "LOTUS_PUBLIC_URL must be an HTTPS origin or an HTTP loopback origin".into(),
    )
}

fn validate_public_origin(value: &str) -> Result<String, ServerError> {
    if value.contains(['#', '?', '@', '\\']) {
        return Err(invalid_public_url());
    }
    let uri = value.parse::<Uri>().map_err(|_| invalid_public_url())?;
    let scheme = uri.scheme_str().ok_or_else(invalid_public_url)?;
    let auth = uri.authority().ok_or_else(invalid_public_url)?;
    let host = auth.host();
    let ip = host.trim_matches(['[', ']']).parse::<IpAddr>().ok();
    let hostname = !host.is_empty()
        && host.split('.').all(|label| {
            !label.is_empty()
                && label
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'-')
                && !label.starts_with('-')
                && !label.ends_with('-')
        });
    let valid_port = if let Some(port) = auth
        .as_str()
        .strip_prefix(host)
        .and_then(|s| s.strip_prefix(':'))
    {
        !port.is_empty()
            && port.bytes().all(|b| b.is_ascii_digit())
            && port.parse::<u16>().is_ok_and(|number| number != 0)
    } else {
        auth.as_str() == host
    };
    let local = ip.is_some_and(|ip| ip.is_loopback()) || host.eq_ignore_ascii_case("localhost");
    if (!hostname && ip.is_none())
        || !valid_port
        || uri.path() != "/"
        || (scheme != "https" && (scheme != "http" || !local))
    {
        return Err(invalid_public_url());
    }
    Ok(format!("{scheme}://{}", auth.as_str().to_ascii_lowercase()))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validates_public_invite_origins() {
        for origin in [
            "https://example.com",
            "https://example.com:9443/",
            "http://localhost:8080",
            "http://127.0.0.1:8080",
            "http://[::1]:8080",
        ] {
            assert!(validate_public_origin(origin).is_ok(), "{origin}");
        }
        for origin in [
            "http://example.com",
            "ftp://localhost",
            "https://a.example:0",
            "https://a.example:65537",
            "https://a.example:",
            "https://a.example/other",
            "https://a.example/#secret",
            "https://a.example/?secret",
            "https://user@a.example",
            "https://a%2Eb.example",
        ] {
            assert!(validate_public_origin(origin).is_err(), "{origin}");
        }
    }
}
