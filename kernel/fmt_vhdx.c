// SPDX-License-Identifier: GPL-2.0
/*
 * fmt_vhdx.c - VHDX / VPC format backend for vdloop
 * Adapted from QEMU block/vhdx.c
 */

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/byteorder/generic.h>

#include "vdloop_uapi.h"
#include "vhdx_format.h"
#include "vd_backend_iface.h"

#define VHDX_BAT_STATE_MASK         0x7ULL
#define VHDX_BAT_PAYLOAD_PRESENT    6ULL
#define VHDX_BAT_FILE_OFFSET_MASK   (~0xFFFFFULL)

struct vhdx_region_header {
	__le32 signature;
	__le32 checksum;
	__le32 entry_count;
	__le32 reserved;
} __attribute__((packed));

struct vhdx_region_entry {
	u8     guid[16];
	__le64 file_offset;
	__le32 length;
	__le32 required;
} __attribute__((packed));

static const u8 VHDX_BAT_GUID[16] = {
	0x66, 0x77, 0xc2, 0x2d, 0x23, 0xf6, 0x00, 0x42,
	0x9d, 0x64, 0x11, 0x5e, 0x9b, 0xfd, 0x4a, 0x08
};

struct vdloop_vhdx_state {
	struct file *file;
	struct vhdx_file_identifier id;
	struct vhdx_header hdr;
	u64 *bat;
	u32 bat_entries;
	u64 bat_offset;
	u32 block_size;
};

static int vhdx_open(struct vdloop_device *lo, struct file *file, u64 *virtual_size)
{
	struct vdloop_vhdx_state *st;
	struct vhdx_region_header r_hdr;
	struct vhdx_region_entry r_ent;
	loff_t pos = 0;
	u32 i, cnt;
	ssize_t n;

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	n = kernel_read(file, &st->id, sizeof(st->id), &pos);
	if (n != sizeof(st->id) || le64_to_cpu(st->id.signature) != VHDX_FILE_ID_SIGNATURE) {
		kfree(st);
		return -EINVAL;
	}

	pos = VHDX_HEADER1_OFFSET;
	n = kernel_read(file, &st->hdr, sizeof(st->hdr), &pos);
	if (n != sizeof(st->hdr) || le32_to_cpu(st->hdr.signature) != VHDX_HEADER_SIGNATURE) {
		kfree(st);
		return -EINVAL;
	}

	pos = VHDX_REGION_TABLE_OFFSET;
	n = kernel_read(file, &r_hdr, sizeof(r_hdr), &pos);
	if (n != sizeof(r_hdr) || le32_to_cpu(r_hdr.signature) != VHDX_REGION_SIGNATURE) {
		kfree(st);
		return -EINVAL;
	}

	cnt = min_t(u32, le32_to_cpu(r_hdr.entry_count), 64U);
	for (i = 0; i < cnt; i++) {
		n = kernel_read(file, &r_ent, sizeof(r_ent), &pos);
		if (n != sizeof(r_ent))
			break;
		if (memcmp(r_ent.guid, VHDX_BAT_GUID, 16) == 0) {
			st->bat_offset = le64_to_cpu(r_ent.file_offset);
			st->bat_entries = le32_to_cpu(r_ent.length) / sizeof(u64);
		}
	}

	st->block_size = 32U * 1024U * 1024U;
	if (st->bat_entries) {
		st->bat = kvmalloc_array(st->bat_entries, sizeof(u64), GFP_KERNEL);
		if (!st->bat) {
			kfree(st);
			return -ENOMEM;
		}
		pos = st->bat_offset;
		n = kernel_read(file, st->bat, (size_t)st->bat_entries * sizeof(u64), &pos);
		if (n != (ssize_t)((size_t)st->bat_entries * sizeof(u64))) {
			kvfree(st->bat);
			kfree(st);
			return -EIO;
		}
	}

	st->file = file;
	*virtual_size = i_size_read(file_inode(file));
	vdloop_set_priv(lo, st);
	return 0;
}

