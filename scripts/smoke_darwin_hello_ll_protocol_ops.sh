#!/bin/bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build-darwin}"
SERVER_BIN="${FUSE_NFSSRV_PATH:-$ROOT_DIR/scripts/fuse_protocol_ops_probe_server.py}"
MOUNT_DIR="${MOUNT_DIR:-/tmp/libfuse3-protocol-ops-smoke-mnt}"
LOG_FILE="${LOG_FILE:-/tmp/libfuse3-protocol-ops-smoke.log}"

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "This smoke script is intended for macOS." >&2
  exit 1
fi

if [[ ! -x "$SERVER_BIN" ]]; then
  echo "probe server not found or not executable: $SERVER_BIN" >&2
  exit 1
fi

mkdir -p "$MOUNT_DIR"
MOUNT_DIR="$(cd "$MOUNT_DIR" && pwd)"
rm -f "$LOG_FILE"

meson setup "$BUILD_DIR" --wipe >/dev/null
ninja -C "$BUILD_DIR" lib/libfuse3.4.dylib example/hello_ll >/dev/null

child_pid=""
cleanup() {
  if [[ -n "$child_pid" ]] && kill -0 "$child_pid" 2>/dev/null; then
    kill "$child_pid" 2>/dev/null || true
    wait "$child_pid" 2>/dev/null || true
  fi
}
trap cleanup EXIT

(
  cd "$ROOT_DIR"
  FUSE_NFSSRV_PATH="$SERVER_BIN" \
    "$BUILD_DIR/example/hello_ll" -s -f -d "$MOUNT_DIR"
) >"$LOG_FILE" 2>&1 &
child_pid=$!

for _ in {1..20}; do
  if [[ -f "$LOG_FILE" ]] && grep -q 'opcode: RENAME2 (45)' "$LOG_FILE"; then
    break
  fi
  if ! kill -0 "$child_pid" 2>/dev/null; then
    break
  fi
  sleep 0.5
done

if kill -0 "$child_pid" 2>/dev/null; then
  kill "$child_pid" 2>/dev/null || true
  wait "$child_pid" 2>/dev/null || true
fi

echo "Smoke log: $LOG_FILE"
cat "$LOG_FILE"

if ! grep -q 'opcode: READDIRPLUS (44)' "$LOG_FILE"; then
  echo "Smoke failed: READDIRPLUS opcode was not observed." >&2
  exit 1
fi
if ! grep -q 'opcode: SETXATTR (21)' "$LOG_FILE"; then
  echo "Smoke failed: SETXATTR opcode was not observed." >&2
  exit 1
fi
if ! grep -q 'opcode: RENAME2 (45)' "$LOG_FILE"; then
  echo "Smoke failed: RENAME2 opcode was not observed." >&2
  exit 1
fi
if grep -q 'protocol ops probe failed:' "$LOG_FILE"; then
  echo "Smoke failed: probe server reported an error." >&2
  exit 1
fi

echo "Smoke passed: hello_ll handled READDIRPLUS, SETXATTR, and RENAME2."
