#!/usr/bin/env bash
set -euo pipefail

BIN=./target/release/vdsk-toolbox
TMP=$(mktemp -d)
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

"$BIN" -V | grep -q '^vdsk-toolbox '

RAW_IN="$TMP/in.raw"
dd if=/dev/urandom of="$RAW_IN" bs=1M count=4 status=none

VDSK="$TMP/disk.vdsk"
"$BIN" import-from-raw "$RAW_IN" "$VDSK"
"$BIN" info "$VDSK" | grep -q 'virtual_size=4194304'

RAW_OUT="$TMP/out.raw"
"$BIN" export-to-raw "$VDSK" "$RAW_OUT"
cmp -s "$RAW_IN" "$RAW_OUT"

"$BIN" compact "$VDSK"
"$BIN" info "$VDSK" | grep -q 'flags=0x31'

"$BIN" seal-golden "$VDSK"
"$BIN" info "$VDSK" | grep -q 'flags=0x35'

DELTA="$TMP/delta.vdsk"
"$BIN" create-delta "$VDSK" "$DELTA"
"$BIN" verify-chain "$DELTA" "$VDSK"
! "$BIN" snap-create "$VDSK" "$TMP/bad.vdsk" 2>/dev/null

echo "ALL_VDSK_TOOLBOX_TESTS_PASSED"
