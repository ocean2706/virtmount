# Using `.vdsk` with OpenStack (Glance / Cinder / Nova)

OpenStack Nova/Cinder expects `raw` or `qcow2` images. Use `vdsk-dm` to **verify**, **flatten**, **compact**, and **export** `.vdsk` chains into Glance/Cinder.

## 1. Flatten & Export `.vdsk` for Glance Upload

```bash
./vdsk-dm verify-chain delta2.vdsk delta1.vdsk base.vdsk
./vdsk-dm export delta2.vdsk delta1.vdsk base.vdsk image.raw

openstack image create "vdsk-image" \
  --file image.raw \
  --disk-format raw \
  --container-format bare
```

## 2. Local Cinder / Compute Node Block Mapping

```bash
LOOP=$(sudo losetup -f --show /var/lib/cinder/volumes/vol1.vdsk)
SECTORS=$(($(./vdsk-dm info /var/lib/cinder/volumes/vol1.vdsk | sed -n 's/.*virtual_size=\([0-9]*\).*/\1/p') / 512))
sudo ./vdsk-dm dm-create cinder_vol1 "$LOOP" "$SECTORS"
```

*(For `.vdi`, `.vmdk`, or `.vhdx` images, convert to raw via `qemu-img convert -O raw` before `openstack image create` or importing into `.vdsk`.)*
