# `vdsk-dm` Audit & Verification Tests

## 1. Rootless Unit & Contract Suite (`make -C vdsk-dm test`)

Runs [`vdsk-dm/test_vdsk_dm.sh`](../vdsk-dm/test_vdsk_dm.sh):
- **C Layout Assertions**: `sizeof(struct vdsk_header_v1) == 4096`, `sizeof(struct vdsk_extent_entry_v1) == 32`, exact offsets (`magic`, `payload_offset`, `virtual_size`, `header_crc32c`), and `flags == 0x11`.
- **BASE `create` / `info`**: Verifies `st_size == 4194304` (`4 MiB`), `flags=0x11`, and CRC32C.
- **Negative CLI Checks**: Rejects existing file (`O_EXCL`), `0` size, and non-numeric strings (`parse_u64`).
- **CRC32C Span**: Bit-flip inside 256-byte span is rejected; bit-flip past byte 256 (`reserved`) is accepted.
- **`dmsetup` Shim**: Verifies `dm-create` emits `create test_vdsk --table 0 2097152 linear /dev/loop0 8192` and `dm-remove` emits `remove test_vdsk`.
- **DELTA & Chain**: Verifies `create-delta` (`flags=0x19`), `verify-chain`, `add-extent`, `list-extents`, `resolve` (`delta:DATA` / `parent`), overlap/null-phys/invalid-state rejections, `compact` (`flags=0x31`), `flatten`, `export`, and 3-layer (`BASE -> DELTA1 -> DELTA2`) `flatten-chain` + cycle detection.

```bash
make -C vdsk-dm test
```

## 2. Gated Root Block/Discard Integration Suite (`sudo make -C vdsk-dm test-qemu`)

Runs [`vdsk-dm/test_qemu_vdsk.sh`](../vdsk-dm/test_qemu_vdsk.sh) (skips cleanly with `exit 0` if root, `losetup`, `dmsetup`, `mkfs.ext4`, or `qemu-system-x86_64` are unavailable):
- Creates a 64 MiB VDSK container (`payload_offset = 4 MiB`), attaches via `losetup`, maps `/dev/mapper/vdsk_qemu_test_*` at offset `8192` sectors via `vdsk-dm dm-create`.
- Formats `ext4`, mounts with `-o discard`, writes `marker.txt`, runs `fstrim -v` (`54.7 MiB trimmed`), unmounts, and tears down DM + loop.
- Verifies `vdsk-dm info` (CRC32C + `flags=0x11`), extracts `slice.raw` via `dd bs=4M skip=1`, and runs `e2fsck -fn` (0 errors).

```bash
sudo make -C vdsk-dm test-qemu
```
