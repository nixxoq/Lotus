use super::handlers_auth::{ClientPeerAddr, resolve_client_ip};
use super::middleware::AuthenticatedUser;
use super::state::AppState;
use crate::crypto::password::{hash_password, verify_password};
use crate::db::invites::{InviteAccess, InviteDraft, InviteSummary, VaultMember};
use crate::error::ServerError;
use axum::extract::{DefaultBodyLimit, Path, State};
use axum::http::{HeaderMap, StatusCode, header};
use axum::response::{Html, Response};
use axum::routing::{delete, get, post};
use axum::{Json, Router, middleware};
use base64::Engine;
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use ring::digest::{SHA256, digest};
use ring::rand::{SecureRandom, SystemRandom};
use serde::{Deserialize, Serialize};
use uuid::Uuid;

#[derive(Deserialize)]
struct CreateInvite {
    role: String,
    mode: String,
    password: Option<String>,
}

#[derive(Deserialize)]
struct InspectInvite {
    token: String,
}

#[derive(Deserialize)]
struct RedeemInvite {
    token: String,
    password: Option<String>,
}

#[derive(Deserialize)]
struct InvitePassword {
    #[serde(deserialize_with = "Deserialize::deserialize")]
    password: Option<String>,
}

#[derive(Serialize)]
struct InvitePasswordStatus {
    enabled: bool,
}

#[derive(Serialize)]
struct CreatedInvite {
    #[serde(flatten)]
    summary: InviteSummary,
    url: String,
}

pub(super) fn routes() -> Router<AppState> {
    Router::new()
        .route("/join", get(join_page))
        .route("/join.js", get(join_script))
        .route("/api/v1/vaults/{vault_id}/invites", get(list).post(create))
        .route(
            "/api/v1/vaults/{vault_id}/invites/{invite_id}",
            delete(revoke),
        )
        .route(
            "/api/v1/vaults/{vault_id}/invite-password",
            get(password_status).put(set_password),
        )
        .route("/api/v1/invites/inspect", post(inspect))
        .route("/api/v1/invites/redeem", post(redeem))
        .layer(DefaultBodyLimit::max(4096))
        .layer(middleware::map_response(no_store))
}

async fn no_store(mut response: Response) -> Response {
    let headers = response.headers_mut();
    headers.insert(
        header::CACHE_CONTROL,
        "no-store".parse().expect("valid cache directive"),
    );
    headers.insert(
        header::REFERRER_POLICY,
        "no-referrer".parse().expect("valid referrer policy"),
    );
    headers.insert(
        header::X_CONTENT_TYPE_OPTIONS,
        "nosniff".parse().expect("valid content type directive"),
    );
    response
}

