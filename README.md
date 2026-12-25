# kernel-vdloop-module

A `/dev/loop`-like Linux kernel block driver (`vdloop`) and userland control tool (`vdlosetup`) for mounting and managing virtual disk images (`.vdi`, `.qcow2`, `.vmdk`, `.vhdx`/`.vpc`) as block devices.

## Capabilities & Goals
- **Thin, Non-Sparse Storage:** `.vdi` images behave as compact, non-sparse files on the host (safe for `cp` and `tar` without `--sparse`).
- **Online In-Place Compaction:** `discard`/`fstrim` marks freed blocks as `VDI_DISCARDED`, and `vdlosetup -C` (`VDLOOP_COMPACT`) relocates trailing blocks and truncates the file in-place with zero extra disk space.
- **Native `.vd` Boot (like Windows VHDX):** Including `vdloop.ko` and `vdlosetup` in an initramfs (`dracut` / `mkinitfs`) allows attaching a `.vdi` at boot and mounting `/` directly from `/dev/vdloop0p2`.

## Structure
- `include/vdloop_uapi.h` — Versioned user/kernel UAPI (`ioctl`s and structs) designed for forward compatibility.
- `kernel/` — Out-of-tree Linux kernel module (`vdloop.ko`).
- `tools/` — Userland `vdlosetup` utility and `vdsnapshot.c` stub.
- `dkms.conf` — DKMS configuration for automatic rebuilds across kernel updates.

## Build & Test (Linux 6.x / 7.x)

1. **Build the module and tools:**
   ```bash
   make
   ```

2. **Load the kernel module:**
   ```bash
   sudo insmod kernel/vdloop.ko
   lsmod | grep vdloop
   # Expected: vdloop  20480  0
   ```

3. **Create a 1 GiB dynamic VDI test image:**
   ```bash
   qemu-img create -f vdi tools/test.vdi 1G
   # Expected: Formatting 'tools/test.vdi', fmt=vdi size=1073741824 static=off
   ```

4. **Attach, verify capacity, list, and detach:**
   ```bash
   sudo ./tools/vdlosetup -v /dev/vdloop0 tools/test.vdi
   # Expected: Attached tools/test.vdi -> /dev/vdloop0 (format=1)

   sudo blockdev --getsize64 /dev/vdloop0
   # Expected: 1073741824

   sudo ./tools/vdlosetup -a
   sudo ./tools/vdlosetup -C /dev/vdloop0   # online in-place compaction
   sudo ./tools/vdlosetup -d /dev/vdloop0
   ```

5. **Partitioning & Formatting (GPT: EFI/FAT32 + ext4):**
   ```bash
   sudo sgdisk -Z /dev/vdloop0
   sudo sgdisk -n 1:0:+100M -t 1:ef00 -c 1:"EFI" /dev/vdloop0
   sudo sgdisk -n 2:0:0     -t 2:8300 -c 2:"Linux" /dev/vdloop0
   sudo partprobe /dev/vdloop0
   ls -l /dev/vdloop0*

   sudo mkfs.vfat -F 32 /dev/vdloop0p1
   sudo mkfs.ext4 /dev/vdloop0p2
   ```

6. **Unload the module:**
   ```bash
   sudo rmmod vdloop
   ```
