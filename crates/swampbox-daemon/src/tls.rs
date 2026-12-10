#![allow(unsafe_code)]

//! Thin `dlopen` async TLS 1.2/1.3 client over the system OpenSSL (`libssl.so.4` / `libssl.so.3`).
//!
//! Loading `libssl` at runtime avoids bundling a duplicate Rust TLS/crypto stack (`rustls`/`ring`),
//! works across both OpenSSL 3 (Ubuntu 24.04) and OpenSSL 4 (Arch Linux) with a single binary,
//! requires no extra build-time `libssl-dev` package, and inherits OS CA trust and TLS updates.

use std::ffi::{CStr, CString, c_char, c_int, c_long, c_uchar, c_uint, c_ulong, c_void};
use std::future::poll_fn;
use std::io;
use std::net::IpAddr;
use std::os::fd::{AsRawFd, RawFd};
use std::pin::Pin;
use std::ptr;
use std::sync::OnceLock;
use std::task::{Context, Poll};

use tokio::io::{AsyncRead, AsyncWrite, Interest, ReadBuf};
use tokio::net::TcpStream;

// Stable OpenSSL 3.x / 4.x ABI constants.
const SSL_VERIFY_PEER: c_int = 1;
const SSL_ERROR_NONE: c_int = 0;
const SSL_ERROR_SSL: c_int = 1;
const SSL_ERROR_WANT_READ: c_int = 2;
const SSL_ERROR_WANT_WRITE: c_int = 3;
const SSL_ERROR_SYSCALL: c_int = 5;
const SSL_ERROR_ZERO_RETURN: c_int = 6;
const SSL_CTRL_MODE: c_int = 33;
const SSL_CTRL_SET_TLSEXT_HOSTNAME: c_int = 55;
const SSL_CTRL_SET_MIN_PROTO_VERSION: c_int = 123;
const TLSEXT_NAMETYPE_HOST_NAME: c_long = 0;
const TLS1_2_VERSION: c_long = 0x0303;
const SSL_MODE_ENABLE_PARTIAL_WRITE: c_long = 0x1;
const SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER: c_long = 0x2;
const SSL_MODE_AUTO_RETRY: c_long = 0x4;
const SSL_OP_IGNORE_UNEXPECTED_EOF: u64 = 0x80;

type FnTlsClientMethod = unsafe extern "C" fn() -> *const c_void;
type FnSslCtxNew = unsafe extern "C" fn(*const c_void) -> *mut c_void;
type FnSslCtxFree = unsafe extern "C" fn(*mut c_void);
type FnSslCtxSetDefaultVerifyPaths = unsafe extern "C" fn(*mut c_void) -> c_int;
type FnSslCtxSetVerify = unsafe extern "C" fn(*mut c_void, c_int, *const c_void);
type FnSslCtxSetOptions = unsafe extern "C" fn(*mut c_void, u64) -> u64;
type FnSslCtxCtrl = unsafe extern "C" fn(*mut c_void, c_int, c_long, *mut c_void) -> c_long;
type FnSslCtxSetAlpnProtos = unsafe extern "C" fn(*mut c_void, *const c_uchar, c_uint) -> c_int;
type FnSslNew = unsafe extern "C" fn(*mut c_void) -> *mut c_void;
type FnSslFree = unsafe extern "C" fn(*mut c_void);
type FnSslSetFd = unsafe extern "C" fn(*mut c_void, c_int) -> c_int;
type FnSslCtrl = unsafe extern "C" fn(*mut c_void, c_int, c_long, *mut c_void) -> c_long;
type FnSslSet1Host = unsafe extern "C" fn(*mut c_void, *const c_char) -> c_int;
type FnSslGet0Param = unsafe extern "C" fn(*mut c_void) -> *mut c_void;
type FnX509VerifyParamSet1IpAsc = unsafe extern "C" fn(*mut c_void, *const c_char) -> c_int;
type FnSslConnect = unsafe extern "C" fn(*mut c_void) -> c_int;
type FnSslRead = unsafe extern "C" fn(*mut c_void, *mut c_void, c_int) -> c_int;
type FnSslWrite = unsafe extern "C" fn(*mut c_void, *const c_void, c_int) -> c_int;
type FnSslGetError = unsafe extern "C" fn(*const c_void, c_int) -> c_int;
type FnSslShutdown = unsafe extern "C" fn(*mut c_void) -> c_int;
type FnSslPending = unsafe extern "C" fn(*const c_void) -> c_int;
type FnSslHasPending = unsafe extern "C" fn(*const c_void) -> c_int;
type FnErrClearError = unsafe extern "C" fn();
type FnErrGetError = unsafe extern "C" fn() -> c_ulong;
type FnErrErrorStringN = unsafe extern "C" fn(c_ulong, *mut c_char, usize);

