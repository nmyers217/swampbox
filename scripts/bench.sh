#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "=== Swampbox Footprint Benchmark ==="
echo "Commit: $(git rev-parse --short HEAD) ($(git describe --tags --always 2>/dev/null || echo 'no-tag'))"

BIN=""
for cand in "$ROOT/c/build/release/swampbox" "$HOME/.local/share/ogremagi.swampbox/bin/swampbox"; do
  if [ -x "$cand" ]; then
    BIN="$cand"
    break
  fi
done

if [ -n "$BIN" ]; then
  BYTES=$(stat -c%s "$BIN")
  KB=$(awk -v b="$BYTES" 'BEGIN { printf "%.1f KiB (%.2f MiB)", b / 1024, b / 1048576 }')
  LDD_COUNT=$(ldd "$BIN" 2>/dev/null | grep -c '=>' || true)
  echo "Binary: $KB ($BYTES bytes) · $LDD_COUNT linked libs ($BIN)"
else
  echo "Binary: (not built yet)"
fi

C_LOC=$(find "$ROOT/c/src" -type f \( -name '*.c' -o -name '*.h' \) -exec cat {} + 2>/dev/null | wc -l || echo 0)
QML_LOC=$(wc -l "$ROOT"/*.qml "$ROOT"/*/*.qml "$ROOT"/lib/Model.js 2>/dev/null | tail -n 1 | awk '{print $1}')
TOTAL_LOC=$((C_LOC + QML_LOC))
echo "LOC:    $TOTAL_LOC total ($C_LOC C11 first-party + $QML_LOC QML/JS)"

PID=$(pgrep -f "swampbox daemon" | head -n 1 || true)
if [ -n "$PID" ]; then
  RSS=$(awk '/^Rss:/ {print $2}' "/proc/$PID/smaps_rollup")
  PSS=$(awk '/^Pss:/ {print $2}' "/proc/$PID/smaps_rollup")
  DIRTY=$(awk '/^Private_Dirty:/ {print $2}' "/proc/$PID/smaps_rollup")
  THREADS=$(ls "/proc/$PID/task" | wc -l)
  FDS=$(ls "/proc/$PID/fd" | wc -l)
  awk -v r="$RSS" -v p="$PSS" -v d="$DIRTY" -v t="$THREADS" -v f="$FDS" -v pid="$PID" \
    'BEGIN { printf "Live:   PID %s · %.2f MB RSS · %.2f MB PSS · %.2f MB PrivateDirty · %s threads · %s FDs\n", pid, r/1024, p/1024, d/1024, t, f }'
else
  echo "Live:   daemon not running"
fi
