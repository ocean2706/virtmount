#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="$DIR/vdsk-dm"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# 1. C struct size & offset assertions
cat >"$TMP/test_layout.c" <<'EOF'
#include <assert.h>
#include <stddef.h>
#include "vdsk_format.h"
int main(void) {
    assert(sizeof(struct vdsk_header_v1) == 4096);
    assert(sizeof(struct vdsk_extent_entry_v1) == 32);
    assert(offsetof(struct vdsk_header_v1, magic) == 0x000);
    assert(offsetof(struct vdsk_header_v1, payload_offset) == 0x018);
    assert(offsetof(struct vdsk_header_v1, virtual_size) == 0x020);
    assert(offsetof(struct vdsk_header_v1, header_crc32c) == 0x0A4);
    assert((VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD) == 0x11);
    return 0;
}
EOF
gcc -Wall -Wextra -Werror -I"$DIR/../vdsk-specs" "$TMP/test_layout.c" -o "$TMP/test_layout"
"$TMP/test_layout"

# 2. create + st_size == 4 MiB + info
IMG="$TMP/disk.vdsk"
"$BIN" create "$IMG" 67108864
[ "$(stat -c %s "$IMG")" -eq 4194304 ]
"$BIN" info "$IMG" | grep -q 'flags=0x11'

# 3. Negative CLI checks (O_EXCL, 0 size, non-numeric)
! "$BIN" create "$IMG" 67108864 2>/dev/null
! "$BIN" create "$TMP/z.vdsk" 0 2>/dev/null
! "$BIN" create "$TMP/bad.vdsk" 123abc 2>/dev/null

# 4. CRC32C bit-flip inside 256-byte span -> must fail; past 256 -> must pass
python3 -c '
p = "'"$IMG"'"
b = bytearray(open(p, "rb").read())
b[0x20] ^= 1
open(p + ".bad", "wb").write(b)
b2 = bytearray(open(p, "rb").read())
b2[300] ^= 1
open(p + ".res", "wb").write(b2)
'
! "$BIN" info "$IMG.bad" 2>/dev/null
"$BIN" info "$IMG.res" >/dev/null

# 5. dmsetup shim for dm-create & dm-remove
mkdir -p "$TMP/bin"
cat >"$TMP/bin/dmsetup" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >"${DMSETUP_LOG:?}"
EOF
chmod +x "$TMP/bin/dmsetup"
export DMSETUP_LOG="$TMP/dm.log"
PATH="$TMP/bin:$PATH" "$BIN" dm-create test_vdsk /dev/loop0 2097152
grep -q '^create test_vdsk --table 0 2097152 linear /dev/loop0 8192$' "$DMSETUP_LOG"
PATH="$TMP/bin:$PATH" "$BIN" dm-remove test_vdsk
grep -q '^remove test_vdsk$' "$DMSETUP_LOG"

# 6. DELTA extent create / verify-chain / add-extent / list-extents / resolve / compact
DELTA="$TMP/delta.vdsk"
"$BIN" create-delta "$IMG" "$DELTA"
"$BIN" verify-chain "$DELTA" "$IMG"
"$BIN" add-extent "$DELTA" 0 4194304 1048576 1
"$BIN" info "$DELTA" | grep -q 'flags=0x19'
"$BIN" list-extents "$DELTA" | grep -q '^\[0\] virt=0 phys=4194304 len=1048576 state=1$'
"$BIN" resolve "$DELTA" 0 1048576 | grep -q '^delta:DATA$'
"$BIN" resolve "$DELTA" 2097152 1048576 | grep -q '^parent$'
! "$BIN" add-extent "$DELTA" 524288 5242880 1048576 1 2>/dev/null
! "$BIN" add-extent "$DELTA" 1048576 0 1048576 1 2>/dev/null
! "$BIN" add-extent "$DELTA" 1048576 5242880 1048576 9 2>/dev/null

# 7. compact sets VDSK_FLAG_PACKED (0x20)
COMPACT="$TMP/compact.vdsk"
"$BIN" compact "$IMG" "$COMPACT"
"$BIN" info "$COMPACT" | grep -q 'flags=0x31'

# 8. flatten & export
FLAT="$TMP/flat.vdsk"
"$BIN" flatten "$DELTA" "$IMG" "$FLAT"
"$BIN" info "$FLAT" | grep -q 'flags=0x11'
RAW="$TMP/out.raw"
"$BIN" export "$FLAT" "$RAW"
[ "$(stat -c %s "$RAW")" -eq 67108864 ]

# 9. 3-layer chain (BASE -> DELTA1 -> DELTA2) + cycle/tamper negatives
BASE3="$TMP/base3.vdsk"
D1="$TMP/d1.vdsk"
D2="$TMP/d2.vdsk"
"$BIN" create "$BASE3" 16777216
"$BIN" create-delta "$BASE3" "$D1"
"$BIN" add-extent "$D1" 0 4194304 1048576 1
"$BIN" add-extent "$D1" 4194304 0 1048576 2
"$BIN" create-delta "$D1" "$D2"
"$BIN" add-extent "$D2" 8388608 4194304 1048576 1
"$BIN" verify-chain "$D2" "$D1" "$BASE3"
FLAT3="$TMP/flat3.vdsk"
"$BIN" flatten-chain "$FLAT3" "$D2" "$D1" "$BASE3"
"$BIN" info "$FLAT3" | grep -q 'flags=0x11'
! "$BIN" verify-chain "$D1" "$D1" "$BASE3" 2>/dev/null

echo "ALL_VDSK_DM_TESTS_PASSED"
