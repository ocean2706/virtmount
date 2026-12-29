# vdsk-dm

Userspace VDSK v1 container & Device-Mapper (`dmsetup`) tool, independent of `vdloop.ko`.

## Build
```bash
make -C vdsk-dm
```

## Usage
```bash
./vdsk-dm/vdsk-dm create disk.vdsk 1073741824
./vdsk-dm/vdsk-dm info disk.vdsk
sudo ./vdsk-dm/vdsk-dm dm-create my_vdsk /dev/loop0 2097152
sudo ./vdsk-dm/vdsk-dm dm-remove my_vdsk
```
