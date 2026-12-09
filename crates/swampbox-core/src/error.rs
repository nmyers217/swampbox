use std::fmt;

use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum ErrorCode {
    BadArgs,
    UnknownOp,
    EngineStopped,
    EngineNotReady,
    EngineBusy,
    ProfileInUse,
    BrowserMissing,
    CdpError,
    PageError,
    Timeout,
    NotSignedIn,
    ArtForbidden,
    ArtFailed,
    AudioFailed,
    Internal,
}

impl ErrorCode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::BadArgs => "bad-args",
            Self::UnknownOp => "unknown-op",
            Self::EngineStopped => "engine-stopped",
            Self::EngineNotReady => "engine-not-ready",
            Self::EngineBusy => "engine-busy",
            Self::ProfileInUse => "profile-in-use",
            Self::BrowserMissing => "browser-missing",
            Self::CdpError => "cdp-error",
            Self::PageError => "page-error",
            Self::Timeout => "timeout",
            Self::NotSignedIn => "not-signed-in",
            Self::ArtForbidden => "art-forbidden",
            Self::ArtFailed => "art-failed",
            Self::AudioFailed => "audio-failed",
            Self::Internal => "internal",
        }
    }
}

#[derive(Debug)]
pub enum SwampboxError {
    Coded { code: ErrorCode, message: String },
    Io(std::io::Error),
    Json(serde_json::Error),
}

impl fmt::Display for SwampboxError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Coded { code, message } => write!(f, "{code:?}: {message}"),
            Self::Io(e) => write!(f, "I/O error: {e}"),
            Self::Json(e) => write!(f, "JSON error: {e}"),
        }
    }
}

impl std::error::Error for SwampboxError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Coded { .. } => None,
            Self::Io(e) => Some(e),
            Self::Json(e) => Some(e),
        }
    }
}

impl From<std::io::Error> for SwampboxError {
    fn from(e: std::io::Error) -> Self {
        Self::Io(e)
    }
}

impl From<serde_json::Error> for SwampboxError {
    fn from(e: serde_json::Error) -> Self {
        Self::Json(e)
    }
}

impl SwampboxError {
    pub fn new(code: ErrorCode, message: impl Into<String>) -> Self {
        Self::Coded {
            code,
            message: message.into(),
        }
    }

    pub fn bad_args(message: impl Into<String>) -> Self {
        Self::new(ErrorCode::BadArgs, message)
    }

    pub fn code(&self) -> ErrorCode {
        match self {
            Self::Coded { code, .. } => *code,
            Self::Io(_) | Self::Json(_) => ErrorCode::Internal,
        }
    }

    pub fn message(&self) -> String {
        match self {
            Self::Coded { message, .. } => message.clone(),
            Self::Io(e) => e.to_string(),
            Self::Json(e) => e.to_string(),
        }
    }
}

pub type Result<T> = std::result::Result<T, SwampboxError>;
