// SPDX-License-Identifier: MPL-2.0
/*
 * vdsk_vhost_blk.c - Native userspace vhost-user-blk daemon for VDSK v1.
 *
 * Exposes a VDSK v1 BASE or DELTA chain over a UNIX domain socket using
 * the vhost-user-blk protocol (shared-memory virtio-blk rings).
 */

#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_ring.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "vdsk_format.h"

#define VDSK_VHOST_VERSION "0.1.0"
#define VDSK_MAX_CHAIN_DEPTH 64
#define VHOST_USER_VERSION 1
#define VHOST_USER_FLAG_REPLY (1U << 2)

/* vhost-user request codes */
enum {
	VHOST_USER_GET_FEATURES = 1,
	VHOST_USER_SET_FEATURES = 2,
	VHOST_USER_SET_OWNER = 3,
	VHOST_USER_RESET_OWNER = 4,
	VHOST_USER_SET_MEM_TABLE = 5,
	VHOST_USER_SET_LOG_BASE = 6,
	VHOST_USER_SET_LOG_FD = 7,
	VHOST_USER_SET_VRING_NUM = 8,
	VHOST_USER_SET_VRING_ADDR = 9,
	VHOST_USER_SET_VRING_BASE = 10,
	VHOST_USER_GET_VRING_BASE = 11,
	VHOST_USER_SET_VRING_KICK = 12,
	VHOST_USER_SET_VRING_CALL = 13,
	VHOST_USER_SET_VRING_ERR = 14,
	VHOST_USER_GET_PROTOCOL_FEATURES = 15,
	VHOST_USER_SET_PROTOCOL_FEATURES = 16,
	VHOST_USER_GET_QUEUE_NUM = 17,
	VHOST_USER_SET_VRING_ENABLE = 18,
	VHOST_USER_GET_CONFIG = 24,
	VHOST_USER_SET_CONFIG = 25,
};

#define VHOST_USER_F_PROTOCOL_FEATURES 30
#define VHOST_USER_PROTOCOL_F_CONFIG 9

struct vhost_user_msg_hdr {
	uint32_t request;
	uint32_t flags;
	uint32_t size;
} __attribute__((packed));

struct vhost_user_mem_region {
	uint64_t guest_phys_addr;
	uint64_t memory_size;
	uint64_t userspace_addr;
	uint64_t mmap_offset;
};

struct vhost_user_mem_table {
	uint32_t nregions;
	uint32_t padding;
	struct vhost_user_mem_region regions[8];
};

struct vhost_vring_state {
	uint32_t index;
	uint32_t num;
};

struct vhost_vring_addr {
	uint32_t index;
	uint32_t flags;
	uint64_t desc_user_addr;
	uint64_t used_user_addr;
	uint64_t avail_user_addr;
	uint64_t log_guest_addr;
};

struct vhost_user_config {
	uint32_t offset;
	uint32_t size;
	uint32_t flags;
	uint8_t region[sizeof(struct virtio_blk_config)];
};

struct mem_region_map {
	uint64_t gpa;
	uint64_t size;
	uint64_t mmap_offset;
	uint64_t userspace_addr;
	uint8_t *host_addr;
	size_t map_len;
};

struct vdsk_chain_layer {
	int fd;
	struct vdsk_header_v1 hdr;
	struct vdsk_extent_entry_v1 *ext;
	uint64_t ext_count;
};

static volatile sig_atomic_t g_stop = 0;
static const char *g_sock_path = NULL;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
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

