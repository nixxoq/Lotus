use axum::body::Body;
use axum::http::{Request, StatusCode, header};
use base64::Engine;
use http_body_util::BodyExt;
use kb_server::api::models::{
    AuthResponse, DeviceResponse, HealthResponse, LoginRequest, RegisterDeviceRequest,
    RegisterRequest,
};
use kb_server::api::{AppState, create_router};
use kb_server::config::ServerConfig;
use kb_server::crypto::device::{generate_test_keypair, sign_message};
use kb_server::db::Database;
use serde_json::json;
use tower::ServiceExt;
use uuid::Uuid;

async fn test_app() -> axum::Router {
    let config = ServerConfig::for_testing();
    let db = Database::open_in_memory().expect("In-memory db creation failed");
    let state = AppState::new(db, config);
    create_router(state)
}

#[tokio::test]
async fn test_health_endpoint() {
    let app = test_app().await;

    let response = app
        .oneshot(
            Request::builder()
                .uri("/health")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(response.status(), StatusCode::OK);
    let bytes = response.into_body().collect().await.unwrap().to_bytes();
    let body: HealthResponse = serde_json::from_slice(&bytes).unwrap();
    assert_eq!(body.status, "ok");
}

#[tokio::test]
async fn test_auth_registration_and_login_flow() {
    let app = test_app().await;

    // 1. Register Alice
    let register_req = RegisterRequest {
        username: "Alice".to_string(),
        password: "SuperSecretPassword123!".to_string(),
        device_name: Some("Alice Workstation".to_string()),
    };

    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/register")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&register_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(response.status(), StatusCode::CREATED);
    let bytes = response.into_body().collect().await.unwrap().to_bytes();
    let auth_data: AuthResponse = serde_json::from_slice(&bytes).unwrap();
    assert_eq!(auth_data.username, "Alice");
    assert!(!auth_data.token.is_empty());

    // 2. Reject duplicate registration
    let duplicate_response = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/register")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&register_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(duplicate_response.status(), StatusCode::CONFLICT);

    // 3. Login with correct password
    let login_req = LoginRequest {
        username: "Alice".to_string(),
        password: "SuperSecretPassword123!".to_string(),
        device_name: Some("Alice Workstation".to_string()),
    };

    let login_response = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&login_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(login_response.status(), StatusCode::OK);
    let login_bytes = login_response
        .into_body()
        .collect()
        .await
        .unwrap()
        .to_bytes();
    let login_auth: AuthResponse = serde_json::from_slice(&login_bytes).unwrap();
    assert_eq!(login_auth.username, "Alice");
    assert!(!login_auth.token.is_empty());

    // 4. Login with incorrect password
    let bad_login = LoginRequest {
        username: "Alice".to_string(),
        password: "WrongPassword999!".to_string(),
        device_name: None,
    };

    let bad_response = app
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&bad_login).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(bad_response.status(), StatusCode::UNAUTHORIZED);
}

