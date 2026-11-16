use axum::body::Body;
use axum::http::{HeaderMap, Request, StatusCode, header};
use http_body_util::BodyExt;
use kb_server::api::models::{AuthResponse, VaultResponse};
use kb_server::api::{AppState, create_router};
use kb_server::config::ServerConfig;
use kb_server::db::Database;
use serde_json::{Value, json};
use tower::ServiceExt;

async fn request(
    app: &axum::Router,
    method: &str,
    uri: &str,
    token: Option<&str>,
    body: Value,
) -> (StatusCode, HeaderMap, String) {
    let mut builder = Request::builder().method(method).uri(uri);
    if let Some(token) = token {
        builder = builder.header(header::AUTHORIZATION, format!("Bearer {token}"));
    }
    if !body.is_null() {
        builder = builder.header(header::CONTENT_TYPE, "application/json");
    }
    let body = if body.is_null() {
        Body::empty()
    } else {
        Body::from(body.to_string())
    };
    let response = app
        .clone()
        .oneshot(builder.body(body).unwrap())
        .await
        .unwrap();
    let (parts, body) = response.into_parts();
    let bytes = body.collect().await.unwrap().to_bytes();
    (
        parts.status,
        parts.headers,
        String::from_utf8(bytes.to_vec()).unwrap(),
    )
}

async fn json_request(
    app: &axum::Router,
    method: &str,
    uri: &str,
    token: Option<&str>,
    body: Value,
    expected: StatusCode,
) -> Value {
    let (status, _, response) = request(app, method, uri, token, body).await;
    assert_eq!(status, expected, "{method} {uri}: {response}");
    if response.is_empty() {
        Value::Null
    } else {
        serde_json::from_str(&response).unwrap()
    }
}

async fn register(app: &axum::Router, username: &str) -> AuthResponse {
    let value = json_request(
        app,
        "POST",
        "/api/v1/auth/register",
        None,
        json!({"username": username, "password":"account password"}),
        StatusCode::CREATED,
    )
    .await;
    serde_json::from_value(value).unwrap()
}

struct Fixture {
    app: axum::Router,
    owner: AuthResponse,
    vault: VaultResponse,
}

impl Fixture {
    async fn new() -> Self {
        let mut config = ServerConfig::for_testing();
        config.public_url = Some("https://notes.example:9443".into());
        let app = create_router(AppState::new(Database::open_in_memory().unwrap(), config));
        let owner = register(&app, "Owner").await;
        let value = json_request(
            &app,
            "POST",
            "/api/v1/vaults",
            Some(&owner.token),
            json!({"name":"Team notes"}),
            StatusCode::CREATED,
        )
        .await;
        let vault: VaultResponse = serde_json::from_value(value).unwrap();
        assert_eq!(vault.role, "owner");
        Self { app, owner, vault }
    }

    fn vault_route(&self, suffix: &str) -> String {
        format!("/api/v1/vaults/{}/{}", self.vault.id, suffix)
    }

    async fn create(&self, role: &str, mode: &str, password: Option<&str>) -> (String, String) {
        let value = json_request(
            &self.app,
            "POST",
            &self.vault_route("invites"),
            Some(&self.owner.token),
            json!({"role": role, "mode": mode, "password": password}),
            StatusCode::CREATED,
        )
        .await;
        assert_eq!(value["role"], role);
        assert_eq!(value["mode"], mode);
        assert!(value["expires_at"].as_i64().unwrap() > 0);
        let url = value["url"].as_str().unwrap();
        let token = url
            .strip_prefix("https://notes.example:9443/join#")
            .unwrap();
        assert_eq!(token.len(), 43);
        (value["id"].as_str().unwrap().into(), token.into())
    }

    async fn inspect(&self, user: &AuthResponse, token: &str, expected: StatusCode) -> Value {
        json_request(
            &self.app,
            "POST",
            "/api/v1/invites/inspect",
            Some(&user.token),
            json!({"token":token}),
            expected,
        )
        .await
    }

    async fn redeem(
        &self,
        user: &AuthResponse,
        token: &str,
        password: Option<&str>,
        expected: StatusCode,
    ) -> Value {
        json_request(
            &self.app,
            "POST",
            "/api/v1/invites/redeem",
            Some(&user.token),
            json!({"token":token, "password":password}),
            expected,
        )
        .await
    }

    async fn password(&self, password: Option<&str>) {
        let result = json_request(
            &self.app,
            "PUT",
            &self.vault_route("invite-password"),
            Some(&self.owner.token),
            json!({"password":password}),
            StatusCode::OK,
        )
        .await;
        assert_eq!(result["enabled"], password.is_some());
    }
}

