use crate::awareness::CoreAwareness;
use crate::document::CoreDocument;
use crate::error::{
    CoreEngineError, CoreEngineErrorCode, catch_ffi, copy_c_string, get_last_error,
};
use std::ffi::CStr;
use std::os::raw::c_char;

pub const CORE_ENGINE_ABI_VERSION: u32 = 0x00010000;

#[repr(C)]
pub struct CoreEngineByteBuffer {
    pub data: *mut u8,
    pub length: usize,
    pub capacity: usize,
}

impl CoreEngineByteBuffer {
    pub const fn empty() -> Self {
        Self {
            data: std::ptr::null_mut(),
            length: 0,
            capacity: 0,
        }
    }
}

#[repr(C)]
pub struct CoreEngineStringBuffer {
    pub data: *mut c_char,
    pub length: usize,
    pub capacity: usize,
}

impl CoreEngineStringBuffer {
    pub const fn empty() -> Self {
        Self {
            data: std::ptr::null_mut(),
            length: 0,
            capacity: 0,
        }
    }
}

pub enum CoreEngineDocumentHandle {}
pub enum CoreEngineAwarenessHandle {}

fn to_c_error(result: Result<(), CoreEngineErrorCode>) -> CoreEngineErrorCode {
    match result {
        Ok(()) => CoreEngineErrorCode::Ok,
        Err(e) => e,
    }
}

unsafe fn parse_c_str_optional(
    ptr: *const c_char,
    default_str: &str,
) -> Result<&str, CoreEngineError> {
    if ptr.is_null() {
        return Ok(default_str);
    }
    // SAFETY: ptr checked non-null.
    let cstr = unsafe { CStr::from_ptr(ptr) };
    cstr.to_str().map_err(CoreEngineError::from)
}

unsafe fn parse_c_str_required<'a>(
    ptr: *const c_char,
    len: usize,
    arg_name: &'static str,
) -> Result<&'a str, CoreEngineError> {
    if ptr.is_null() {
        return Err(CoreEngineError::NullPointer(arg_name));
    }
    // SAFETY: ptr is non-null and valid for len bytes.
    let slice = unsafe { std::slice::from_raw_parts(ptr as *const u8, len) };
    std::str::from_utf8(slice).map_err(CoreEngineError::from)
}

fn write_byte_buffer(
    mut vec: Vec<u8>,
    out_ptr: *mut CoreEngineByteBuffer,
) -> Result<(), CoreEngineError> {
    if out_ptr.is_null() {
        return Err(CoreEngineError::NullPointer("output byte buffer pointer"));
    }
    vec.shrink_to_fit();
    let length = vec.len();
    let capacity = vec.capacity();
    let data = vec.as_mut_ptr();
    std::mem::forget(vec);

    // SAFETY: out_ptr checked non-null.
    unsafe {
        *out_ptr = CoreEngineByteBuffer {
            data,
            length,
            capacity,
        };
    }
    Ok(())
}

fn write_string_buffer(
    string: String,
    out_ptr: *mut CoreEngineStringBuffer,
) -> Result<(), CoreEngineError> {
    if out_ptr.is_null() {
        return Err(CoreEngineError::NullPointer("output string buffer pointer"));
    }
    let mut bytes = string.into_bytes();
    let length = bytes.len();
    bytes.push(0); // Null terminator for C compatibility
    bytes.shrink_to_fit();
    let capacity = bytes.capacity();
    let data = bytes.as_mut_ptr() as *mut c_char;
    std::mem::forget(bytes);

    // SAFETY: out_ptr checked non-null.
    unsafe {
        *out_ptr = CoreEngineStringBuffer {
            data,
            length,
            capacity,
        };
    }
    Ok(())
}

#[unsafe(no_mangle)]
pub extern "C" fn core_engine_abi_version() -> u32 {
    CORE_ENGINE_ABI_VERSION
}

