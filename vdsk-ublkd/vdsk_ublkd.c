// SPDX-License-Identifier: MPL-2.0
/*
 * vdsk_ublkd.c - Native userspace ublk block server for VDSK v1.
 *
 * Uses Linux in-tree ublk_drv (/dev/ublk-control + /dev/ublkcN) via direct
 * io_uring syscalls (no liburing or libublksrv dependency).
 */

#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/io_uring.h>
#include <linux/ublk_cmd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "vdsk_format.h"

#define VDSK_UBLKD_VERSION "0.1.0"
#define VDSK_MAX_CHAIN_DEPTH 64
#define UBLK_CTRL_DEV "/dev/ublk-control"
#define QUEUE_DEPTH 64
#define MAX_IO_SIZE (1024U * 1024U)

struct vdsk_chain_layer {
	int fd;
	struct vdsk_header_v1 hdr;
	struct vdsk_extent_entry_v1 *ext;
	uint64_t ext_count;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_abort = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int sys_io_uring_setup(unsigned entries, struct io_uring_params *p)
{
	return (int)syscall(__NR_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
			      unsigned flags, sigset_t *sig)
{
	return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete, flags, sig, 0);
}

static uint32_t crc32c_buf(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;
	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ ((crc & 1U) ? 0x82F63B78U : 0U);
	}
	return ~crc;
}

static ssize_t pread_full(int fd, void *buf, size_t len, off_t off)
{
	uint8_t *p = (uint8_t *)buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done, off + (off_t)done);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (n == 0) break;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

static int pwrite_full(int fd, const void *buf, size_t len, off_t off)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = pwrite(fd, p + done, len - done, off + (off_t)done);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

static int load_hdr_fd(int fd, struct vdsk_header_v1 *hdr)
{
	struct vdsk_header_v1 tmp;
	if (pread(fd, hdr, sizeof(*hdr), 0) != (ssize_t)sizeof(*hdr))
		return -1;
	if (memcmp(hdr->magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN) != 0)
		return -1;
	if (le32toh(hdr->version) != VDSK_VERSION_1 ||
	    le32toh(hdr->header_size) != VDSK_HEADER_SIZE)
		return -1;
	tmp = *hdr;
	tmp.header_crc32c = 0;
	if (le32toh(hdr->header_crc32c) != crc32c_buf(&tmp, VDSK_CRC_SPAN_BYTES))
		return -1;
	return 0;
}

static int flush_hdr_fd(int fd, struct vdsk_header_v1 *hdr)
{
	struct vdsk_header_v1 tmp = *hdr;
	tmp.header_crc32c = 0;
	hdr->header_crc32c = htole32(crc32c_buf(&tmp, VDSK_CRC_SPAN_BYTES));
	if (pwrite(fd, hdr, sizeof(*hdr), 0) != (ssize_t)sizeof(*hdr))
		return -1;
	return fdatasync(fd);
}

static void chain_free(struct vdsk_chain_layer *layers, int n)
{
	for (int i = 0; i < n; i++) {
		free(layers[i].ext);
		if (layers[i].fd >= 0) close(layers[i].fd);
	}
}

static int chain_load(const char *const *paths, int count, int rw_leaf,
		      struct vdsk_chain_layer *layers)
{
	if (count <= 0 || count > VDSK_MAX_CHAIN_DEPTH)
		return -1;
	for (int i = 0; i < count; i++) {
		layers[i].fd = -1;
		layers[i].ext = NULL;
		layers[i].ext_count = 0;
	}
	for (int i = 0; i < count; i++) {
		int flags = (i == 0 && rw_leaf) ? (O_RDWR | O_NOFOLLOW) : (O_RDONLY | O_NOFOLLOW);
		layers[i].fd = open(paths[i], flags);
		if (layers[i].fd < 0) {
			perror(paths[i]);
			chain_free(layers, count);
			return -1;
		}
		if (i == 0 && rw_leaf && flock(layers[i].fd, LOCK_EX | LOCK_NB) < 0) {
			perror("flock");
			chain_free(layers, count);
			return -1;
		}
		if (load_hdr_fd(layers[i].fd, &layers[i].hdr) < 0) {
			fprintf(stderr, "vdsk-ublkd: invalid header: %s\n", paths[i]);
			chain_free(layers, count);
			return -1;
		}
		if (le32toh(layers[i].hdr.image_type) == VDSK_TYPE_DELTA) {
			uint64_t cnt = le64toh(layers[i].hdr.index_entries);
			uint64_t ioff = le64toh(layers[i].hdr.index_offset);
			if (cnt > 0) {
				layers[i].ext = calloc(cnt, sizeof(*layers[i].ext));
				if (!layers[i].ext ||
				    pread(layers[i].fd, layers[i].ext,
					  cnt * sizeof(*layers[i].ext), (off_t)ioff) !=
					(ssize_t)(cnt * sizeof(*layers[i].ext))) {
					chain_free(layers, count);
					return -1;
				}
				layers[i].ext_count = cnt;
			}
		}
		if (i > 0) {
			for (int j = 0; j < i; j++) {
				if (memcmp(layers[j].hdr.image_uuid,
					   layers[i].hdr.image_uuid, VDSK_UUID_LEN) == 0) {
					fprintf(stderr, "vdsk-ublkd: cycle detected at hop %d\n", i);
					chain_free(layers, count);
					return -1;
				}
			}
			if (memcmp(layers[i - 1].hdr.parent_uuid,
				   layers[i].hdr.image_uuid, VDSK_UUID_LEN) != 0) {
				fprintf(stderr, "vdsk-ublkd: parent_uuid mismatch at hop %d\n", i);
				chain_free(layers, count);
				return -1;
			}
		}
	}
	return 0;
}

