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

---

## 3. E2E Guest-Booted Alpine QEMU Proof (`task-1205`)

Separate from the host-side `test-qemu` contract check above, `task-1205` exercises a full guest-booted Alpine Linux UEFI VM backed by `vdsk-dm` (`losetup` + `dmsetup` linear mapping at `payload_offset`).

- **Setup**: `vdsk-dm create /tmp/alpine_dm.vdsk 1073741824`, `losetup`, `vdsk-dm dm-create vdsk_alpine_e2e`, `sgdisk` + `kpartx -av -p p`, `mkfs.vfat` + `mkfs.ext4`, Alpine `linux-virt` + `BOOTX64.EFI`.
- **Guest Boot & Integrity**: QEMU booted OVMF UEFI -> GRUB -> `linux-virt`, printed `ALPINE_BOOT_TEST_OK`, and executed `poweroff -f` (24s).
- **Host Remount Verification**:
  - `Host SHA256: OK`, `Host MD5: OK`
  - `e2fsck -fn /dev/mapper/vdsk_alpine_e2ep2`: `2681/59136 files (0.1% non-contiguous), 33638/236283 blocks`, 0 errors.
  - `vdsk-dm info`: `version=1 header_size=4096 payload_offset=4194304 virtual_size=1073741824 sector_size=512 flags=0x11 gen=1 crc32c=0xdd09803f`.
- **Dirty / Generation Semantics**: `gen=1` with `flags=0x11` (no `VDSK_FLAG_DIRTY` bit) is expected after a clean `poweroff -f` on a `BASE` image. A `DELTA` image or crash-poweroff (`kill -9` QEMU) variant would require explicit dirty tracking.
- **Teardown**: `umount`, `e2fsck -fn`, `kpartx -dv -p p`, `vdsk-dm dm-remove vdsk_alpine_e2e`, and `losetup -d` all ran on teardown, leaving zero stale loop or mapper nodes.

---

## 4. Kernel / Block-Layer Observations

- **`WRITE_ZEROES` (`op 0x9`) on `loop` / `dm`**: `operation not supported` messages for `op 0x9:(WRITE_ZEROES)` on `loop` / `dm` are expected kernel fallback noise (the block layer falls back to normal zero-writes).
- **`vdloop0` Sector `2048` / `206848` `EIO` (Dec 29)**: Observed `EIO` + journal-recovery on `vdloop0` at sectors `2048` and `206848` during earlier kernel-module testing; recorded here for `vdloop.ko` kernel-module re-verification.