#[unsafe(no_mangle)]
pub extern "C" fn core_engine_error_string(code: CoreEngineErrorCode) -> *const c_char {
    match code {
        CoreEngineErrorCode::Ok => c"Success".as_ptr(),
        CoreEngineErrorCode::NullPointer => c"Null pointer argument".as_ptr(),
        CoreEngineErrorCode::InvalidHandle => c"Invalid or corrupted handle".as_ptr(),
        CoreEngineErrorCode::InvalidUtf8 => c"Invalid UTF-8 string encoding".as_ptr(),
        CoreEngineErrorCode::DecodeFailed => c"Binary decode failed".as_ptr(),
        CoreEngineErrorCode::ApplyFailed => c"CRDT update application failed".as_ptr(),
        CoreEngineErrorCode::Panic => c"Rust panic intercepted".as_ptr(),
        CoreEngineErrorCode::BufferTooSmall => c"Destination buffer too small".as_ptr(),
        CoreEngineErrorCode::InvalidArgument => c"Invalid argument".as_ptr(),
        CoreEngineErrorCode::Unknown => c"Unknown error".as_ptr(),
    }
}

/// # Safety
/// If `out_buf` is non-null, it must point to writable memory of `buf_len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_last_error_message(
    out_buf: *mut c_char,
    buf_len: usize,
) -> usize {
    let msg = get_last_error();
    unsafe { copy_c_string(&msg, out_buf, buf_len) }
}

/// # Safety
/// `buf` must be a valid pointer to CoreEngineByteBuffer or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_byte_buffer_free(buf: *mut CoreEngineByteBuffer) {
    if buf.is_null() {
        return;
    }
    let b = unsafe { &mut *buf };
    if !b.data.is_null() && b.capacity > 0 {
        unsafe {
            let _ = Vec::from_raw_parts(b.data, b.length, b.capacity);
        }
        b.data = std::ptr::null_mut();
        b.length = 0;
        b.capacity = 0;
    }
}

/// # Safety
/// `buf` must be a valid pointer to CoreEngineStringBuffer or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_string_buffer_free(buf: *mut CoreEngineStringBuffer) {
    if buf.is_null() {
        return;
    }
    let b = unsafe { &mut *buf };
    if !b.data.is_null() && b.capacity > 0 {
        unsafe {
            let _ = Vec::from_raw_parts(b.data as *mut u8, b.length + 1, b.capacity);
        }
        b.data = std::ptr::null_mut();
        b.length = 0;
        b.capacity = 0;
    }
}

/// # Safety
/// `out_handle` must point to writable memory for a pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_create(
    client_id: u64,
    out_handle: *mut *mut CoreEngineDocumentHandle,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_handle.is_null() {
            return Err(CoreEngineError::NullPointer("out_handle"));
        }
        let doc = Box::new(CoreDocument::new(if client_id == 0 {
            None
        } else {
            Some(client_id)
        }));
        let raw = Box::into_raw(doc) as *mut CoreEngineDocumentHandle;
        unsafe { *out_handle = raw };
        Ok(())
    }))
}

/// # Safety
/// `handle` must be a pointer returned from `core_engine_document_create` or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_destroy(
    handle: *mut CoreEngineDocumentHandle,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if handle.is_null() {
            return Ok(());
        }
        unsafe {
            let _ = Box::from_raw(handle as *mut CoreDocument);
        }
        Ok(())
    }))
}

/// # Safety
/// `handle` and `out_id` must be valid, non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_client_id(
    handle: *const CoreEngineDocumentHandle,
    out_id: *mut u64,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_id.is_null() {
            return Err(CoreEngineError::NullPointer("out_id"));
        }
        let doc = unsafe { CoreDocument::validate(handle as *const CoreDocument)? };
        let cid = doc.client_id();
        unsafe { *out_id = cid };
        Ok(())
    }))
}

/// # Safety
/// `handle` and `chunk` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_insert_text(
    handle: *mut CoreEngineDocumentHandle,
    branch: *const c_char,
    index: u32,
    chunk: *const c_char,
    chunk_len: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate_mut(handle as *mut CoreDocument)? };
        let branch_name = unsafe { parse_c_str_optional(branch, "default")? };
        let text_chunk = unsafe { parse_c_str_required(chunk, chunk_len, "text chunk")? };
        doc.insert_text(branch_name, index, text_chunk)
    }))
}

