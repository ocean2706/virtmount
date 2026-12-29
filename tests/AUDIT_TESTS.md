# Audit Verification Scripts

## 1. 2 GiB Stress + `SIGKILL` Fault-Injection + `fstrim` + `VDLOOP_COMPACT` + `qemu-img check`

```bash
#!/usr/bin/env bash
set -euo pipefail

MNT="/mnt/vdtest"
mkdir -p "$MNT"

for FMT in vdi vhdx vmdk; do
  IMG="/tmp/prod_${FMT}.${FMT}"
  rm -f "$IMG"
  qemu-img create -f "$FMT" "$IMG" 2G
  sudo ./tools/vdlosetup /dev/vdloop0 "$IMG"
  sudo sgdisk -Z /dev/vdloop0
  sudo sgdisk -n 1:0:+100M -t 1:ef00 /dev/vdloop0
  sudo sgdisk -n 2:0:0     -t 2:8300 /dev/vdloop0
  sudo partprobe /dev/vdloop0
  sudo sgdisk -v /dev/vdloop0

  sudo mkfs.ext4 -q -F /dev/vdloop0p2
  sudo mount -o discard /dev/vdloop0p2 "$MNT"

  sudo dd if=/dev/urandom of="$MNT/big1" bs=1M count=64 status=none conv=fsync
  (sudo dd if=/dev/urandom of="$MNT/killme" bs=1M count=128 status=none) &
  DPID=$!
  sleep 0.1
  sudo kill -9 "$DPID" 2>/dev/null || true
  wait "$DPID" 2>/dev/null || true

  sudo rm -f "$MNT/big1" "$MNT/killme"
  sudo fstrim -v "$MNT"
  sudo umount "$MNT"

  sudo ./tools/vdlosetup -C /dev/vdloop0
  sudo e2fsck -fn /dev/vdloop0p2
  sudo ./tools/vdlosetup -d /dev/vdloop0
  qemu-img check "$IMG"
  rm -f "$IMG"
done
```

## 2. E2E QEMU UEFI Boot + In-VM `sha256sum`/`md5sum` + Host Remount Verification

```bash
#!/usr/bin/env bash
set -euo pipefail

MNT="/mnt/vdtest"
mkdir -p "$MNT"

for FMT in vdi vmdk vhdx; do
  IMG="/tmp/e2e_${FMT}.${FMT}"
  LOG="/tmp/e2e_${FMT}.log"
  rm -f "$IMG" "$LOG"

  qemu-img create -f "$FMT" "$IMG" 1G
  sudo ./tools/vdlosetup /dev/vdloop0 "$IMG"
  sudo sgdisk -Z /dev/vdloop0
  sudo sgdisk -n 1:0:+100M -t 1:ef00 /dev/vdloop0
  sudo sgdisk -n 2:0:0     -t 2:8300 /dev/vdloop0
  sudo partprobe /dev/vdloop0

  SRC_LOOP=$(sudo losetup -fP --show /tmp/alpine_base.raw)
  sudo dd if="${SRC_LOOP}p1" of=/dev/vdloop0p1 bs=4M status=none conv=fsync
  sudo dd if="${SRC_LOOP}p2" of=/dev/vdloop0p2 bs=4M status=none conv=fsync
  sudo losetup -d "$SRC_LOOP"

  sudo mount /dev/vdloop0p2 "$MNT"
  sudo tee "$MNT/etc/local.d/vdtest.start" >/dev/null <<'TEST'
#!/bin/sh
exec >/dev/ttyS0 2>&1
set -e
mount -o remount,rw / || true
dd if=/dev/urandom of=/root/boot_test.bin bs=1M count=8
sha256sum /root/boot_test.bin > /root/boot_test.sha256
md5sum /root/boot_test.bin > /root/boot_test.md5
sha256sum -c /root/boot_test.sha256
md5sum -c /root/boot_test.md5
echo "ALPINE_BOOT_TEST_OK"
poweroff -f
TEST
  sudo chmod +x "$MNT/etc/local.d/vdtest.start"
  sudo umount "$MNT"
  sudo ./tools/vdlosetup -d /dev/vdloop0

  timeout 45 qemu-system-x86_64 -m 512M -enable-kvm -display none -no-reboot \
    -chardev file,id=ser0,path="$LOG" -serial chardev:ser0 \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/edk2/ovmf/OVMF_CODE.fd \
    -drive if=pflash,format=raw,file=/tmp/OVMF_VARS.fd \
    -drive file="$IMG",format="$FMT",if=virtio

  grep -q "ALPINE_BOOT_TEST_OK" "$LOG"

  sudo ./tools/vdlosetup /dev/vdloop0 "$IMG"
  sudo partprobe /dev/vdloop0
  sudo mount /dev/vdloop0p2 "$MNT"
  EXP_SHA=$(awk '{print $1}' "$MNT/root/boot_test.sha256")
  GOT_SHA=$(sha256sum "$MNT/root/boot_test.bin" | awk '{print $1}')
  EXP_MD5=$(awk '{print $1}' "$MNT/root/boot_test.md5")
  GOT_MD5=$(md5sum "$MNT/root/boot_test.bin" | awk '{print $1}')
  [ "$EXP_SHA" = "$GOT_SHA" ] && [ "$EXP_MD5" = "$GOT_MD5" ]
  sudo umount "$MNT"
  sudo e2fsck -fn /dev/vdloop0p2
  sudo ./tools/vdlosetup -d /dev/vdloop0
  qemu-img check "$IMG"
  rm -f "$IMG" "$LOG"
done
```
