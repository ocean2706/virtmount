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

ROOT_PARTUUID=$(blkid -s PARTUUID -o value "${DEV}p2")
EFI_PARTUUID=$(blkid -s PARTUUID -o value "${DEV}p1")

cat > "$MNT/etc/fstab" <<EOF
PARTUUID=${ROOT_PARTUUID}  /          ext4  defaults,discard  0 1
PARTUUID=${EFI_PARTUUID}   /boot/efi  vfat  defaults          0 2
EOF

chroot "$MNT" /bin/sh -eux <<'EOF'
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
apk update
apk add --no-cache alpine-base linux-virt grub grub-efi efibootmgr e2fsprogs
EOF

cat > "$MNT/boot/grub/grub.cfg" <<EOF
set timeout=1
set default=0

menuentry "Alpine Linux (linux-virt)" {
    search --no-floppy --set=root --file /boot/vmlinuz-virt
    linux /boot/vmlinuz-virt root=PARTUUID=${ROOT_PARTUUID} rootfstype=ext4 rw quiet
    initrd /boot/initramfs-virt
}
EOF

chroot "$MNT" /bin/sh -eux <<'EOF'
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p /boot/efi/EFI/BOOT
grub-mkstandalone -O x86_64-efi -o /boot/efi/EFI/BOOT/BOOTX64.EFI \
  "boot/grub/grub.cfg=/boot/grub/grub.cfg"
rc-update add devfs sysinit
rc-update add mdev sysinit
rc-update add hwdrivers sysinit
rc-update add networking boot
rc-update add local default
EOF

umount -R "$MNT"
```
