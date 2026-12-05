#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="$HOME/.local/share/mise/shims:$HOME/.cargo/bin:$PATH"

cd "$ROOT"
cargo build --release --bin swampbox
install -Dm755 "$ROOT/target/release/swampbox" "$ROOT/plugin/bin/swampbox"

TARGET="$HOME/.config/omarchy/plugins/ogremagi.swampbox"
if [ -L "$TARGET" ]; then
  rm -f "$TARGET"
fi
mkdir -p "$TARGET"
rsync -a --delete --exclude="lib/tests" "$ROOT/plugin/" "$TARGET/"

omarchy plugin validate "$TARGET"
echo "Installed cleanly to $TARGET"
