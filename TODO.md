# TODO (`VDSK v1` / `ublk` / `vhost-user-blk`)

> Note: `vdloop.ko` and `vdlosetup` are deprecated; active development is on `vdsk-toolbox`, `vdublk-rust`, `vdsk-ublkd`, `vdsk-vhost-user-blk`, and `vdsk-dm`.

## Completed (`v0.9.5`)
- [x] **`VDSK v1` Format (`vdsk-specs/VDSK_SPEC.md`):** `4 KiB` header, `CRC32C`, `4 MiB` `payload_offset`, `du == ls` (`VDSK_FLAG_PACKED`), Mode 1 & Mode 2 lifecycles.
- [x] **Snapshotting & Golden Images (`vdsk-dm`, `vdsk-toolbox`):** `seal-golden`, `create-delta`, `verify-chain`, `flatten-chain`, `snap-create`, `snap-revert`, `snap-commit`, and offline `compact`.
- [x] **`ublk` Userspace Servers (`vdsk-ublkd`, `vdublk-rust`):** `io_uring` (`/dev/ublk-control` + `/dev/ublkcN`) with native `VDSK`, `VDI`, `VMDK`, and `VHDX` (`VHDX_VIRTUAL_DISK_SIZE_GUID`) support.
- [x] **`vhost-user-blk` (`vdsk-vhost-user-blk`):** Direct QEMU `vhost-user-blk-pci` attach without `losetup`/`dmsetup`.
- [x] **Format Backends (Legacy `vdloop.ko`):** `VHDX (fmt_vhdx.c)` and `VMDK (fmt_vmdk.c)`.

## Remaining / Future
- [ ] **`vdublk-rust` / `vdsk-ublkd` Live `DELTA` Writes:** Direct in-daemon extent allocation on `DELTA` overlays (currently RO; use `vdsk-dm`/`vdsk-toolbox` for `BASE` snapshots).
- [ ] **Proxmox `pvesm` Plugin:** `PVE::Storage::Custom::*` integration for `.vdsk` + `ublk`.
- [ ] **Legacy `vdloop.ko` (Deprecated):** `QCOW2`, `vdlosetup -a`, and `DKMS`/initramfs hooks remain archived.