struct OpenSslApi {
    ctx: *mut c_void,
    ssl_new: FnSslNew,
    ssl_free: FnSslFree,
    ssl_set_fd: FnSslSetFd,
    ssl_ctrl: FnSslCtrl,
    ssl_set1_host: FnSslSet1Host,
    ssl_get0_param: FnSslGet0Param,
    x509_set1_ip_asc: FnX509VerifyParamSet1IpAsc,
    ssl_connect: FnSslConnect,
    ssl_read: FnSslRead,
    ssl_write: FnSslWrite,
    ssl_get_error: FnSslGetError,
    ssl_shutdown: FnSslShutdown,
    ssl_pending: FnSslPending,
    ssl_has_pending: FnSslHasPending,
    err_clear_error: FnErrClearError,
    err_get_error: FnErrGetError,
    err_error_string_n: FnErrErrorStringN,
}

// SAFETY: `SSL_CTX` is configured once before sharing and OpenSSL 3+/4+ `SSL_CTX` is thread-safe
// for concurrent `SSL_new(ctx)` calls. Function pointers are immutable process-wide addresses.
unsafe impl Send for OpenSslApi {}
unsafe impl Sync for OpenSslApi {}

static OPENSSL_API: OnceLock<Result<OpenSslApi, String>> = OnceLock::new();