static void chain_read_slice(const struct vdsk_chain_layer *layers, int count,
			     uint64_t virt_off, uint8_t *buf, size_t len)
{
	size_t done = 0;
	while (done < len) {
		uint64_t cur = virt_off + done;
		size_t step = len - done;
		int resolved = 0;
		for (int l = 0; l < count && !resolved; l++) {
			uint32_t itype = le32toh(layers[l].hdr.image_type);
			uint64_t poff = le64toh(layers[l].hdr.payload_offset);
			if (itype == VDSK_TYPE_BASE) {
				ssize_t r = pread_full(layers[l].fd, buf + done, step, (off_t)(poff + cur));
				if (r < 0) r = 0;
				if ((size_t)r < step)
					memset(buf + done + r, 0, step - (size_t)r);
				resolved = 1;
			} else {
				for (uint64_t e = 0; e < layers[l].ext_count; e++) {
					uint64_t vs = le64toh(layers[l].ext[e].virt_offset);
					uint64_t el = le64toh(layers[l].ext[e].length);
					uint32_t st = le32toh(layers[l].ext[e].state);
					if (cur >= vs && cur < vs + el) {
						size_t avail = (size_t)((vs + el) - cur);
						if (avail < step) step = avail;
						if (st == VDSK_EXT_ZERO) {
							memset(buf + done, 0, step);
							resolved = 1;
						} else if (st == VDSK_EXT_DATA) {
							uint64_t ps = le64toh(layers[l].ext[e].phys_offset);
							ssize_t r = pread_full(layers[l].fd, buf + done, step,
									       (off_t)(ps + (cur - vs)));
							if (r < 0) r = 0;
							if ((size_t)r < step)
								memset(buf + done + r, 0, step - (size_t)r);
							resolved = 1;
						}
						break;
					}
				}
			}
		}
		if (!resolved)
			memset(buf + done, 0, step);
		done += step;
	}
}

struct ublk_ring {
	int ring_fd;
	struct io_uring_params p;
	uint8_t *sq_ptr;
	uint8_t *cq_ptr;
	struct io_uring_sqe *sqes;
	uint32_t *sq_head, *sq_tail, *sq_mask, *sq_array;
	uint32_t *cq_head, *cq_tail, *cq_mask;
	struct io_uring_cqe *cqes;
	size_t sq_sz, cq_sz, sqe_sz;
};

static void ublk_ring_destroy(struct ublk_ring *r)
{
	if (r->sq_ptr && r->sq_ptr != MAP_FAILED) munmap(r->sq_ptr, r->sq_sz);
	if (r->cq_ptr && r->cq_ptr != MAP_FAILED) munmap(r->cq_ptr, r->cq_sz);
	if (r->sqes && r->sqes != MAP_FAILED) munmap(r->sqes, r->sqe_sz);
	if (r->ring_fd >= 0) close(r->ring_fd);
	r->ring_fd = -1;
}

