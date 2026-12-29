// SPDX-License-Identifier: GPL-2.0
/*
 * vdloop.c - Virtual Disk Loop block device driver (Linux 6.x+ blk-mq)
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include <linux/idr.h>
#include <linux/miscdevice.h>

#include "vdloop_uapi.h"
#include "vdi_format.h"
#include "vd_backend_iface.h"

#define VDLOOP_NAME "vdloop"

struct vdloop_vdi_state {
	struct vdi_header hdr;
	u32 *bmap;
	u32 block_size;
	u32 blocks_in_image;
	u64 offset_data;
};

struct vdloop_device {
	int number;
	struct gendisk *disk;
	struct blk_mq_tag_set tag_set;
	struct file *backing_file;
	struct vdloop_config cfg;
	const struct vdloop_fmt_ops *fmt_ops;
	void *fmt_priv;
	struct mutex lock;
	struct workqueue_struct *wq;
	bool compacting;
};

int vdloop_kread_full(struct file *file, void *buf, size_t len, loff_t pos)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = kernel_read(file, (char *)buf + done, len - done, &pos);
		if (n <= 0)
			return n < 0 ? (int)n : -EIO;
		done += (size_t)n;
	}
	return 0;
}

int vdloop_kwrite_full(struct file *file, const void *buf, size_t len, loff_t pos)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = kernel_write(file, (const char *)buf + done, len - done, &pos);
		if (n <= 0)
			return n < 0 ? (int)n : -EIO;
		done += (size_t)n;
	}
	return 0;
}

void *vdloop_get_priv(struct vdloop_device *lo)
{
	return lo->fmt_priv;
}

void vdloop_set_priv(struct vdloop_device *lo, void *priv)
{
	lo->fmt_priv = priv;
}

static int raw_open(struct vdloop_device *lo, struct file *file, u64 *virtual_size)
{
	*virtual_size = i_size_read(file_inode(file));
	return 0;
}

static void raw_close(struct vdloop_device *lo) {}

static int raw_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	ssize_t ret = kernel_read(lo->backing_file, buf, len, &pos);
	return (ret < 0) ? (int)ret : 0;
}

static int raw_write(struct vdloop_device *lo, const void *buf, size_t len, loff_t pos)
{
	ssize_t ret = kernel_write(lo->backing_file, buf, len, &pos);
	return (ret < 0) ? (int)ret : 0;
}

static int raw_flush(struct vdloop_device *lo)
{
	return vfs_fsync(lo->backing_file, 0);
}

static const struct vdloop_fmt_ops raw_fmt_ops = {
	.name  = "raw",
	.open  = raw_open,
	.close = raw_close,
	.read  = raw_read,
	.write = raw_write,
	.flush = raw_flush,
};

static int vdi_open(struct vdloop_device *lo, struct file *file, u64 *virtual_size)
{
	struct vdloop_vdi_state *st;
	loff_t pos = 0;
	size_t bmap_bytes;
	ssize_t n;

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	n = kernel_read(file, &st->hdr, sizeof(st->hdr), &pos);
	if (n != sizeof(st->hdr) || le32_to_cpu(st->hdr.signature) != VDI_SIGNATURE) {
		kfree(st);
		return -EINVAL;
	}

	st->block_size = le32_to_cpu(st->hdr.block_size);
	st->blocks_in_image = le32_to_cpu(st->hdr.blocks_in_image);
	st->offset_data = le32_to_cpu(st->hdr.offset_data);
	*virtual_size = le64_to_cpu(st->hdr.disk_size);

	bmap_bytes = (size_t)st->blocks_in_image * sizeof(u32);
	st->bmap = kvmalloc(bmap_bytes, GFP_KERNEL);
	if (!st->bmap) {
		kfree(st);
		return -ENOMEM;
	}

	pos = le32_to_cpu(st->hdr.offset_bmap);
	n = kernel_read(file, st->bmap, bmap_bytes, &pos);
	if (n != (ssize_t)bmap_bytes) {
		kvfree(st->bmap);
		kfree(st);
		return -EIO;
	}

	lo->fmt_priv = st;
	return 0;
}

static void vdi_close(struct vdloop_device *lo)
{
	struct vdloop_vdi_state *st = lo->fmt_priv;

	if (st) {
		kvfree(st->bmap);
		kfree(st);
		lo->fmt_priv = NULL;
	}
}

static int vdi_read(struct vdloop_device *lo, void *buf, size_t len, loff_t pos)
{
	struct vdloop_vdi_state *st = lo->fmt_priv;
	u32 blk_idx = (u32)(pos / st->block_size);
	u32 blk_off = (u32)(pos % st->block_size);
	u32 phys_blk;
	loff_t phys_pos;

	if (blk_idx >= st->blocks_in_image)
		return -EIO;

	phys_blk = le32_to_cpu(st->bmap[blk_idx]);
	if (!VDI_IS_ALLOCATED(phys_blk)) {
		memset(buf, 0, len);
		return 0;
	}

	phys_pos = st->offset_data + ((loff_t)phys_blk * st->block_size) + blk_off;
	return vdloop_kread_full(lo->backing_file, buf, len, phys_pos);
}

static int vdi_write(struct vdloop_device *lo, const void *buf, size_t len, loff_t pos)
{
	struct vdloop_vdi_state *st = lo->fmt_priv;
	u32 blk_idx = (u32)(pos / st->block_size);
	u32 blk_off = (u32)(pos % st->block_size);
	u32 phys_blk;
	loff_t phys_pos, bmap_pos;

	if (blk_idx >= st->blocks_in_image)
		return -EIO;

	phys_blk = le32_to_cpu(st->bmap[blk_idx]);
	if (!VDI_IS_ALLOCATED(phys_blk)) {
		__le32 le_blk;
		u32 new_blk = le32_to_cpu(st->hdr.blocks_allocated);

		phys_blk = new_blk;
		if (vfs_fallocate(lo->backing_file, 0,
				  st->offset_data + ((loff_t)new_blk * st->block_size),
				  st->block_size))
			return -EIO;
		le_blk = cpu_to_le32(new_blk);
		st->bmap[blk_idx] = le_blk;
		st->hdr.blocks_allocated = cpu_to_le32(new_blk + 1);

		bmap_pos = le32_to_cpu(st->hdr.offset_bmap) + ((loff_t)blk_idx * sizeof(u32));
		if (vdloop_kwrite_full(lo->backing_file, &le_blk, sizeof(le_blk), bmap_pos))
			return -EIO;
		{
			loff_t hdr_pos = offsetof(struct vdi_header, blocks_allocated);
			if (vdloop_kwrite_full(lo->backing_file, &st->hdr.blocks_allocated, sizeof(u32), hdr_pos))
				return -EIO;
		}
	}

	phys_pos = st->offset_data + ((loff_t)phys_blk * st->block_size) + blk_off;
	return vdloop_kwrite_full(lo->backing_file, buf, len, phys_pos);
}

static int vdi_discard(struct vdloop_device *lo, size_t len, loff_t pos)
{
	struct vdloop_vdi_state *st = lo->fmt_priv;
	loff_t end = pos + (loff_t)len;
	loff_t cur = round_up(pos, st->block_size);

	while (cur + st->block_size <= end) {
		u32 blk_idx = (u32)(cur / st->block_size);
		if (blk_idx < st->blocks_in_image &&
		    VDI_IS_ALLOCATED(le32_to_cpu(st->bmap[blk_idx]))) {
			__le32 le_disc = cpu_to_le32(VDI_DISCARDED);
			loff_t bmap_pos = le32_to_cpu(st->hdr.offset_bmap) +
					  ((loff_t)blk_idx * sizeof(u32));
			st->bmap[blk_idx] = le_disc;
			kernel_write(lo->backing_file, &le_disc, sizeof(le_disc), &bmap_pos);
		}
		cur += st->block_size;
	}
	return 0;
}

static int vdi_compact(struct vdloop_device *lo)
{
	struct vdloop_vdi_state *st = lo->fmt_priv;
	u32 alloc = le32_to_cpu(st->hdr.blocks_allocated);
	u32 i;
	void *buf;
	int ret = 0;

	if (!alloc)
		return 0;

	buf = kvmalloc(st->block_size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (i = 0; i < alloc; i++) {
		u32 last_phys = alloc - 1;
		u32 j, k;
		bool p_used = false;
		loff_t src_pos, dst_pos, bmap_pos;

		for (k = 0; k < st->blocks_in_image; k++) {
			if (le32_to_cpu(st->bmap[k]) == i) {
				p_used = true;
				break;
			}
		}
		if (p_used)
			continue;

		while (alloc > i) {
			last_phys = alloc - 1;
			for (j = 0; j < st->blocks_in_image; j++) {
				if (le32_to_cpu(st->bmap[j]) == last_phys)
					break;
			}
			if (j < st->blocks_in_image)
				break;
			alloc--;
		}
		if (alloc <= i)
			break;

		src_pos = st->offset_data + ((loff_t)last_phys * st->block_size);
		dst_pos = st->offset_data + ((loff_t)i * st->block_size);
		if (vdloop_kread_full(lo->backing_file, buf, st->block_size, src_pos) ||
		    vdloop_kwrite_full(lo->backing_file, buf, st->block_size, dst_pos)) {
			ret = -EIO;
			break;
		}

		st->bmap[j] = cpu_to_le32(i);
		bmap_pos = le32_to_cpu(st->hdr.offset_bmap) + ((loff_t)j * sizeof(u32));
		if (vdloop_kwrite_full(lo->backing_file, &st->bmap[j], sizeof(u32), bmap_pos)) {
			ret = -EIO;
			break;
		}
		alloc--;
	}

	kvfree(buf);
	if (ret == 0) {
		st->hdr.blocks_allocated = cpu_to_le32(alloc);
		{
			loff_t hdr_pos = offsetof(struct vdi_header, blocks_allocated);
			kernel_write(lo->backing_file, &st->hdr.blocks_allocated, sizeof(u32), &hdr_pos);
		}
		vfs_truncate(&lo->backing_file->f_path, st->offset_data + ((loff_t)alloc * st->block_size));
	}
	return ret;
}

static const struct vdloop_fmt_ops vdi_fmt_ops = {
	.name    = "vdi",
	.open    = vdi_open,
	.close   = vdi_close,
	.read    = vdi_read,
	.write   = vdi_write,
	.flush   = raw_flush,
	.discard = vdi_discard,
	.compact = vdi_compact,
};

static int vdloop_major;
static DEFINE_IDR(vdloop_index_idr);
static DEFINE_MUTEX(vdloop_ctl_mutex);

extern const struct vdloop_fmt_ops vhdx_fmt_ops;
extern const struct vdloop_fmt_ops vmdk_fmt_ops;

static int vdloop_validate_file(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct block_device *sb_bdev;

	if (!S_ISREG(inode->i_mode))
		return -EINVAL;

	sb_bdev = inode->i_sb->s_bdev;
	if (sb_bdev) {
		int maj = MAJOR(sb_bdev->bd_dev);
		if (maj == vdloop_major || maj == 7 /* LOOP_MAJOR */)
			return -ELOOP;
	}
	return 0;
}

