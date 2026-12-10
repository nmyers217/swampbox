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
  SIZE_FMT=$(awk -v b="$BYTES" 'BEGIN { printf "%.2f MB (%.1f KiB)", b / 1000000, b / 1024 }')
  if (ldd "$BIN" 2>&1 || true) | grep -q 'not a dynamic executable\|statically linked'; then
    LDD_DESC="0 ldd libs (static)"
  else
    LDD_COUNT=$(ldd "$BIN" 2>/dev/null | grep -c '=>' || true)
    LDD_DESC="$LDD_COUNT ldd libs"
  fi
  echo "Binary: $SIZE_FMT ($BYTES bytes) · $LDD_DESC ($BIN)"
else
  echo "Binary: (not built yet)"
fi

C_LOC=$(find "$ROOT/c/src" -type f \( -name '*.c' -o -name '*.h' \) -exec cat {} + 2>/dev/null | wc -l || echo 0)
QML_LOC=$(wc -l "$ROOT"/*.qml "$ROOT"/*/*.qml "$ROOT"/lib/Model.js 2>/dev/null | tail -n 1 | awk '{print $1}')
TOTAL_LOC=$((C_LOC + QML_LOC))
echo "LOC:    $TOTAL_LOC total ($C_LOC C11 first-party + $QML_LOC QML/JS)"

PID=$(pgrep -f "swampbox daemon" | head -n 1 || true)
if [ -n "$PID" ]; then
  PAGE_BYTES=$(getconf PAGESIZE)
  STATM_RSS_PAGES=$(awk '{print $2}' "/proc/$PID/statm")
  RSS=$(awk '/^Rss:/ {print $2}' "/proc/$PID/smaps_rollup")
  PSS=$(awk '/^Pss:/ {print $2}' "/proc/$PID/smaps_rollup")
  DIRTY=$(awk '/^Private_Dirty:/ {print $2}' "/proc/$PID/smaps_rollup")
  ANON=$(awk '/^RssAnon:/ {print $2}' "/proc/$PID/status")
  THREADS=$(ls "/proc/$PID/task" | wc -l)
  FDS=$(ls "/proc/$PID/fd" | wc -l)
  MAPPED_SO=$(awk '/\.so(\.[0-9]+)*$/ { print $6 }' "/proc/$PID/maps" | sort -u | wc -l)
  awk -v sp="$STATM_RSS_PAGES" -v pb="$PAGE_BYTES" -v r="$RSS" -v p="$PSS" -v d="$DIRTY" -v a="${ANON:-0}" -v t="$THREADS" -v f="$FDS" -v so="$MAPPED_SO" -v pid="$PID" \
    'BEGIN { printf "Live:   PID %s · btop RSS %.2f MiB (smaps %.2f MiB RSS · %.2f MiB PSS · %.2f MiB Dirty · %.2f MiB Anon) · %s threads · %s FDs · %s mapped .so\n", pid, (sp*pb)/1048576, r/1024, p/1024, d/1024, a/1024, t, f, so }'
  if [ -n "$BIN" ]; then
    STATE=$("$BIN" status 2>/dev/null || echo "unknown")
    echo "State:  $STATE"
  fi
else
  echo "Live:   daemon not running"
fi
