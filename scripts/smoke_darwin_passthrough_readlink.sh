#!/bin/bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build-darwin}"
SERVER_BIN="${FUSE_NFSSRV_PATH:-/Users/alexf/work/new_fuse/go-nfsv4/go-nfsv4}"
MOUNT_DIR="${MOUNT_DIR:-/tmp/libfuse3-passthrough-smoke-mnt}"
LOG_FILE="${LOG_FILE:-/tmp/libfuse3-passthrough-smoke.log}"
READLINK_PATH="${READLINK_PATH:-$MOUNT_DIR/home}"
EXPECTED_TARGET="${EXPECTED_TARGET:-/System/Volumes/Data/home}"

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "This smoke script is intended for macOS." >&2
  exit 1
fi

if [[ ! -x "$SERVER_BIN" ]]; then
  echo "go-nfsv4 binary not found or not executable: $SERVER_BIN" >&2
  exit 1
fi

mkdir -p "$MOUNT_DIR"
MOUNT_DIR="$(cd "$MOUNT_DIR" && pwd)"
rm -f "$LOG_FILE"

meson setup "$BUILD_DIR" --wipe >/dev/null
ninja -C "$BUILD_DIR" lib/libfuse3.4.dylib example/passthrough >/dev/null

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
    "$BUILD_DIR/example/passthrough" -s -o backend=fskit -f -d "$MOUNT_DIR"
) >"$LOG_FILE" 2>&1 &
child_pid=$!

for _ in {1..20}; do
  if [[ -L "$READLINK_PATH" ]]; then
    break
  fi
  if ! kill -0 "$child_pid" 2>/dev/null; then
    break
  fi
  sleep 0.5
done

if [[ ! -L "$READLINK_PATH" ]]; then
  echo "Smoke failed: $READLINK_PATH did not appear as a symlink." >&2
  cat "$LOG_FILE" >&2 || true
  exit 1
fi

target="$(readlink "$READLINK_PATH")"
if [[ "$target" != "$EXPECTED_TARGET" ]]; then
  echo "Smoke failed: expected readlink target $EXPECTED_TARGET, got $target" >&2
  cat "$LOG_FILE" >&2 || true
  exit 1
fi

if ! kill -0 "$child_pid" 2>/dev/null; then
  echo "Smoke failed: passthrough exited after readlink." >&2
  cat "$LOG_FILE" >&2 || true
  exit 1
fi

echo "Smoke log: $LOG_FILE"
cat "$LOG_FILE"
echo "Smoke passed: passthrough handled zero-body READLINK and stayed mounted."