/// # Safety
/// `handle` must be a valid, active pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_delete_text(
    handle: *mut CoreEngineDocumentHandle,
    branch: *const c_char,
    index: u32,
    len: u32,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate_mut(handle as *mut CoreDocument)? };
        let branch_name = unsafe { parse_c_str_optional(branch, "default")? };
        doc.delete_text(branch_name, index, len)
    }))
}

/// # Safety
/// `handle` must be active, `branch` must be null or a valid C string, and
/// `inserted` must be valid for `inserted_len` bytes (null allowed for length zero).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_apply_local_edit(
    handle: *mut CoreEngineDocumentHandle,
    branch: *const c_char,
    index: u32,
    removed: u32,
    inserted: *const c_char,
    inserted_len: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        // SAFETY: The caller provides the document handle and valid input buffers.
        let doc = unsafe { CoreDocument::validate_mut(handle.cast())? };
        let name = unsafe { parse_c_str_optional(branch, "default")? };
        let text = if inserted_len == 0 {
            ""
        } else {
            unsafe { parse_c_str_required(inserted, inserted_len, "inserted text")? }
        };
        doc.apply_local_edit(name, index, removed, text)
    }))
}

#[repr(C)]
pub struct CoreEngineTextEdit {
    pub index: u32,
    pub removed: u32,
    pub inserted: *const c_char,
    pub inserted_len: usize,
}

/// # Safety
/// The handle must be active. The branch must be null or a valid C string.
/// For a nonzero count, edits must point to that many readable entries with
/// readable inserted buffers of the declared lengths.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_apply_local_edits(
    handle: *mut CoreEngineDocumentHandle,
    branch: *const c_char,
    edits: *const CoreEngineTextEdit,
    count: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate_mut(handle.cast())? };
        let name = unsafe { parse_c_str_optional(branch, "default")? };
        if count == 0 {
            return Ok(());
        }
        if edits.is_null() || count > isize::MAX as usize / size_of::<CoreEngineTextEdit>() {
            return Err(CoreEngineError::InvalidArgument(
                "Invalid edit array".into(),
            ));
        }
        let mut input = Vec::with_capacity(count);
        // SAFETY: The caller supplies an array and buffers valid for this call.
        for edit in unsafe { std::slice::from_raw_parts(edits, count) } {
            let inserted = if edit.inserted_len == 0 {
                ""
            } else {
                unsafe { parse_c_str_required(edit.inserted, edit.inserted_len, "inserted text")? }
            };
            input.push((edit.index, edit.removed, inserted));
        }
        doc.apply_local_edits(name, &input)
    }))
}

/// # Safety
/// `handle` must be active, `branch` must be null or a valid C string, and
/// `out_changed` must point to writable memory.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_local_history_step(
    handle: *mut CoreEngineDocumentHandle,
    branch: *const c_char,
    redo: u8,
    out_changed: *mut u8,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_changed.is_null() {
            return Err(CoreEngineError::NullPointer("out_changed"));
        }
        if redo > 1 {
            return Err(CoreEngineError::InvalidArgument(
                "Invalid redo flag".to_string(),
            ));
        }
        // SAFETY: The caller provides the document handle and valid input/output pointers.
        let doc = unsafe { CoreDocument::validate_mut(handle.cast())? };
        let name = unsafe { parse_c_str_optional(branch, "default")? };
        unsafe { *out_changed = u8::from(doc.local_history_step(name, redo != 0)) };
        Ok(())
    }))
}

