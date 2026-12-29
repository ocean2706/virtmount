// SPDX-License-Identifier: GPL-2.0
/*
 * fmt_vmdk.c - VMDK4 sparse extent format backend for vdloop
 * Adapted from QEMU block/vmdk.c
 */

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/byteorder/generic.h>

#include "vdloop_uapi.h"
#include "vmdk_format.h"
#include "vd_backend_iface.h"

struct vdloop_vmdk_state {
	struct file *file;
	u32 magic;
	struct vmdk4_header hdr;
	u32 *gd;
	u32 gd_size;
	u32 gtes_per_gt;
	u64 grain_bytes;
};

static int vmdk_open(struct vdloop_device *lo, struct file *file, u64 *virtual_size)
{
	struct vdloop_vmdk_state *st;
	loff_t pos = 0;
	u64 gd_sectors, gt_bytes;
	ssize_t n;

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	n = kernel_read(file, &st->magic, sizeof(st->magic), &pos);
	if (n != sizeof(st->magic) || le32_to_cpu(st->magic) != VMDK4_MAGIC) {
		kfree(st);
		return -EINVAL;
	}

	n = kernel_read(file, &st->hdr, sizeof(st->hdr), &pos);
	if (n != sizeof(st->hdr)) {
		kfree(st);
		return -EIO;
	}

	*virtual_size = le64_to_cpu(st->hdr.capacity) << 9;
	st->grain_bytes = le64_to_cpu(st->hdr.grain_size) << 9;
	st->gtes_per_gt = le32_to_cpu(st->hdr.num_gtes_per_gt);
	if (!st->grain_bytes || !st->gtes_per_gt) {
		kfree(st);
		return -EINVAL;
	}

	gt_bytes = (u64)st->gtes_per_gt * st->grain_bytes;
	gd_sectors = DIV_ROUND_UP(*virtual_size, gt_bytes);
	st->gd_size = (u32)gd_sectors;
	st->gd = kvmalloc_array(st->gd_size, sizeof(u32), GFP_KERNEL);
	if (!st->gd) {
		kfree(st);
		return -ENOMEM;
	}

	pos = le64_to_cpu(st->hdr.gd_offset) << 9;
	n = kernel_read(file, st->gd, (size_t)st->gd_size * sizeof(u32), &pos);
	if (n != (ssize_t)((size_t)st->gd_size * sizeof(u32))) {
		kvfree(st->gd);
		kfree(st);
		return -EIO;
	}

	st->file = file;
	vdloop_set_priv(lo, st);
	return 0;
}

static void vmdk_close(struct vdloop_device *lo)
{
	struct vdloop_vmdk_state *st = vdloop_get_priv(lo);

	if (st) {
		kvfree(st->gd);
		kfree(st);
		vdloop_set_priv(lo, NULL);
	}
}

static int vmdk_lookup_grain(struct file *file, struct vdloop_vmdk_state *st,
			     loff_t pos, bool alloc, u64 *grain_sector)
{
	u64 gt_bytes = (u64)st->gtes_per_gt * st->grain_bytes;
	u32 gd_idx = (u32)(pos / gt_bytes);
	u32 gte_idx = (u32)((pos % gt_bytes) / st->grain_bytes);
	u32 gt_sec;
	__le32 gte;
	loff_t gte_pos;
	ssize_t n;

	if (gd_idx >= st->gd_size)
		return -EIO;

	gt_sec = le32_to_cpu(st->gd[gd_idx]);
	if (!gt_sec)
		return -EIO;

	gte_pos = ((loff_t)gt_sec << 9) + ((loff_t)gte_idx * sizeof(u32));
	n = kernel_read(file, &gte, sizeof(gte), &gte_pos);
	if (n != sizeof(gte))
		return -EIO;

	*grain_sector = le32_to_cpu(gte);
	if (*grain_sector == 0 && alloc) {
		loff_t eof = round_up(i_size_read(file_inode(file)), (loff_t)st->grain_bytes);
		u32 new_sec = (u32)(eof >> 9);
		__le32 le_sec = cpu_to_le32(new_sec);

		if (vfs_fallocate(file, 0, eof, st->grain_bytes))
			return -EIO;
		gte_pos = ((loff_t)gt_sec << 9) + ((loff_t)gte_idx * sizeof(u32));
		if (kernel_write(file, &le_sec, sizeof(le_sec), &gte_pos) != sizeof(le_sec))
			return -EIO;
		*grain_sector = new_sec;
	}
	return 0;
}