static int read_full(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t n = read(fd, p, len);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (n == 0) return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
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
			fprintf(stderr, "vdsk-vhost: invalid header: %s\n", paths[i]);
			chain_free(layers, count);
			return -1;
		}
		if (le64toh(layers[i].hdr.image_type) == VDSK_TYPE_DELTA) {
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
			if (memcmp(layers[i - 1].hdr.parent_uuid,
				   layers[i].hdr.image_uuid, VDSK_UUID_LEN) != 0) {
				fprintf(stderr, "vdsk-vhost: parent_uuid mismatch at hop %d\n", i);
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
				ssize_t r = pread(layers[l].fd, buf + done, step, (off_t)(poff + cur));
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
							ssize_t r = pread(layers[l].fd, buf + done, step,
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

struct vhost_blk_state {
	struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
	int n_layers;
	int readonly;
	int dirty_set;
	uint64_t virtual_size;
	uint64_t acked_features;
	uint64_t proto_features;
	struct mem_region_map mem[8];
	int n_mem;
	uint16_t vq_num;
	struct vring_desc *desc;
	struct vring_avail *avail;
	struct vring_used *used;
	int kick_fd;
	int call_fd;
	int enabled;
	uint16_t last_avail_idx;
	pthread_t worker;
	int worker_running;
};

static void *gpa_to_hva(struct vhost_blk_state *s, uint64_t gpa, uint32_t len)
{
	for (int i = 0; i < s->n_mem; i++) {
		if (gpa >= s->mem[i].gpa &&
		    (gpa - s->mem[i].gpa) + len <= s->mem[i].size) {
			return s->mem[i].host_addr + (gpa - s->mem[i].gpa);
		}
	}
	return NULL;
}

static void *uaddr_to_hva(struct vhost_blk_state *s, uint64_t uaddr)
{
	for (int i = 0; i < s->n_mem; i++) {
		if (uaddr >= s->mem[i].userspace_addr &&
		    uaddr < s->mem[i].userspace_addr + s->mem[i].size) {
			return s->mem[i].host_addr + (uaddr - s->mem[i].userspace_addr);
		}
	}
	return NULL;
}

static void mark_dirty(struct vhost_blk_state *s)
{
	if (s->dirty_set || s->readonly)
		return;
	s->layers[0].hdr.flags = htole64(le64toh(s->layers[0].hdr.flags) | VDSK_FLAG_DIRTY);
	s->layers[0].hdr.generation = htole64(le64toh(s->layers[0].hdr.generation) + 1);
	(void)flush_hdr_fd(s->layers[0].fd, &s->layers[0].hdr);
	s->dirty_set = 1;
}

static void clear_packed_if_base(struct vhost_blk_state *s)
{
	if (le32toh(s->layers[0].hdr.image_type) != VDSK_TYPE_BASE)
		return;
	uint64_t fl = le64toh(s->layers[0].hdr.flags);
	if (fl & VDSK_FLAG_PACKED) {
		s->layers[0].hdr.flags = htole64(fl & ~VDSK_FLAG_PACKED);
		(void)flush_hdr_fd(s->layers[0].fd, &s->layers[0].hdr);
	}
}

static uint8_t handle_blk_req(struct vhost_blk_state *s, uint16_t head, uint32_t *written_len)
{
	struct vring_desc *d = &s->desc[head];
	struct virtio_blk_outhdr *req = gpa_to_hva(s, le64toh(d->addr), sizeof(*req));
	if (!req || le32toh(d->len) < sizeof(*req))
		return VIRTIO_BLK_S_IOERR;

	uint32_t type = le32toh(req->type);
	uint64_t sector = le64toh(req->sector);
	uint64_t off = sector * 512ULL;
	uint8_t status = VIRTIO_BLK_S_OK;
	*written_len = 0;

	/* Walk data descriptors until the 1-byte status descriptor */
	uint16_t idx = head;
	while (le16toh(s->desc[idx].flags) & VRING_DESC_F_NEXT) {
		idx = le16toh(s->desc[idx].next);
		if (idx >= s->vq_num)
			return VIRTIO_BLK_S_IOERR;
		struct vring_desc *cur = &s->desc[idx];
		uint32_t dlen = le32toh(cur->len);
		uint16_t dflags = le16toh(cur->flags);
		if (!(dflags & VRING_DESC_F_NEXT)) {
			/* Status byte */
			uint8_t *st_ptr = gpa_to_hva(s, le64toh(cur->addr), 1);
			if (st_ptr) *st_ptr = status;
			*written_len += 1;
			break;
		}
		void *buf = gpa_to_hva(s, le64toh(cur->addr), dlen);
		if (!buf) {
			status = VIRTIO_BLK_S_IOERR;
			continue;
		}
		if (type == VIRTIO_BLK_T_IN) {
			if (off + dlen > s->virtual_size) {
				status = VIRTIO_BLK_S_IOERR;
			} else {
				chain_read_slice(s->layers, s->n_layers, off, buf, dlen);
				*written_len += dlen;
				off += dlen;
			}
		} else if (type == VIRTIO_BLK_T_OUT) {
			if (s->readonly || off + dlen > s->virtual_size ||
			    le32toh(s->layers[0].hdr.image_type) != VDSK_TYPE_BASE) {
				status = VIRTIO_BLK_S_IOERR;
			} else {
				mark_dirty(s);
				uint64_t poff = le64toh(s->layers[0].hdr.payload_offset);
				if (pwrite(s->layers[0].fd, buf, dlen, (off_t)(poff + off)) != (ssize_t)dlen)
					status = VIRTIO_BLK_S_IOERR;
				off += dlen;
			}
		} else if (type == VIRTIO_BLK_T_FLUSH) {
			if (!s->readonly && fdatasync(s->layers[0].fd) < 0)
				status = VIRTIO_BLK_S_IOERR;
		} else if (type == VIRTIO_BLK_T_DISCARD || type == VIRTIO_BLK_T_WRITE_ZEROES) {
			struct virtio_blk_discard_write_zeroes *dwz = buf;
			if (s->readonly || dlen < sizeof(*dwz)) {
				status = VIRTIO_BLK_S_IOERR;
			} else if (le32toh(s->layers[0].hdr.image_type) == VDSK_TYPE_BASE) {
				uint64_t doff = le64toh(dwz->sector) * 512ULL;
				uint64_t dbytes = (uint64_t)le32toh(dwz->num_sectors) * 512ULL;
				uint64_t poff = le64toh(s->layers[0].hdr.payload_offset);
				if (doff + dbytes <= s->virtual_size) {
					mark_dirty(s);
					(void)fallocate(s->layers[0].fd,
							FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
							(off_t)(poff + doff), (off_t)dbytes);
					clear_packed_if_base(s);
				}
			}
		} else {
			status = VIRTIO_BLK_S_UNSUPP;
		}
	}
	return status;
}

static void *vq_worker(void *arg)
{
	struct vhost_blk_state *s = (struct vhost_blk_state *)arg;
	struct pollfd pfd = { .fd = s->kick_fd, .events = POLLIN };
	while (!g_stop && s->worker_running) {
		int rc = poll(&pfd, 1, 100);
		if (rc <= 0) continue;
		uint64_t val;
		(void)read(s->kick_fd, &val, sizeof(val));
		if (!s->enabled || !s->desc || !s->avail || !s->used) continue;

		while (s->last_avail_idx != le16toh(s->avail->idx)) {
			uint16_t aidx = s->last_avail_idx % s->vq_num;
			uint16_t head = le16toh(s->avail->ring[aidx]);
			uint32_t wlen = 0;
			(void)handle_blk_req(s, head, &wlen);

			uint16_t uidx = le16toh(s->used->idx) % s->vq_num;
			s->used->ring[uidx].id = htole32(head);
			s->used->ring[uidx].len = htole32(wlen);
			__sync_synchronize();
			s->used->idx = htole16(le16toh(s->used->idx) + 1);
			s->last_avail_idx++;
		}
		if (s->call_fd >= 0) {
			uint64_t one = 1;
			(void)write(s->call_fd, &one, sizeof(one));
		}
	}
	return NULL;
}

static int recv_vhost_msg(int sock, struct vhost_user_msg_hdr *hdr,
			  uint8_t *payload, size_t max_pay, int *fds, int *nfds)
{
	struct iovec iov = { .iov_base = hdr, .iov_len = sizeof(*hdr) };
	char cbuf[CMSG_SPACE(sizeof(int) * 8)];
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cbuf,
		.msg_controllen = sizeof(cbuf),
	};
	ssize_t n = recvmsg(sock, &msg, 0);
	if (n <= 0) return -1;
	*nfds = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
			int cnt = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			if (cnt > 8) cnt = 8;
			memcpy(fds, CMSG_DATA(c), (size_t)cnt * sizeof(int));
			*nfds = cnt;
		}
	}
	if (hdr->size > max_pay) return -1;
	if (hdr->size > 0 && read_full(sock, payload, hdr->size) < 0)
		return -1;
	return 0;
}

