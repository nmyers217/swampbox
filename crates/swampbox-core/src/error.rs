use serde::{Deserialize, Serialize};
use thiserror::Error;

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

#[derive(Debug, Error)]
pub enum SwampboxError {
    #[error("{code:?}: {message}")]
    Coded { code: ErrorCode, message: String },

    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),

    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),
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
