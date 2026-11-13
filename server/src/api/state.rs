use crate::api::rate_limit::AuthRateLimiter;
use crate::config::ServerConfig;
use crate::db::Database;
use std::sync::Arc;

/// Global application state shared across all Axum request handlers.
#[derive(Clone)]
pub struct AppState {
    pub db: Arc<Database>,
    pub config: Arc<ServerConfig>,
    pub rate_limiter: Arc<AuthRateLimiter>,
    pub(super) live: Arc<LiveHub>,
}

impl AppState {
    pub fn new(db: Database, config: ServerConfig) -> Self {
        Self {
            db: Arc::new(db),
            config: Arc::new(config),
            // Standard: 10 attempts per account, 30 per IP per 60s, 10,000 max entries
            rate_limiter: Arc::new(AuthRateLimiter::standard()),
            live: Arc::default(),
        }
    }

    pub fn with_rate_limiter(
        db: Database,
        config: ServerConfig,
        rate_limiter: AuthRateLimiter,
    ) -> Self {
        Self {
            db: Arc::new(db),
            config: Arc::new(config),
            rate_limiter: Arc::new(rate_limiter),
            live: Arc::default(),
        }
    }
}
use crate::api::live::LiveHub;