#[tokio::test]
async fn open_invite_preserves_roles_and_supports_idempotent_redemption() {
    let f = Fixture::new().await;
    let member = register(&f.app, "Existing").await;
    let editor = register(&f.app, "Accepting editor").await;
    let stranger = register(&f.app, "Other account").await;
    let add = |user: &AuthResponse, role: &str| json!({"user_id":user.user_id, "role":role});
    json_request(
        &f.app,
        "POST",
        &f.vault_route("members"),
        Some(&f.owner.token),
        add(&member, "viewer"),
        StatusCode::NO_CONTENT,
    )
    .await;
    let (id, token) = f.create("editor", "open", None).await;
    let pending = json_request(
        &f.app,
        "GET",
        &f.vault_route("invites"),
        Some(&f.owner.token),
        Value::Null,
        StatusCode::OK,
    )
    .await;
    assert_eq!(pending.as_array().unwrap().len(), 1);
    assert_eq!(pending[0]["id"], id);
    assert!(!pending.to_string().contains(&token) && pending[0].get("url").is_none());

    for action in ["inspect", "redeem"] {
        json_request(
            &f.app,
            "POST",
            &format!("/api/v1/invites/{action}"),
            None,
            json!({"token":token}),
            StatusCode::UNAUTHORIZED,
        )
        .await;
    }
    json_request(
        &f.app,
        "GET",
        &f.vault_route("invites"),
        Some(&member.token),
        Value::Null,
        StatusCode::UNAUTHORIZED,
    )
    .await;
    let existing = f.redeem(&member, &token, None, StatusCode::OK).await;
    assert_eq!(existing["role"], "viewer");

    let context = f.inspect(&editor, &token, StatusCode::OK).await;
    assert_eq!(context["vault_id"], f.vault.id.to_string());
    assert_eq!(context["vault_name"], "Team notes");
    assert_eq!(context["role"], "editor");
    assert_eq!(context["requires_password"], false);
    assert_eq!(
        f.redeem(&editor, &token, None, StatusCode::OK).await,
        context
    );
    assert_eq!(
        f.redeem(&editor, &token, None, StatusCode::OK).await,
        context
    );
    assert_eq!(
        f.redeem(&stranger, &token, None, StatusCode::NOT_FOUND)
            .await["error"],
        "INVITE_UNAVAILABLE"
    );
    let vaults = json_request(
        &f.app,
        "GET",
        "/api/v1/vaults",
        Some(&editor.token),
        Value::Null,
        StatusCode::OK,
    )
    .await;
    assert_eq!(vaults.as_array().unwrap().len(), 1);
    assert_eq!(vaults[0]["role"], "editor");
    let roster = json_request(
        &f.app,
        "GET",
        &f.vault_route("members"),
        Some(&f.owner.token),
        Value::Null,
        StatusCode::OK,
    )
    .await;
    assert_eq!(roster.as_array().unwrap().len(), 3);
    assert!(
        roster
            .as_array()
            .unwrap()
            .iter()
            .any(|member| member["user_id"] == editor.user_id.to_string())
    );
    json_request(
        &f.app,
        "DELETE",
        &f.vault_route(&format!("members/{}", editor.user_id)),
        Some(&f.owner.token),
        Value::Null,
        StatusCode::NO_CONTENT,
    )
    .await;
    f.redeem(&editor, &token, None, StatusCode::NOT_FOUND).await;
    json_request(
        &f.app,
        "POST",
        &f.vault_route("members"),
        Some(&f.owner.token),
        add(&editor, "editor"),
        StatusCode::NO_CONTENT,
    )
    .await;
    f.redeem(&editor, &token, None, StatusCode::NOT_FOUND).await;
}

