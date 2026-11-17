use crate::error::CoreEngineError;
use std::collections::HashMap;
use std::sync::Mutex;
use yrs::block::ClientID;
use yrs::undo::{Options as UndoOptions, UndoManager};
use yrs::updates::decoder::{Decode, Decoder, DecoderV1};
use yrs::updates::encoder::Encode;
use yrs::{
    Assoc, Doc, GetString, IndexScope, IndexedSequence, OffsetKind, Options, ReadTxn, StateVector,
    StickyIndex, Text, Transact, Update,
};

const LOCAL_EDITOR_ORIGIN: &str = "local-editor";
const MAX_ANCHOR_BYTES: usize = 1024;

/// Managed container representing a single local or remote Yrs CRDT document replica.
///
/// Heap-allocated as `Box<CoreDocument>` by `core_engine_document_create`.
/// The document lock serializes Yrs operations, including history callbacks.
/// All handle destruction must happen via `core_engine_document_destroy`.
pub struct CoreDocument {
    // Drop observers before releasing the document. History access always takes the document lock first.
    history: Mutex<HashMap<String, UndoManager<()>>>,
    doc: Mutex<Doc>,
}

impl CoreDocument {
    pub fn new(client_id: Option<u64>) -> Self {
        let mut options = Options {
            offset_kind: OffsetKind::Utf16,
            ..Default::default()
        };
        if let Some(id) = client_id.filter(|id| *id != 0) {
            options.client_id = ClientID::new(id);
        }
        let doc = Doc::with_options(options);
        Self {
            history: Mutex::new(HashMap::new()),
            doc: Mutex::new(doc),
        }
    }

