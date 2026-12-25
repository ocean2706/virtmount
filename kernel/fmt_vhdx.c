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

struct vdloop_vhdx_state {
	struct vhdx_file_identifier id;
	struct vhdx_header hdr;
	u64 *bat;
	u32 bat_entries;
};

static int vhdx_open(struct vdloop_device *lo, struct file *file, u64 *virtual_size)
{
	struct vdloop_vhdx_state *st;
	loff_t pos = 0;
	u32 reg_sig;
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
	n = kernel_read(file, &reg_sig, sizeof(reg_sig), &pos);
	if (n != sizeof(reg_sig) || le32_to_cpu(reg_sig) != VHDX_REGION_SIGNATURE) {
		kfree(st);
		return -EINVAL;
	}

	*virtual_size = i_size_read(file_inode(file));
	return 0;
}

static void vhdx_close(struct vdloop_device *lo)
{
}

static int vhdx_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	memset(buf, 0, len);
	return 0;
}

static int vhdx_discard(struct vdloop_device *lo, size_t len, loff_t pos)
{
	/* TODO: Clear BAT entries for full blocks and punch holes */
	(void)lo;
	(void)len;
	(void)pos;
	return 0;
}

static int vhdx_compact(struct vdloop_device *lo)
{
	/* TODO: Relocate trailing BAT payload blocks into freed slots and vfs_truncate */
	(void)lo;
	return 0;
}

const struct vdloop_fmt_ops vhdx_fmt_ops = {
	.name    = "vhdx",
	.open    = vhdx_open,
	.close   = vhdx_close,
	.read    = vhdx_read,
	.discard = vhdx_discard,
	.compact = vhdx_compact,
};
