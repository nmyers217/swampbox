#![allow(unsafe_code)]

//! Thin `dlopen` gzip decompressor over system `libz.so.1`.
//!
//! Replaces `flate2` + `miniz_oxide` + `crc32fast` + `adler2` + `simd-adler32` with ~100 lines
//! of FFI and zero extra `ldd` or build-time dependencies.

use std::ffi::{CStr, c_char, c_int, c_uint, c_ulong, c_void};
use std::mem::{self, size_of};
use std::ptr;
use std::sync::OnceLock;

const Z_OK: c_int = 0;
const Z_STREAM_END: c_int = 1;
const Z_NO_FLUSH: c_int = 0;
const Z_BUF_ERROR: c_int = -5;
const GZIP_WINDOW_BITS: c_int = 15 + 32; // auto-detect gzip / zlib header
const ZLIB_ABI_VERSION: &CStr = c"1.2.11";

#[repr(C)]
struct ZStream {
    next_in: *const u8,
    avail_in: c_uint,
    total_in: c_ulong,
    next_out: *mut u8,
    avail_out: c_uint,
    total_out: c_ulong,
    msg: *const c_char,
    state: *mut c_void,
    zalloc: *const c_void,
    zfree: *const c_void,
    opaque: *mut c_void,
    data_type: c_int,
    adler: c_ulong,
    reserved: c_ulong,
}

type FnInflateInit2 = unsafe extern "C" fn(*mut ZStream, c_int, *const c_char, c_int) -> c_int;
type FnInflate = unsafe extern "C" fn(*mut ZStream, c_int) -> c_int;
type FnInflateReset = unsafe extern "C" fn(*mut ZStream) -> c_int;
type FnInflateEnd = unsafe extern "C" fn(*mut ZStream) -> c_int;

#[cfg(test)]
type FnDeflateInit2 = unsafe extern "C" fn(
    *mut ZStream,
    c_int,
    c_int,
    c_int,
    c_int,
    c_int,
    *const c_char,
    c_int,
) -> c_int;
#[cfg(test)]
type FnDeflate = unsafe extern "C" fn(*mut ZStream, c_int) -> c_int;
#[cfg(test)]
type FnDeflateEnd = unsafe extern "C" fn(*mut ZStream) -> c_int;

struct ZlibApi {
    inflate_init2: FnInflateInit2,
    inflate: FnInflate,
    inflate_reset: FnInflateReset,
    inflate_end: FnInflateEnd,
    #[cfg(test)]
    deflate_init2: FnDeflateInit2,
    #[cfg(test)]
    deflate: FnDeflate,
    #[cfg(test)]
    deflate_end: FnDeflateEnd,
}

static ZLIB_API: OnceLock<Result<ZlibApi, String>> = OnceLock::new();

fn load_zlib() -> Result<&'static ZlibApi, String> {
    let res = ZLIB_API.get_or_init(|| {
        unsafe fn sym<T: Copy>(handle: *mut c_void, name: &CStr) -> Result<T, String> {
            let ptr = unsafe { libc::dlsym(handle, name.as_ptr()) };
            if ptr.is_null() {
                return Err(format!("libz missing symbol {}", name.to_string_lossy()));
            }
            Ok(unsafe { mem::transmute_copy(&ptr) })
        }

        let handle = unsafe {
            let mut h = libc::dlopen(c"libz.so.1".as_ptr(), libc::RTLD_LAZY | libc::RTLD_LOCAL);
            if h.is_null() {
                h = libc::dlopen(c"libz.so".as_ptr(), libc::RTLD_LAZY | libc::RTLD_LOCAL);
            }
            h
        };
        if handle.is_null() {
            return Err("libz.so.1 not found (install zlib)".into());
        }

        unsafe {
            Ok(ZlibApi {
                inflate_init2: sym(handle, c"inflateInit2_")?,
                inflate: sym(handle, c"inflate")?,
                inflate_reset: sym(handle, c"inflateReset")?,
                inflate_end: sym(handle, c"inflateEnd")?,
                #[cfg(test)]
                deflate_init2: sym(handle, c"deflateInit2_")?,
                #[cfg(test)]
                deflate: sym(handle, c"deflate")?,
                #[cfg(test)]
                deflate_end: sym(handle, c"deflateEnd")?,
            })
        }
    });
    res.as_ref().map_err(Clone::clone)
}

#[derive(Debug)]
pub(crate) enum GunzipError {
    LimitExceeded,
    Corrupt(String),
}

struct InflateGuard<'a> {
    api: &'a ZlibApi,
    strm: ZStream,
}

impl Drop for InflateGuard<'_> {
    fn drop(&mut self) {
        unsafe {
            let _ = (self.api.inflate_end)(&raw mut self.strm);
        }
    }
}

