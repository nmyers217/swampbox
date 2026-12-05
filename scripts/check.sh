#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="$HOME/.local/share/mise/shims:$HOME/.cargo/bin:$PATH"

cd "$ROOT"
echo "==> cargo fmt --all -- --check"
cargo fmt --all -- --check

echo "==> cargo clippy --all-targets -- -D warnings"
cargo clippy --all-targets -- -D warnings

echo "==> cargo test"
cargo test

echo "==> node --test (agent + model)"
node --test agent/tests/*.test.mjs lib/tests/*.test.mjs

echo "==> qmllint (syntax & local imports)"
TMP_I="$(mktemp -d)"
trap 'rm -rf "$TMP_I"' EXIT
ln -s /usr/share/omarchy/shell "$TMP_I/qs"
/usr/lib/qt6/bin/qmllint -I "$TMP_I" -I "$ROOT" --unqualified disable --missing-property disable --unresolved-type disable $(find "$ROOT" -maxdepth 3 -name "*.qml" | sort)

echo "==> omarchy plugin validate"
omarchy plugin validate "$ROOT"

echo "==> omarchy agent look plugin"
omarchy agent look plugin "$ROOT"

echo "==> ALL CHECKS PASSED"