static int ublk_ring_init(struct ublk_ring *r, unsigned entries, unsigned flags)
{
	memset(r, 0, sizeof(*r));
	r->p.flags = flags;
	r->ring_fd = sys_io_uring_setup(entries, &r->p);
	if (r->ring_fd < 0)
		return -1;

	r->sq_sz = r->p.sq_off.array + r->p.sq_entries * sizeof(uint32_t);
	r->cq_sz = r->p.cq_off.cqes + r->p.cq_entries * sizeof(struct io_uring_cqe);
	r->sqe_sz = r->p.sq_entries * ((flags & IORING_SETUP_SQE128) ? 128U : sizeof(struct io_uring_sqe));
	r->sq_ptr = mmap(NULL, r->sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
			 r->ring_fd, IORING_OFF_SQ_RING);
	r->cq_ptr = mmap(NULL, r->cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
			 r->ring_fd, IORING_OFF_CQ_RING);
	r->sqes = mmap(NULL, r->sqe_sz,
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
		       r->ring_fd, IORING_OFF_SQES);
	if (r->sq_ptr == MAP_FAILED || r->cq_ptr == MAP_FAILED || r->sqes == MAP_FAILED) {
		ublk_ring_destroy(r);
		return -1;
	}

	r->sq_head = (uint32_t *)(r->sq_ptr + r->p.sq_off.head);
	r->sq_tail = (uint32_t *)(r->sq_ptr + r->p.sq_off.tail);
	r->sq_mask = (uint32_t *)(r->sq_ptr + r->p.sq_off.ring_mask);
	r->sq_array = (uint32_t *)(r->sq_ptr + r->p.sq_off.array);
	r->cq_head = (uint32_t *)(r->cq_ptr + r->p.cq_off.head);
	r->cq_tail = (uint32_t *)(r->cq_ptr + r->p.cq_off.tail);
	r->cq_mask = (uint32_t *)(r->cq_ptr + r->p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)(r->cq_ptr + r->p.cq_off.cqes);
	return 0;
}

static int ublk_ctrl_cmd(int ctrl_fd, uint32_t cmd_op, struct ublksrv_ctrl_cmd *cmd)
{
	struct ublk_ring r;
	if (ublk_ring_init(&r, 4, IORING_SETUP_SQE128) < 0)
		return -1;

	uint32_t tail = *r.sq_tail;
	uint32_t idx = tail & *r.sq_mask;
	struct io_uring_sqe *sqe = &r.sqes[idx];
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = ctrl_fd;
	sqe->cmd_op = cmd_op;
	memcpy(sqe->cmd, cmd, sizeof(*cmd));
	r.sq_array[idx] = idx;
	__sync_synchronize();
	*r.sq_tail = tail + 1;

	int er;
	do {
		er = sys_io_uring_enter(r.ring_fd, 1, 1, IORING_ENTER_GETEVENTS, NULL);
	} while (er < 0 && errno == EINTR);
	if (er < 0) {
		ublk_ring_destroy(&r);
		return -1;
	}
	uint32_t chead = *r.cq_head;
	int res = r.cqes[chead & *r.cq_mask].res;
	*r.cq_head = chead + 1;
	ublk_ring_destroy(&r);
	if (res < 0) {
		errno = -res;
		return -1;
	}
	return 0;
}

enum fmt_backend {
	FMT_VDSK = 0,
	FMT_VDI  = 1,
	FMT_VMDK = 2,
	FMT_VHDX = 3,
};

struct ublk_srv_state {
	enum fmt_backend backend;
	struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
	int n_layers;
	int readonly;
	int dirty_set;
	uint64_t virtual_size;
	/* Foreign format metadata (VDI / VMDK / VHDX) */
	int f_fd;
	uint32_t f_block_size;
	uint64_t f_off_data;
	uint32_t *f_vdi_bmap;
	uint32_t f_vdi_blocks;
	uint64_t f_vmdk_gd_off;
	uint32_t f_vmdk_gtes_per_gt;
	uint64_t f_vhdx_bat_off;
	int dev_id;
	int ctrl_fd;
	int char_fd;
	pthread_mutex_t hdr_lock;
};

