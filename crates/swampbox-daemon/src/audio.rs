use std::process::{Command, Stdio};

use serde_json::Value;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};

async fn run_pactl(args: &[&str]) -> Result<Vec<u8>> {
    let owned: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
    let out = tokio::task::spawn_blocking(move || {
        Command::new("/usr/bin/pactl")
            .args(&owned)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .output()
    })
    .await
    .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("pactl join: {e}")))?
    .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("pactl failed: {e}")))?;

    if !out.status.success() {
        let stderr = String::from_utf8_lossy(&out.stderr);
        return Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("pactl {} failed: {}", args.join(" "), stderr.trim()),
        ));
    }
    Ok(out.stdout)
}

/// Move all PipeWire/PulseAudio playback streams belonging to `engine_pid` to `sink`.
pub async fn move_engine_streams(engine_pid: u32, sink: &str) -> Result<usize> {
    let stdout = run_pactl(&["-f", "json", "list", "sink-inputs"]).await?;
    let inputs: Vec<Value> = serde_json::from_slice(&stdout).map_err(|e| {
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
            .pointer("/properties/application.process.id")
            .and_then(Value::as_str)
            .and_then(|s| s.parse::<u32>().ok());
        if stream_pid == Some(engine_pid) {
            run_pactl(&["move-sink-input", &index.to_string(), sink]).await?;
            moved += 1;
        }
    }
    Ok(moved)
}