static int vdloop_set_fd(struct vdloop_device *lo, struct vdloop_config __user *arg)
{
	struct vdloop_config cfg;
	struct file *file;
	const struct vdloop_fmt_ops *ops;
	u64 vsize = 0, end = 0;
	int ret;

	if (copy_from_user(&cfg, arg, sizeof(cfg)))
		return -EFAULT;
	if (cfg.version != VDLOOP_UAPI_VERSION)
		return -EINVAL;
	if (check_add_overflow(cfg.offset, cfg.size_limit, &end))
		return -EOVERFLOW;

	switch (cfg.format) {
	case VDLOOP_FMT_RAW:  ops = &raw_fmt_ops; break;
	case VDLOOP_FMT_VDI:  ops = &vdi_fmt_ops; break;
	case VDLOOP_FMT_VMDK: ops = &vmdk_fmt_ops; break;
	case VDLOOP_FMT_VHDX: ops = &vhdx_fmt_ops; break;
	default:              return -EOPNOTSUPP;
	}
	file = fget(cfg.fd);
	if (!file)
		return -EBADF;

	ret = vdloop_validate_file(file);
	if (ret) {
		fput(file);
		return ret;
	}

	{
		struct vdloop_device *other;
		struct inode *ino = file_inode(file);
		int id;

		mutex_lock(&vdloop_ctl_mutex);
		idr_for_each_entry(&vdloop_index_idr, other, id) {
			if (other != lo && other->backing_file) {
				struct inode *o_ino = file_inode(other->backing_file);
				if (o_ino->i_sb->s_dev == ino->i_sb->s_dev &&
				    o_ino->i_ino == ino->i_ino) {
					mutex_unlock(&vdloop_ctl_mutex);
					fput(file);
					return -EBUSY;
				}
			}
		}
		mutex_unlock(&vdloop_ctl_mutex);
	}

	mutex_lock(&lo->lock);
	if (lo->backing_file) {
		mutex_unlock(&lo->lock);
		fput(file);
		return -EBUSY;
	}
	ret = ops->open(lo, file, &vsize);
	if (ret) {
		mutex_unlock(&lo->lock);
		fput(file);
		return ret;
	}
	if (cfg.offset > vsize) {
		if (ops->close)
			ops->close(lo);
		mutex_unlock(&lo->lock);
		fput(file);
		return -EINVAL;
	}
	vsize -= cfg.offset;
	if (cfg.size_limit && cfg.size_limit < vsize)
		vsize = cfg.size_limit;

	lo->backing_file = file;
	lo->fmt_ops = ops;
	lo->cfg = cfg;
	set_disk_ro(lo->disk, !!(cfg.flags & 1));
	set_capacity(lo->disk, vsize >> 9);
	mutex_unlock(&lo->lock);
	return 0;
}

