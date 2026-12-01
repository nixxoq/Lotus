use std::cell::RefCell;
use std::ffi::CString;
use std::os::raw::c_char;
use thiserror::Error;

/// ABI-stable numeric status codes returned across the C FFI boundary.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LotusCoreErrorCode {
    Ok = 0,
    NullPointer = 1,
    InvalidHandle = 2,
    InvalidUtf8 = 3,
    DecodeFailed = 4,
    ApplyFailed = 5,
    Panic = 6,
    BufferTooSmall = 7,
    InvalidArgument = 8,
    Unknown = 99,
}

#[derive(Error, Debug)]
pub enum LotusCoreError {
    #[error("Null pointer argument: {0}")]
    NullPointer(&'static str),

    #[error("Invalid or corrupted handle: {0}")]
    InvalidHandle(&'static str),

    #[error("Invalid UTF-8 string: {0}")]
    InvalidUtf8(#[from] std::str::Utf8Error),

    #[error("Failed to decode Yrs binary data: {0}")]
    DecodeFailed(String),

    #[error("Failed to apply Yrs update: {0}")]
    ApplyFailed(String),

    #[error("Invalid argument: {0}")]
    InvalidArgument(String),

    #[error("Internal panic caught: {0}")]
    Panic(String),
}

impl LotusCoreError {
    pub const fn error_code(&self) -> LotusCoreErrorCode {
        match self {
            Self::NullPointer(_) => LotusCoreErrorCode::NullPointer,
            Self::InvalidHandle(_) => LotusCoreErrorCode::InvalidHandle,
            Self::InvalidUtf8(_) => LotusCoreErrorCode::InvalidUtf8,
            Self::DecodeFailed(_) => LotusCoreErrorCode::DecodeFailed,
            Self::ApplyFailed(_) => LotusCoreErrorCode::ApplyFailed,
            Self::InvalidArgument(_) => LotusCoreErrorCode::InvalidArgument,
            Self::Panic(_) => LotusCoreErrorCode::Panic,
        }
    }
}

thread_local! {
    static LAST_ERROR_MESSAGE: RefCell<String> = const { RefCell::new(String::new()) };
}

pub fn set_last_error(msg: impl Into<String>) {
    LAST_ERROR_MESSAGE.with(|cell| {
        *cell.borrow_mut() = msg.into();
    });
}

pub fn clear_last_error() {
    LAST_ERROR_MESSAGE.with(|cell| {
        cell.borrow_mut().clear();
    });
}

pub fn get_last_error() -> String {
    LAST_ERROR_MESSAGE.with(|cell| cell.borrow().clone())
}

/// Executes an FFI closure, intercepting panics and translating errors to ABI codes.
pub fn catch_ffi<F, T>(f: F) -> Result<T, LotusCoreErrorCode>
where
    F: FnOnce() -> Result<T, LotusCoreError>,
{
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)) {
        Ok(Ok(val)) => {
            clear_last_error();
            Ok(val)
        }
        Ok(Err(err)) => {
            set_last_error(err.to_string());
            Err(err.error_code())
        }
        Err(panic_payload) => {
            let msg = if let Some(s) = panic_payload.downcast_ref::<&str>() {
                (*s).to_string()
            } else if let Some(s) = panic_payload.downcast_ref::<String>() {
                s.clone()
            } else {
                "Unknown panic payload".to_string()
            };
            set_last_error(format!("Rust panic caught at FFI boundary: {msg}"));
            Err(LotusCoreErrorCode::Panic)
        }
    }
}

pub const fn error_code_to_str(code: LotusCoreErrorCode) -> &'static str {
    match code {
        LotusCoreErrorCode::Ok => "Success",
        LotusCoreErrorCode::NullPointer => "Null pointer argument",
        LotusCoreErrorCode::InvalidHandle => "Invalid or corrupted handle",
        LotusCoreErrorCode::InvalidUtf8 => "Invalid UTF-8 string encoding",
        LotusCoreErrorCode::DecodeFailed => "Binary decode failed",
        LotusCoreErrorCode::ApplyFailed => "CRDT update application failed",
        LotusCoreErrorCode::Panic => "Rust panic intercepted",
        LotusCoreErrorCode::BufferTooSmall => "Destination buffer too small",
        LotusCoreErrorCode::InvalidArgument => "Invalid argument",
        LotusCoreErrorCode::Unknown => "Unknown error",
    }
}

/// Copies a string slice into a caller-supplied C buffer.
///
/// # Safety
/// If `out_buf` is non-null, it must point to writable memory of at least `buf_len` bytes.
pub unsafe fn copy_c_string(src: &str, out_buf: *mut c_char, buf_len: usize) -> usize {
    if out_buf.is_null() || buf_len == 0 {
        return src.len() + 1;
    }
    let cstr = match CString::new(src) {
        Ok(s) => s,
        Err(_) => CString::new("Error string contained internal null").unwrap_or_default(),
    };
    let bytes = cstr.as_bytes_with_nul();
    let to_copy = std::cmp::min(bytes.len(), buf_len);
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr() as *const c_char, out_buf, to_copy);
        if to_copy > 0 && to_copy < bytes.len() {
            *out_buf.add(to_copy - 1) = 0;
        }
    }
    bytes.len()
}
