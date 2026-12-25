# kernel-vdloop-module

A `/dev/loop`-like Linux kernel block driver (`vdloop`) and userland control tool (`vdlosetup`) for mounting and managing virtual disk images (`.vdi`, `.qcow2`, etc.) as block devices.

## Structure
- `include/vdloop_uapi.h` — Versioned user/kernel UAPI (`ioctl`s and structs) designed for forward compatibility.
- `kernel/` — Out-of-tree Linux kernel module (`vdloop.ko`).
- `tools/` — Userland `vdlosetup` utility.
- `dkms.conf` — DKMS configuration for automatic rebuilds across kernel updates.