static int send_vhost_reply(int sock, uint32_t req, const void *data, uint32_t size)
{
	struct vhost_user_msg_hdr hdr = {
		.request = req,
		.flags = VHOST_USER_VERSION | VHOST_USER_FLAG_REPLY,
		.size = size,
	};
	if (write_full(sock, &hdr, sizeof(hdr)) < 0) return -1;
	if (size > 0 && write_full(sock, data, size) < 0) return -1;
	return 0;
}

static void handle_client(int client_fd, struct vhost_blk_state *s)
{
	uint8_t payload[4096];
	struct vhost_user_msg_hdr hdr;
	int fds[8], nfds = 0;

	while (!g_stop && recv_vhost_msg(client_fd, &hdr, payload, sizeof(payload), fds, &nfds) == 0) {
		switch (hdr.request) {
		case VHOST_USER_GET_FEATURES: {
			uint64_t f = (1ULL << VIRTIO_BLK_F_SIZE_MAX) |
				     (1ULL << VIRTIO_BLK_F_SEG_MAX) |
				     (1ULL << VIRTIO_BLK_F_FLUSH) |
				     (1ULL << VIRTIO_BLK_F_DISCARD) |
				     (1ULL << VIRTIO_BLK_F_WRITE_ZEROES) |
				     (1ULL << VHOST_USER_F_PROTOCOL_FEATURES);
			if (s->readonly)
				f |= (1ULL << VIRTIO_BLK_F_RO);
			send_vhost_reply(client_fd, hdr.request, &f, sizeof(f));
			break;
		}
		case VHOST_USER_SET_FEATURES:
			if (hdr.size >= 8)
				memcpy(&s->acked_features, payload, 8);
			break;
		case VHOST_USER_GET_PROTOCOL_FEATURES: {
			uint64_t pf = (1ULL << VHOST_USER_PROTOCOL_F_CONFIG);
			send_vhost_reply(client_fd, hdr.request, &pf, sizeof(pf));
			break;
		}
		case VHOST_USER_SET_PROTOCOL_FEATURES:
			if (hdr.size >= 8)
				memcpy(&s->proto_features, payload, 8);
			break;
		case VHOST_USER_GET_QUEUE_NUM: {
			uint64_t qn = 1;
			send_vhost_reply(client_fd, hdr.request, &qn, sizeof(qn));
			break;
		}
		case VHOST_USER_SET_MEM_TABLE: {
			struct vhost_user_mem_table *mt = (struct vhost_user_mem_table *)payload;
			s->n_mem = (int)mt->nregions;
			if (s->n_mem > 8) s->n_mem = 8;
			for (int i = 0; i < s->n_mem && i < nfds; i++) {
				size_t mlen = (size_t)(mt->regions[i].memory_size + mt->regions[i].mmap_offset);
				uint8_t *addr = mmap(NULL, mlen, PROT_READ | PROT_WRITE,
						     MAP_SHARED, fds[i], 0);
				s->mem[i].gpa = mt->regions[i].guest_phys_addr;
				s->mem[i].size = mt->regions[i].memory_size;
				s->mem[i].mmap_offset = mt->regions[i].mmap_offset;
				s->mem[i].userspace_addr = mt->regions[i].userspace_addr;
				s->mem[i].map_len = mlen;
				s->mem[i].host_addr = (addr == MAP_FAILED) ? NULL : (addr + mt->regions[i].mmap_offset);
				close(fds[i]);
			}
			break;
		}
		case VHOST_USER_SET_VRING_NUM: {
			struct vhost_vring_state *vs = (struct vhost_vring_state *)payload;
			s->vq_num = (uint16_t)vs->num;
			break;
		}
		case VHOST_USER_SET_VRING_BASE: {
			struct vhost_vring_state *vs = (struct vhost_vring_state *)payload;
			s->last_avail_idx = (uint16_t)vs->num;
			break;
		}
		case VHOST_USER_GET_VRING_BASE: {
			struct vhost_vring_state vs = { .index = 0, .num = s->last_avail_idx };
			send_vhost_reply(client_fd, hdr.request, &vs, sizeof(vs));
			break;
		}
		case VHOST_USER_SET_VRING_ADDR: {
			struct vhost_vring_addr *va = (struct vhost_vring_addr *)payload;
			s->desc = uaddr_to_hva(s, va->desc_user_addr);
			s->avail = uaddr_to_hva(s, va->avail_user_addr);
			s->used = uaddr_to_hva(s, va->used_user_addr);
			break;
		}
		case VHOST_USER_SET_VRING_KICK:
			if (nfds > 0) {
				if (s->kick_fd >= 0) close(s->kick_fd);
				s->kick_fd = fds[0];
				if (!s->worker_running) {
					s->worker_running = 1;
					pthread_create(&s->worker, NULL, vq_worker, s);
				}
			}
			break;
		case VHOST_USER_SET_VRING_CALL:
			if (nfds > 0) {
				if (s->call_fd >= 0) close(s->call_fd);
				s->call_fd = fds[0];
			}
			break;
		case VHOST_USER_SET_VRING_ENABLE: {
			struct vhost_vring_state *vs = (struct vhost_vring_state *)payload;
			s->enabled = (vs->num != 0);
			break;
		}
		case VHOST_USER_GET_CONFIG: {
			struct vhost_user_config cfg;
			memcpy(&cfg, payload, sizeof(cfg));
			struct virtio_blk_config blk_cfg = {0};
			blk_cfg.capacity = htole64(s->virtual_size / 512ULL);
			blk_cfg.size_max = htole32(1048576U);
			blk_cfg.seg_max = htole32(128U);
			blk_cfg.blk_size = htole32(512U);
			memcpy(cfg.region, &blk_cfg, sizeof(blk_cfg));
			send_vhost_reply(client_fd, hdr.request, &cfg, hdr.size);
			break;
		}
		default:
			for (int i = 0; i < nfds; i++) close(fds[i]);
			break;
		}
	}
}