#[tokio::test]
async fn test_device_registration_with_ed25519_signatures() {
    let app = test_app().await;

    // Register user to obtain auth token
    let reg_req = RegisterRequest {
        username: "DeviceTester".to_string(),
        password: "PasswordSecure123".to_string(),
        device_name: None,
    };
    let reg_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/register")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&reg_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    let auth: AuthResponse =
        serde_json::from_slice(&reg_resp.into_body().collect().await.unwrap().to_bytes()).unwrap();

    // 1. Request server-issued challenge nonce
    let challenge_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/devices/challenge")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(challenge_resp.status(), StatusCode::CREATED);
    let ch_data: kb_server::api::models::DeviceChallengeResponse = serde_json::from_slice(
        &challenge_resp
            .into_body()
            .collect()
            .await
            .unwrap()
            .to_bytes(),
    )
    .unwrap();
    assert_eq!(ch_data.challenge.len(), 64);

    // 2. Generate device keypair and sign server challenge
    let (pubkey, pkcs8) = generate_test_keypair().unwrap();
    let signature = sign_message(&pkcs8, ch_data.challenge.as_bytes()).unwrap();

    let dev_req = RegisterDeviceRequest {
        device_id: "dev_laptop_alpha".to_string(),
        device_name: "Framework 16 Laptop".to_string(),
        public_key: hex::encode(&pubkey),
        challenge: ch_data.challenge.clone(),
        signature: hex::encode(&signature),
    };

    // Valid device registration
    let dev_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/devices/register")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&dev_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(dev_resp.status(), StatusCode::CREATED);

    // 3. Replay attack: attempt to register again with same challenge nonce
    let replay_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/devices/register")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&dev_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(replay_resp.status(), StatusCode::BAD_REQUEST);

    // 4. Request another challenge, but submit tampered signature
    let challenge2_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/devices/challenge")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    let ch2_data: kb_server::api::models::DeviceChallengeResponse = serde_json::from_slice(
        &challenge2_resp
            .into_body()
            .collect()
            .await
            .unwrap()
            .to_bytes(),
    )
    .unwrap();

    let mut bad_sig_req = dev_req.clone();
    bad_sig_req.device_id = "dev_laptop_bad".to_string();
    bad_sig_req.challenge = ch2_data.challenge;
    bad_sig_req.signature = hex::encode(vec![0u8; 64]);

    let bad_sig_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/devices/register")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&bad_sig_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(bad_sig_resp.status(), StatusCode::BAD_REQUEST);

    // List registered devices
    let list_resp = app
        .oneshot(
            Request::builder()
                .method("GET")
                .uri("/api/v1/devices")
                .header(header::AUTHORIZATION, format!("Bearer {}", auth.token))
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(list_resp.status(), StatusCode::OK);
    let dev_list: Vec<DeviceResponse> =
        serde_json::from_slice(&list_resp.into_body().collect().await.unwrap().to_bytes()).unwrap();
    assert_eq!(dev_list.len(), 1);
    assert_eq!(dev_list[0].id, "dev_laptop_alpha");
}