async fn join_page() -> ([(header::HeaderName, &'static str); 1], Html<&'static str>) {
    (
        [(
            header::CONTENT_SECURITY_POLICY,
            "default-src 'none'; script-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'",
        )],
        Html(include_str!("pages/join.html")),
    )
}

async fn join_script() -> ([(header::HeaderName, &'static str); 1], &'static str) {
    (
        [(header::CONTENT_TYPE, "text/javascript; charset=utf-8")],
        include_str!("pages/join.js"),
    )
}

fn hash_token(token: &str) -> Result<ring::digest::Digest, ServerError> {
    if token.len() != 43 {
        return Err(ServerError::InviteUnavailable);
    }
    let decoded = URL_SAFE_NO_PAD
        .decode(token)
        .map_err(|_| ServerError::InviteUnavailable)?;
    if decoded.len() != 32 {
        return Err(ServerError::InviteUnavailable);
    }
    Ok(digest(&SHA256, &decoded))
}

async fn password_work<T: Send + 'static>(
    state: &AppState,
    work: impl FnOnce() -> Result<T, ServerError> + Send + 'static,
) -> Result<T, ServerError> {
    let permit = state
        .invite_password_slots
        .clone()
        .try_acquire_owned()
        .map_err(|_| ServerError::RateLimited("Try the invitation again shortly".into()))?;
    tokio::task::spawn_blocking(move || {
        let _permit = permit;
        work()
    })
    .await
    .map_err(|_| ServerError::Internal("Invitation password task failed".into()))?
}

async fn make_verifier(state: &AppState, password: String) -> Result<String, ServerError> {
    if !(8..=256).contains(&password.len()) || password.trim().is_empty() {
        return Err(ServerError::BadRequest(
            "Invite passwords must contain between 8 and 256 UTF-8 bytes, including a non-whitespace character".into(),
        ));
    }
    let iterations = state.config.pbkdf2_iterations;
    password_work(state, move || hash_password(&password, iterations)).await
}

async fn create(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
    Json(request): Json<CreateInvite>,
) -> Result<(StatusCode, Json<CreatedInvite>), ServerError> {
    state.db.require_invite_owner(vault, auth.user_id)?;
    if !matches!(request.role.as_str(), "editor" | "viewer") {
        return Err(ServerError::BadRequest(
            "Choose viewer or editor for the invitation".into(),
        ));
    }
    let verifier = match (request.mode.as_str(), request.password) {
        ("custom", Some(password)) => Some(make_verifier(&state, password).await?),
        ("open" | "default", None) => None,
        _ => {
            return Err(ServerError::BadRequest(
                "Invalid invitation password mode or password".into(),
            ));
        }
    };
    let origin = state.config.invite_origin()?;
    let mut random = [0u8; 32];
    SystemRandom::new()
        .fill(&mut random)
        .map_err(|_| ServerError::Crypto("Could not generate an invitation token".into()))?;
    let token = URL_SAFE_NO_PAD.encode(random);
    let hash = digest(&SHA256, &random);
    let summary = state.db.create_invite(
        vault,
        auth.user_id,
        InviteDraft {
            role: &request.role,
            mode: &request.mode,
            verifier: verifier.as_deref(),
            token_hash: hash.as_ref(),
        },
    )?;
    Ok((
        StatusCode::CREATED,
        Json(CreatedInvite {
            summary,
            url: format!("{origin}/join#{token}"),
        }),
    ))
}

async fn list(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
) -> Result<Json<Vec<InviteSummary>>, ServerError> {
    Ok(Json(state.db.list_invites(vault, auth.user_id)?))
}

async fn revoke(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path((vault, invite)): Path<(Uuid, Uuid)>,
) -> Result<StatusCode, ServerError> {
    state.db.revoke_invite(vault, auth.user_id, invite)?;
    Ok(StatusCode::NO_CONTENT)
}

async fn password_status(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
) -> Result<Json<InvitePasswordStatus>, ServerError> {
    let enabled = state.db.invite_password_enabled(vault, auth.user_id)?;
    Ok(Json(InvitePasswordStatus { enabled }))
}

async fn set_password(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
    Json(request): Json<InvitePassword>,
) -> Result<Json<InvitePasswordStatus>, ServerError> {
    state.db.require_invite_owner(vault, auth.user_id)?;
    let verifier = match request.password {
        Some(password) => Some(make_verifier(&state, password).await?),
        None => None,
    };
    state
        .db
        .set_invite_password(vault, auth.user_id, verifier.as_deref())?;
    Ok(Json(InvitePasswordStatus {
        enabled: verifier.is_some(),
    }))
}

pub(super) async fn list_members(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
) -> Result<Json<Vec<VaultMember>>, ServerError> {
    Ok(Json(state.db.list_vault_members(vault, auth.user_id)?))
}

async fn inspect(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Json(request): Json<InspectInvite>,
) -> Result<Json<InviteAccess>, ServerError> {
    let hash = hash_token(&request.token)?;
    Ok(Json(
        state.db.inspect_invite(hash.as_ref(), auth.user_id)?.access,
    ))
}

fn hide_rate_limit_source(error: ServerError) -> ServerError {
    match error {
        ServerError::RateLimited(_) => {
            ServerError::RateLimited("Try the invitation again shortly".into())
        }
        error => error,
    }
}

async fn redeem(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    ClientPeerAddr(peer): ClientPeerAddr,
    headers: HeaderMap,
    Json(request): Json<RedeemInvite>,
) -> Result<Json<InviteAccess>, ServerError> {
    let hash = hash_token(&request.token)?;
    let candidate = state.db.inspect_invite(hash.as_ref(), auth.user_id)?;
    if let Some(verifier) = &candidate.verifier {
        let client_ip = resolve_client_ip(peer.ip(), &headers, &state.config.trusted_proxies);
        state
            .invite_rate_limiter
            .check_and_record_auth(&auth.user_id.to_string(), Some(&client_ip.to_string()))
            .map_err(hide_rate_limit_source)?;
        state
            .invite_rate_limiter
            .check_and_record(&format!("invite:{}", hex::encode(hash.as_ref())))
            .map_err(hide_rate_limit_source)?;
        let password = request
            .password
            .ok_or(ServerError::InvitePasswordRequired)?;
        if password.len() > 256 {
            return Err(ServerError::InvitePasswordInvalid);
        }
        let stored = verifier.clone();
        if !password_work(&state, move || verify_password(&password, &stored)).await? {
            return Err(ServerError::InvitePasswordInvalid);
        }
    }
    Ok(Json(state.db.redeem_invite(
        hash.as_ref(),
        auth.user_id,
        candidate.verifier.as_deref(),
    )?))
}
