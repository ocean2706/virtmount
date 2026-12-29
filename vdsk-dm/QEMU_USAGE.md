# Using `.vdsk` Images with QEMU

Since QEMU does not natively parse `.vdsk`, you can expose `.vdsk` containers via **Device-Mapper (`dm-linear`)** or **flatten + export** without patching QEMU.

## 1. Live VM Boot via Device-Mapper

```bash
LOOP=$(sudo losetup -f --show disk.vdsk)
SECTORS=$(($(./vdsk-dm/vdsk-dm info disk.vdsk | sed -n 's/.*virtual_size=\([0-9]*\).*/\1/p') / 512))
sudo ./vdsk-dm/vdsk-dm dm-create vm_vdsk "$LOOP" "$SECTORS"

sudo qemu-system-x86_64 -m 1G -enable-kvm \
  -drive file=/dev/mapper/vm_vdsk,format=raw,if=virtio,discard=unmap
```

Teardown after VM shutdown:
```bash
sudo ./vdsk-dm/vdsk-dm dm-remove vm_vdsk
sudo losetup -d "$LOOP"
```

## 2. Mode 1 — Golden -> Leaf Chain Boot (`leaf-attach` / `leaf-detach`)

```bash
./vdsk-dm/vdsk-dm seal-golden golden.vdsk
./vdsk-dm/vdsk-dm create-delta golden.vdsk leaf.vdsk
sudo ./vdsk-dm/vdsk-dm leaf-attach vm_leaf leaf.vdsk golden.vdsk

sudo qemu-system-x86_64 -m 1G -enable-kvm \
  -drive file=/dev/mapper/vm_leaf,format=raw,if=virtio,discard=unmap

sudo ./vdsk-dm/vdsk-dm leaf-detach vm_leaf
```

## 3. Mode 2 — Snapshot, Revert, Commit, & Offline `compact`

*(Quiesce/stop the guest or run QMP `fsfreeze` before host-side `snap-revert` / `snap-commit` / `compact`.)*

```bash
./vdsk-dm/vdsk-dm snap-create work.vdsk snap1.vdsk
./vdsk-dm/vdsk-dm snap-commit snap1.vdsk work.vdsk
./vdsk-dm/vdsk-dm compact work.vdsk   # offline in-place du == ls (VDSK_FLAG_PACKED)
```

## 4. Direct Chain `export` (`DELTA` -> `.raw`)

```bash
./vdsk-dm/vdsk-dm verify-chain delta2.vdsk delta1.vdsk base.vdsk
./vdsk-dm/vdsk-dm export delta2.vdsk delta1.vdsk base.vdsk vm.raw

qemu-system-x86_64 -m 1G -enable-kvm -drive file=vm.raw,format=raw,if=virtio
```

## 5. Native `vhost-user-blk` (`vdsk-vhost-user-blk`, No `losetup`/`dmsetup`)

```bash
./vdsk-vhost-user-blk/vdsk-vhost-user-blk /tmp/vdsk.sock disk.vdsk &
qemu-system-x86_64 -m 1G -enable-kvm \
  -object memory-backend-memfd,id=mem,size=1G,share=on \
  -numa node,memdev=mem \
  -chardev socket,id=char0,path=/tmp/vdsk.sock \
  -device vhost-user-blk-pci,chardev=char0,id=blk0
```

## 6. Using `.vdi`, `.vmdk`, and `.vhdx` Images

Convert existing `.vdi`, `.vmdk`, or `.vhdx` images into `.vdsk` (or mount directly with `vdloop.ko`):

```bash
qemu-img convert -O raw disk.vdi disk.raw   # works for .vdi, .vmdk, .vhdx
./vdsk-dm/vdsk-dm create disk.vdsk "$(stat -c %s disk.raw)"
dd if=disk.raw of=disk.vdsk bs=4M seek=1 conv=notrunc
```
