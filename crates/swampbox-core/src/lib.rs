pub mod config;
pub mod error;
pub mod model;
pub mod protocol;

pub const PLUGIN_ID: &str = "ogremagi.swampbox";
pub const VERSION: &str = env!("CARGO_PKG_VERSION");

pub const ART_ALLOWED_HOSTS: &[&str] = &[
    "lh3.googleusercontent.com",
    "yt3.googleusercontent.com",
    "i.ytimg.com",
    "yt3.ggpht.com",
    "lh3.ggpht.com",
    "www.gstatic.com",
];