static int open_foreign_if_applicable(const char *path, struct ublk_srv_state *s)
{
	int ro = 0;
	int fd = open(path, O_RDWR | O_NOFOLLOW);
	if (fd < 0) {
		fd = open(path, O_RDONLY | O_NOFOLLOW);
		ro = 1;
	}
	if (fd < 0)
		return -1;

	uint8_t h[512];
	if (pread_full(fd, h, sizeof(h), 0) != (ssize_t)sizeof(h)) {
		close(fd);
		return -1;
	}
	if (memcmp(h, VDSK_MAGIC_STR, VDSK_MAGIC_LEN) == 0) {
		close(fd);
		return 0; /* VDSK */
	}

	uint32_t vdi_sig;
	memcpy(&vdi_sig, h + 0x40, 4);
	if (le32toh(vdi_sig) == 0xbeda107fU) {
		uint32_t off_blocks, off_data, cb_block;
		uint64_t cb_disk;
		memcpy(&off_blocks, h + 0x154, 4);
		memcpy(&off_data, h + 0x158, 4);
		memcpy(&cb_disk, h + 0x170, 8);
		memcpy(&cb_block, h + 0x178, 4);
		s->backend = FMT_VDI;
		s->f_fd = fd;
		s->readonly = ro;
		s->virtual_size = le64toh(cb_disk);
		s->f_block_size = le32toh(cb_block);
		if (s->f_block_size == 0) { close(fd); return -1; }
		s->f_off_data = le32toh(off_data);
		uint64_t blocks64 = s->virtual_size / s->f_block_size;
		if (blocks64 > (UINT32_MAX / 4U)) { close(fd); return -1; }
		s->f_vdi_blocks = (uint32_t)blocks64;
		uint32_t off_b = le32toh(off_blocks);
		struct stat vst;
		if (fstat(fd, &vst) < 0 ||
		    (uint64_t)off_b + (uint64_t)s->f_vdi_blocks * 4ULL > (uint64_t)vst.st_size) {
			close(fd);
			return -1;
		}
		s->f_vdi_bmap = calloc(s->f_vdi_blocks, sizeof(uint32_t));
		if (!s->f_vdi_bmap ||
		    pread_full(fd, s->f_vdi_bmap, s->f_vdi_blocks * 4U,
			       (off_t)off_b) < 0) {
			free(s->f_vdi_bmap);
			close(fd);
			return -1;
		}
		return 1;
	}
	if (memcmp(h, "KDMV", 4) == 0) {
		uint64_t cap, grain_sec, gd_sec;
		uint32_t gtes;
		memcpy(&cap, h + 0x0c, 8);
		memcpy(&grain_sec, h + 0x14, 8);
		memcpy(&gtes, h + 0x34, 4);
		memcpy(&gd_sec, h + 0x38, 8);
		uint64_t gsec64 = le64toh(grain_sec);
		uint64_t cap64 = le64toh(cap);
		if (gsec64 == 0 || gsec64 > (UINT32_MAX / 512ULL) || cap64 > (UINT64_MAX / 512ULL)) {
			close(fd);
			return -1;
		}
		s->backend = FMT_VMDK;
		s->f_fd = fd;
		s->readonly = ro;
		s->virtual_size = cap64 * 512ULL;
		s->f_block_size = (uint32_t)(gsec64 * 512ULL);
		s->f_vmdk_gtes_per_gt = le32toh(gtes);
		s->f_vmdk_gd_off = le64toh(gd_sec) * 512ULL;
		return 1;
	}
	if (memcmp(h, "vhdxfile", 8) == 0) {
		s->backend = FMT_VHDX;
		s->f_fd = fd;
		s->f_block_size = 32U * 1024U * 1024U;
		struct stat st;
		if (fstat(fd, &st) < 0) { close(fd); return -1; }
		uint64_t vsize = (uint64_t)st.st_size;
		uint8_t rtbl[4096];
		if (pread_full(fd, rtbl, sizeof(rtbl), 0x30000) == (ssize_t)sizeof(rtbl)) {
			static const uint8_t meta_guid[16] = {
				0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b,
				0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e,
			};
			static const uint8_t vdisk_guid[16] = {
				0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48,
				0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8,
			};
			uint32_t rcnt;
			memcpy(&rcnt, rtbl + 8, 4);
			rcnt = le32toh(rcnt);
			if (rcnt > 127) rcnt = 127;
			uint64_t meta_off = 0;
			for (uint32_t i = 0; i < rcnt; i++) {
				if (memcmp(rtbl + 16 + i * 32, meta_guid, 16) == 0) {
					memcpy(&meta_off, rtbl + 16 + i * 32 + 16, 8);
					meta_off = le64toh(meta_off);
					break;
				}
			}
			uint8_t mtbl[4096];
			if (meta_off != 0 && pread_full(fd, mtbl, sizeof(mtbl), (off_t)meta_off) == (ssize_t)sizeof(mtbl)) {
				uint16_t mcnt;
				memcpy(&mcnt, mtbl + 10, 2);
				mcnt = le16toh(mcnt);
				if (mcnt > 127) mcnt = 127;
				for (uint16_t i = 0; i < mcnt; i++) {
					if (memcmp(mtbl + 32 + i * 32, vdisk_guid, 16) == 0) {
						uint32_t ioff;
						uint64_t vd_sz;
						memcpy(&ioff, mtbl + 32 + i * 32 + 16, 4);
						ioff = le32toh(ioff);
						if (pread_full(fd, &vd_sz, 8, (off_t)(meta_off + ioff)) == 8)
							vsize = le64toh(vd_sz);
						break;
					}
				}
			}
		}
		s->virtual_size = vsize;
		s->readonly = 1;
		return 1;
	}
	close(fd);
	return -1;
}