#[tokio::test]
async fn password_modes_revoke_only_the_expected_pending_links() {
    let f = Fixture::new().await;
    let bob = register(&f.app, "Password Bob").await;
    let charlie = register(&f.app, "Password Charlie").await;
    let (_, open) = f.create("viewer", "open", None).await;
    let (_, custom) = f
        .create("viewer", "custom", Some("separate password"))
        .await;
    f.password(Some("original vault password")).await;
    f.inspect(&bob, &open, StatusCode::NOT_FOUND).await;
    let error = json_request(
        &f.app,
        "POST",
        &f.vault_route("invites"),
        Some(&f.owner.token),
        json!({"role":"viewer","mode":"open"}),
        StatusCode::CONFLICT,
    )
    .await;
    assert_eq!(error["error"], "INVITE_MODE_CHANGED");
    let (status, _, _) = request(
        &f.app,
        "PUT",
        &f.vault_route("invite-password"),
        Some(&f.owner.token),
        json!({}),
    )
    .await;
    assert_eq!(status, StatusCode::UNPROCESSABLE_ENTITY);

    let (_, original) = f.create("editor", "default", None).await;
    assert_eq!(
        f.inspect(&bob, &original, StatusCode::OK).await["requires_password"],
        true
    );
    assert_eq!(
        f.redeem(&bob, &original, None, StatusCode::FORBIDDEN).await["error"],
        "INVITE_PASSWORD_REQUIRED"
    );
    assert_eq!(
        f.redeem(
            &bob,
            &original,
            Some("wrong password"),
            StatusCode::FORBIDDEN
        )
        .await["error"],
        "INVITE_PASSWORD_INVALID"
    );
    let accepted = f
        .redeem(
            &bob,
            &original,
            Some("original vault password"),
            StatusCode::OK,
        )
        .await;
    assert_eq!(accepted["requires_password"], false);

    let (_, rotating) = f.create("editor", "default", None).await;
    f.password(Some("new vault password")).await;
    f.inspect(&charlie, &rotating, StatusCode::NOT_FOUND).await;
    assert_eq!(
        f.redeem(&bob, &original, None, StatusCode::OK).await,
        accepted
    );
    let (_, disabling) = f.create("viewer", "default", None).await;
    f.password(None).await;
    f.inspect(&charlie, &disabling, StatusCode::NOT_FOUND).await;
    let response = f
        .redeem(&charlie, &custom, Some("separate password"), StatusCode::OK)
        .await;
    assert_eq!(response["role"], "viewer");
    let (id, token) = f.create("viewer", "open", None).await;
    json_request(
        &f.app,
        "DELETE",
        &f.vault_route(&format!("invites/{id}")),
        Some(&f.owner.token),
        Value::Null,
        StatusCode::NO_CONTENT,
    )
    .await;
    f.inspect(&charlie, &token, StatusCode::NOT_FOUND).await;
}

#[tokio::test]
async fn concurrent_redemptions_allow_one_account() {
    let f = Fixture::new().await;
    let bob = register(&f.app, "Parallel Bob").await;
    let charlie = register(&f.app, "Parallel Charlie").await;
    let (_, token) = f
        .create("viewer", "custom", Some("concurrent password"))
        .await;
    let url = "/api/v1/invites/redeem";
    let body = json!({"token":token,"password":"concurrent password"});
    let (one, two) = tokio::join!(
        request(&f.app, "POST", url, Some(&bob.token), body.clone()),
        request(&f.app, "POST", url, Some(&charlie.token), body)
    );
    assert!(
        (one.0 == StatusCode::OK && two.0 == StatusCode::NOT_FOUND)
            || (two.0 == StatusCode::OK && one.0 == StatusCode::NOT_FOUND),
        "{one:?} {two:?}"
    );
    let winner = if one.0 == StatusCode::OK {
        &bob
    } else {
        &charlie
    };
    assert_eq!(
        f.redeem(winner, &token, None, StatusCode::OK).await["role"],
        "viewer"
    );
}

#[tokio::test]
async fn invite_password_limits_apply_across_accounts_without_consuming_the_link() {
    let f = Fixture::new().await;
    let bob = register(&f.app, "Limited Bob").await;
    let charlie = register(&f.app, "Limited Charlie").await;
    let (_, token) = f.create("viewer", "custom", Some("correct password")).await;
    for _ in 0..10 {
        f.redeem(&bob, &token, Some("wrong password"), StatusCode::FORBIDDEN)
            .await;
    }
    assert_eq!(
        f.redeem(
            &charlie,
            &token,
            Some("correct password"),
            StatusCode::TOO_MANY_REQUESTS
        )
        .await["error"],
        "RATE_LIMITED"
    );
    assert_eq!(
        f.inspect(&charlie, &token, StatusCode::OK).await["requires_password"],
        true
    );
}

#[tokio::test]
async fn browser_handoff_has_no_credentials_or_third_party_resources() {
    let f = Fixture::new().await;
    let (status, headers, html) = request(
        &f.app,
        "GET",
        "/join?untrusted=not-reflected",
        None,
        Value::Null,
    )
    .await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(headers[header::REFERRER_POLICY], "no-referrer");
    assert_eq!(headers[header::CACHE_CONTROL], "no-store");
    assert!(
        headers[header::CONTENT_SECURITY_POLICY]
            .to_str()
            .unwrap()
            .contains("default-src 'none'")
    );
    assert!(html.contains("Open LocalFirstKB") && html.contains("Copy invite link"));
    assert!(!html.contains("not-reflected"));
    let (status, headers, script) = request(&f.app, "GET", "/join.js", None, Value::Null).await;
    assert_eq!(status, StatusCode::OK);
    assert_eq!(
        headers[header::CONTENT_TYPE],
        "text/javascript; charset=utf-8"
    );
    assert!(script.contains("localfirstkb://join?server=") && script.contains("location.hash"));
    assert!(!script.contains("fetch("));
}