fn load_openssl() -> io::Result<&'static OpenSslApi> {
    let res = OPENSSL_API.get_or_init(|| {
        unsafe fn sym<T: Copy>(handle: *mut c_void, name: &CStr) -> Result<T, String> {
            let ptr = unsafe { libc::dlsym(handle, name.as_ptr()) };
            if ptr.is_null() {
                return Err(format!("libssl missing symbol {}", name.to_string_lossy()));
            }
            Ok(unsafe { std::mem::transmute_copy(&ptr) })
        }

        let handle = unsafe {
            let mut h = ptr::null_mut();
            for cand in [c"libssl.so.4", c"libssl.so.3", c"libssl.so"] {
                h = libc::dlopen(cand.as_ptr(), libc::RTLD_LAZY | libc::RTLD_LOCAL);
                if !h.is_null() {
                    break;
                }
            }
            h
        };
        if handle.is_null() {
            return Err("libssl.so.4 / libssl.so.3 not found (install openssl)".into());
        }

        unsafe {
            let tls_client_method: FnTlsClientMethod = sym(handle, c"TLS_client_method")?;
            let ssl_ctx_new: FnSslCtxNew = sym(handle, c"SSL_CTX_new")?;
            let ssl_ctx_free: FnSslCtxFree = sym(handle, c"SSL_CTX_free")?;
            let ssl_ctx_set_default_verify_paths: FnSslCtxSetDefaultVerifyPaths =
                sym(handle, c"SSL_CTX_set_default_verify_paths")?;
            let ssl_ctx_set_verify: FnSslCtxSetVerify = sym(handle, c"SSL_CTX_set_verify")?;
            let ssl_ctx_set_options: FnSslCtxSetOptions = sym(handle, c"SSL_CTX_set_options")?;
            let ssl_ctx_ctrl: FnSslCtxCtrl = sym(handle, c"SSL_CTX_ctrl")?;
            let ssl_ctx_set_alpn_protos: FnSslCtxSetAlpnProtos =
                sym(handle, c"SSL_CTX_set_alpn_protos")?;

            let api = OpenSslApi {
                ctx: ptr::null_mut(),
                ssl_new: sym(handle, c"SSL_new")?,
                ssl_free: sym(handle, c"SSL_free")?,
                ssl_set_fd: sym(handle, c"SSL_set_fd")?,
                ssl_ctrl: sym(handle, c"SSL_ctrl")?,
                ssl_set1_host: sym(handle, c"SSL_set1_host")?,
                ssl_get0_param: sym(handle, c"SSL_get0_param")?,
                x509_set1_ip_asc: sym(handle, c"X509_VERIFY_PARAM_set1_ip_asc")?,
                ssl_connect: sym(handle, c"SSL_connect")?,
                ssl_read: sym(handle, c"SSL_read")?,
                ssl_write: sym(handle, c"SSL_write")?,
                ssl_get_error: sym(handle, c"SSL_get_error")?,
                ssl_shutdown: sym(handle, c"SSL_shutdown")?,
                ssl_pending: sym(handle, c"SSL_pending")?,
                ssl_has_pending: sym(handle, c"SSL_has_pending")?,
                err_clear_error: sym(handle, c"ERR_clear_error")?,
                err_get_error: sym(handle, c"ERR_get_error")?,
                err_error_string_n: sym(handle, c"ERR_error_string_n")?,
            };

            let method = tls_client_method();
            if method.is_null() {
                return Err("TLS_client_method returned null".into());
            }
            let ctx = ssl_ctx_new(method);
            if ctx.is_null() {
                return Err("SSL_CTX_new failed".into());
            }
            if ssl_ctx_set_default_verify_paths(ctx) != 1 {
                ssl_ctx_free(ctx);
                return Err("SSL_CTX_set_default_verify_paths failed".into());
            }
            ssl_ctx_set_verify(ctx, SSL_VERIFY_PEER, ptr::null());
            ssl_ctx_ctrl(
                ctx,
                SSL_CTRL_SET_MIN_PROTO_VERSION,
                TLS1_2_VERSION,
                ptr::null_mut(),
            );
            ssl_ctx_ctrl(
                ctx,
                SSL_CTRL_MODE,
                SSL_MODE_ENABLE_PARTIAL_WRITE
                    | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER
                    | SSL_MODE_AUTO_RETRY,
                ptr::null_mut(),
            );
            ssl_ctx_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
            let alpn = b"\x08http/1.1";
            let _ = ssl_ctx_set_alpn_protos(ctx, alpn.as_ptr(), alpn.len() as c_uint);

            Ok(OpenSslApi { ctx, ..api })
        }
    });

    res.as_ref().map_err(|msg| io::Error::other(msg.clone()))
}

impl OpenSslApi {
    fn last_error_string(&self) -> String {
        let mut msgs = Vec::new();
        let mut buf = [0 as c_char; 256];
        loop {
            let code = unsafe { (self.err_get_error)() };
            if code == 0 {
                break;
            }
            unsafe { (self.err_error_string_n)(code, buf.as_mut_ptr(), buf.len()) };
            let msg = unsafe { CStr::from_ptr(buf.as_ptr()) }
                .to_string_lossy()
                .into_owned();
            msgs.push(msg);
            if msgs.len() >= 4 {
                break;
            }
        }
        if msgs.is_empty() {
            "OpenSSL error".to_string()
        } else {
            msgs.join("; ")
        }
    }
}

enum SslOutcome {
    Done(c_int),
    Eof,
    SwitchInterest(Interest),
    Err(io::Error),
}

pub(crate) struct TlsStream {
    api: &'static OpenSslApi,
    ssl: *mut c_void,
    tcp: TcpStream,
}

// SAFETY: `TlsStream` has unique ownership of its `*mut SSL` and `TcpStream` and never shares
// the `SSL` handle across threads concurrently.
unsafe impl Send for TlsStream {}

impl Drop for TlsStream {
    fn drop(&mut self) {
        if !self.ssl.is_null() {
            unsafe { (self.api.ssl_free)(self.ssl) };
            self.ssl = ptr::null_mut();
        }
    }
}

