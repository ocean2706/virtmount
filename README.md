# VirtMount (`VDSK v1` / `ublk` / `vhost-user-blk`)

> **Deprecation Notice:** The out-of-tree kernel driver `vdloop.ko` and `vdlosetup` are **deprecated** in favor of Linux's in-tree **`ublk_drv`** (`vdsk-ublkd` / `vdublk-rust`), **`vhost-user-blk`** (`vdsk-vhost-user-blk`), and **`dm-linear`** (`vdsk-dm`).  
> **Why:** Moving the block/format layer to userspace over `io_uring` (`ublk`) and shared-memory virtqueues (`vhost-user-blk`) eliminates out-of-tree kernel module ABI breakage, avoids kernel-panic risks on malformed images, and works out of the box on standard Linux 6.0+ kernels.

---

## Architecture Overview

| Component | Path | Purpose |
| :--- | :--- | :--- |
| **`vdsk-dm`** | `vdsk-dm/vdsk-dm` | `VDSK v1` container management, `du == ls` compaction, Mode 1/Mode 2 snapshots, and `dm-linear` mapping |
| **`vdsk-ublkd`** | `vdsk-ublkd/vdsk-ublkd` | C `io_uring` `ublk` server (`/dev/ublkbN`) for `VDSK`, `VDI`, `VMDK`, and `VHDX` |
| **`vdublk-rust`** | `vdublk-rust/target/release/vdublk-rust` | Rust `io_uring` `ublk` server (`/dev/ublkbN`) for `VDSK`, `VDI`, `VMDK`, and `VHDX` |
| **`vdsk-vhost-user-blk`** | `vdsk-vhost-user-blk/vdsk-vhost-user-blk` | Userspace `vhost-user-blk` daemon for direct QEMU `vhost-user-blk-pci` attach |

---

## `VDSK v1` Disk Format, Golden Images, & Snapshotting

The `VDSK v1` format (`vdsk-specs/VDSK_SPEC.md`) uses a `4 KiB` primary header (`CRC32C` checksummed) and a `4 MiB` (`4194304`-byte) default `payload_offset`, supporting two explicit lifecycles in **`vdsk-dm`**:

- **Mode 1 — Golden Image -> Leaf Chains (`seal-golden`, `create-delta`, `leaf-attach`, `leaf-detach`):**
  - `vdsk-dm seal-golden <base.vdsk>` marks a verified `BASE` read-only (`VDSK_FLAG_READONLY`, `0444`).
  - `vdsk-dm create-delta <parent.vdsk> <leaf.vdsk>` creates `DELTA` overlay chains (`parent_uuid` + SHA-256 `parent_digest` verified).
  - Live `snap-*` operations are blocked on Mode 1 leaves and golden bases (exit `6`).
- **Mode 2 — Live Snapshot Session + Commit (`snap-create`, `snap-revert`, `snap-commit`, `compact`):**
  - `snap-create <base.vdsk> <snap.vdsk>` creates a `DELTA` snapshot on a writable `BASE`.
  - `snap-revert <snap.vdsk> <base.vdsk>` restores `BASE` (bumping `generation` and rejecting stale pre-revert `snap-commit`s with exit `4`).
  - `snap-commit <leaf_snap.vdsk> [...] <base.vdsk>` merges the snapshot chain back into `BASE` with `VDSK_FLAG_DIRTY` crash-safety.
  - `vdsk-dm compact <base.vdsk>` performs offline staging-safe compaction (`VDSK_FLAG_PACKED = 0x20`, `du == ls`).

---

## Migration Path (`vdloop` -> `ublk` / `vhost-user-blk`)

- **Host block device (replacing `vdlosetup`):**
  ```bash
  sudo modprobe ublk_drv
  sudo ./vdsk-ublkd/vdsk-ublkd disk.vdsk --id 0   # or ./vdublk-rust/target/release/vdublk-rust
  ```
- **Direct QEMU attach (zero host block device):** Use `vdsk-vhost-user-blk` (`-device vhost-user-blk-pci`).

## Usage Guides

- [QEMU Usage](vdsk-dm/QEMU_USAGE.md)
- [Proxmox VE Usage](vdsk-dm/USAGE_PROXMOX.md)
- [Libvirt / `virsh` Usage](vdsk-dm/USAGE_LIBVIRT.md)
- [OpenStack / CloudStack Usage](vdsk-dm/USAGE_OPENSTACK.md)

---

## Enterprise, Large Disks, & Storage-Level Efficiency (In-Progress Analysis)

- **Direct Block Backing Over Monolithic Files:** For large-volume enterprise workloads, direct block backing via **Ceph (RBD)**, **LVM slicing**, or similar block storage backends is preferred over multi-terabyte flat/sparse disk files, regardless of backend quality.
- **Project Purpose:** Provide a unified layer for **disk introspection**, **ease of migration and preparation tasks**, and **golden image management** across heterogeneous hypervisors and storage backends.
- **Storage-Layer Deduplication & Compression:** Deduplication and compression belong at the storage layer (Ceph/RBD, LVM/thin-pool, ZFS, or host filesystem) rather than re-implemented inside image formats.
- **How `VDSK v1` Aligns:**
  - `origin_type` tracks provenance (`RAW`, `LV`, `RBD`, `NBD`, `CEPH`) without coupling payload layout to a single backend.
  - `4 MiB` (`4194304`-byte) aligned `payload_offset` maps cleanly to `dm-linear` / block-device extents without unaligned RMW penalties.
  - `VDSK_EXT_ZERO` barriers and offline `compact` (`VDSK_FLAG_PACKED`, `du == ls`) keep freed space reclaimable and predictable for underlying thin-provisioned storage.