/// Decompress gzip (or multi-member gzip) bytes, aborting early if output exceeds `max_bytes`.
pub(crate) fn gunzip(raw: &[u8], max_bytes: Option<usize>) -> Result<Vec<u8>, GunzipError> {
    if raw.is_empty() {
        return Ok(Vec::new());
    }
    let api = load_zlib().map_err(GunzipError::Corrupt)?;
    let strm = ZStream {
        next_in: raw.as_ptr(),
        avail_in: c_uint::try_from(raw.len())
            .map_err(|_| GunzipError::Corrupt("gzip input exceeds 4 GiB".into()))?,
        total_in: 0,
        next_out: ptr::null_mut(),
        avail_out: 0,
        total_out: 0,
        msg: ptr::null(),
        state: ptr::null_mut(),
        zalloc: ptr::null(),
        zfree: ptr::null(),
        opaque: ptr::null_mut(),
        data_type: 0,
        adler: 0,
        reserved: 0,
    };

    let mut guard = InflateGuard { api, strm };
    let init_rc = unsafe {
        (api.inflate_init2)(
            &raw mut guard.strm,
            GZIP_WINDOW_BITS,
            ZLIB_ABI_VERSION.as_ptr(),
            c_int::try_from(size_of::<ZStream>()).unwrap_or(112),
        )
    };
    if init_rc != Z_OK {
        return Err(GunzipError::Corrupt(format!(
            "zlib inflateInit2 failed: {init_rc}"
        )));
    }

    let mut out = Vec::with_capacity(raw.len().saturating_mul(2).min(64 * 1024));
    let mut chunk = [0u8; 16 * 1024];

    loop {
        guard.strm.next_out = chunk.as_mut_ptr();
        guard.strm.avail_out = c_uint::try_from(chunk.len()).unwrap_or(16 * 1024);

        let rc = unsafe { (api.inflate)(&raw mut guard.strm, Z_NO_FLUSH) };
        let produced = chunk.len() - guard.strm.avail_out as usize;
        if produced > 0 {
            if let Some(lim) = max_bytes
                && out.len().saturating_add(produced) > lim
            {
                return Err(GunzipError::LimitExceeded);
            }
            out.extend_from_slice(&chunk[..produced]);
        }

        match rc {
            Z_OK => {}
            Z_STREAM_END => {
                if guard.strm.avail_in == 0 {
                    return Ok(out);
                }
                // Handle concatenated multi-member gzip streams.
                let reset_rc = unsafe { (api.inflate_reset)(&raw mut guard.strm) };
                if reset_rc != Z_OK {
                    return Err(GunzipError::Corrupt(format!(
                        "zlib inflateReset failed: {reset_rc}"
                    )));
                }
            }
            Z_BUF_ERROR if guard.strm.avail_in == 0 => {
                return Err(GunzipError::Corrupt("truncated gzip stream".into()));
            }
            other => {
                return Err(GunzipError::Corrupt(format!("zlib inflate error: {other}")));
            }
        }
    }
}

#[cfg(test)]
pub(crate) fn gzip_compress(raw: &[u8]) -> Vec<u8> {
    const Z_FINISH: c_int = 4;
    const Z_DEFLATED: c_int = 8;
    const GZIP_ENCODE_WINDOW_BITS: c_int = 15 + 16;

    let api = load_zlib().expect("libz should load");
    let mut strm = ZStream {
        next_in: raw.as_ptr(),
        avail_in: c_uint::try_from(raw.len()).expect("input fits u32"),
        total_in: 0,
        next_out: ptr::null_mut(),
        avail_out: 0,
        total_out: 0,
        msg: ptr::null(),
        state: ptr::null_mut(),
        zalloc: ptr::null(),
        zfree: ptr::null(),
        opaque: ptr::null_mut(),
        data_type: 0,
        adler: 0,
        reserved: 0,
    };
    let rc = unsafe {
        (api.deflate_init2)(
            &raw mut strm,
            6,
            Z_DEFLATED,
            GZIP_ENCODE_WINDOW_BITS,
            8,
            0,
            ZLIB_ABI_VERSION.as_ptr(),
            c_int::try_from(size_of::<ZStream>()).unwrap_or(112),
        )
    };
    assert_eq!(rc, Z_OK, "deflateInit2 failed");

    let mut out = Vec::new();
    let mut chunk = [0u8; 4096];
    loop {
        strm.next_out = chunk.as_mut_ptr();
        strm.avail_out = c_uint::try_from(chunk.len()).unwrap_or(4096);
        let rc = unsafe { (api.deflate)(&raw mut strm, Z_FINISH) };
        let produced = chunk.len() - strm.avail_out as usize;
        out.extend_from_slice(&chunk[..produced]);
        if rc == Z_STREAM_END {
            break;
        }
        assert_eq!(rc, Z_OK, "deflate failed: {rc}");
    }
    unsafe {
        let _ = (api.deflate_end)(&raw mut strm);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gzip_roundtrip_and_limit_enforcement() {
        let payload = b"swampbox native zlib test payload ".repeat(128);
        let gz = gzip_compress(&payload);
        assert!(gz.len() < payload.len());
        assert_eq!(gunzip(&gz, None).unwrap(), payload);
        assert!(matches!(
            gunzip(&gz, Some(64)),
            Err(GunzipError::LimitExceeded)
        ));
    }
}
