//! The C interface in `rmgk_replays.h`: `.rmgr` match replays, read with the
//! `rmgr` library, and where their matches are in a `.krec` recording.

mod locate;
mod summary;

use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

pub use locate::{Krec, Link};
pub use summary::{header_json, input_sequences, summarize};

/// A panic must not unwind into C++: it gives `None` instead.
fn guard<T>(work: impl FnOnce() -> Option<T>) -> Option<T> {
    catch_unwind(AssertUnwindSafe(work)).ok().flatten()
}

fn to_c(value: Option<serde_json::Value>) -> *mut c_char {
    value
        .and_then(|value| CString::new(value.to_string()).ok())
        .map_or(std::ptr::null_mut(), CString::into_raw)
}

/// # Safety
/// `data` must point to `len` readable bytes, or be null with `len` 0.
unsafe fn bytes<'a>(data: *const u8, len: usize) -> &'a [u8] {
    if data.is_null() || len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(data, len)
    }
}

/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_header(data: *const u8, len: usize) -> *mut c_char {
    let data = bytes(data, len);
    to_c(guard(|| header_json(data)))
}

/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_summary(data: *const u8, len: usize) -> *mut c_char {
    let data = bytes(data, len);
    to_c(guard(|| {
        let replay = rmgr::parse_replay(data).ok()?;
        serde_json::to_value(summarize(&replay)).ok()
    }))
}

/// # Safety
/// `records` must point to `count * width` readable bytes and `names` to
/// `names_len`.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_krec_new(
    records: *const u8,
    count: usize,
    width: usize,
    names: *const u8,
    names_len: usize,
) -> *mut Krec {
    let Some(len) = count.checked_mul(width) else {
        return std::ptr::null_mut();
    };
    let records = bytes(records, len);
    let names = bytes(names, names_len);
    guard(|| Krec::new(records, width, &String::from_utf8_lossy(names)))
        .map_or(std::ptr::null_mut(), |krec| Box::into_raw(Box::new(krec)))
}

/// # Safety
/// `krec` must come from `rmgk_replays_krec_new` and not have been freed.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_krec_free(krec: *mut Krec) {
    if !krec.is_null() {
        drop(Box::from_raw(krec));
    }
}

/// # Safety
/// `krec` must be a live handle (or null) and `data` point to `len` readable
/// bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_locate(
    krec: *const Krec,
    data: *const u8,
    len: usize,
    estimate: i64,
) -> *mut c_char {
    let Some(krec) = krec.as_ref() else {
        return std::ptr::null_mut();
    };
    let data = bytes(data, len);
    to_c(guard(|| {
        let replay = rmgr::parse_replay(data).ok()?;
        let link = krec.locate(&replay, estimate);
        Some(serde_json::json!({ "summary": summarize(&replay), "link": link }))
    }))
}

/// # Safety
/// `string` must come from this library and not have been freed.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_string_free(string: *mut c_char) {
    if !string.is_null() {
        drop(CString::from_raw(string));
    }
}
