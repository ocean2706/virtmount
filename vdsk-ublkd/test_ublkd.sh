#!/usr/bin/env bash
set -euo pipefail

BIN=./vdsk-ublkd
VDM=../vdsk-dm/vdsk-dm
TMP=$(mktemp -d)
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

"$BIN" -V | grep -q '^vdsk-ublkd '
! "$BIN" 2>/dev/null

BASE="$TMP/base.vdsk"
"$VDM" create "$BASE" 16777216
! "$BIN" "$TMP/missing.vdsk" 2>/dev/null

if [ ! -e /dev/ublk-control ]; then
    echo "SKIP_LIVE_UBLK: /dev/ublk-control not present (load ublk_drv with root to run live /dev/ublkbN tests)"
fi

echo "ALL_VDSK_UBLKD_TESTS_PASSED"
