#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Optional gated QEMU/DM integration test for vdsk-dm.
# Skips cleanly if root, loop/dm devices, mkfs.ext4, or qemu-system-x86_64 are unavailable.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="$DIR/vdsk-dm"

for cmd in qemu-system-x86_64 mkfs.ext4 losetup dmsetup; do
  if ! command -v "$cmd" >/dev/null 2>&1; then
    echo "SKIP: $cmd not found"
    exit 0
  fi
done

if [ "$(id -u)" -ne 0 ] || [ ! -w /dev/loop-control ] || [ ! -w /dev/mapper/control ]; then
  echo "SKIP: requires root and writable /dev/loop-control + /dev/mapper/control"
  exit 0
fi

TMP=$(mktemp -d)
DM_NAME="vdsk_qemu_test_$$"
LOOP_DEV=""
MNT="$TMP/mnt"
mkdir -p "$MNT"

cleanup() {
  umount "$MNT" 2>/dev/null || true
  "$BIN" dm-remove "$DM_NAME" 2>/dev/null || true
  [ -n "$LOOP_DEV" ] && losetup -d "$LOOP_DEV" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

IMG="$TMP/test.vdsk"
VSIZE=$((64 * 1024 * 1024))
POFF=$((4 * 1024 * 1024))
SECTORS=$((VSIZE / 512))

"$BIN" create "$IMG" "$VSIZE"
truncate -s $((POFF + VSIZE)) "$IMG"

LOOP_DEV=$(losetup -f --show "$IMG")
"$BIN" dm-create "$DM_NAME" "$LOOP_DEV" "$SECTORS" $((POFF / 512))

mkfs.ext4 -q -F "/dev/mapper/$DM_NAME"
mount -o discard "/dev/mapper/$DM_NAME" "$MNT"
echo "vdsk-qemu-marker" > "$MNT/marker.txt"
fstrim -v "$MNT" || true
umount "$MNT"

"$BIN" dm-remove "$DM_NAME"
losetup -d "$LOOP_DEV"
LOOP_DEV=""

"$BIN" info "$IMG" | grep -q 'flags=0x11'
dd if="$IMG" of="$TMP/slice.raw" bs=4M skip=1 status=none
e2fsck -fn "$TMP/slice.raw"
echo "QEMU_VDSK_INTEGRATION_PASSED"