static int foreign_rw(struct ublk_srv_state *s, int is_write, uint64_t off,
		      uint8_t *buf, uint32_t len)
{
	if (s->backend == FMT_VDI) {
		if (s->f_block_size == 0) return -EIO;
		uint32_t blk = (uint32_t)(off / s->f_block_size);
		uint32_t boff = (uint32_t)(off % s->f_block_size);
		if (blk >= s->f_vdi_blocks) return -EIO;
		uint32_t idx = le32toh(s->f_vdi_bmap[blk]);
		if (idx >= 0xfffffffeU) {
			if (is_write) return -EIO;
			memset(buf, 0, len);
			return (int)len;
		}
		off_t foff = (off_t)(s->f_off_data + (uint64_t)idx * s->f_block_size + boff);
		if (is_write)
			return pwrite_full(s->f_fd, buf, len, foff) < 0 ? -EIO : (int)len;
		ssize_t r = pread_full(s->f_fd, buf, len, foff);
		if (r < 0) return -EIO;
		if ((uint32_t)r < len) memset(buf + r, 0, len - (uint32_t)r);
		return (int)len;
	}
	if (s->backend == FMT_VMDK) {
		if (s->f_block_size == 0 || s->f_vmdk_gtes_per_gt == 0) return -EIO;
		uint32_t grain = (uint32_t)(off / s->f_block_size);
		uint32_t goff = (uint32_t)(off % s->f_block_size);
		uint32_t gd_idx = grain / s->f_vmdk_gtes_per_gt;
		uint32_t gt_idx = grain % s->f_vmdk_gtes_per_gt;
		uint32_t gt_sec = 0, g_sec = 0;
		if (pread_full(s->f_fd, &gt_sec, 4, (off_t)(s->f_vmdk_gd_off + (uint64_t)gd_idx * 4ULL)) != 4)
			return -EIO;
		gt_sec = le32toh(gt_sec);
		if (gt_sec == 0) {
			if (is_write) return -EIO;
			memset(buf, 0, len);
			return (int)len;
		}
		if (pread_full(s->f_fd, &g_sec, 4, (off_t)((uint64_t)gt_sec * 512ULL + (uint64_t)gt_idx * 4ULL)) != 4)
			return -EIO;
		g_sec = le32toh(g_sec);
		if (g_sec == 0) {
			if (is_write) return -EIO;
			memset(buf, 0, len);
			return (int)len;
		}
		off_t foff = (off_t)((uint64_t)g_sec * 512ULL + goff);
		if (is_write)
			return pwrite_full(s->f_fd, buf, len, foff) < 0 ? -EIO : (int)len;
		ssize_t r = pread_full(s->f_fd, buf, len, foff);
		if (r < 0) return -EIO;
		if ((uint32_t)r < len) memset(buf + r, 0, len - (uint32_t)r);
		return (int)len;
	}
	return -EIO;
}

static void mark_dirty(struct ublk_srv_state *s)
{
	if (s->backend != FMT_VDSK)
		return;
	pthread_mutex_lock(&s->hdr_lock);
	if (!s->dirty_set && !s->readonly) {
		s->layers[0].hdr.flags = htole64(le64toh(s->layers[0].hdr.flags) | VDSK_FLAG_DIRTY);
		s->layers[0].hdr.generation = htole64(le64toh(s->layers[0].hdr.generation) + 1);
		(void)flush_hdr_fd(s->layers[0].fd, &s->layers[0].hdr);
		s->dirty_set = 1;
	}
	pthread_mutex_unlock(&s->hdr_lock);
}

static int handle_ublk_io(struct ublk_srv_state *s, const struct ublksrv_io_desc *iod,
			  uint8_t *buf)
{
	uint32_t op = ublksrv_get_op(iod);
	uint64_t off = iod->start_sector * 512ULL;
	uint32_t len = iod->nr_sectors * 512U;

	switch (op) {
	case UBLK_IO_OP_READ:
		if (off + len > s->virtual_size) return -EIO;
		if (s->backend != FMT_VDSK)
			return foreign_rw(s, 0, off, buf, len);
		chain_read_slice(s->layers, s->n_layers, off, buf, len);
		return (int)len;
	case UBLK_IO_OP_WRITE:
		if (s->readonly || off + len > s->virtual_size)
			return -EIO;
		if (s->backend != FMT_VDSK)
			return foreign_rw(s, 1, off, buf, len);
		if (le32toh(s->layers[0].hdr.image_type) != VDSK_TYPE_BASE)
			return -EIO;
		mark_dirty(s);
		if (pwrite_full(s->layers[0].fd, buf, len,
				(off_t)(le64toh(s->layers[0].hdr.payload_offset) + off)) < 0)
			return -EIO;
		return (int)len;
	case UBLK_IO_OP_FLUSH: {
		int ffd = (s->backend == FMT_VDSK) ? s->layers[0].fd : s->f_fd;
		if (!s->readonly && ffd >= 0 && fdatasync(ffd) < 0)
			return -EIO;
		return 0;
	}
	case UBLK_IO_OP_DISCARD:
	case UBLK_IO_OP_WRITE_ZEROES:
		if (s->readonly || off > s->virtual_size || len > s->virtual_size - off)
			return -EIO;
		if (s->backend != FMT_VDSK)
			return -EOPNOTSUPP;
		if (le32toh(s->layers[0].hdr.image_type) == VDSK_TYPE_BASE) {
			uint64_t poff = le64toh(s->layers[0].hdr.payload_offset);
			mark_dirty(s);
				if (fallocate(s->layers[0].fd,
					      FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
					      (off_t)(poff + off), (off_t)len) == 0) {
					pthread_mutex_lock(&s->hdr_lock);
					uint64_t fl = le64toh(s->layers[0].hdr.flags);
					if (fl & VDSK_FLAG_PACKED) {
						s->layers[0].hdr.flags = htole64(fl & ~VDSK_FLAG_PACKED);
						(void)flush_hdr_fd(s->layers[0].fd, &s->layers[0].hdr);
					}
					pthread_mutex_unlock(&s->hdr_lock);
				}
		}
		return 0;
	default:
		return -ENOTSUP;
	}
}

