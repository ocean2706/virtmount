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

static const u8 VHDX_META_GUID[16] = {
	0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b,
	0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e
};

static const u8 VHDX_VSIZE_GUID[16] = {
	0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48,
	0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8
};

static const u8 VHDX_FILE_PARAM_GUID[16] = {
	0x37, 0x67, 0xa1, 0xca, 0x36, 0xfa, 0x43, 0x4d,
	0xb3, 0xb6, 0x33, 0xf0, 0xaa, 0x44, 0xe7, 0x6b
};

struct vhdx_file_params {
	__le32 block_size;
	__le32 flags;
} __attribute__((packed));

struct vhdx_meta_header {
	__le64 signature;
	__le16 reserved;
	__le16 entry_count;
	__le32 reserved2[5];
} __attribute__((packed));

struct vhdx_meta_entry {
	u8     item_id[16];
	__le32 offset;
	__le32 length;
	__le32 flags;
	__le32 reserved;
} __attribute__((packed));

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

	u64 meta_offset = 0;
	cnt = min_t(u32, le32_to_cpu(r_hdr.entry_count), 64U);
	for (i = 0; i < cnt; i++) {
		n = kernel_read(file, &r_ent, sizeof(r_ent), &pos);
		if (n != sizeof(r_ent))
			break;
		if (memcmp(r_ent.guid, VHDX_BAT_GUID, 16) == 0) {
			st->bat_offset = le64_to_cpu(r_ent.file_offset);
			st->bat_entries = le32_to_cpu(r_ent.length) / sizeof(u64);
		} else if (memcmp(r_ent.guid, VHDX_META_GUID, 16) == 0) {
			meta_offset = le64_to_cpu(r_ent.file_offset);
		}
	}

	st->block_size = 32U * 1024U * 1024U;
	*virtual_size = i_size_read(file_inode(file));
	if (meta_offset) {
		struct vhdx_meta_header m_hdr;
		struct vhdx_meta_entry m_ent;
		loff_t mpos = meta_offset;
		if (kernel_read(file, &m_hdr, sizeof(m_hdr), &mpos) == sizeof(m_hdr)) {
			u16 mcnt = min_t(u16, le16_to_cpu(m_hdr.entry_count), 64U);
			for (i = 0; i < mcnt; i++) {
				if (kernel_read(file, &m_ent, sizeof(m_ent), &mpos) != sizeof(m_ent))
					break;
				if (memcmp(m_ent.item_id, VHDX_VSIZE_GUID, 16) == 0) {
					__le64 vs;
					loff_t vpos = meta_offset + le32_to_cpu(m_ent.offset);
					if (kernel_read(file, &vs, sizeof(vs), &vpos) == sizeof(vs))
						*virtual_size = le64_to_cpu(vs);
				} else if (memcmp(m_ent.item_id, VHDX_FILE_PARAM_GUID, 16) == 0) {
					struct vhdx_file_params fp;
					loff_t fpos = meta_offset + le32_to_cpu(m_ent.offset);
					if (kernel_read(file, &fp, sizeof(fp), &fpos) == sizeof(fp) &&
					    le32_to_cpu(fp.block_size) >= 1024U * 1024U)
						st->block_size = le32_to_cpu(fp.block_size);
				}
			}
		}
	}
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
		loff_t eof = round_up(i_size_read(file_inode(st->file)), (loff_t)st->block_size);
		__le64 le_ent = cpu_to_le64((u64)eof | VHDX_BAT_PAYLOAD_PRESENT);
		loff_t bat_pos = st->bat_offset + ((loff_t)idx * sizeof(u64));

		if (vfs_fallocate(st->file, 0, eof, st->block_size))
			return -EIO;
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
	struct vdloop_vhdx_state *st = vdloop_get_priv(lo);
	u64 max_end = 0;
	u32 i;

	if (!st || !st->bat)
		return 0;

	for (i = 0; i < st->bat_entries; i++) {
		u64 ent = le64_to_cpu(st->bat[i]);
		if ((ent & VHDX_BAT_STATE_MASK) == VHDX_BAT_PAYLOAD_PRESENT) {
			u64 end = (ent & VHDX_BAT_FILE_OFFSET_MASK) + st->block_size;
			if (end > max_end)
				max_end = end;
		}
	}
	if (max_end > 0)
		vfs_truncate(&st->file->f_path, max_end);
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