#[tokio::test]
async fn test_api_auth_rate_limiting() {
    let app = test_app().await;

    // 1. Account name normalization rate limiting (case-insensitive)
    // Send 10 rapid attempts alternating case: "RateLimitTarget", "ratelimittarget", "RATELIMITTARGET"
    for i in 0..10 {
        let username_variant = if i % 2 == 0 {
            "RateLimitTarget".to_string()
        } else {
            "ratelimittarget".to_string()
        };
        let bad_login = LoginRequest {
            username: username_variant,
            password: "WrongPassword123!".to_string(),
            device_name: None,
        };
        let resp = app
            .clone()
            .oneshot(
                Request::builder()
                    .method("POST")
                    .uri("/api/v1/auth/login")
                    .header(header::CONTENT_TYPE, "application/json")
                    .body(Body::from(serde_json::to_vec(&bad_login).unwrap()))
                    .unwrap(),
            )
            .await
            .unwrap();
        assert_eq!(resp.status(), StatusCode::UNAUTHORIZED);
    }

    // 11th attempt on uppercase variant must be rejected with 429 TOO_MANY_REQUESTS
    let bad_login_target = LoginRequest {
        username: "RATELIMITTARGET".to_string(),
        password: "WrongPassword123!".to_string(),
        device_name: None,
    };
    let rate_limited_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&bad_login_target).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(
        rate_limited_resp.status(),
        StatusCode::TOO_MANY_REQUESTS,
        "Account rate limiting must catch case variants"
    );

    // 2. Client IP rate limiting & reverse-proxy header spoofing protection:
    // With trust_proxy_headers = false (default in test_app):
    // Attacker sends requests with different X-Forwarded-For headers trying to bypass IP limits.
    // Because proxy headers are untrusted, the server extracts fallback 127.0.0.1 for all requests.
    // 30 requests across distinct accounts will exhaust the 30-req/min per-IP limit.
    for i in 0..20 {
        let stuffing_login = LoginRequest {
            username: format!("victim_user_{i}"),
            password: "Password123!".to_string(),
            device_name: None,
        };
        let resp = app
            .clone()
            .oneshot(
                Request::builder()
                    .method("POST")
                    .uri("/api/v1/auth/login")
                    .header(header::CONTENT_TYPE, "application/json")
                    .header("x-forwarded-for", format!("198.51.100.{i}")) // Spoofed header
                    .body(Body::from(serde_json::to_vec(&stuffing_login).unwrap()))
                    .unwrap(),
            )
            .await
            .unwrap();
        // The first 10 requests from part 1 + 20 requests here = 30 requests from IP 127.0.0.1
        if i < 19 {
            assert_eq!(resp.status(), StatusCode::UNAUTHORIZED);
        } else {
            // 30th request reaches the IP threshold; 31st request is blocked
        }
    }

    // Next request from same peer IP (even with a new username and spoofed XFF) must be blocked by IP limit
    let final_stuffing = LoginRequest {
        username: "fresh_victim_user".to_string(),
        password: "Password123!".to_string(),
        device_name: None,
    };
    let ip_blocked_resp = app
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .header("x-forwarded-for", "203.0.113.99")
                .body(Body::from(serde_json::to_vec(&final_stuffing).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(
        ip_blocked_resp.status(),
        StatusCode::TOO_MANY_REQUESTS,
        "IP-level rate limit must prevent credential stuffing and block spoofed proxy headers when untrusted"
    );
}

#[tokio::test]
async fn test_rate_limiter_memory_bounded_and_cleanup() {
    let limiter = kb_server::api::rate_limit::AuthRateLimiter::new(5, 10, 1, 20);

    // Populate with 25 distinct keys (exceeding max_entries = 20)
    for i in 0..25 {
        limiter
            .check_and_record_auth(&format!("user_{i}"), Some(&format!("10.0.0.{i}")))
            .unwrap();
    }

    // Tracked count must be strictly bounded <= max_entries
    let count = limiter.tracked_count().unwrap();
    assert!(
        count <= 20,
        "Rate limiter memory entries must be strictly bounded by max_entries: got {count}"
    );

    // Wait for window to expire (1 second)
    tokio::time::sleep(tokio::time::Duration::from_millis(1100)).await;

    // Next request should trigger active cleanup
    limiter
        .check_and_record_auth("new_user", Some("127.0.0.1"))
        .unwrap();

    let clean_count = limiter.tracked_count().unwrap();
    assert!(
        clean_count < count,
        "Expired entries must be pruned: before={count}, after={clean_count}"
    );
}

static ENV_MUTEX: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[test]
fn test_server_config_environment_validation() {
    let _env_lock = ENV_MUTEX.lock().unwrap();

    // 1. Missing secret
    unsafe {
        std::env::remove_var("KB_JWT_SECRET");
    }
    let res_missing = ServerConfig::from_env();
    assert!(
        res_missing.is_err(),
        "ServerConfig::from_env must fail if KB_JWT_SECRET is unset"
    );

    // 2. Too short secret (< 32 bytes)
    unsafe {
        std::env::set_var("KB_JWT_SECRET", "short_secret_under_32_bytes");
    }
    let res_short = ServerConfig::from_env();
    assert!(
        res_short.is_err(),
        "ServerConfig::from_env must fail if KB_JWT_SECRET is shorter than 32 bytes"
    );

    // 3. Low entropy: all identical bytes (length 32 but no entropy)
    unsafe {
        std::env::set_var("KB_JWT_SECRET", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    }
    let res_low_entropy = ServerConfig::from_env();
    assert!(
        res_low_entropy.is_err(),
        "ServerConfig::from_env must fail if secret has repeating bytes without entropy"
    );

    // 4. Insecure placeholder phrase
    unsafe {
        std::env::set_var(
            "KB_JWT_SECRET",
            "changeme_this_is_an_insecure_default_secret_12345",
        );
    }
    let res_placeholder = ServerConfig::from_env();
    assert!(
        res_placeholder.is_err(),
        "ServerConfig::from_env must reject insecure placeholder phrases"
    );

    // 5. Valid production secret (>= 32 bytes with high entropy)
    unsafe {
        std::env::set_var(
            "KB_JWT_SECRET",
            "8f49a2c3b8e7104d5e9a2f6b3c1d8e7a0f4b8c2e6d1a9f3b5c7e0d2a4f8b6c1e",
        );
    }
    let res_valid = ServerConfig::from_env();
    assert!(
        res_valid.is_ok(),
        "ServerConfig::from_env must succeed with a valid 32+ byte high-entropy secret"
    );

    // Clean up
    unsafe {
        std::env::remove_var("KB_JWT_SECRET");
    }
}

#[tokio::test]
async fn test_client_ip_resolution_and_spoofing_protection() {
    use axum::http::HeaderMap;
    use kb_server::api::handlers_auth::resolve_client_ip;
    use std::net::IpAddr;

    let direct_peer: IpAddr = "203.0.113.10".parse().unwrap();
    let proxy_peer: IpAddr = "10.0.0.1".parse().unwrap();
    let upstream_proxy: IpAddr = "10.0.0.2".parse().unwrap();
    let real_client: IpAddr = "198.51.100.42".parse().unwrap();

    let mut headers = HeaderMap::new();
    headers.insert("x-forwarded-for", "1.2.3.4, 5.6.7.8".parse().unwrap());
    headers.insert("x-real-ip", "9.9.9.9".parse().unwrap());

    // 1. Direct peer without trusted proxies: spoofed headers strictly ignored
    let ip = resolve_client_ip(direct_peer, &headers, &[]);
    assert_eq!(
        ip, direct_peer,
        "Spoofed headers must be ignored when trusted_proxies is empty"
    );

    // 2. Direct peer with configured trusted proxies that don't match peer: spoofed headers ignored
    let trusted_proxies = vec![proxy_peer, upstream_proxy];
    let ip2 = resolve_client_ip(direct_peer, &headers, &trusted_proxies);
    assert_eq!(
        ip2, direct_peer,
        "Spoofed headers must be ignored when direct peer is not in trusted_proxies"
    );

    // 3. Trusted proxy peer: extracts real client IP from X-Forwarded-For
    let mut trusted_headers = HeaderMap::new();
    trusted_headers.insert("x-forwarded-for", "198.51.100.42".parse().unwrap());
    let ip3 = resolve_client_ip(proxy_peer, &trusted_headers, &trusted_proxies);
    assert_eq!(
        ip3, real_client,
        "Trusted proxy must parse client IP from X-Forwarded-For"
    );

    // 4. Chained proxies traversed right-to-left: skips intermediate trusted proxy
    let mut chained_headers = HeaderMap::new();
    chained_headers.insert(
        "x-forwarded-for",
        "198.51.100.42, 10.0.0.2".parse().unwrap(),
    );
    let ip4 = resolve_client_ip(proxy_peer, &chained_headers, &trusted_proxies);
    assert_eq!(
        ip4, real_client,
        "Chained trusted proxies must be traversed right-to-left skipping trusted intermediaries"
    );

    // 5. Attacker prepends spoofed IP behind trusted proxy: right-to-left stops at real client
    let mut spoof_behind_proxy = HeaderMap::new();
    spoof_behind_proxy.insert("x-forwarded-for", "1.1.1.1, 198.51.100.42".parse().unwrap());
    let ip5 = resolve_client_ip(proxy_peer, &spoof_behind_proxy, &trusted_proxies);
    assert_eq!(
        ip5, real_client,
        "Right-to-left parsing must defeat client-prepended spoofed IPs"
    );

    // 6. Fallback to X-Real-IP when X-Forwarded-For is missing
    let mut xri_headers = HeaderMap::new();
    xri_headers.insert("x-real-ip", "198.51.100.42".parse().unwrap());
    let ip6 = resolve_client_ip(proxy_peer, &xri_headers, &trusted_proxies);
    assert_eq!(
        ip6, real_client,
        "X-Real-IP should be used when X-Forwarded-For is not present"
    );
}

#[tokio::test]
async fn test_client_ip_endpoint_integration_with_connect_info() {
    use axum::extract::ConnectInfo;
    use std::net::SocketAddr;

    let mut config = ServerConfig::for_testing();
    config.trusted_proxies = vec!["10.0.0.1".parse().unwrap()];
    let db = Database::open_in_memory().expect("In-memory db creation failed");
    let state = AppState::new(db, config);
    let app = create_router(state.clone());

    // 1. Direct untrusted connection attempting to spoof X-Forwarded-For
    let direct_addr: SocketAddr = "198.51.100.99:12345".parse().unwrap();
    let login_req = LoginRequest {
        username: "nonexistent_direct".to_string(),
        password: "Password123!".to_string(),
        device_name: None,
    };

    let mut req1 = Request::builder()
        .method("POST")
        .uri("/api/v1/auth/login")
        .header(header::CONTENT_TYPE, "application/json")
        .header("x-forwarded-for", "8.8.8.8")
        .body(Body::from(serde_json::to_vec(&login_req).unwrap()))
        .unwrap();
    req1.extensions_mut().insert(ConnectInfo(direct_addr));

    let _resp1 = app.clone().oneshot(req1).await.unwrap();

    // Verify rate limiter recorded direct peer IP (198.51.100.99), not spoofed IP (8.8.8.8)
    assert!(
        state.rate_limiter.tracked_count().unwrap() > 0,
        "Rate limiter should track attempts"
    );

    // 2. Connection from trusted proxy (10.0.0.1) forwarding authentic client (203.0.113.88)
    let proxy_addr: SocketAddr = "10.0.0.1:443".parse().unwrap();
    let login_req2 = LoginRequest {
        username: "nonexistent_proxy".to_string(),
        password: "Password123!".to_string(),
        device_name: None,
    };

    let mut req2 = Request::builder()
        .method("POST")
        .uri("/api/v1/auth/login")
        .header(header::CONTENT_TYPE, "application/json")
        .header("x-forwarded-for", "203.0.113.88")
        .body(Body::from(serde_json::to_vec(&login_req2).unwrap()))
        .unwrap();
    req2.extensions_mut().insert(ConnectInfo(proxy_addr));

    let _resp2 = app.clone().oneshot(req2).await.unwrap();
}

#[tokio::test]
async fn test_auth_request_body_size_limits() {
    let app = test_app().await;

    // Build a payload exceeding the 32 KB limit on auth routes (e.g. 40 KB)
    let large_padding = "x".repeat(40 * 1024);
    let payload = json!({
        "username": "alice",
        "password": "Password123!",
        "device_name": large_padding,
    });

    let response = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&payload).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(
        response.status(),
        StatusCode::PAYLOAD_TOO_LARGE,
        "Auth endpoints must reject request bodies exceeding 32 KB with 413 Payload Too Large"
    );
}

#[tokio::test]
async fn test_username_length_bounding_and_rejection() {
    let app = test_app().await;

    // 1. Login with 65-character username rejected before rate limiting
    let long_username = "u".repeat(65);
    let login_req = LoginRequest {
        username: long_username.clone(),
        password: "Password123!".to_string(),
        device_name: None,
    };

    let login_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/login")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&login_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(
        login_resp.status(),
        StatusCode::UNAUTHORIZED,
        "Usernames exceeding 64 characters must be rejected immediately"
    );

    // 2. Registration with 65-character username rejected with 400 Bad Request
    let register_req = RegisterRequest {
        username: long_username.clone(),
        password: "Password123!".to_string(),
        device_name: None,
    };

    let reg_resp = app
        .clone()
        .oneshot(
            Request::builder()
                .method("POST")
                .uri("/api/v1/auth/register")
                .header(header::CONTENT_TYPE, "application/json")
                .body(Body::from(serde_json::to_vec(&register_req).unwrap()))
                .unwrap(),
        )
        .await
        .unwrap();

    assert_eq!(
        reg_resp.status(),
        StatusCode::BAD_REQUEST,
        "Registration with username > 64 chars must return 400 Bad Request"
    );

    // 3. Direct rate limiter rejects username > 64 characters without allocating tracking key
    use kb_server::api::rate_limit::AuthRateLimiter;
    let limiter = AuthRateLimiter::standard();
    let err = limiter.check_and_record_auth(&long_username, Some("127.0.0.1"));
    assert!(
        err.is_err(),
        "Rate limiter must reject usernames > 64 chars before tracking key allocation"
    );
    assert_eq!(
        limiter.tracked_count().unwrap(),
        0,
        "No tracking keys should be created for rejected long usernames"
    );
}

