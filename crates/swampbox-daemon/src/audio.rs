use std::process::Stdio;

use serde_json::Value;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::process::Command;

/// Move all PipeWire/PulseAudio playback streams belonging to `engine_pid` to `sink`.
pub async fn move_engine_streams(engine_pid: u32, sink: &str) -> Result<usize> {
    if engine_pid == 0 {
        return Err(SwampboxError::new(
            ErrorCode::EngineStopped,
            "engine is not running",
        ));
    }

    let output = Command::new("/usr/bin/pactl")
        .args(["-f", "json", "list", "sink-inputs"])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .output()
        .await
        .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("pactl failed: {e}")))?;

    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("pactl list sink-inputs failed: {}", stderr.trim()),
        ));
    }

    let inputs: Vec<Value> = serde_json::from_slice(&output.stdout).map_err(|e| {
        SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("parse pactl json failed: {e}"),
        )
    })?;

    let mut moved = 0_usize;
    for input in inputs {
        let Some(index) = input.get("index").and_then(Value::as_u64) else {
            continue;
        };
        let stream_pid = input
            .get("properties")
            .and_then(|p| p.get("application.process.id"))
            .and_then(Value::as_str)
            .and_then(|s| s.parse::<u32>().ok());

        if stream_pid != Some(engine_pid) {
            continue;
        }

        let res = Command::new("/usr/bin/pactl")
            .args(["move-sink-input", &index.to_string(), sink])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .output()
            .await
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("pactl move failed: {e}"))
            })?;

        if !res.status.success() {
            let stderr = String::from_utf8_lossy(&res.stderr);
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("pactl move-sink-input failed: {}", stderr.trim()),
            ));
        }
        moved += 1;
    }

    Ok(moved)
}
