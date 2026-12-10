#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

cd "$ROOT"
JOBS="$(nproc 2>/dev/null || echo 4)"

echo "==> Shell syntax check"
bash -n "$ROOT/bin/swampbox" "$ROOT"/scripts/*.sh

echo "==> C11 ASan/UBSan/LSan test suite"
make -C "$ROOT/c" -j"$JOBS" test

echo "==> C11 release build + release test suite"
make -C "$ROOT/c" -j"$JOBS" release test-rel

echo "==> node --test (model & launcher)"
node --test lib/tests/*.test.mjs

echo "==> qmllint (syntax, local imports, & strict missing-property checks)"
TMP_I="$(mktemp -d)"
trap 'rm -rf "$TMP_I"' EXIT
ln -s /usr/share/omarchy/shell "$TMP_I/qs"
QML_FILES=$(find "$ROOT" -maxdepth 3 -name "*.qml" | sort)
/usr/lib/qt6/bin/qmllint -I "$TMP_I" -I "$ROOT" --unqualified disable --unresolved-type disable --missing-property error $QML_FILES

echo "==> omarchy plugin validate"
omarchy plugin validate "$ROOT"

echo "==> QML runtime smoke (all views & components offscreen)"
bash "$ROOT/scripts/qml_smoke.sh"

echo "==> omarchy agent look plugin"
omarchy agent look plugin "$ROOT"

echo "==> ALL CHECKS PASSED"
