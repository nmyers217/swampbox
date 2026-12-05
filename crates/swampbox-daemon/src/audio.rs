use std::collections::HashSet;
use std::process::Stdio;

use serde_json::Value;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::process::Command;

/// Move all PipeWire/PulseAudio playback streams belonging to `engine_pid` (or its child processes,
/// such as Chromium's AudioService utility process) to the target `sink`.
pub async fn move_engine_streams(engine_pid: u32, sink: &str) -> Result<usize> {
    if engine_pid == 0 {
        return Err(SwampboxError::new(
            ErrorCode::EngineStopped,
            "engine is not running",
        ));
    }

    let pids = collect_process_tree(engine_pid);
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
        let props = input.get("properties");
        let stream_pid = props
            .and_then(|p| p.get("application.process.id"))
            .and_then(Value::as_str)
            .and_then(|s| s.parse::<u32>().ok());

        let is_match = stream_pid.is_some_and(|p| pids.contains(&p));
        if !is_match {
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

/// Collect `root_pid` and all descendant PIDs from `/proc`.
fn collect_process_tree(root_pid: u32) -> HashSet<u32> {
    let mut parent_map: Vec<(u32, u32)> = Vec::new();
    if let Ok(entries) = std::fs::read_dir("/proc") {
        for entry in entries.flatten() {
            let Ok(pid) = entry.file_name().to_string_lossy().parse::<u32>() else {
                continue;
            };
            if let Ok(stat) = std::fs::read_to_string(entry.path().join("stat"))
                && let Some(rparen) = stat.rfind(')')
            {
                let rest = &stat[rparen + 1..];
                let mut fields = rest.split_whitespace();
                // field 0 is state, field 1 is ppid
                let _state = fields.next();
                if let Some(ppid) = fields.next().and_then(|s| s.parse::<u32>().ok()) {
                    parent_map.push((pid, ppid));
                }
            }
        }
    }

    let mut tree = HashSet::new();
    tree.insert(root_pid);
    loop {
        let before = tree.len();
        for &(pid, ppid) in &parent_map {
            if tree.contains(&ppid) {
                tree.insert(pid);
            }
        }
        if tree.len() == before {
            break;
        }
    }
    tree
}
