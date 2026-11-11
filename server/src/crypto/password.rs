use crate::error::ServerError;
use ring::pbkdf2::{PBKDF2_HMAC_SHA512, derive, verify};
use ring::rand::{SecureRandom, SystemRandom};
use std::num::NonZeroU32;

const SALT_LEN: usize = 16;
const HASH_LEN: usize = 64; // SHA-512 outputs 64 bytes

/// Computes a secure password hash using PBKDF2-HMAC-SHA512 with a random 16-byte salt.
///
/// Output format: `$pbkdf2-sha512$i=<iterations>$s=<salt_hex>$h=<hash_hex>`
pub fn hash_password(password: &str, iterations: u32) -> Result<String, ServerError> {
    let rng = SystemRandom::new();
    let mut salt = [0u8; SALT_LEN];
    rng.fill(&mut salt)
        .map_err(|_| ServerError::Crypto("Failed to generate random salt".to_string()))?;

    let iter_nonzero = NonZeroU32::new(iterations).ok_or_else(|| {
        ServerError::Crypto("PBKDF2 iterations must be greater than zero".to_string())
    })?;

    let mut hash = [0u8; HASH_LEN];
    derive(
        PBKDF2_HMAC_SHA512,
        iter_nonzero,
        &salt,
        password.as_bytes(),
        &mut hash,
    );

    let salt_hex = hex::encode(salt);
    let hash_hex = hex::encode(hash);

    Ok(format!(
        "$pbkdf2-sha512$i={iterations}$s={salt_hex}$h={hash_hex}"
    ))
}

/// Verifies a plain-text password against a stored formatted PBKDF2 hash in constant time.
pub fn verify_password(password: &str, stored: &str) -> Result<bool, ServerError> {
    // Expected format: $pbkdf2-sha512$i=<iter>$s=<salt_hex>$h=<hash_hex>
    let parts: Vec<&str> = stored.split('$').filter(|s| !s.is_empty()).collect();
    if parts.len() != 4 || parts[0] != "pbkdf2-sha512" {
        return Err(ServerError::Crypto(
            "Malformed stored password hash format".to_string(),
        ));
    }

    let iterations: u32 = parts[1]
        .strip_prefix("i=")
        .and_then(|s| s.parse().ok())
        .ok_or_else(|| ServerError::Crypto("Invalid iteration count in hash".to_string()))?;

    let salt_hex = parts[2]
        .strip_prefix("s=")
        .ok_or_else(|| ServerError::Crypto("Missing salt component in hash".to_string()))?;
    let salt = hex::decode(salt_hex)
        .map_err(|_| ServerError::Crypto("Invalid salt hex in stored hash".to_string()))?;

    let expected_hash_hex = parts[3]
        .strip_prefix("h=")
        .ok_or_else(|| ServerError::Crypto("Missing hash component in hash".to_string()))?;
    let expected_hash = hex::decode(expected_hash_hex)
        .map_err(|_| ServerError::Crypto("Invalid hash hex in stored hash".to_string()))?;

    let iter_nonzero = NonZeroU32::new(iterations)
        .ok_or_else(|| ServerError::Crypto("Iteration count must be non-zero".to_string()))?;

    let match_result = verify(
        PBKDF2_HMAC_SHA512,
        iter_nonzero,
        &salt,
        password.as_bytes(),
        &expected_hash,
    );

    Ok(match_result.is_ok())
}
