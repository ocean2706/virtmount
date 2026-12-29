# Using `.vdsk` with Libvirt / `virsh`

Libvirt (`qemu-kvm`) can attach a `.vdsk` container via `/dev/mapper/<name>` (`type='block'`) with `discard='unmap'`.

## 1. Map `.vdsk` on the Host

```bash
LOOP=$(sudo losetup -f --show /var/lib/libvirt/images/vm1.vdsk)
SECTORS=$(($(./vdsk-dm info /var/lib/libvirt/images/vm1.vdsk | sed -n 's/.*virtual_size=\([0-9]*\).*/\1/p') / 512))
sudo ./vdsk-dm dm-create libvirt_vm1 "$LOOP" "$SECTORS"
```

## 2. Domain XML `<disk>` Snippet

```xml
<disk type='block' device='disk'>
  <driver name='qemu' type='raw' discard='unmap'/>
  <source dev='/dev/mapper/libvirt_vm1'/>
  <target dev='vda' bus='virtio'/>
</disk>
```

## 3. Teardown

```bash
sudo virsh shutdown vm1
sudo ./vdsk-dm dm-remove libvirt_vm1
sudo losetup -d "$LOOP"
./vdsk-dm compact /var/lib/libvirt/images/vm1.vdsk   # optional offline du == ls
```

*(For `.vdi`, `.vmdk`, or `.vhdx` sources, convert to raw with `qemu-img convert -O raw` and write at `4 MiB` offset into a `.vdsk` container, or attach directly via `vdloop.ko`.)*