static void submit_io_cmd(struct ublk_ring *r, int char_fd, uint32_t cmd_op,
			  uint16_t tag, int32_t result, uint64_t addr)
{
	uint32_t tail = *r->sq_tail;
	uint32_t idx = tail & *r->sq_mask;
	struct io_uring_sqe *sqe = (struct io_uring_sqe *)((uint8_t *)r->sqes + (size_t)idx * 128U);
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = char_fd;
	sqe->cmd_op = cmd_op;
	sqe->user_data = tag;
	struct ublksrv_io_cmd *cmd = (struct ublksrv_io_cmd *)sqe->cmd;
	cmd->q_id = 0;
	cmd->tag = tag;
	cmd->result = result;
	cmd->addr = addr;
	r->sq_array[idx] = idx;
	__sync_synchronize();
	*r->sq_tail = tail + 1;
}

struct start_thread_arg {
	int ctrl_fd;
	int dev_id;
	pid_t pid;
	int rc;
	int err;
};

static void *start_dev_thread(void *arg)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &set, NULL);

	struct start_thread_arg *a = (struct start_thread_arg *)arg;
	struct ublksrv_ctrl_cmd start_cmd = {
		.dev_id = (uint32_t)a->dev_id,
		.queue_id = 0xffff,
		.data[0] = (uint64_t)a->pid,
	};
	a->rc = ublk_ctrl_cmd(a->ctrl_fd, UBLK_U_CMD_START_DEV, &start_cmd);
	a->err = (a->rc < 0) ? errno : 0;
	if (a->rc < 0) {
		errno = a->err;
		perror("UBLK_CMD_START_DEV");
		g_abort = 1;
	}
	return NULL;
}

