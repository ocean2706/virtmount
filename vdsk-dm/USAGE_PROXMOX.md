# Using `.vdsk` with Proxmox VE

Proxmox VE can consume `.vdsk` images via **Device-Mapper (`dm-linear`)** or **`vdloop`** as a raw block device, or by flattening/exporting to `qcow2`/`raw`.

## 1. Attach `.vdsk` as a Block Device for a Proxmox VM (`qm`)

```bash
# Map .vdsk via loop + dm-linear (offset 8192)
LOOP=$(losetup -f --show /var/lib/vz/images/100/disk.vdsk)
SECTORS=$(($(./vdsk-dm info /var/lib/vz/images/100/disk.vdsk | sed -n 's/.*virtual_size=\([0-9]*\).*/\1/p') / 512))
./vdsk-dm dm-create pve_vm100 "$LOOP" "$SECTORS"

# Attach /dev/mapper/pve_vm100 to VM 100
qm set 100 --scsi0 /dev/mapper/pve_vm100,discard=on
```

## 2. Import Flattened `.vdsk` into Proxmox Storage

```bash
./vdsk-dm export delta2.vdsk delta1.vdsk base.vdsk /tmp/vm100.raw
qm importdisk 100 /tmp/vm100.raw local-lvm --format raw
```

## 3. Native `ublk` Block Device (`vdsk-ublkd`, No Out-of-Tree Kernel Module)

```bash
modprobe ublk_drv
./vdsk-ublkd/vdsk-ublkd /var/lib/vz/images/100/disk.vdsk &
# Exposes /dev/ublkb0 (supports host mount, dmsetup, or qm set 100 --scsi0 /dev/ublkb0,discard=on)
```

*(Note: Proxmox `pvesm` has no built-in `.vdsk` plugin; use `vdsk-ublkd` via a `systemd` unit or `PVE::Storage::Custom::*` hook, and run `dmsetup remove` / `vdsk-ublkd del <id>` on teardown. For `.vdi`, `.vmdk`, or `.vhdx` sources, convert to raw via `qemu-img convert -O raw` or attach via `vdloop.ko`.)*