static int vdloop_clr_fd(struct vdloop_device *lo)
{
	struct file *filp;

	mutex_lock(&lo->lock);
	filp = lo->backing_file;
	if (!filp) {
		mutex_unlock(&lo->lock);
		return -ENXIO;
	}
	lo->backing_file = NULL;
	mutex_unlock(&lo->lock);

	flush_workqueue(lo->wq);

	mutex_lock(&lo->lock);
	vfs_fsync(filp, 0);
	if (lo->fmt_ops && lo->fmt_ops->close)
		lo->fmt_ops->close(lo);
	lo->fmt_ops = NULL;
	memset(&lo->cfg, 0, sizeof(lo->cfg));
	set_disk_ro(lo->disk, 0);
	set_capacity(lo->disk, 0);
	mutex_unlock(&lo->lock);

	fput(filp);
	return 0;
}

static int vdloop_ioctl(struct block_device *bdev, blk_mode_t mode,
			unsigned int cmd, unsigned long arg)
{
	struct vdloop_device *lo = bdev->bd_disk->private_data;

	switch (cmd) {
	case VDLOOP_SET_FD:
		return vdloop_set_fd(lo, (struct vdloop_config __user *)arg);
	case VDLOOP_CLR_FD:
		return vdloop_clr_fd(lo);
	case VDLOOP_GET_STATUS: {
		struct vdloop_config cfg_copy;

		mutex_lock(&lo->lock);
		cfg_copy = lo->cfg;
		mutex_unlock(&lo->lock);
		if (copy_to_user((void __user *)arg, &cfg_copy, sizeof(cfg_copy)))
			return -EFAULT;
		return 0;
	}
	case VDLOOP_COMPACT: {
		int ret = -EOPNOTSUPP;
		unsigned int memflags;

		mutex_lock(&lo->lock);
		if (disk_openers(lo->disk) > 1) {
			mutex_unlock(&lo->lock);
			return -EBUSY;
		}
		lo->compacting = true;
		mutex_unlock(&lo->lock);

		memflags = blk_mq_freeze_queue(lo->disk->queue);
		flush_workqueue(lo->wq);
		mutex_lock(&lo->lock);
		if (lo->backing_file && lo->fmt_ops && lo->fmt_ops->compact)
			ret = lo->fmt_ops->compact(lo);
		lo->compacting = false;
		mutex_unlock(&lo->lock);
		blk_mq_unfreeze_queue(lo->disk->queue, memflags);
		return ret;
	}
	default:
		return -ENOTTY;
	}
}