static int parse_dev_id(const char *str, int *out)
{
	if (!str || *str == '\0')
		return -1;
	char *end = NULL;
	errno = 0;
	long v = strtol(str, &end, 10);
	if (errno != 0 || !end || *end != '\0' || v < 0 || v > 0x7fffffffL)
		return -1;
	*out = (int)v;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && (strcmp(argv[1], "-V") == 0 || strcmp(argv[1], "--version") == 0)) {
		printf("vdsk-ublkd %s\n", VDSK_UBLKD_VERSION);
		return 0;
	}
	if (argc >= 3 && strcmp(argv[1], "del") == 0) {
		int dev_id = -1;
		if (parse_dev_id(argv[2], &dev_id) < 0) {
			fprintf(stderr, "vdsk-ublkd: invalid dev_id '%s'\n", argv[2]);
			return 1;
		}
		int cfd = open(UBLK_CTRL_DEV, O_RDWR);
		if (cfd < 0) { perror(UBLK_CTRL_DEV); return 1; }
		struct ublksrv_ctrl_cmd cmd = { .dev_id = (uint32_t)dev_id, .queue_id = 0xffff };
		(void)ublk_ctrl_cmd(cfd, UBLK_U_CMD_STOP_DEV, &cmd);
		int rc = ublk_ctrl_cmd(cfd, UBLK_U_CMD_DEL_DEV, &cmd);
		close(cfd);
		return rc < 0 ? 1 : 0;
	}
	if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		fprintf(stderr, "Usage:\n"
				"  %s <leaf_or_base.vdsk> [parent1.vdsk ...] [--id N]\n"
				"  %s del <dev_id>\n"
				"  %s -V | --version\n", argv[0], argv[0], argv[0]);
		return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct ublk_srv_state s = {0};
	pthread_mutex_init(&s.hdr_lock, NULL);
	s.dev_id = -1;
	s.ctrl_fd = -1;
	s.char_fd = -1;
	int n_paths = argc - 1;
	if (argc >= 4 && strcmp(argv[argc - 2], "--id") == 0) {
		if (parse_dev_id(argv[argc - 1], &s.dev_id) < 0) {
			fprintf(stderr, "vdsk-ublkd: invalid --id '%s'\n", argv[argc - 1]);
			pthread_mutex_destroy(&s.hdr_lock);
			return 1;
		}
		n_paths -= 2;
	}
	s.n_layers = n_paths;
	s.f_fd = -1;
	int f_rc = (n_paths == 1) ? open_foreign_if_applicable(argv[1], &s) : 0;
	if (f_rc < 0) {
		pthread_mutex_destroy(&s.hdr_lock);
		return 1;
	}
	if (f_rc == 0) {
		if (chain_load((const char *const *)&argv[1], s.n_layers, 1, s.layers) < 0) {
			pthread_mutex_destroy(&s.hdr_lock);
			return 1;
		}
		s.virtual_size = le64toh(s.layers[0].hdr.virtual_size);
		s.readonly = (le64toh(s.layers[0].hdr.flags) & VDSK_FLAG_READONLY) ||
			     (le32toh(s.layers[0].hdr.image_type) == VDSK_TYPE_DELTA);
	}

	s.ctrl_fd = open(UBLK_CTRL_DEV, O_RDWR);
	if (s.ctrl_fd < 0) {
		perror(UBLK_CTRL_DEV);
		if (s.f_fd >= 0) close(s.f_fd);
	free(s.f_vdi_bmap);
	chain_free(s.layers, s.n_layers);
		return 1;
	}

	struct ublksrv_ctrl_dev_info info = {
		.nr_hw_queues = 1,
		.queue_depth = QUEUE_DEPTH,
		.max_io_buf_bytes = MAX_IO_SIZE,
		.dev_id = (uint32_t)s.dev_id,
		.flags = UBLK_F_URING_CMD_COMP_IN_TASK | UBLK_F_CMD_IOCTL_ENCODE,
		.ublksrv_pid = getpid(),
	};
	struct ublksrv_ctrl_cmd add_cmd = {
		.dev_id = (uint32_t)s.dev_id,
		.queue_id = 0xffff,
		.addr = (uint64_t)(uintptr_t)&info,
		.len = sizeof(info),
	};
	if (ublk_ctrl_cmd(s.ctrl_fd, UBLK_U_CMD_ADD_DEV, &add_cmd) < 0) {
		perror("UBLK_CMD_ADD_DEV");
		close(s.ctrl_fd);
		if (s.f_fd >= 0) close(s.f_fd);
	free(s.f_vdi_bmap);
	chain_free(s.layers, s.n_layers);
		return 1;
	}
	s.dev_id = (int)info.dev_id;
	fprintf(stderr, "[vdsk-ublkd] ADD_DEV ok (dev_id=%d)\n", s.dev_id);
	fflush(stderr);

	struct ublk_params params = {
		.len = sizeof(params),
		.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD,
		.basic = {
			.attrs = s.readonly ? UBLK_ATTR_READ_ONLY : 0,
			.logical_bs_shift = 9,
			.physical_bs_shift = 9,
			.io_opt_shift = 12,
			.io_min_shift = 9,
			.max_sectors = MAX_IO_SIZE / 512U,
			.dev_sectors = s.virtual_size / 512ULL,
		},
		.discard = {
			.discard_alignment = 4096,
			.discard_granularity = 4096,
			.max_discard_sectors = MAX_IO_SIZE / 512U,
			.max_write_zeroes_sectors = MAX_IO_SIZE / 512U,
			.max_discard_segments = 1,
		},
	};
	struct ublksrv_ctrl_cmd p_cmd = {
		.dev_id = (uint32_t)s.dev_id,
		.queue_id = 0xffff,
		.addr = (uint64_t)(uintptr_t)&params,
		.len = sizeof(params),
	};
	size_t iod_sz = QUEUE_DEPTH * sizeof(struct ublksrv_io_desc);
	struct ublksrv_io_desc *iods = MAP_FAILED;
	uint8_t *io_bufs = NULL;
	struct ublk_ring ring = { .ring_fd = -1 };
	if (ublk_ctrl_cmd(s.ctrl_fd, UBLK_U_CMD_SET_PARAMS, &p_cmd) < 0) {
		perror("UBLK_CMD_SET_PARAMS");
		goto out_del;
	}

	char cdev[64];
	snprintf(cdev, sizeof(cdev), "/dev/ublkc%d", s.dev_id);
	s.char_fd = open(cdev, O_RDWR);
	if (s.char_fd < 0) {
		perror(cdev);
		goto out_del;
	}

	iods = mmap(NULL, iod_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
		    s.char_fd, 0);
	if (iods == MAP_FAILED) {
		perror("mmap ublkc");
		goto out_del;
	}

	io_bufs = calloc(QUEUE_DEPTH, MAX_IO_SIZE);
	if (!io_bufs || ublk_ring_init(&ring, QUEUE_DEPTH * 2, IORING_SETUP_SQE128) < 0) {
		fprintf(stderr, "vdsk-ublkd: ring init failed\n");
		goto out_del;
	}

	for (uint16_t t = 0; t < QUEUE_DEPTH; t++)
		submit_io_cmd(&ring, s.char_fd, UBLK_U_IO_FETCH_REQ, t, 0,
			      (uint64_t)(uintptr_t)(io_bufs + (size_t)t * MAX_IO_SIZE));
	int er = sys_io_uring_enter(ring.ring_fd, QUEUE_DEPTH, 0, 0, NULL);
	if (er != QUEUE_DEPTH) {
		perror("initial FETCH_REQ");
		goto out_del;
	}

	struct start_thread_arg sarg = {
		.ctrl_fd = s.ctrl_fd,
		.dev_id = s.dev_id,
		.pid = getpid(),
		.rc = 0,
		.err = 0,
	};
	pthread_t sthread;
	pthread_create(&sthread, NULL, start_dev_thread, &sarg);

	printf("vdsk-ublkd serving /dev/ublkb%d (%s, %llu bytes)\n",
	       s.dev_id, s.readonly ? "RO" : "RW", (unsigned long long)s.virtual_size);
	fflush(stdout);

	struct pollfd pfd = { .fd = ring.ring_fd, .events = POLLIN };
	while (!g_stop && !g_abort) {
		int pr = poll(&pfd, 1, 200);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (pr == 0) continue;
		if (pfd.revents & (POLLERR | POLLNVAL)) break;
		if (sys_io_uring_enter(ring.ring_fd, 0, 1, IORING_ENTER_GETEVENTS, NULL) < 0) {
			if (errno == EINTR) continue;
			break;
		}
		uint32_t chead = *ring.cq_head;
		uint32_t ctail = *ring.cq_tail;
		uint32_t sub = 0;
		while (chead != ctail) {
			struct io_uring_cqe *cqe = &ring.cqes[chead & *ring.cq_mask];
			uint16_t tag = (uint16_t)cqe->user_data;
			uint8_t *buf = io_bufs + (size_t)tag * MAX_IO_SIZE;
			if (cqe->res == UBLK_IO_RES_ABORT) {
				g_abort = 1;
				submit_io_cmd(&ring, s.char_fd, UBLK_U_IO_COMMIT_AND_FETCH_REQ,
					      tag, -EIO, (uint64_t)(uintptr_t)buf);
				sub++;
				chead++;
				continue;
			}
			int res = handle_ublk_io(&s, &iods[tag], buf);
			submit_io_cmd(&ring, s.char_fd, UBLK_U_IO_COMMIT_AND_FETCH_REQ,
				      tag, res, (uint64_t)(uintptr_t)buf);
			sub++;
			chead++;
		}
		*ring.cq_head = chead;
		if (sub > 0)
			sys_io_uring_enter(ring.ring_fd, sub, 0, 0, NULL);
	}

	pthread_join(sthread, NULL);
	if (sarg.rc == 0 && s.dev_id >= 0 && s.ctrl_fd >= 0) {
		struct ublksrv_ctrl_cmd scmd = { .dev_id = (uint32_t)s.dev_id, .queue_id = 0xffff };
		(void)ublk_ctrl_cmd(s.ctrl_fd, UBLK_U_CMD_STOP_DEV, &scmd);
	}

