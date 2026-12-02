mod support;

use lotus_server::crypto::device::{verify_device_signature, verify_device_signature_hex};
use lotus_server::crypto::password::{hash_password, verify_password};
use lotus_server::crypto::token::{TokenClaims, create_session_token, verify_session_token};
use lotus_server::error::ServerError;
use support::{generate_test_keypair, sign_message};
use uuid::Uuid;

#[test]
fn test_password_hashing_and_verification() {
    let password = "CorrectHorseBatteryStaple!2026";
    let hash = hash_password(password, 1_000).expect("Password hashing failed");

    assert!(hash.starts_with("$pbkdf2-sha512$i=1000$s="));

    // Valid password matches
    let ok = verify_password(password, &hash).expect("Verification failed");
    assert!(ok, "Correct password should match");

    // Invalid password fails
    let wrong = verify_password("WrongPassword!", &hash).expect("Verification failed");
    assert!(!wrong, "Incorrect password should not match");
}

#[test]
fn test_password_hash_tampering() {
    let _hash = hash_password("secret123", 1_000).unwrap();
    // Tamper with hash format
    let bad_format = "invalid$format$hash";
    assert!(verify_password("secret123", bad_format).is_err());
}

#[test]
fn test_session_token_roundtrip() {
    let secret = b"01234567890123456789012345678901"; // 32 bytes
    let user_id = Uuid::new_v4();
    let device_id = "device_linux_desktop_01".to_string();

    let claims = TokenClaims::new(user_id, device_id.clone(), 3600).unwrap();
    let token = create_session_token(&claims, secret).expect("Token generation failed");

    let verified = verify_session_token(&token, secret).expect("Token verification failed");
    assert_eq!(verified.user_id, user_id);
    assert_eq!(verified.device_id, device_id);
    assert!(!verified.is_expired().unwrap());
}

#[test]
fn test_session_token_expired() {
    let secret = b"01234567890123456789012345678901";
    let user_id = Uuid::new_v4();

    // Token with 0 duration and artificially expired timestamp
    let mut claims = TokenClaims::new(user_id, "dev_expired".into(), 0).unwrap();
    claims.expires_at = claims.issued_at.saturating_sub(10); // 10 seconds ago

    let token = create_session_token(&claims, secret).unwrap();
    let res = verify_session_token(&token, secret);
    match res {
        Err(ServerError::TokenExpired) => (),
        other => panic!("Expected ServerError::TokenExpired, got: {:?}", other),
    }
}

#[test]
fn test_session_token_tampered() {
    let secret = b"01234567890123456789012345678901";
    let user_id = Uuid::new_v4();
    let claims = TokenClaims::new(user_id, "dev_tamper".into(), 3600).unwrap();
    let token = create_session_token(&claims, secret).unwrap();

    let parts: Vec<&str> = token.split('.').collect();
    assert_eq!(parts.len(), 2);

    // Tamper with payload
    let tampered_token = format!("{}a.{}", parts[0], parts[1]);
    assert!(verify_session_token(&tampered_token, secret).is_err());

    // Tamper with wrong secret
    let wrong_secret = b"99999999999999999999999999999999";
    assert!(verify_session_token(&token, wrong_secret).is_err());
}

#[test]
fn test_ed25519_device_signature_verification() {
    let (pubkey, pkcs8) = generate_test_keypair().expect("Keypair gen failed");
    assert_eq!(pubkey.len(), 32);

    let message = b"challenge_nonce_register_device_xyz";
    let sig = sign_message(&pkcs8, message).expect("Signing failed");
    assert_eq!(sig.len(), 64);

    // Valid signature passes
    verify_device_signature(&pubkey, message, &sig).expect("Valid signature should verify");

    // Hex verification
    let pubkey_hex = hex::encode(&pubkey);
    let sig_hex = hex::encode(&sig);
    verify_device_signature_hex(&pubkey_hex, message, &sig_hex)
        .expect("Hex verification should succeed");

    // Corrupted message fails
    let corrupted_msg = b"corrupted_nonce_payload";
    assert!(verify_device_signature(&pubkey, corrupted_msg, &sig).is_err());

    // Corrupted signature fails
    let mut bad_sig = sig.clone();
    bad_sig[0] ^= 0xFF;
    assert!(verify_device_signature(&pubkey, message, &bad_sig).is_err());
}
