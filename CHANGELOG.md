# Changelog

## 0.4.2 (2026-12-26)
- Added `(s_dev, i_ino)` backing-file overlap check (`-EBUSY`) in `vdloop_set_fd()` to prevent attaching the same `.vd` image to multiple `/dev/vdloopN` devices simultaneously.

## 0.4.1 (2026-12-26)
- Merged `qemu-code/` and `virtbox-code/` headers into `include/` so `kernel-vdloop-module` is self-contained.

## 0.4.0 (2026-12-26)
- Implemented VHDX Metadata-region `virtual_size` parsing, BAT read/write/discard, and `vhdx_compact()`.
- Implemented VMDK `vmdk_discard()` and `vmdk_compact()`.

## 0.3.0 (2026-12-25)
- Implemented `vmdk_read`, `vmdk_write`, `vmdk_close`, and `vmdk_lookup_grain()` in `fmt_vmdk.c` (via `vdloop_get_priv`/`vdloop_set_priv`).
- Wired `vmdk_fmt_ops` and `vhdx_fmt_ops` in `vdloop_set_fd()`.
- Added `VDLOOP_COMPACT` ioctl and `vdlosetup -C` / `--compact` for online in-place VDI compaction (`vfs_truncate`).
- Added `vdi_discard` (`VDI_DISCARDED`) and `REQ_OP_DISCARD` routing.
- Added `/dev/vdloop-control` (`idr`-backed unlimited dynamic `/dev/vdloopN` allocation) and `vdlosetup -f` / `--find`.
- Added `fmt_vhdx.c` and `fmt_vmdk.c` backend skeletons and `vdsnapshot.c` stub.
- Fixed concurrent `vdi_write()` race with `lo->lock` in `vdloop_handle_rq()`.
- Fixed `vfs_fsync(NULL)` oops on `vdlosetup -d` and added `flush_workqueue()`, `set_disk_ro()`, `vdloop_validate_file()`, and overflow checks.
- Added `DEPLOY.ALPINE.md` and `ISSUES.md`.

## 0.2.0 (2026-12-25)
- Aligned `vdlosetup` flags with `losetup` (`-F`/`--format`, `-o`/`--offset`, `--sizelimit`, `-b`/`--sector-size`, `-P`/`--partscan`, `-r`/`--read-only`, `-v`/`--verbose`, `-V`/`--version`).

## 0.1.0 (2026-12-25)
- Initial `vdloop` Linux 6.x/7.x `blk-mq` driver, `vdloop_uapi.h`, `vdlosetup`, and `dkms.conf`.