static int vmdk_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	struct vdloop_vmdk_state *st = vdloop_get_priv(lo);
	u64 grain_sec = 0;
	loff_t phys_pos;
	ssize_t ret;

	if (!st)
		return -EIO;
	if (vmdk_lookup_grain(st->file, st, pos, false, &grain_sec))
		return -EIO;
	if (!grain_sec) {
		memset(buf, 0, len);
		return 0;
	}
	phys_pos = ((loff_t)grain_sec << 9) + (pos % st->grain_bytes);
	ret = kernel_read(st->file, buf, len, &phys_pos);
	return (ret < 0) ? (int)ret : 0;
}

static int vmdk_write(struct vdloop_device *lo, const void *buf, size_t len, loff_t pos)
{
	struct vdloop_vmdk_state *st = vdloop_get_priv(lo);
	u64 grain_sec = 0;
	loff_t phys_pos;
	ssize_t ret;

	if (!st)
		return -EIO;
	if (vmdk_lookup_grain(st->file, st, pos, true, &grain_sec))
		return -EIO;
	phys_pos = ((loff_t)grain_sec << 9) + (pos % st->grain_bytes);
	ret = kernel_write(st->file, buf, len, &phys_pos);
	return (ret < 0) ? (int)ret : 0;
}

static int vmdk_discard(struct vdloop_device *lo, size_t len, loff_t pos)
{
	struct vdloop_vmdk_state *st = vdloop_get_priv(lo);
	loff_t end = pos + (loff_t)len;
	loff_t cur;

	if (!st || !st->grain_bytes)
		return 0;

	cur = round_up(pos, st->grain_bytes);
	while (cur + st->grain_bytes <= end) {
		u64 gt_bytes = (u64)st->gtes_per_gt * st->grain_bytes;
		u32 gd_idx = (u32)(cur / gt_bytes);
		u32 gte_idx = (u32)((cur % gt_bytes) / st->grain_bytes);
		if (gd_idx < st->gd_size && st->gd[gd_idx]) {
			u32 gt_sec = le32_to_cpu(st->gd[gd_idx]);
			loff_t gte_pos = ((loff_t)gt_sec << 9) + ((loff_t)gte_idx * sizeof(u32));
			__le32 zero = 0;
			kernel_write(st->file, &zero, sizeof(zero), &gte_pos);
		}
		cur += st->grain_bytes;
	}
	return 0;
}

static int vmdk_compact(struct vdloop_device *lo)
{
	struct vdloop_vmdk_state *st = vdloop_get_priv(lo);
	u64 max_end = 0;
	u32 gd_idx, gte_idx;

	if (!st || !st->gd)
		return 0;

	for (gd_idx = 0; gd_idx < st->gd_size; gd_idx++) {
		u32 gt_sec = le32_to_cpu(st->gd[gd_idx]);
		if (!gt_sec)
			continue;
		for (gte_idx = 0; gte_idx < st->gtes_per_gt; gte_idx++) {
			__le32 gte;
			loff_t gte_pos = ((loff_t)gt_sec << 9) + ((loff_t)gte_idx * sizeof(u32));
			if (kernel_read(st->file, &gte, sizeof(gte), &gte_pos) == sizeof(gte) && gte) {
				u64 end = ((u64)le32_to_cpu(gte) << 9) + st->grain_bytes;
				if (end > max_end)
					max_end = end;
			}
		}
	}
	if (max_end > 0)
		vfs_truncate(&st->file->f_path, max_end);
	return 0;
}

const struct vdloop_fmt_ops vmdk_fmt_ops = {
	.name    = "vmdk",
	.open    = vmdk_open,
	.close   = vmdk_close,
	.read    = vmdk_read,
	.write   = vmdk_write,
	.discard = vmdk_discard,
	.compact = vmdk_compact,
};
