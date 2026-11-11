use crate::error::ServerError;
use ring::rand::SystemRandom;
use ring::signature::{ED25519, Ed25519KeyPair, KeyPair, UnparsedPublicKey};

/// Verifies an Ed25519 digital signature against a message and 32-byte public key.
pub fn verify_device_signature(
    public_key_bytes: &[u8],
    message: &[u8],
    signature_bytes: &[u8],
) -> Result<(), ServerError> {
    if public_key_bytes.len() != 32 {
        return Err(ServerError::Crypto(format!(
            "Ed25519 public key must be exactly 32 bytes, got {}",
            public_key_bytes.len()
        )));
    }
    if signature_bytes.len() != 64 {
        return Err(ServerError::Crypto(format!(
            "Ed25519 signature must be exactly 64 bytes, got {}",
            signature_bytes.len()
        )));
    }

    let peer_public_key = UnparsedPublicKey::new(&ED25519, public_key_bytes);
    peer_public_key
        .verify(message, signature_bytes)
        .map_err(|_| ServerError::InvalidSignature)
}

/// Verifies an Ed25519 signature where public key and signature are encoded as hex strings.
pub fn verify_device_signature_hex(
    public_key_hex: &str,
    message: &[u8],
    signature_hex: &str,
) -> Result<(), ServerError> {
    let pubkey_bytes = hex::decode(public_key_hex)
        .map_err(|e| ServerError::Crypto(format!("Invalid hex for device public key: {e}")))?;
    let sig_bytes = hex::decode(signature_hex)
        .map_err(|e| ServerError::Crypto(format!("Invalid hex for signature: {e}")))?;

    verify_device_signature(&pubkey_bytes, message, &sig_bytes)
}

/// Generates a test Ed25519 keypair and returns `(public_key_bytes, pkcs8_document)`.
/// Useful for unit and integration testing of device authentication.
pub fn generate_test_keypair() -> Result<(Vec<u8>, Vec<u8>), ServerError> {
    let rng = SystemRandom::new();
    let pkcs8 = Ed25519KeyPair::generate_pkcs8(&rng)
        .map_err(|e| ServerError::Crypto(format!("Failed to generate Ed25519 keypair: {e}")))?;

    let key_pair = Ed25519KeyPair::from_pkcs8_maybe_unchecked(pkcs8.as_ref())
        .map_err(|e| ServerError::Crypto(format!("Failed to parse generated PKCS#8 key: {e}")))?;

    let pubkey = key_pair.public_key().as_ref().to_vec();
    Ok((pubkey, pkcs8.as_ref().to_vec()))
}

/// Signs a message using a PKCS#8 Ed25519 private key.
pub fn sign_message(pkcs8_bytes: &[u8], message: &[u8]) -> Result<Vec<u8>, ServerError> {
    let key_pair = Ed25519KeyPair::from_pkcs8_maybe_unchecked(pkcs8_bytes)
        .map_err(|e| ServerError::Crypto(format!("Failed to parse PKCS#8 private key: {e}")))?;

    let sig = key_pair.sign(message);
    Ok(sig.as_ref().to_vec())
}
