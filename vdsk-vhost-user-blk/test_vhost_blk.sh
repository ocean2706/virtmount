#!/usr/bin/env bash
set -euo pipefail

BIN=./vdsk-vhost-user-blk
VDM=../vdsk-dm/vdsk-dm
TMP=$(mktemp -d)
PID=""
cleanup() {
    [ -n "$PID" ] && kill "$PID" 2>/dev/null || true
    wait "$PID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT

BASE="$TMP/base.vdsk"
DELTA="$TMP/delta.vdsk"
SOCK="$TMP/vhost.sock"

"$VDM" create "$BASE" 16777216
"$VDM" create-delta "$BASE" "$DELTA"
"$VDM" add-extent "$DELTA" 0 4194304 1048576 1
"$VDM" add-extent "$DELTA" 4194304 0 1048576 2

# 1. Mode 1 (DELTA chain) -> RO feature bit (1<<5 = 0x20) + capacity check
"$BIN" "$SOCK" "$DELTA" "$BASE" >/dev/null 2>&1 &
PID=$!
for _ in $(seq 1 20); do [ -S "$SOCK" ] && break; sleep 0.05; done

python3 - "$SOCK" <<'PY'
import socket, struct, sys

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])

# VHOST_USER_GET_FEATURES = 1
s.sendall(struct.pack("<III", 1, 1, 0))
hdr = s.recv(12)
req, flags, size = struct.unpack("<III", hdr)
assert req == 1 and size == 8
(feats,) = struct.unpack("<Q", s.recv(8))
assert feats & (1 << 5), f"expected VIRTIO_BLK_F_RO, got {hex(feats)}"

# VHOST_USER_GET_CONFIG = 24
cfg_req = struct.pack("<III", 0, 96, 0) + b"\x00" * 96
s.sendall(struct.pack("<III", 24, 1, len(cfg_req)) + cfg_req)
hdr = s.recv(12)
req, flags, size = struct.unpack("<III", hdr)
assert req == 24 and size >= 20
resp = s.recv(size)
(cap,) = struct.unpack("<Q", resp[12:20])
assert cap == 16777216 // 512, f"unexpected capacity {cap}"
s.close()
PY

kill "$PID"
wait "$PID" 2>/dev/null || true
PID=""
test ! -S "$SOCK"

# 2. Mode 2 (writable BASE) -> no RO bit
"$BIN" "$SOCK" "$BASE" >/dev/null 2>&1 &
PID=$!
for _ in $(seq 1 20); do [ -S "$SOCK" ] && break; sleep 0.05; done

python3 - "$SOCK" <<'PY'
import socket, struct, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(struct.pack("<III", 1, 1, 0))
s.recv(12)
(feats,) = struct.unpack("<Q", s.recv(8))
assert not (feats & (1 << 5)), f"unexpected VIRTIO_BLK_F_RO on writable BASE: {hex(feats)}"
s.close()
PY

kill "$PID"
wait "$PID" 2>/dev/null || true
PID=""
test ! -S "$SOCK"

echo "ALL_VDSK_VHOST_BLK_TESTS_PASSED"