out_del:
	pthread_mutex_lock(&s.hdr_lock);
	if (s.backend == FMT_VDSK && s.dirty_set && !s.readonly) {
		s.layers[0].hdr.flags = htole64(le64toh(s.layers[0].hdr.flags) & ~VDSK_FLAG_DIRTY);
		(void)flush_hdr_fd(s.layers[0].fd, &s.layers[0].hdr);
	}
	pthread_mutex_unlock(&s.hdr_lock);
	if (iods != MAP_FAILED) munmap(iods, iod_sz);
	ublk_ring_destroy(&ring);
	if (s.char_fd >= 0) close(s.char_fd);
	if (s.dev_id >= 0 && s.ctrl_fd >= 0) {
		struct ublksrv_ctrl_cmd dcmd = { .dev_id = (uint32_t)s.dev_id, .queue_id = 0xffff };
		(void)ublk_ctrl_cmd(s.ctrl_fd, UBLK_U_CMD_DEL_DEV, &dcmd);
	}
	if (s.ctrl_fd >= 0) close(s.ctrl_fd);
	free(io_bufs);
	pthread_mutex_destroy(&s.hdr_lock);
	if (s.f_fd >= 0) close(s.f_fd);
	free(s.f_vdi_bmap);
	chain_free(s.layers, s.n_layers);
	return 0;
}
