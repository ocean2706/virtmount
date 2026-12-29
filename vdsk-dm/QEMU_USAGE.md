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

## 2. Snapshot Chain (`DELTA`) Flatten & Export

```bash
./vdsk-dm/vdsk-dm verify-chain delta2.vdsk delta1.vdsk base.vdsk
./vdsk-dm/vdsk-dm flatten-chain flat.vdsk delta2.vdsk delta1.vdsk base.vdsk
./vdsk-dm/vdsk-dm export flat.vdsk vm.raw

qemu-system-x86_64 -m 1G -enable-kvm -drive file=vm.raw,format=raw,if=virtio
```