impl TlsStream {
    pub(crate) async fn connect(host: &str, tcp: TcpStream) -> io::Result<Self> {
        let api = load_openssl()?;
        let c_host = CString::new(host)
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid TLS host"))?;

        let ssl = unsafe { (api.ssl_new)(api.ctx) };
        if ssl.is_null() {
            return Err(io::Error::other(api.last_error_string()));
        }

        let mut stream = Self { api, ssl, tcp };

        unsafe {
            if (api.ssl_set_fd)(stream.ssl, stream.tcp.as_raw_fd()) != 1 {
                return Err(io::Error::other(api.last_error_string()));
            }
            if host.parse::<IpAddr>().is_ok() {
                let param = (api.ssl_get0_param)(stream.ssl);
                if param.is_null() || (api.x509_set1_ip_asc)(param, c_host.as_ptr()) != 1 {
                    return Err(io::Error::other(api.last_error_string()));
                }
            } else {
                if (api.ssl_ctrl)(
                    stream.ssl,
                    SSL_CTRL_SET_TLSEXT_HOSTNAME,
                    TLSEXT_NAMETYPE_HOST_NAME,
                    c_host.as_ptr().cast_mut().cast(),
                ) != 1
                {
                    return Err(io::Error::other(api.last_error_string()));
                }
                if (api.ssl_set1_host)(stream.ssl, c_host.as_ptr()) != 1 {
                    return Err(io::Error::other(api.last_error_string()));
                }
            }
        }

        poll_fn(|cx| stream.poll_handshake(cx)).await?;
        Ok(stream)
    }

    pub(crate) fn as_raw_fd(&self) -> RawFd {
        self.tcp.as_raw_fd()
    }

    pub(crate) fn has_buffered_plaintext(&self) -> bool {
        unsafe { (self.api.ssl_pending)(self.ssl) > 0 }
    }

    fn classify_ssl_ret(&self, ret: c_int, expected: Interest) -> io::Result<SslOutcome> {
        if ret > 0 {
            return Ok(SslOutcome::Done(ret));
        }
        let err = unsafe { (self.api.ssl_get_error)(self.ssl, ret) };
        match err {
            SSL_ERROR_WANT_READ => {
                if expected == Interest::READABLE {
                    Err(io::ErrorKind::WouldBlock.into())
                } else {
                    Ok(SslOutcome::SwitchInterest(Interest::READABLE))
                }
            }
            SSL_ERROR_WANT_WRITE => {
                if expected == Interest::WRITABLE {
                    Err(io::ErrorKind::WouldBlock.into())
                } else {
                    Ok(SslOutcome::SwitchInterest(Interest::WRITABLE))
                }
            }
            SSL_ERROR_ZERO_RETURN => Ok(SslOutcome::Eof),
            SSL_ERROR_SYSCALL => {
                let os_err = io::Error::last_os_error();
                if os_err.raw_os_error() == Some(0) {
                    Ok(SslOutcome::Eof)
                } else {
                    Ok(SslOutcome::Err(os_err))
                }
            }
            SSL_ERROR_SSL | SSL_ERROR_NONE => Ok(SslOutcome::Err(io::Error::other(
                self.api.last_error_string(),
            ))),
            other => Ok(SslOutcome::Err(io::Error::other(format!(
                "OpenSSL error code {other}"
            )))),
        }
    }

