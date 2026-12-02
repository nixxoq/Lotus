#![allow(dead_code)]

use lotus_server::config::ServerConfig;
use lotus_server::error::ServerError;
use ring::rand::SystemRandom;
use ring::signature::{Ed25519KeyPair, KeyPair};
use std::path::PathBuf;

pub fn test_config() -> ServerConfig {
    ServerConfig {
        bind_address: "127.0.0.1:0".to_string(),
        public_url: None,
        database_path: ":memory:".to_string(),
        storage_path: PathBuf::from("/tmp/lotus_test_storage"),
        jwt_secret: vec![
            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54,
            0x32, 0x10, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
            0x77, 0x88, 0x99, 0x00,
        ],
        pbkdf2_iterations: 1_000,
        token_duration_secs: 3600,
        trusted_proxies: Vec::new(),
        sync_prune: false,
    }
}

pub fn generate_test_keypair() -> Result<(Vec<u8>, Vec<u8>), ServerError> {
    let rng = SystemRandom::new();
    let pkcs8 = Ed25519KeyPair::generate_pkcs8(&rng)
        .map_err(|e| ServerError::Crypto(format!("Failed to generate Ed25519 keypair: {e}")))?;
    let key_pair = Ed25519KeyPair::from_pkcs8_maybe_unchecked(pkcs8.as_ref())
        .map_err(|e| ServerError::Crypto(format!("Failed to parse generated PKCS#8 key: {e}")))?;
    Ok((
        key_pair.public_key().as_ref().to_vec(),
        pkcs8.as_ref().to_vec(),
    ))
}

pub fn sign_message(pkcs8_bytes: &[u8], message: &[u8]) -> Result<Vec<u8>, ServerError> {
    let key_pair = Ed25519KeyPair::from_pkcs8_maybe_unchecked(pkcs8_bytes)
        .map_err(|e| ServerError::Crypto(format!("Failed to parse PKCS#8 private key: {e}")))?;
    Ok(key_pair.sign(message).as_ref().to_vec())
}