static int vdloop_bdev_open(struct gendisk *disk, blk_mode_t mode)
{
	struct vdloop_device *lo = disk->private_data;
	int ret = 0;

	mutex_lock(&lo->lock);
	if (lo->compacting)
		ret = -EBUSY;
	mutex_unlock(&lo->lock);
	return ret;
}

static const struct block_device_operations vdloop_fops = {
	.owner = THIS_MODULE,
	.open  = vdloop_bdev_open,
	.ioctl = vdloop_ioctl,
};

struct vdloop_cmd {
	struct work_struct work;
	struct request *rq;
};

static void vdloop_handle_rq(struct work_struct *work)
{
	struct vdloop_cmd *cmd = container_of(work, struct vdloop_cmd, work);
	struct request *rq = cmd->rq;
	struct vdloop_device *lo = rq->q->queuedata;
	struct bio_vec bvec;
	struct req_iterator iter;
	loff_t pos = (loff_t)blk_rq_pos(rq) << 9;
	int ret = 0;

	mutex_lock(&lo->lock);
	if (!lo->backing_file || !lo->fmt_ops) {
		mutex_unlock(&lo->lock);
		ret = -EIO;
		goto done;
	}

	if ((lo->cfg.flags & 1) &&
	    (rq_data_dir(rq) == WRITE || req_op(rq) == REQ_OP_DISCARD)) {
		mutex_unlock(&lo->lock);
		ret = -EROFS;
		goto done;
	}

	if (pos + blk_rq_bytes(rq) > (get_capacity(lo->disk) << 9)) {
		mutex_unlock(&lo->lock);
		ret = -EIO;
		goto done;
	}

	pos += lo->cfg.offset;

	if (req_op(rq) == REQ_OP_FLUSH) {
		if (lo->fmt_ops && lo->fmt_ops->flush)
			ret = lo->fmt_ops->flush(lo);
		mutex_unlock(&lo->lock);
		goto done;
	}

	if (req_op(rq) == REQ_OP_DISCARD) {
		if (lo->fmt_ops && lo->fmt_ops->discard)
			ret = lo->fmt_ops->discard(lo, blk_rq_bytes(rq), pos);
		mutex_unlock(&lo->lock);
		goto done;
	}

	rq_for_each_segment(bvec, rq, iter) {
		void *kaddr = kmap_local_page(bvec.bv_page) + bvec.bv_offset;

		if (rq_data_dir(rq) == WRITE)
			ret = lo->fmt_ops->write(lo, kaddr, bvec.bv_len, pos);
		else
			ret = lo->fmt_ops->read(lo, kaddr, bvec.bv_len, pos);

		kunmap_local(kaddr);
		if (ret)
			break;
		pos += bvec.bv_len;
	}
	mutex_unlock(&lo->lock);

done:
	blk_mq_end_request(rq, ret ? errno_to_blk_status(ret) : BLK_STS_OK);
}

