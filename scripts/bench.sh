#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

SOAK_SECS=0
SOAK_INTERVAL=5
if [ "${1:-}" = "--soak" ]; then
  SOAK_SECS="${2:-60}"
  SOAK_INTERVAL="${3:-5}"
elif [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
  echo "Usage: $0 [--soak [duration_secs=60] [interval_secs=5]]"
  exit 0
fi

echo "=== Swampbox Footprint Benchmark ==="
echo "Commit: $(git rev-parse --short HEAD) ($(git describe --tags --always 2>/dev/null || echo 'no-tag'))"

BIN=""
for cand in "$ROOT/c/build/release/swampbox" "$HOME/.local/share/ogremagi.swampbox/bin/swampbox"; do
  if [ -x "$cand" ]; then
    BIN="$cand"
    break
  fi
done

IS_STATIC=0
if [ -n "$BIN" ]; then
  BYTES=$(stat -c%s "$BIN")
  SIZE_FMT=$(awk -v b="$BYTES" 'BEGIN { printf "%.2f MB (%.1f KiB)", b / 1000000, b / 1024 }')
  if (ldd "$BIN" 2>&1 || true) | grep -q 'not a dynamic executable\|statically linked'; then
    LDD_DESC="0 ldd libs (static)"
    IS_STATIC=1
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

sample_live() {
  local pid="$1"
  local page_bytes statm_pages rss pss dirty anon threads fds mapped_so zombies
  page_bytes=$(getconf PAGESIZE)
  statm_pages=$(awk '{print $2}' "/proc/$pid/statm")
  rss=$(awk '/^Rss:/ {print $2}' "/proc/$pid/smaps_rollup")
  pss=$(awk '/^Pss:/ {print $2}' "/proc/$pid/smaps_rollup")
  dirty=$(awk '/^Private_Dirty:/ {print $2}' "/proc/$pid/smaps_rollup")
  anon=$(awk '/^RssAnon:/ {print $2}' "/proc/$pid/status")
  threads=$(ls "/proc/$pid/task" | wc -l)
  fds=$(ls "/proc/$pid/fd" | wc -l)
  mapped_so=$(awk '/\.so(\.[0-9]+)*$/ { print $6 }' "/proc/$pid/maps" | sort -u | wc -l)
  zombies=$(ps -eo ppid=,stat= | awk -v p="$pid" '$1==p && $2~/Z/ {c++} END{print c+0}')
  awk -v sp="$statm_pages" -v pb="$page_bytes" -v r="$rss" -v p="$pss" -v d="$dirty" -v a="${anon:-0}" -v t="$threads" -v f="$fds" -v so="$mapped_so" -v z="$zombies" \
    'BEGIN { printf "%.2f %.2f %.2f %.2f %.2f %s %s %s %s\n", (sp*pb)/1048576, r/1024, p/1024, d/1024, a/1024, t, f, so, z }'
}

PID=$(pgrep -f "swampbox daemon" | head -n 1 || true)
if [ -n "$PID" ]; then
  read -r BTOP_MIB RSS_MIB PSS_MIB DIRTY_MIB ANON_MIB THREADS FDS MAPPED_SO ZOMBIES < <(sample_live "$PID")
  printf "Live:   PID %s · btop RSS %s MiB (smaps %s MiB RSS · %s MiB PSS · %s MiB Dirty · %s MiB Anon) · %s threads · %s FDs · %s mapped .so · %s zombies\n" \
    "$PID" "$BTOP_MIB" "$RSS_MIB" "$PSS_MIB" "$DIRTY_MIB" "$ANON_MIB" "$THREADS" "$FDS" "$MAPPED_SO" "$ZOMBIES"
  if [ -n "$BIN" ]; then
    STATE=$("$BIN" status 2>/dev/null || echo "unknown")
    echo "State:  $STATE"
  fi
else
  echo "Live:   daemon not running"
  if [ "$SOAK_SECS" -gt 0 ]; then
    echo "ERROR: --soak requires a running swampbox daemon" >&2
    exit 1
  fi
fi

if [ "$SOAK_SECS" -gt 0 ]; then
  echo ""
  echo "=== Soak Monitor (${SOAK_SECS}s @ ${SOAK_INTERVAL}s interval, PID $PID) ==="
  printf "%-6s | %-10s | %-10s | %-4s | %-4s | %-4s | %-7s\n" "Time" "btop RSS" "Dirty" "Thr" "FDs" ".so" "Zombies"
  elapsed=0
  min_rss=""
  max_rss=""
  max_fds=0
  max_zombies=0
  max_so=0
  while [ "$elapsed" -le "$SOAK_SECS" ]; do
    if [ ! -d "/proc/$PID" ]; then
      echo "ERROR: daemon PID $PID exited during soak at t=${elapsed}s" >&2
      exit 1
    fi
    read -r btop_m _ _ dirty_m _ thr fds so zom < <(sample_live "$PID")
    printf "%4ds  | %6s MiB | %6s MiB | %4s | %4s | %4s | %7s\n" "$elapsed" "$btop_m" "$dirty_m" "$thr" "$fds" "$so" "$zom"
    if [ -z "$min_rss" ] || awk -v a="$btop_m" -v b="$min_rss" 'BEGIN{exit !(a < b)}'; then min_rss="$btop_m"; fi
    if [ -z "$max_rss" ] || awk -v a="$btop_m" -v b="$max_rss" 'BEGIN{exit !(a > b)}'; then max_rss="$btop_m"; fi
    if [ "$fds" -gt "$max_fds" ]; then max_fds="$fds"; fi
    if [ "$zom" -gt "$max_zombies" ]; then max_zombies="$zom"; fi
    if [ "$so" -gt "$max_so" ]; then max_so="$so"; fi
    if [ "$elapsed" -ge "$SOAK_SECS" ]; then break; fi
    sleep "$SOAK_INTERVAL"
    elapsed=$((elapsed + SOAK_INTERVAL))
  done
  drift=$(awk -v hi="$max_rss" -v lo="$min_rss" 'BEGIN{printf "%.2f", hi - lo}')
  echo "Summary: btop RSS min=${min_rss} MiB · max=${max_rss} MiB · span=${drift} MiB · max_fds=${max_fds} · max_so=${max_so} · max_zombies=${max_zombies}"
  if [ "$max_zombies" -gt 0 ]; then
    echo "FAIL: detected $max_zombies zombie child process(es)" >&2
    exit 1
  fi
  if [ "$IS_STATIC" -eq 1 ] && [ "$max_so" -gt 0 ]; then
    echo "FAIL: static binary mapped $max_so shared library file(s)" >&2
    exit 1
  fi
fi
