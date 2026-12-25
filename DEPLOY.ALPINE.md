# Deploying Alpine Linux (Minimal + `linux-virt`) to `/dev/vdloop0`

Assumes `/dev/vdloop0` is already partitioned and formatted (`p1` = EFI/FAT32, `p2` = ext4) as described in [README.md](README.md).

```bash
#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/vdloop0"
MNT="/mnt/vdloop_alpine"
ALPINE_VER="3.21"
ALPINE_TAR="alpine-minirootfs-3.21.2-x86_64.tar.gz"
ALPINE_URL="https://dl-cdn.alpinelinux.org/alpine/v${ALPINE_VER}/releases/x86_64/${ALPINE_TAR}"

mkdir -p "$MNT"
mount "${DEV}p2" "$MNT"
mkdir -p "$MNT/boot/efi"
mount "${DEV}p1" "$MNT/boot/efi"

curl -fsSL "$ALPINE_URL" -o "/tmp/${ALPINE_TAR}"
tar -xzf "/tmp/${ALPINE_TAR}" -C "$MNT"

cp /etc/resolv.conf "$MNT/etc/resolv.conf"
mount --bind /dev  "$MNT/dev"
mount --bind /proc "$MNT/proc"
mount --bind /sys  "$MNT/sys"

cat > "$MNT/etc/fstab" <<'EOF'
/dev/vda2  /          ext4  defaults,discard  0 1
/dev/vda1  /boot/efi  vfat  defaults          0 2
EOF

chroot "$MNT" /bin/sh -eux <<'EOF'
apk update
apk add --no-cache alpine-base linux-virt grub grub-efi efibootmgr e2fsprogs
grub-install --target=x86_64-efi --efi-directory=/boot/efi --bootloader-id=alpine --removable --no-nvram
grub-mkconfig -o /boot/grub/grub.cfg
rc-update add devfs sysinit
rc-update add mdev sysinit
rc-update add hwdrivers sysinit
rc-update add networking boot
rc-update add local default
EOF

umount -R "$MNT"
```
