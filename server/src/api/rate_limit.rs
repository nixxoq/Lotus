use crate::error::ServerError;
use std::collections::HashMap;
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};

/// In-memory sliding-window rate limiter tracking account identity and client IP.
pub struct AuthRateLimiter {
    attempts: Mutex<HashMap<String, Vec<u64>>>,
    max_requests_per_account: usize,
    max_requests_per_ip: usize,
    window_secs: u64,
    max_entries: usize,
}

impl AuthRateLimiter {
    pub fn new(
        max_requests_per_account: usize,
        max_requests_per_ip: usize,
        window_secs: u64,
        max_entries: usize,
    ) -> Self {
        Self {
            attempts: Mutex::new(HashMap::new()),
            max_requests_per_account,
            max_requests_per_ip,
            window_secs,
            max_entries,
        }
    }

    /// Standard configuration: 10 attempts/user, 30 attempts/IP per 60s, 10k max entries.
    pub fn standard() -> Self {
        Self::new(10, 30, 60, 10_000)
    }

    /// Checks rate limits for normalized account name and client IP.
    pub fn check_and_record_auth(
        &self,
        username: &str,
        client_ip: Option<&str>,
    ) -> Result<(), ServerError> {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
            .as_secs();
        let cutoff = now.saturating_sub(self.window_secs);

        let trimmed_user = username.trim();
        if trimmed_user.len() > 64 {
            return Err(ServerError::BadRequest(
                "Username exceeds maximum length of 64 characters".to_string(),
            ));
        }

        let normalized_user = trimmed_user.to_lowercase();
        let user_key = format!("user:{normalized_user}");
        let ip_key = client_ip.map(|ip| format!("ip:{}", ip.trim()));

        let mut map = self
            .attempts
            .lock()
            .map_err(|_| ServerError::Internal("Rate limiter mutex poisoned".to_string()))?;

        if !map.is_empty() {
            map.retain(|_, timestamps| {
                timestamps.retain(|&t| t > cutoff);
                !timestamps.is_empty()
            });
        }

        if let Some(user_timestamps) = map.get_mut(&user_key) {
            user_timestamps.retain(|&t| t > cutoff);
            if user_timestamps.len() >= self.max_requests_per_account {
                return Err(ServerError::RateLimited(format!(
                    "Too many authentication attempts for account '{normalized_user}'. Max {} attempts per {} seconds.",
                    self.max_requests_per_account, self.window_secs
                )));
            }
        }

        if let Some(ref ip_k) = ip_key
            && let Some(ip_timestamps) = map.get_mut(ip_k)
        {
            ip_timestamps.retain(|&t| t > cutoff);
            if ip_timestamps.len() >= self.max_requests_per_ip {
                return Err(ServerError::RateLimited(format!(
                    "Too many authentication attempts from client IP. Max {} attempts per {} seconds.",
                    self.max_requests_per_ip, self.window_secs
                )));
            }
        }

        Self::enforce_capacity(&mut map, self.max_entries);
        map.entry(user_key).or_default().push(now);

        if let Some(ip_k) = ip_key {
            Self::enforce_capacity(&mut map, self.max_entries);
            map.entry(ip_k).or_default().push(now);
        }

        Ok(())
    }

    /// Single-key check for generic rate limiting.
    pub fn check_and_record(&self, key: &str) -> Result<(), ServerError> {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| ServerError::Internal(format!("Clock error: {e}")))?
            .as_secs();
        let cutoff = now.saturating_sub(self.window_secs);

        let mut map = self
            .attempts
            .lock()
            .map_err(|_| ServerError::Internal("Rate limiter mutex poisoned".to_string()))?;

        if !map.is_empty() {
            map.retain(|_, timestamps| {
                timestamps.retain(|&t| t > cutoff);
                !timestamps.is_empty()
            });
        }

        if let Some(timestamps) = map.get_mut(key) {
            timestamps.retain(|&t| t > cutoff);
            if timestamps.len() >= self.max_requests_per_account {
                return Err(ServerError::RateLimited(format!(
                    "Too many requests for '{key}'. Max {} attempts per {} seconds.",
                    self.max_requests_per_account, self.window_secs
                )));
            }
        }

        Self::enforce_capacity(&mut map, self.max_entries);
        map.entry(key.to_string()).or_default().push(now);
        Ok(())
    }

    fn enforce_capacity(map: &mut HashMap<String, Vec<u64>>, max_entries: usize) {
        if map.len() >= max_entries {
            // Evict keys with fewest attempts first to resist cache-pollution floods against active counters.
            let oldest_key = map
                .iter()
                .min_by_key(|(_, ts)| (ts.len(), ts.last().copied().unwrap_or(0)))
                .map(|(k, _)| k.clone());
            if let Some(k) = oldest_key {
                map.remove(&k);
            }
        }
    }

    /// Returns the current number of tracked keys in memory (for testing and diagnostics).
    pub fn tracked_count(&self) -> Result<usize, ServerError> {
        let map = self
            .attempts
            .lock()
            .map_err(|_| ServerError::Internal("Rate limiter mutex poisoned".to_string()))?;
        Ok(map.len())
    }
}