static blk_status_t vdloop_queue_rq(struct blk_mq_hw_ctx *hctx,
				    const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct vdloop_device *lo = rq->q->queuedata;
	struct vdloop_cmd *cmd = blk_mq_rq_to_pdu(rq);

	blk_mq_start_request(rq);
	if (!lo->backing_file || !lo->fmt_ops) {
		blk_mq_end_request(rq, BLK_STS_IOERR);
		return BLK_STS_OK;
	}
	cmd->rq = rq;
	INIT_WORK(&cmd->work, vdloop_handle_rq);
	queue_work(lo->wq, &cmd->work);
	return BLK_STS_OK;
}

static const struct blk_mq_ops vdloop_mq_ops = {
	.queue_rq = vdloop_queue_rq,
};

/* vdloop_index_idr and vdloop_ctl_mutex defined at top */

static int vdloop_add(int i)
{
	struct vdloop_device *lo;
	int err;

	lo = kzalloc(sizeof(*lo), GFP_KERNEL);
	if (!lo)
		return -ENOMEM;

	mutex_init(&lo->lock);
	err = idr_alloc(&vdloop_index_idr, lo, i >= 0 ? i : 0, i >= 0 ? i + 1 : 0, GFP_KERNEL);
	if (err < 0)
		goto err_free;
	lo->number = err;

	lo->wq = alloc_workqueue(VDLOOP_NAME, WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	if (!lo->wq) {
		err = -ENOMEM;
		goto err_idr;
	}

	lo->tag_set.ops = &vdloop_mq_ops;
	lo->tag_set.nr_hw_queues = 1;
	lo->tag_set.queue_depth = 64;
	lo->tag_set.cmd_size = sizeof(struct vdloop_cmd);
	err = blk_mq_alloc_tag_set(&lo->tag_set);
	if (err)
		goto err_wq;

	{
		struct queue_limits lim = {
			.logical_block_size = 512,
			.max_hw_discard_sectors = UINT_MAX >> 9,
			.discard_granularity = 4096,
		};
		lo->disk = blk_mq_alloc_disk(&lo->tag_set, &lim, lo);
	}
	if (IS_ERR(lo->disk)) {
		err = PTR_ERR(lo->disk);
		goto err_tag;
	}

	lo->disk->major = vdloop_major;
	lo->disk->first_minor = lo->number * 16;
	lo->disk->minors = 16;
	lo->disk->fops = &vdloop_fops;
	lo->disk->private_data = lo;
	snprintf(lo->disk->disk_name, DISK_NAME_LEN, "vdloop%d", lo->number);
	set_capacity(lo->disk, 0);

	err = add_disk(lo->disk);
	if (err)
		goto err_disk;

	return lo->number;

err_disk:
	put_disk(lo->disk);
err_tag:
	blk_mq_free_tag_set(&lo->tag_set);
err_wq:
	destroy_workqueue(lo->wq);
err_idr:
	idr_remove(&vdloop_index_idr, lo->number);
err_free:
	kfree(lo);
	return err;
}

static void vdloop_remove(struct vdloop_device *lo)
{
	del_gendisk(lo->disk);
	put_disk(lo->disk);
	blk_mq_free_tag_set(&lo->tag_set);
	destroy_workqueue(lo->wq);
	idr_remove(&vdloop_index_idr, lo->number);
	kfree(lo);
}

static long vdloop_control_ioctl(struct file *file, unsigned int cmd, unsigned long parm)
{
	struct vdloop_device *lo;
	int id, ret = -ENOSYS;

	mutex_lock(&vdloop_ctl_mutex);
	switch (cmd) {
	case VDLOOP_CTL_ADD:
		ret = vdloop_add((int)parm);
		break;
	case VDLOOP_CTL_REMOVE:
		lo = idr_find(&vdloop_index_idr, (int)parm);
		if (!lo) {
			ret = -ENODEV;
		} else if (lo->backing_file) {
			ret = -EBUSY;
		} else {
			vdloop_remove(lo);
			ret = 0;
		}
		break;
	case VDLOOP_CTL_GET_FREE:
		idr_for_each_entry(&vdloop_index_idr, lo, id) {
			if (!lo->backing_file) {
				ret = id;
				goto out;
			}
		}
		ret = vdloop_add(-1);
		break;
	default:
		ret = -ENOTTY;
	}
out:
	mutex_unlock(&vdloop_ctl_mutex);
	return ret;
}

static const struct file_operations vdloop_ctl_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = vdloop_control_ioctl,
};

