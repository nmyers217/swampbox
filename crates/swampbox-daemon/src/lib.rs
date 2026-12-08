pub mod art;
pub mod audio;
pub mod auth;
pub mod cdp;
pub mod ejs;
pub mod engine;
pub mod hypr;
pub mod innertube;
pub mod mpris;
pub mod mpv;
pub mod parse;
pub mod server;
pub mod stream;

pub use server::run_daemon;