int main(int argc, char **argv)
{
	if (argc < 3 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		fprintf(stderr, "Usage: %s <socket_path> <leaf_or_base.vdsk> [parent1.vdsk ...]\n", argv[0]);
		return 1;
	}
	if (strcmp(argv[1], "-V") == 0 || strcmp(argv[1], "--version") == 0) {
		printf("vdsk-vhost-user-blk %s\n", VDSK_VHOST_VERSION);
		return 0;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct vhost_blk_state s = {0};
	s.kick_fd = -1;
	s.call_fd = -1;
	s.n_layers = argc - 2;
	g_sock_path = argv[1];

	/* Check if leaf is read-only (VDSK_FLAG_READONLY or DELTA) */
	if (chain_load((const char *const *)&argv[2], s.n_layers, 1, s.layers) < 0)
		return 1;

	s.virtual_size = le64toh(s.layers[0].hdr.virtual_size);
	s.readonly = (le64toh(s.layers[0].hdr.flags) & VDSK_FLAG_READONLY) ||
		     (le32toh(s.layers[0].hdr.image_type) == VDSK_TYPE_DELTA);

	int srv = socket(AF_UNIX, SOCK_STREAM, 0);
	if (srv < 0) { perror("socket"); chain_free(s.layers, s.n_layers); return 1; }

	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);
	unlink(g_sock_path);
	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 1) < 0) {
		perror("bind/listen");
		close(srv);
		chain_free(s.layers, s.n_layers);
		return 1;
	}
	printf("vdsk-vhost-user-blk listening on %s (%s, %llu bytes)\n",
	       g_sock_path, s.readonly ? "RO" : "RW", (unsigned long long)s.virtual_size);
	fflush(stdout);

	while (!g_stop) {
		struct pollfd pfd = { .fd = srv, .events = POLLIN };
		if (poll(&pfd, 1, 200) <= 0) continue;
		int cli = accept(srv, NULL, NULL);
		if (cli >= 0) {
			handle_client(cli, &s);
			close(cli);
		}
	}

	if (s.worker_running) {
		s.worker_running = 0;
		pthread_join(s.worker, NULL);
	}
	if (s.dirty_set && !s.readonly) {
		s.layers[0].hdr.flags = htole64(le64toh(s.layers[0].hdr.flags) & ~VDSK_FLAG_DIRTY);
		(void)flush_hdr_fd(s.layers[0].fd, &s.layers[0].hdr);
	}
	close(srv);
	unlink(g_sock_path);
	chain_free(s.layers, s.n_layers);
	return 0;
}