static void vhdx_close(struct vdloop_device *lo)
{
	struct vdloop_vhdx_state *st = vdloop_get_priv(lo);

	if (st) {
		kvfree(st->bat);
		kfree(st);
		vdloop_set_priv(lo, NULL);
	}
}

static int vhdx_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	struct vdloop_vhdx_state *st = vdloop_get_priv(lo);
	u32 idx;
	u64 entry, phys_off;
	loff_t phys_pos;
	ssize_t ret;

	if (!st || !st->bat)
		return -EIO;

	idx = (u32)(pos / st->block_size);
	if (idx >= st->bat_entries)
		return -EIO;

	entry = le64_to_cpu(st->bat[idx]);
	if ((entry & VHDX_BAT_STATE_MASK) != VHDX_BAT_PAYLOAD_PRESENT) {
		memset(buf, 0, len);
		return 0;
	}

	phys_off = entry & VHDX_BAT_FILE_OFFSET_MASK;
	phys_pos = phys_off + (pos % st->block_size);
	ret = kernel_read(st->file, buf, len, &phys_pos);
	return (ret < 0) ? (int)ret : 0;
}

static int vhdx_write(struct vdloop_device *lo, const void *buf, size_t len, loff_t pos)
{
	struct vdloop_vhdx_state *st = vdloop_get_priv(lo);
	u32 idx;
	u64 entry, phys_off;
	loff_t phys_pos;
	ssize_t ret;

	if (!st || !st->bat)
		return -EIO;

	idx = (u32)(pos / st->block_size);
	if (idx >= st->bat_entries)
		return -EIO;

	entry = le64_to_cpu(st->bat[idx]);
	if ((entry & VHDX_BAT_STATE_MASK) != VHDX_BAT_PAYLOAD_PRESENT) {
		loff_t eof = round_up(i_size_read(file_inode(st->file)), 1024ULL * 1024ULL);
		__le64 le_ent = cpu_to_le64((u64)eof | VHDX_BAT_PAYLOAD_PRESENT);
		loff_t bat_pos = st->bat_offset + ((loff_t)idx * sizeof(u64));

		st->bat[idx] = le_ent;
		if (kernel_write(st->file, &le_ent, sizeof(le_ent), &bat_pos) != sizeof(le_ent))
			return -EIO;
		phys_off = (u64)eof;
	} else {
		phys_off = entry & VHDX_BAT_FILE_OFFSET_MASK;
	}

	phys_pos = phys_off + (pos % st->block_size);
	ret = kernel_write(st->file, buf, len, &phys_pos);
	return (ret < 0) ? (int)ret : 0;
}

static int vhdx_discard(struct vdloop_device *lo, size_t len, loff_t pos)
{
	struct vdloop_vhdx_state *st = vdloop_get_priv(lo);
	loff_t end = pos + (loff_t)len;
	loff_t cur = round_up(pos, st->block_size);

	if (!st || !st->bat)
		return 0;

	while (cur + st->block_size <= end) {
		u32 idx = (u32)(cur / st->block_size);
		if (idx < st->bat_entries &&
		    (le64_to_cpu(st->bat[idx]) & VHDX_BAT_STATE_MASK) == VHDX_BAT_PAYLOAD_PRESENT) {
			__le64 zero_ent = 0;
			loff_t bat_pos = st->bat_offset + ((loff_t)idx * sizeof(u64));
			st->bat[idx] = 0;
			kernel_write(st->file, &zero_ent, sizeof(zero_ent), &bat_pos);
		}
		cur += st->block_size;
	}
	return 0;
}

static int vhdx_compact(struct vdloop_device *lo)
{
	(void)lo;
	return 0;
}

const struct vdloop_fmt_ops vhdx_fmt_ops = {
	.name    = "vhdx",
	.open    = vhdx_open,
	.close   = vhdx_close,
	.read    = vhdx_read,
	.write   = vhdx_write,
	.discard = vhdx_discard,
	.compact = vhdx_compact,
};