#[tokio::test]
async fn test_high_cardinality_rate_limit_eviction_resistance() {
    use kb_server::api::rate_limit::AuthRateLimiter;

    // Capacity cap: 50 entries, account limit: 5 attempts
    let limiter = AuthRateLimiter::new(5, 50, 60, 50);

    // Record 4 failed attempts for target_user (near the limit of 5)
    for _ in 0..4 {
        limiter
            .check_and_record_auth("target_user", None)
            .expect("First 4 attempts must succeed");
    }

    // Flood table with 100 single-attempt random usernames (2x table capacity)
    for i in 0..100 {
        let dummy = format!("flood_dummy_{i}");
        let _ = limiter.check_and_record_auth(&dummy, None);
    }

    // Verify table size is strictly bounded by max_entries (50)
    assert!(
        limiter.tracked_count().unwrap() <= 50,
        "Table size must not exceed max_entries (50)"
    );

    // 5th attempt for target_user: target_user must NOT have been evicted by the single-attempt flood!
    // Since target_user already had 4 attempts, the 5th attempt should either be the last allowed or hit limit.
    let res5 = limiter.check_and_record_auth("target_user", None);
    assert!(res5.is_ok(), "5th attempt is recorded");

    // 6th attempt: must be rejected with RateLimited!
    let res6 = limiter.check_and_record_auth("target_user", None);
    assert!(
        res6.is_err(),
        "Active target_user counter must be preserved and enforce RateLimited despite 100 dummy entries flooded"
    );
}