/// # Safety
/// `handle` must be active, `branch` must be null or a valid C string, and
/// `out_anchor` must point to writable memory for a byte buffer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_create_text_anchor(
    handle: *const CoreEngineDocumentHandle,
    branch: *const c_char,
    index: u32,
    associate_before: u8,
    out_anchor: *mut CoreEngineByteBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if associate_before > 1 {
            return Err(CoreEngineError::InvalidArgument(
                "Invalid text anchor association".to_string(),
            ));
        }
        // SAFETY: The caller provides the document handle and valid input/output pointers.
        let doc = unsafe { CoreDocument::validate(handle.cast())? };
        let name = unsafe { parse_c_str_optional(branch, "default")? };
        write_byte_buffer(
            doc.create_text_anchor(name, index, associate_before != 0)?,
            out_anchor,
        )
    }))
}

/// # Safety
/// `handle` must be active, `branch` must be null or a valid C string, `anchor`
/// valid for `anchor_len` bytes, and both output pointers writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_resolve_text_anchor(
    handle: *const CoreEngineDocumentHandle,
    branch: *const c_char,
    anchor: *const u8,
    anchor_len: usize,
    out_index: *mut u32,
    out_resolved: *mut u8,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if anchor.is_null() || out_index.is_null() || out_resolved.is_null() {
            return Err(CoreEngineError::NullPointer("text anchor input or output"));
        }
        // SAFETY: The caller provides the document handle and valid input/output buffers.
        let doc = unsafe { CoreDocument::validate(handle.cast())? };
        let name = unsafe { parse_c_str_optional(branch, "default")? };
        let bytes = unsafe { std::slice::from_raw_parts(anchor, anchor_len) };
        let result = doc.resolve_text_anchor(name, bytes)?;
        unsafe {
            *out_index = result.unwrap_or(0);
            *out_resolved = u8::from(result.is_some());
        }
        Ok(())
    }))
}

/// # Safety
/// `handle` and `out_str` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_get_text(
    handle: *const CoreEngineDocumentHandle,
    branch: *const c_char,
    out_str: *mut CoreEngineStringBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate(handle as *const CoreDocument)? };
        let branch_name = unsafe { parse_c_str_optional(branch, "default")? };
        let content = doc.get_text(branch_name);
        write_string_buffer(content, out_str)
    }))
}

/// # Safety
/// `handle` and `out_len` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_get_text_length(
    handle: *const CoreEngineDocumentHandle,
    branch: *const c_char,
    out_len: *mut u32,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_len.is_null() {
            return Err(CoreEngineError::NullPointer("out_len"));
        }
        let doc = unsafe { CoreDocument::validate(handle as *const CoreDocument)? };
        let branch_name = unsafe { parse_c_str_optional(branch, "default")? };
        let len = doc.get_text_length(branch_name);
        unsafe { *out_len = len };
        Ok(())
    }))
}

/// # Safety
/// `handle` and `out_buf` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_state_vector(
    handle: *const CoreEngineDocumentHandle,
    out_buf: *mut CoreEngineByteBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate(handle as *const CoreDocument)? };
        let sv = doc.state_vector_v1();
        write_byte_buffer(sv, out_buf)
    }))
}

/// # Safety
/// `handle` and `out_buf` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_encode_update(
    handle: *const CoreEngineDocumentHandle,
    state_vector_data: *const u8,
    state_vector_len: usize,
    out_buf: *mut CoreEngineByteBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let doc = unsafe { CoreDocument::validate(handle as *const CoreDocument)? };
        let sv_opt = if !state_vector_data.is_null() && state_vector_len > 0 {
            Some(unsafe { std::slice::from_raw_parts(state_vector_data, state_vector_len) })
        } else {
            None
        };
        let update = doc.encode_update_v1(sv_opt)?;
        write_byte_buffer(update, out_buf)
    }))
}

/// # Safety
/// `handle` and `update_data` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_document_apply_update(
    handle: *mut CoreEngineDocumentHandle,
    update_data: *const u8,
    update_len: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if update_data.is_null() {
            return Err(CoreEngineError::NullPointer("update_data"));
        }
        let doc = unsafe { CoreDocument::validate_mut(handle as *mut CoreDocument)? };
        let slice = unsafe { std::slice::from_raw_parts(update_data, update_len) };
        doc.apply_update_v1(slice)
    }))
}

