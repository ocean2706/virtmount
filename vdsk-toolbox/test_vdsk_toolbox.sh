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

WORK="$TMP/work.vdsk"
"$BIN" create "$WORK" 16777216
"$BIN" info "$WORK" | grep -q 'virtual_size=16777216'
"$BIN" snap-create "$WORK" "$TMP/snap1.vdsk"
"$BIN" verify-chain "$TMP/snap1.vdsk" "$WORK"

mkdir -p "$TMP/bin"
cat >"$TMP/bin/dmsetup" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >"${DMSETUP_LOG:?}"
EOF
chmod +x "$TMP/bin/dmsetup"
export DMSETUP_LOG="$TMP/dm.log"
PATH="$TMP/bin:$PATH" "$BIN" dm-create tb_vdsk /dev/loop0 32768
grep -q '^create tb_vdsk --table 0 32768 linear /dev/loop0 8192$' "$DMSETUP_LOG"
PATH="$TMP/bin:$PATH" "$BIN" dm-remove tb_vdsk
grep -q '^remove tb_vdsk$' "$DMSETUP_LOG"

echo "ALL_VDSK_TOOLBOX_TESTS_PASSED"
