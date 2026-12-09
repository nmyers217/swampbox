pub mod art;
pub mod audio;
pub mod auth;
pub mod ejs;
pub mod engine;
pub mod innertube;
pub mod mpris;
pub mod offline;
pub mod parse;
pub mod player;
pub mod server;
pub mod stream;

pub use server::run_daemon;

#[cfg(target_env = "gnu")]
#[allow(unsafe_code)]
unsafe extern "C" {
    fn malloc_trim(pad: usize) -> std::ffi::c_int;
}

#[inline]
#[allow(unsafe_code)]
pub(crate) fn trim_heap() {
    #[cfg(target_env = "gnu")]
    unsafe {
        let _ = malloc_trim(0);
    }
}