    /// # Safety
    /// If non-null, `ptr` must point to an active, aligned `CoreDocument`.
    pub unsafe fn validate<'a>(
        ptr: *const CoreDocument,
    ) -> Result<&'a CoreDocument, CoreEngineError> {
        if ptr.is_null() {
            return Err(CoreEngineError::NullPointer("document handle"));
        }
        Ok(unsafe { &*ptr })
    }

    /// # Safety
    /// If non-null, `ptr` must point to an active, aligned `CoreDocument`.
    pub unsafe fn validate_mut<'a>(
        ptr: *mut CoreDocument,
    ) -> Result<&'a CoreDocument, CoreEngineError> {
        if ptr.is_null() {
            return Err(CoreEngineError::NullPointer("document handle"));
        }
        Ok(unsafe { &*ptr })
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Doc> {
        self.doc.lock().unwrap_or_else(|p| p.into_inner())
    }

    pub fn client_id(&self) -> u64 {
        let doc = self.lock();
        doc.client_id().get()
    }

    pub fn doc_clone(&self) -> Doc {
        let doc = self.lock();
        doc.clone()
    }

    pub fn insert_text(
        &self,
        branch: &str,
        index: u32,
        chunk: &str,
    ) -> Result<(), CoreEngineError> {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let mut txn = doc.transact_mut();
        validate_utf16_offset(&text.get_string(&txn), index)?;
        text.insert(&mut txn, index, chunk);
        Ok(())
    }

    pub fn delete_text(&self, branch: &str, index: u32, len: u32) -> Result<(), CoreEngineError> {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let mut txn = doc.transact_mut();
        let end = index.checked_add(len).ok_or_else(|| {
            CoreEngineError::InvalidArgument("UTF-16 range overflows".to_string())
        })?;
        let content = text.get_string(&txn);
        validate_utf16_offset(&content, index)?;
        validate_utf16_offset(&content, end)?;
        text.remove_range(&mut txn, index, len);
        Ok(())
    }

    pub fn apply_local_edit(
        &self,
        branch: &str,
        index: u32,
        removed: u32,
        inserted: &str,
    ) -> Result<(), CoreEngineError> {
        self.apply_local_edits(branch, &[(index, removed, inserted)])
    }

    pub fn apply_local_edits(
        &self,
        branch: &str,
        edits: &[(u32, u32, &str)],
    ) -> Result<(), CoreEngineError> {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let checked = {
            let txn = doc.transact();
            let content = text.get_string(&txn);
            let mut chars = content.chars();
            let mut utf16 = 0;
            let mut byte = 0;
            let mut byte_at = |offset: u32| -> Result<usize, CoreEngineError> {
                while utf16 < offset {
                    let ch = chars.next().ok_or_else(|| {
                        CoreEngineError::InvalidArgument("Edit exceeds document length".into())
                    })?;
                    utf16 += ch.len_utf16() as u32;
                    byte += ch.len_utf8();
                }
                if utf16 != offset {
                    return Err(CoreEngineError::InvalidArgument(
                        "Overlapping edits or invalid UTF-16 boundary".into(),
                    ));
                }
                Ok(byte)
            };
            let mut checked = Vec::with_capacity(edits.len());
            for &(index, removed, inserted) in edits {
                let end = index.checked_add(removed).ok_or_else(|| {
                    CoreEngineError::InvalidArgument("UTF-16 range overflows".into())
                })?;
                let begin_byte = byte_at(index)?;
                let end_byte = byte_at(end)?;
                if &content[begin_byte..end_byte] != inserted {
                    checked.push((index, removed, inserted));
                }
            }
            checked
        };
        if checked.is_empty() {
            return Ok(());
        }
        let mut history = self.history.lock().unwrap_or_else(|p| p.into_inner());
        if !history.contains_key(branch) {
            let mut manager = UndoManager::with_options(UndoOptions {
                capture_timeout_millis: 0,
                ..UndoOptions::default()
            });
            manager.expand_scope(&doc, &text);
            manager.include_origin(LOCAL_EDITOR_ORIGIN);
            history.insert(branch.to_owned(), manager);
        }
        let mut txn = doc.transact_mut_with(LOCAL_EDITOR_ORIGIN);
        for (index, removed, inserted) in checked.into_iter().rev() {
            if removed > 0 {
                text.remove_range(&mut txn, index, removed);
            }
            if !inserted.is_empty() {
                text.insert(&mut txn, index, inserted);
            }
        }
        Ok(())
    }

    pub fn local_history_step(&self, branch: &str, redo: bool) -> bool {
        let _doc = self.lock();
        let mut history = self.history.lock().unwrap_or_else(|p| p.into_inner());
        match history.get_mut(branch) {
            Some(manager) if redo => manager.redo_blocking(),
            Some(manager) => manager.undo_blocking(),
            None => false,
        }
    }

    pub fn create_text_anchor(
        &self,
        branch: &str,
        index: u32,
        before: bool,
    ) -> Result<Vec<u8>, CoreEngineError> {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let txn = doc.transact();
        validate_utf16_offset(&text.get_string(&txn), index)?;
        let assoc = if before { Assoc::Before } else { Assoc::After };
        let anchor = if assoc == Assoc::After && index == text.len(&txn) {
            StickyIndex::new(IndexScope::Root(branch.into()), assoc)
        } else {
            text.sticky_index(&txn, index, assoc).ok_or_else(|| {
                CoreEngineError::InvalidArgument("Cannot anchor the UTF-16 offset".to_string())
            })?
        };
        let encoded = anchor.encode_v1();
        if encoded.len() > MAX_ANCHOR_BYTES {
            return Err(CoreEngineError::InvalidArgument(
                "Text anchor exceeds size limit".to_string(),
            ));
        }
        Ok(encoded)
    }

    pub fn resolve_text_anchor(
        &self,
        branch: &str,
        encoded: &[u8],
    ) -> Result<Option<u32>, CoreEngineError> {
        if encoded.is_empty() || encoded.len() > MAX_ANCHOR_BYTES {
            return Err(CoreEngineError::InvalidArgument(
                "Invalid text anchor size".to_string(),
            ));
        }
        let mut decoder = DecoderV1::from(encoded);
        let anchor = StickyIndex::decode(&mut decoder).map_err(|error| {
            CoreEngineError::DecodeFailed(format!("Invalid text anchor: {error}"))
        })?;
        if !decoder.read_to_end().is_ok_and(|rest| rest.is_empty()) {
            return Err(CoreEngineError::DecodeFailed(
                "Trailing bytes in text anchor".to_string(),
            ));
        }
        let doc = self.lock();
        let txn = doc.transact();
        let Some(text) = txn.get_text(branch) else {
            return Ok(match anchor.scope() {
                IndexScope::Root(name) if name.as_ref() == branch => Some(0),
                _ => None,
            });
        };
        let Some(offset) = anchor.get_offset(&txn) else {
            return Ok(None);
        };
        if !std::ptr::eq(text.as_ref(), offset.branch.as_ref())
            || validate_utf16_offset(&text.get_string(&txn), offset.index).is_err()
        {
            return Ok(None);
        }
        Ok(Some(offset.index))
    }

    pub fn get_text(&self, branch: &str) -> String {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let txn = doc.transact();
        text.get_string(&txn)
    }

    pub fn get_text_length(&self, branch: &str) -> u32 {
        let doc = self.lock();
        let text = doc.get_or_insert_text(branch);
        let txn = doc.transact();
        text.len(&txn)
    }

    pub fn state_vector_v1(&self) -> Vec<u8> {
        let doc = self.lock();
        let txn = doc.transact();
        txn.state_vector().encode_v1()
    }

    pub fn encode_update_v1(
        &self,
        state_vector_bytes: Option<&[u8]>,
    ) -> Result<Vec<u8>, CoreEngineError> {
        let doc = self.lock();
        let txn = doc.transact();
        let sv = match state_vector_bytes {
            Some(bytes) if !bytes.is_empty() => StateVector::decode_v1(bytes)
                .map_err(|e| CoreEngineError::DecodeFailed(format!("Invalid state vector: {e}")))?,
            _ => StateVector::default(),
        };
        Ok(txn.encode_state_as_update_v1(&sv))
    }

    pub fn apply_update_v1(&self, update_bytes: &[u8]) -> Result<(), CoreEngineError> {
        if update_bytes.is_empty() {
            return Err(CoreEngineError::DecodeFailed(
                "Update buffer is empty".to_string(),
            ));
        }
        let update = Update::decode_v1(update_bytes)
            .map_err(|e| CoreEngineError::DecodeFailed(format!("Failed to decode update: {e}")))?;
        let doc = self.lock();
        let mut txn = doc.transact_mut();
        txn.apply_update(update)
            .map_err(|e| CoreEngineError::ApplyFailed(format!("Failed to apply update: {e}")))?;
        Ok(())
    }

    pub fn validate_snapshot(bytes: &[u8]) -> Result<(), CoreEngineError> {
        let mut decoder = DecoderV1::from(bytes);
        let update = Update::decode(&mut decoder)
            .map_err(|e| CoreEngineError::DecodeFailed(format!("Invalid snapshot: {e}")))?;
        if !decoder.read_to_end().is_ok_and(|tail| tail.is_empty()) {
            return Err(CoreEngineError::DecodeFailed(
                "Trailing snapshot bytes".into(),
            ));
        }
        let doc = Doc::new();
        let mut txn = doc.transact_mut();
        txn.apply_update(update)
            .map_err(|e| CoreEngineError::ApplyFailed(format!("Invalid snapshot: {e}")))?;
        if txn.store().pending_update().is_some() || txn.store().pending_ds().is_some() {
            return Err(CoreEngineError::ApplyFailed(
                "Snapshot has unresolved Yrs dependencies".into(),
            ));
        }
        Ok(())
    }
}

fn validate_utf16_offset(text: &str, offset: u32) -> Result<usize, CoreEngineError> {
    let mut position = 0usize;
    let offset = offset as usize;
    for (byte, character) in text.char_indices() {
        if position == offset {
            return Ok(byte);
        }
        position += character.len_utf16();
        if position > offset {
            break;
        }
    }
    if position == offset {
        return Ok(text.len());
    }
    Err(CoreEngineError::InvalidArgument(format!(
        "Offset {offset} is outside the text or splits a UTF-16 surrogate pair"
    )))
}
