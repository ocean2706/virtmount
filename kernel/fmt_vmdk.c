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
	if (n != sizeof(st->magic) || be32_to_cpu(st->magic) != VMDK4_MAGIC) {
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

	return 0;
}

static void vmdk_close(struct vdloop_device *lo)
{
	/* Note: lo->fmt_priv is cleared by caller if stored there */
}

static int vmdk_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	memset(buf, 0, len);
	return 0;
}

static int vmdk_discard(struct vdloop_device *lo, size_t len, loff_t pos)
{
	/* TODO: Clear Grain Table entries for full grains and punch holes */
	(void)lo;
	(void)len;
	(void)pos;
	return 0;
}

static int vmdk_compact(struct vdloop_device *lo)
{
	/* TODO: Relocate trailing grains into freed GTE slots and vfs_truncate */
	(void)lo;
	return 0;
}

const struct vdloop_fmt_ops vmdk_fmt_ops = {
	.name    = "vmdk",
	.open    = vmdk_open,
	.close   = vmdk_close,
	.read    = vmdk_read,
	.discard = vmdk_discard,
	.compact = vmdk_compact,
};
