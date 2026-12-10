#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

cd "$ROOT"
JOBS="$(nproc 2>/dev/null || echo 4)"

echo "==> C11 release build + ASan/UBSan/LSan test suite"
make -C "$ROOT/c" -j"$JOBS" test release

echo "==> node --test (model)"
node --test lib/tests/*.test.mjs

echo "==> qmllint (syntax, local imports, & property checks)"
TMP_I="$(mktemp -d)"
trap 'rm -rf "$TMP_I"' EXIT
ln -s /usr/share/omarchy/shell "$TMP_I/qs"
QML_FILES=$(find "$ROOT" -maxdepth 3 -name "*.qml" | sort)
/usr/lib/qt6/bin/qmllint -I "$TMP_I" -I "$ROOT" --unqualified disable --missing-property disable --unresolved-type disable $QML_FILES
BAD_PROPS=$(/usr/lib/qt6/bin/qmllint -I "$TMP_I" -I "$ROOT" --unqualified disable --unresolved-type disable $QML_FILES 2>&1 | grep "Could not find property" || true)
if [ -n "$BAD_PROPS" ]; then
  echo "$BAD_PROPS" >&2
  exit 1
fi

echo "==> omarchy plugin validate"
omarchy plugin validate "$ROOT"

echo "==> QML runtime smoke (all views & components offscreen)"
bash "$ROOT/scripts/qml_smoke.sh"

echo "==> omarchy agent look plugin"
omarchy agent look plugin "$ROOT"

echo "==> ALL CHECKS PASSED"