    fn poll_ssl_op<F>(
        &mut self,
        cx: &mut Context<'_>,
        initial: Interest,
        allow_direct_if_pending: bool,
        mut op: F,
    ) -> Poll<io::Result<c_int>>
    where
        F: FnMut(&OpenSslApi, *mut c_void) -> c_int,
    {
        if allow_direct_if_pending && unsafe { (self.api.ssl_has_pending)(self.ssl) != 0 } {
            unsafe { (self.api.err_clear_error)() };
            let ret = op(self.api, self.ssl);
            match self.classify_ssl_ret(ret, Interest::READABLE) {
                Ok(SslOutcome::Done(n)) => return Poll::Ready(Ok(n)),
                Ok(SslOutcome::Eof) => return Poll::Ready(Ok(0)),
                Ok(SslOutcome::Err(e)) => return Poll::Ready(Err(e)),
                Ok(SslOutcome::SwitchInterest(_)) | Err(_) => {
                    // Buffered record was incomplete or needs I/O; fall through to reactor loop.
                }
            }
        }

        let mut want = initial;
        loop {
            let api = self.api;
            let ssl = self.ssl;
            let step = self.tcp.try_io(want, || {
                unsafe { (api.err_clear_error)() };
                let ret = op(api, ssl);
                self.classify_ssl_ret(ret, want)
            });

            match step {
                Ok(SslOutcome::Done(n)) => return Poll::Ready(Ok(n)),
                Ok(SslOutcome::Eof) => return Poll::Ready(Ok(0)),
                Ok(SslOutcome::SwitchInterest(next)) => {
                    want = next;
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    let ready = if want == Interest::READABLE {
                        self.tcp.poll_read_ready(cx)
                    } else {
                        self.tcp.poll_write_ready(cx)
                    };
                    match ready {
                        Poll::Ready(Ok(())) => {}
                        Poll::Ready(Err(err)) => return Poll::Ready(Err(err)),
                        Poll::Pending => return Poll::Pending,
                    }
                }
                Ok(SslOutcome::Err(e)) | Err(e) => return Poll::Ready(Err(e)),
            }
        }
    }

    fn poll_handshake(&mut self, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.poll_ssl_op(cx, Interest::WRITABLE, false, |api, ssl| unsafe {
            (api.ssl_connect)(ssl)
        }) {
            Poll::Ready(Ok(n)) if n > 0 => Poll::Ready(Ok(())),
            Poll::Ready(Ok(_)) => Poll::Ready(Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "TLS handshake closed by peer",
            ))),
            Poll::Ready(Err(e)) => Poll::Ready(Err(e)),
            Poll::Pending => Poll::Pending,
        }
    }
}

impl AsyncRead for TlsStream {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        let len = buf.remaining().min(c_int::MAX as usize);
        if len == 0 {
            return Poll::Ready(Ok(()));
        }
        let dst = buf.initialize_unfilled_to(len);
        let ptr = dst.as_mut_ptr().cast::<c_void>();
        let cap = c_int::try_from(len).unwrap_or(c_int::MAX);
        match self.poll_ssl_op(cx, Interest::READABLE, true, |api, ssl| unsafe {
            (api.ssl_read)(ssl, ptr, cap)
        }) {
            Poll::Ready(Ok(n)) => {
                if n > 0 {
                    buf.advance(n as usize);
                }
                Poll::Ready(Ok(()))
            }
            Poll::Ready(Err(e)) => Poll::Ready(Err(e)),
            Poll::Pending => Poll::Pending,
        }
    }
}

impl AsyncWrite for TlsStream {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        let len = buf.len().min(c_int::MAX as usize);
        if len == 0 {
            return Poll::Ready(Ok(0));
        }
        let ptr = buf.as_ptr().cast::<c_void>();
        let cap = c_int::try_from(len).unwrap_or(c_int::MAX);
        match self.poll_ssl_op(cx, Interest::WRITABLE, false, |api, ssl| unsafe {
            (api.ssl_write)(ssl, ptr, cap)
        }) {
            Poll::Ready(Ok(n)) if n > 0 => Poll::Ready(Ok(n as usize)),
            Poll::Ready(Ok(_)) => Poll::Ready(Err(io::Error::new(
                io::ErrorKind::WriteZero,
                "TLS write closed by peer",
            ))),
            Poll::Ready(Err(e)) => Poll::Ready(Err(e)),
            Poll::Pending => Poll::Pending,
        }
    }

    fn poll_flush(self: Pin<&mut Self>, _cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        if !self.ssl.is_null() {
            unsafe {
                (self.api.err_clear_error)();
                let _ = (self.api.ssl_shutdown)(self.ssl);
            }
        }
        Pin::new(&mut self.tcp).poll_shutdown(cx)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn loads_system_openssl_and_initializes_ctx() {
        let api = load_openssl().expect("system libssl should load");
        assert!(!api.ctx.is_null());
    }
}