/// # Safety
/// `data` must reference `length` readable bytes for the duration of the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_validate_snapshot(
    data: *const u8,
    length: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if data.is_null() {
            return Err(CoreEngineError::NullPointer("data"));
        }
        CoreDocument::validate_snapshot(unsafe { std::slice::from_raw_parts(data, length) })
    }))
}

/// # Safety
/// `doc_handle` and `out_handle` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_create(
    doc_handle: *const CoreEngineDocumentHandle,
    out_handle: *mut *mut CoreEngineAwarenessHandle,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_handle.is_null() {
            return Err(CoreEngineError::NullPointer("out_handle"));
        }
        let doc = unsafe { CoreDocument::validate(doc_handle as *const CoreDocument)? };
        let awareness = Box::new(CoreAwareness::new(doc));
        let raw = Box::into_raw(awareness) as *mut CoreEngineAwarenessHandle;
        unsafe { *out_handle = raw };
        Ok(())
    }))
}

/// # Safety
/// `handle` must be a valid pointer returned from `core_engine_awareness_create` or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_destroy(
    handle: *mut CoreEngineAwarenessHandle,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if handle.is_null() {
            return Ok(());
        }
        unsafe {
            let _ = Box::from_raw(handle as *mut CoreAwareness);
        }
        Ok(())
    }))
}

/// # Safety
/// `handle` and `out_id` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_client_id(
    handle: *const CoreEngineAwarenessHandle,
    out_id: *mut u64,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if out_id.is_null() {
            return Err(CoreEngineError::NullPointer("out_id"));
        }
        let awareness = unsafe { CoreAwareness::validate(handle as *const CoreAwareness)? };
        let cid = awareness.client_id();
        unsafe { *out_id = cid };
        Ok(())
    }))
}

/// # Safety
/// `handle` and `json_str` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_set_local_state(
    handle: *mut CoreEngineAwarenessHandle,
    json_str: *const c_char,
    json_len: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let awareness = unsafe { CoreAwareness::validate_mut(handle as *mut CoreAwareness)? };
        let state = unsafe { parse_c_str_required(json_str, json_len, "json presence state")? };
        awareness.set_local_state(state)
    }))
}

/// # Safety
/// `handle` and `out_str` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_get_local_state(
    handle: *const CoreEngineAwarenessHandle,
    out_str: *mut CoreEngineStringBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let awareness = unsafe { CoreAwareness::validate(handle as *const CoreAwareness)? };
        let state = awareness.get_local_state().unwrap_or_default();
        write_string_buffer(state, out_str)
    }))
}

/// # Safety
/// `handle` and `out_str` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_get_state_for_client(
    handle: *const CoreEngineAwarenessHandle,
    client_id: u64,
    out_str: *mut CoreEngineStringBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let awareness = unsafe { CoreAwareness::validate(handle as *const CoreAwareness)? };
        let state = awareness.state_for_client(client_id).unwrap_or_default();
        write_string_buffer(state, out_str)
    }))
}

/// # Safety
/// `handle` and `out_buf` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_encode_update(
    handle: *const CoreEngineAwarenessHandle,
    out_buf: *mut CoreEngineByteBuffer,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        let awareness = unsafe { CoreAwareness::validate(handle as *const CoreAwareness)? };
        let update = awareness.encode_update()?;
        write_byte_buffer(update, out_buf)
    }))
}

/// # Safety
/// `handle` and `update_data` must be valid non-null pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn core_engine_awareness_apply_update(
    handle: *mut CoreEngineAwarenessHandle,
    update_data: *const u8,
    update_len: usize,
) -> CoreEngineErrorCode {
    to_c_error(catch_ffi(|| {
        if update_data.is_null() {
            return Err(CoreEngineError::NullPointer("update_data"));
        }
        let awareness = unsafe { CoreAwareness::validate_mut(handle as *mut CoreAwareness)? };
        let slice = unsafe { std::slice::from_raw_parts(update_data, update_len) };
        awareness.apply_update(slice)
    }))
}
