# TODO

## Snapshots & Differencing Images
- [ ] **Snapshotting (`vdsnapshot`):** Implement offline snapshot creation, listing, merging, and deletion across `.vdi`, `.vmdk`, and `.vhd`/`.vhdx`/`.vpc` (treated as one format).
- [ ] **Live Snapshotting:** Support online/live snapshot creation and backing-chain switching while `/dev/vdloopN` is attached.
- [ ] **Parent-chain reads:** Resolve unallocated blocks in differencing images by walking parent backing files.

## Format Backends
- [x] **VHDX (`fmt_vhdx.c`):** Metadata-region `virtual_size` parsing, BAT read/write/discard, and `vhdx_compact`.
- [x] **VMDK (`fmt_vmdk.c`):** Grain-table read/write, `vmdk_discard`, and `vmdk_compact`.
- [ ] **QCOW2:** Add `fmt_qcow2.c` backend.

## Driver & Tooling
- [ ] **`vdlosetup -a`:** Implement listing all attached `/dev/vdloopN` devices with backing file paths.
- [ ] **DKMS & Initramfs:** Add `dracut` / `mkinitfs` hooks for native `.vd` rootfs boot.
