pub mod config;
pub mod error;
pub mod model;
pub mod protocol;

pub const PLUGIN_ID: &str = "ogremagi.swampbox";
pub const LEGACY_PLUGIN_ID: &str = "swampbox";
pub const VERSION: &str = env!("CARGO_PKG_VERSION");
pub const APP_HOST: &str = "music.youtube.com";
pub const APP_URL: &str = "https://music.youtube.com/";
pub const SIGNIN_URL: &str = "https://accounts.google.com/ServiceLogin?service=youtube&uilel=3&passive=true&continue=https%3A%2F%2Fmusic.youtube.com%2F";
pub const ACCOUNT_CHOOSER_URL: &str = "https://accounts.google.com/AccountChooser?service=youtube&continue=https%3A%2F%2Fmusic.youtube.com%2F";
pub const LOGOUT_URL: &str =
    "https://accounts.google.com/Logout?continue=https://music.youtube.com/";
pub const PROFILE_DIR_NAME: &str = "Swampbox";
pub const HYPR_SPECIAL_WORKSPACE: &str = "special:swampbox";
pub const WINDOW_APP_ID: &str = "chrome-music.youtube.com__-Swampbox";

pub const ART_ALLOWED_HOSTS: &[&str] = &[
    "lh3.googleusercontent.com",
    "yt3.googleusercontent.com",
    "i.ytimg.com",
    "yt3.ggpht.com",
    "lh3.ggpht.com",
    "www.gstatic.com",
];
