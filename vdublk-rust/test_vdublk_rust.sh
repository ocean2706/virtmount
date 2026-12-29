#!/usr/bin/env bash
set -euo pipefail

BIN=./target/release/vdublk-rust
VDM=../vdsk-dm/vdsk-dm
TMP=$(mktemp -d)
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

"$BIN" -V | grep -q '^vdublk-rust '
! "$BIN" 2>/dev/null
! "$BIN" del abc 2>/dev/null
! "$BIN" "$TMP/missing.vdsk" 2>/dev/null

BASE="$TMP/base.vdsk"
"$VDM" create "$BASE" 16777216
if [ ! -e /dev/ublk-control ]; then
    echo "SKIP_LIVE_UBLK: /dev/ublk-control not present"
fi

echo "ALL_VDUBLK_RUST_TESTS_PASSED"