static struct miscdevice vdloop_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "vdloop-control",
	.fops  = &vdloop_ctl_fops,
};

static int __init vdloop_init(void)
{
	int ret;

	vdloop_major = register_blkdev(0, VDLOOP_NAME);
	if (vdloop_major < 0)
		return vdloop_major;

	ret = misc_register(&vdloop_misc);
	if (ret) {
		unregister_blkdev(vdloop_major, VDLOOP_NAME);
		return ret;
	}

	mutex_lock(&vdloop_ctl_mutex);
	vdloop_add(0);
	mutex_unlock(&vdloop_ctl_mutex);

	pr_info("vdloop: registered major %d (/dev/vdloop-control)\n", vdloop_major);
	return 0;
}

static int vdloop_exit_cb(int id, void *ptr, void *data)
{
	vdloop_remove((struct vdloop_device *)ptr);
	return 0;
}

static void __exit vdloop_exit(void)
{
	misc_deregister(&vdloop_misc);
	mutex_lock(&vdloop_ctl_mutex);
	idr_for_each(&vdloop_index_idr, vdloop_exit_cb, NULL);
	idr_destroy(&vdloop_index_idr);
	mutex_unlock(&vdloop_ctl_mutex);
	unregister_blkdev(vdloop_major, VDLOOP_NAME);
	pr_info("vdloop: unloaded\n");
}

module_init(vdloop_init);
module_exit(vdloop_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("vdloop contributors");
MODULE_DESCRIPTION("Virtual Disk Loop Block Device Driver");