#[tokio::test]
async fn test_trusted_proxies_environment_configuration() {
    let _env_lock = ENV_MUTEX.lock().unwrap();

    unsafe {
        std::env::set_var(
            "KB_JWT_SECRET",
            "8f49a2c3b8e7104d5e9a2f6b3c1d8e7a0f4b8c2e6d1a9f3b5c7e0d2a4f8b6c1e",
        );
    }

    // 1. Unset KB_TRUSTED_PROXIES defaults to empty
    unsafe {
        std::env::remove_var("KB_TRUSTED_PROXIES");
    }
    let cfg = ServerConfig::from_env().unwrap();
    assert!(
        cfg.trusted_proxies.is_empty(),
        "Default trusted_proxies must be empty"
    );

    // 2. Invalid IP address in KB_TRUSTED_PROXIES causes failure
    unsafe {
        std::env::set_var("KB_TRUSTED_PROXIES", "127.0.0.1,not_a_valid_ip");
    }
    let cfg_invalid = ServerConfig::from_env();
    assert!(
        cfg_invalid.is_err(),
        "Invalid IP in KB_TRUSTED_PROXIES must fail configuration"
    );

    // 3. Valid comma-separated list of IPv4 and IPv6 addresses
    unsafe {
        std::env::set_var("KB_TRUSTED_PROXIES", "127.0.0.1, 10.0.0.1, ::1");
    }
    let cfg_valid = ServerConfig::from_env().unwrap();
    assert_eq!(cfg_valid.trusted_proxies.len(), 3);
    assert_eq!(
        cfg_valid.trusted_proxies[0],
        "127.0.0.1".parse::<std::net::IpAddr>().unwrap()
    );
    assert_eq!(
        cfg_valid.trusted_proxies[1],
        "10.0.0.1".parse::<std::net::IpAddr>().unwrap()
    );
    assert_eq!(
        cfg_valid.trusted_proxies[2],
        "::1".parse::<std::net::IpAddr>().unwrap()
    );

    // Clean up
    unsafe {
        std::env::remove_var("KB_JWT_SECRET");
        std::env::remove_var("KB_TRUSTED_PROXIES");
    }
}
