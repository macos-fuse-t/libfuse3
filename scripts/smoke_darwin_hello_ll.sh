#!/bin/bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build-darwin}"
SERVER_BIN="${FUSE_NFSSRV_PATH:-/Users/alexf/work/new_fuse/go-nfsv4/go-nfsv4}"
MOUNT_DIR="${MOUNT_DIR:-/tmp/libfuse3-smoke-mnt}"
LOG_FILE="${LOG_FILE:-/tmp/libfuse3-smoke-hello-ll.log}"
EXPECT_OUTSIZE="${EXPECT_OUTSIZE:-40}"
EXPECT_GETATTR_OUTSIZE="${EXPECT_GETATTR_OUTSIZE:-120}"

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
    "$BUILD_DIR/example/hello_ll" -f -d "$MOUNT_DIR"
) >"$LOG_FILE" 2>&1 &
child_pid=$!

found_init=0
found_init_reply=0
found_expected_outsize=0
found_getattr=0
found_expected_getattr_outsize=0

for _ in {1..20}; do
  if [[ -f "$LOG_FILE" ]]; then
    if grep -q 'opcode: INIT (26)' "$LOG_FILE"; then
      found_init=1
    fi
    if grep -q 'success, outsize:' "$LOG_FILE"; then
      found_init_reply=1
    fi
    if grep -q "success, outsize: $EXPECT_OUTSIZE" "$LOG_FILE"; then
      found_expected_outsize=1
    fi
    if grep -q 'opcode: GETATTR (3)' "$LOG_FILE"; then
      found_getattr=1
    fi
    if grep -q "success, outsize: $EXPECT_GETATTR_OUTSIZE" "$LOG_FILE"; then
      found_expected_getattr_outsize=1
    fi
  fi

  if [[ $found_init -eq 1 && $found_init_reply -eq 1 && $found_expected_outsize -eq 1 && $found_getattr -eq 1 && $found_expected_getattr_outsize -eq 1 ]]; then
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

if [[ $found_init -ne 1 ]]; then
  echo "Smoke failed: INIT request was not observed." >&2
  exit 1
fi
if [[ $found_init_reply -ne 1 ]]; then
  echo "Smoke failed: INIT reply success was not observed." >&2
  exit 1
fi
if [[ $found_expected_outsize -ne 1 ]]; then
  echo "Smoke failed: expected INIT outsize $EXPECT_OUTSIZE was not observed." >&2
  exit 1
fi
if [[ $found_getattr -ne 1 ]]; then
  echo "Smoke failed: GETATTR request was not observed after INIT." >&2
  exit 1
fi
if [[ $found_expected_getattr_outsize -ne 1 ]]; then
  echo "Smoke failed: expected GETATTR outsize $EXPECT_GETATTR_OUTSIZE was not observed." >&2
  exit 1
fi

echo "Smoke passed: hello_ll completed extended INIT and GETATTR with expected reply sizes."
