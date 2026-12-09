use std::fmt;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ErrorCode {
    BadArgs,
    UnknownOp,
    EngineStopped,
    EngineBusy,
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
            Self::EngineBusy => "engine-busy",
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
pub struct SwampboxError {
    pub code: ErrorCode,
    pub message: String,
}

impl fmt::Display for SwampboxError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{:?}: {}", self.code, self.message)
    }
}

impl std::error::Error for SwampboxError {}

impl From<std::io::Error> for SwampboxError {
    fn from(e: std::io::Error) -> Self {
        Self::new(ErrorCode::Internal, e.to_string())
    }
}

impl From<serde_json::Error> for SwampboxError {
    fn from(e: serde_json::Error) -> Self {
        Self::new(ErrorCode::Internal, e.to_string())
    }
}

impl SwampboxError {
    pub fn new(code: ErrorCode, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }

    pub fn bad_args(message: impl Into<String>) -> Self {
        Self::new(ErrorCode::BadArgs, message)
    }

    pub const fn code(&self) -> ErrorCode {
        self.code
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

pub type Result<T> = std::result::Result<T, SwampboxError>;
