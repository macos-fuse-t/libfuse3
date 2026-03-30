#!/bin/bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build-darwin}"
SERVER_BIN="${FUSE_NFSSRV_PATH:-/Users/alexf/work/new_fuse/go-nfsv4/go-nfsv4}"
MOUNT_DIR="${MOUNT_DIR:-/tmp/libfuse3-passthrough-unmount-mnt}"
LOG_FILE="${LOG_FILE:-/tmp/libfuse3-passthrough-unmount.log}"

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

if [[ ! -d "$BUILD_DIR" ]]; then
  meson setup "$BUILD_DIR" "$ROOT_DIR" >/dev/null
else
  meson setup "$BUILD_DIR" "$ROOT_DIR" --reconfigure >/dev/null
fi
ninja -C "$BUILD_DIR" lib/libfuse3.4.dylib example/passthrough >/dev/null

child_pid=""
cleanup() {
  diskutil unmount force "$MOUNT_DIR" >/dev/null 2>&1 || true
  if [[ -n "$child_pid" ]] && kill -0 "$child_pid" 2>/dev/null; then
    kill "$child_pid" 2>/dev/null || true
    wait "$child_pid" 2>/dev/null || true
  fi
}
trap cleanup EXIT

(
  cd "$ROOT_DIR"
  exec env FUSE_NFSSRV_PATH="$SERVER_BIN" \
    "$BUILD_DIR/example/passthrough" --plus -o backend=fskit -f "$MOUNT_DIR"
) >"$LOG_FILE" 2>&1 &
child_pid=$!

for _ in {1..10}; do
  if ! kill -0 "$child_pid" 2>/dev/null; then
    echo "Smoke failed: passthrough exited before unmount." >&2
    cat "$LOG_FILE" >&2 || true
    exit 1
  fi
  sleep 0.5
done

diskutil unmount force "$MOUNT_DIR" >/dev/null

for _ in {1..20}; do
  if ! kill -0 "$child_pid" 2>/dev/null; then
    break
  fi
  sleep 0.5
done

if kill -0 "$child_pid" 2>/dev/null; then
  echo "Smoke failed: passthrough did not exit after OS-side unmount." >&2
  cat "$LOG_FILE" >&2 || true
  exit 1
fi

wait "$child_pid" || true

echo "Smoke log: $LOG_FILE"
cat "$LOG_FILE"
echo "Smoke passed: passthrough exited after OS-side unmount."
