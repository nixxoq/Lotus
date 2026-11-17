use crate::document::CoreDocument;
use crate::error::CoreEngineError;
use std::sync::Mutex;
use yrs::block::ClientID;
use yrs::sync::awareness::{Awareness, AwarenessUpdate};
use yrs::updates::decoder::Decode;
use yrs::updates::encoder::Encode;

/// Ephemeral user presence state container.
pub struct CoreAwareness {
    inner: Mutex<Awareness>,
}

impl CoreAwareness {
    pub fn new(doc: &CoreDocument) -> Self {
        let doc_clone = doc.doc_clone();
        Self {
            inner: Mutex::new(Awareness::new(doc_clone)),
        }
    }

    /// # Safety
    /// If non-null, `ptr` must point to an active, aligned `CoreAwareness`.
    pub unsafe fn validate<'a>(
        ptr: *const CoreAwareness,
    ) -> Result<&'a CoreAwareness, CoreEngineError> {
        if ptr.is_null() {
            return Err(CoreEngineError::NullPointer("awareness handle"));
        }
        Ok(unsafe { &*ptr })
    }

    /// # Safety
    /// If non-null, `ptr` must point to an active, aligned `CoreAwareness`.
    pub unsafe fn validate_mut<'a>(
        ptr: *mut CoreAwareness,
    ) -> Result<&'a CoreAwareness, CoreEngineError> {
        if ptr.is_null() {
            return Err(CoreEngineError::NullPointer("awareness handle"));
        }
        Ok(unsafe { &*ptr })
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Awareness> {
        self.inner.lock().unwrap_or_else(|p| p.into_inner())
    }

    pub fn client_id(&self) -> u64 {
        let inner = self.lock();
        inner.client_id().get()
    }

    pub fn set_local_state(&self, json_str: &str) -> Result<(), CoreEngineError> {
        let mut inner = self.lock();
        inner.set_local_state_raw(json_str);
        Ok(())
    }

    pub fn get_local_state(&self) -> Option<String> {
        let inner = self.lock();
        inner.local_state_raw().map(|s| s.to_string())
    }

    pub fn state_for_client(&self, client_id: u64) -> Option<String> {
        let inner = self.lock();
        let cid = ClientID::new(client_id);
        for (id, state) in inner.iter() {
            if id == cid {
                return state.data.map(|s| s.to_string());
            }
        }
        None
    }

    pub fn encode_update(&self) -> Result<Vec<u8>, CoreEngineError> {
        let inner = self.lock();
        let update = inner.update().map_err(|e| {
            CoreEngineError::DecodeFailed(format!("Failed to generate awareness update: {e}"))
        })?;
        Ok(update.encode_v1())
    }

    pub fn apply_update(&self, update_bytes: &[u8]) -> Result<(), CoreEngineError> {
        if update_bytes.is_empty() {
            return Err(CoreEngineError::DecodeFailed(
                "Awareness update buffer is empty".to_string(),
            ));
        }
        let update = AwarenessUpdate::decode_v1(update_bytes).map_err(|e| {
            CoreEngineError::DecodeFailed(format!("Failed to decode awareness update: {e}"))
        })?;
        let mut inner = self.lock();
        inner.apply_update(update).map_err(|e| {
            CoreEngineError::ApplyFailed(format!("Failed to apply awareness update: {e}"))
        })?;
        Ok(())
    }
}
