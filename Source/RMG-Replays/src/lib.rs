//! The C interface in `rmgk_replays.h`: `.rmgr` match replays, read with the
//! `rmgr` library, and where their matches are in a `.krec` recording.

mod locate;
mod playback;
mod summary;

use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

pub use locate::{Krec, Link};
pub use playback::playback_json;
pub use summary::{begins_with, error_json, header_json, input_sequences, summarize};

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
    to_c(guard(|| Some(header_json(data))))
}

/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_summary(data: *const u8, len: usize) -> *mut c_char {
    let data = bytes(data, len);
    to_c(guard(|| match rmgr::parse_replay(data) {
        Ok(replay) => serde_json::to_value(summarize(&replay)).ok(),
        Err(error) => Some(error_json(&error)),
    }))
}

/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_playback(data: *const u8, len: usize) -> *mut c_char {
    let data = bytes(data, len);
    to_c(guard(|| Some(playback_json(data))))
}

/// 1 when every human player's inputs in the `.rmgr` file `shorter` are those
/// `longer` starts with, and there are enough of them to mean something.
///
/// # Safety
/// Each pointer must have its length of readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_begins_with(
    longer: *const u8,
    longer_len: usize,
    shorter: *const u8,
    shorter_len: usize,
) -> i32 {
    let (longer, shorter) = (bytes(longer, longer_len), bytes(shorter, shorter_len));
    guard(|| {
        let longer = rmgr::parse_replay(longer).ok()?;
        let shorter = rmgr::parse_replay(shorter).ok()?;
        Some(begins_with(&longer, &shorter))
    })
    .map_or(0, i32::from)
}

/// # Safety
/// `records` must point to `count * width` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rmgk_replays_krec_new(
    records: *const u8,
    count: usize,
    width: usize,
) -> *mut Krec {
    let Some(len) = count.checked_mul(width) else {
        return std::ptr::null_mut();
    };
    let records = bytes(records, len);
    guard(|| Krec::new(records, width))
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
) -> *mut c_char {
    let Some(krec) = krec.as_ref() else {
        return std::ptr::null_mut();
    };
    let data = bytes(data, len);
    to_c(guard(|| {
        let replay = rmgr::parse_replay(data).ok()?;
        let link = krec.locate(&replay);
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
