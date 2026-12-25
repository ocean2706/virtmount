# Deploying Alpine Linux (Minimal + `linux-virt`) to `/dev/vdloop0`

## 0. Create, Partition, and Format `test.vdi`

```bash
qemu-img create -f vdi test.vdi 1G
./vdlosetup -v -P /dev/vdloop0 test.vdi
sgdisk -Z /dev/vdloop0
sgdisk -n 1:0:+100M -t 1:ef00 -c 1:"EFI" /dev/vdloop0
sgdisk -n 2:0:0     -t 2:8300 -c 2:"Linux" /dev/vdloop0
partprobe /dev/vdloop0
mkfs.vfat -F 32 -n ALPEFI /dev/vdloop0p1
mkfs.ext4 -F /dev/vdloop0p2
```

## 1. Host Preparation Script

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

chroot "$MNT" /bin/true
```

## 2. Chroot Setup Script (`chroot /mnt/vdloop_alpine /bin/sh`)

Run inside `chroot /mnt/vdloop_alpine /bin/sh`:

```sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
set -eux

apk update
apk add --no-cache alpine-base linux-virt grub grub-efi efibootmgr e2fsprogs

ROOT_UUID=$(blkid /dev/vdloop0p2 | sed -n 's/.*UUID="\([^"]*\)".*/\1/p')
EFI_UUID=$(blkid /dev/vdloop0p1 | sed -n 's/.*UUID="\([^"]*\)".*/\1/p')
echo $ROOT_UUID
echo $EFI_UUID

cat > /etc/fstab <<EOF
UUID=${ROOT_UUID}  /          ext4  defaults,discard  0 1
UUID=${EFI_UUID}   /boot/efi  vfat  defaults          0 2
EOF
cat /etc/fstab
cat > /boot/grub/grub.cfg <<EOF
insmod part_gpt
insmod ext2
set timeout=1
set default=0

menuentry "Alpine Linux (linux-virt)" {
    search --no-floppy --set=root --file /boot/vmlinuz-virt
    linux /boot/vmlinuz-virt root=UUID=${ROOT_UUID} rootfstype=ext4 rw quiet
    initrd /boot/initramfs-virt
}
EOF
cat  /boot/grub/grub.cfg
mkdir -p /boot/efi/EFI/BOOT
grub-mkstandalone -O x86_64-efi -o /boot/efi/EFI/BOOT/BOOTX64.EFI \
  "boot/grub/grub.cfg=/boot/grub/grub.cfg"

rc-update add devfs sysinit
rc-update add mdev sysinit
rc-update add hwdrivers sysinit
rc-update add networking boot
rc-update add local default
```

## 3. Host Cleanup

After exiting `chroot`:

```bash
umount -R /mnt/vdloop_alpine
./vdlosetup -d /dev/vdloop0

# Verify kernel released everything from vdloop0
./vdlosetup -a               # should list nothing for vdloop0
mount | grep vdloop          # should return nothing
lsmod | grep vdloop          # 3rd column (refcount) should be 0
fuser -v /dev/vdloop0*       # should return nothing
```
