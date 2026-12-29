// SPDX-License-Identifier: MPL-2.0
/*
 * vdsk_dm.c - Userspace VDSK v1 & Device-Mapper (dmsetup) tool,
 * independent of vdloop.ko.
 */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vdsk_format.h"

#define VDSK_DM_VERSION "0.4.0"
#define VDSK_MAX_CHAIN_DEPTH 64

struct vdsk_chain_layer {
	int fd;
	struct vdsk_header_v1 hdr;
	struct vdsk_extent_entry_v1 *ext;
	uint64_t ext_count;
};

static uint32_t crc32c_sw(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0x82f63b78U & (uint32_t)-(int32_t)(crc & 1U));
	}
	return ~crc;
}

static inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_buf(const void *data, size_t len, uint8_t out[32])
{
	static const uint32_t k[64] = {
		0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
		0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
		0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
		0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
		0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
		0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
		0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
		0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
	};
	uint32_t h[8] = {
		0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
		0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
	};
	size_t padded = ((len + 9 + 63) / 64) * 64;
	uint8_t *buf = calloc(1, padded);
	const uint8_t *src = (const uint8_t *)data;
	uint64_t bits = (uint64_t)len * 8ULL;

	if (!buf)
		exit(1);
	memcpy(buf, src, len);
	buf[len] = 0x80;
	for (int i = 0; i < 8; i++)
		buf[padded - 1 - i] = (uint8_t)(bits >> (i * 8));

	for (size_t off = 0; off < padded; off += 64) {
		uint32_t w[64], a, b, c, d, e, f, g, hh;
		for (int i = 0; i < 16; i++)
			w[i] = ((uint32_t)buf[off + i*4] << 24) | ((uint32_t)buf[off + i*4 + 1] << 16) |
			       ((uint32_t)buf[off + i*4 + 2] << 8) | buf[off + i*4 + 3];
		for (int i = 16; i < 64; i++) {
			uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
			uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
			w[i] = w[i-16] + s0 + w[i-7] + s1;
		}
		a=h[0]; b=h[1]; c=h[2]; d=h[3]; e=h[4]; f=h[5]; g=h[6]; hh=h[7];
		for (int i = 0; i < 64; i++) {
			uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
			uint32_t ch = (e & f) ^ ((~e) & g);
			uint32_t t1 = hh + S1 + ch + k[i] + w[i];
			uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = S0 + maj;
			hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
		}
		h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
	}
	free(buf);
	for (int i = 0; i < 8; i++) {
		out[i*4]   = (uint8_t)(h[i] >> 24);
		out[i*4+1] = (uint8_t)(h[i] >> 16);
		out[i*4+2] = (uint8_t)(h[i] >> 8);
		out[i*4+3] = (uint8_t)h[i];
	}
}

static int read_full(int fd, void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = read(fd, (uint8_t *)buf + done, len - done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = write(fd, (const uint8_t *)buf + done, len - done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

static uint64_t parse_u64(const char *s, const char *name)
{
	char *end = NULL;
	uint64_t val;

	errno = 0;
	val = strtoull(s, &end, 0);
	if (errno || !end || *end != '\0') {
		fprintf(stderr, "Invalid %s: %s\n", name, s);
		exit(1);
	}
	return val;
}

static void hdr_digest(const struct vdsk_header_v1 *hdr, uint8_t out[32])
{
	struct vdsk_header_v1 tmp = *hdr;
	tmp.header_crc32c = 0;
	sha256_buf(&tmp, sizeof(tmp), out);
}

static int hdr_flush(int fd, struct vdsk_header_v1 *hdr, int set_dirty)
{
	uint64_t flags = le64toh(hdr->flags);
	if (set_dirty) {
		flags |= VDSK_FLAG_DIRTY;
		hdr->generation = htole64(le64toh(hdr->generation) + 1);
	} else {
		flags &= ~VDSK_FLAG_DIRTY;
	}
	hdr->flags = htole64(flags);
	hdr->header_crc32c = 0;
	hdr->header_crc32c = htole32(crc32c_sw(hdr, VDSK_CRC_SPAN_BYTES));
	if (lseek(fd, 0, SEEK_SET) < 0 || write_full(fd, hdr, sizeof(*hdr)) < 0 || fdatasync(fd) < 0)
		return -1;
	return 0;
}

static int load_hdr(const char *path, struct vdsk_header_v1 *hdr)
{
	uint32_t exp_crc, act_crc;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (read_full(fd, hdr, sizeof(*hdr)) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (memcmp(hdr->magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN) != 0 ||
	    le32toh(hdr->version) != VDSK_VERSION_1 ||
	    le32toh(hdr->header_size) != VDSK_HEADER_SIZE) {
		errno = EINVAL;
		return -1;
	}
	exp_crc = le32toh(hdr->header_crc32c);
	hdr->header_crc32c = 0;
	act_crc = crc32c_sw(hdr, VDSK_CRC_SPAN_BYTES);
	hdr->header_crc32c = htole32(exp_crc);
	if (exp_crc != act_crc) {
		errno = EBADMSG;
		return -1;
	}
	return 0;
}

static void chain_free(struct vdsk_chain_layer *layers, int n)
{
	for (int i = 0; i < n; i++) {
		free(layers[i].ext);
		if (layers[i].fd >= 0)
			close(layers[i].fd);
	}
}

static int chain_load(const char *const *paths, int count, int force,
		      struct vdsk_chain_layer *layers)
{
	if (count <= 0 || count > VDSK_MAX_CHAIN_DEPTH) {
		fprintf(stderr, "Chain depth %d out of bounds (1..%d)\n", count, VDSK_MAX_CHAIN_DEPTH);
		return 4;
	}
	for (int i = 0; i < count; i++) {
		layers[i].fd = -1;
		layers[i].ext = NULL;
		layers[i].ext_count = 0;
	}
	for (int i = 0; i < count; i++) {
		if (load_hdr(paths[i], &layers[i].hdr) < 0) {
			fprintf(stderr, "Chain header error: %s\n", paths[i]);
			chain_free(layers, count);
			return 4;
		}
		if ((le64toh(layers[i].hdr.flags) & VDSK_FLAG_DIRTY) && !force) {
			fprintf(stderr, "Layer %s has VDSK_FLAG_DIRTY set (use --force)\n", paths[i]);
			chain_free(layers, count);
			return 5;
		}
		for (int j = 0; j < i; j++) {
			if (memcmp(layers[i].hdr.image_uuid, layers[j].hdr.image_uuid, VDSK_UUID_LEN) == 0) {
				fprintf(stderr, "Cycle detected in chain at %s\n", paths[i]);
				chain_free(layers, count);
				return 4;
			}
		}
		if (i > 0) {
			uint8_t dig[32];
			hdr_digest(&layers[i].hdr, dig);
			if (memcmp(layers[i - 1].hdr.parent_uuid, layers[i].hdr.image_uuid, VDSK_UUID_LEN) != 0 ||
			    memcmp(layers[i - 1].hdr.parent_digest, dig, 32) != 0) {
				fprintf(stderr, "Chain mismatch at hop %d -> %d\n", i - 1, i);
				chain_free(layers, count);
				return 4;
			}
		}
		layers[i].fd = open(paths[i], O_RDONLY);
		if (layers[i].fd < 0) {
			chain_free(layers, count);
			return 4;
		}
		if (le32toh(layers[i].hdr.image_type) == VDSK_TYPE_DELTA) {
			uint64_t cnt = le64toh(layers[i].hdr.index_entries);
			uint64_t idx_off = le64toh(layers[i].hdr.index_offset);
			if (cnt > 0) {
				layers[i].ext = calloc(cnt, sizeof(struct vdsk_extent_entry_v1));
				if (!layers[i].ext ||
				    lseek(layers[i].fd, (off_t)idx_off, SEEK_SET) < 0 ||
				    read_full(layers[i].fd, layers[i].ext, cnt * sizeof(struct vdsk_extent_entry_v1)) < 0) {
					chain_free(layers, count);
					return 4;
				}
				layers[i].ext_count = cnt;
			}
		}
	}
	if (le32toh(layers[count - 1].hdr.image_type) != VDSK_TYPE_BASE) {
		fprintf(stderr, "Chain does not terminate at VDSK_TYPE_BASE\n");
		chain_free(layers, count);
		return 4;
	}
	return 0;
}

static void chain_read_slice(const struct vdsk_chain_layer *layers, int count,
			     uint64_t virt_off, uint8_t *buf, size_t len)
{
	memset(buf, 0, len);
	for (int l = 0; l < count; l++) {
		if (le32toh(layers[l].hdr.image_type) == VDSK_TYPE_BASE) {
			uint64_t poff = le64toh(layers[l].hdr.payload_offset);
			lseek(layers[l].fd, (off_t)(poff + virt_off), SEEK_SET);
			(void)read(layers[l].fd, buf, len);
			return;
		}
		for (uint64_t i = 0; i < layers[l].ext_count; i++) {
			uint64_t ev = le64toh(layers[l].ext[i].virt_offset);
			uint64_t el = le64toh(layers[l].ext[i].length);
			uint32_t es = le32toh(layers[l].ext[i].state);
			if (virt_off >= ev && virt_off < ev + el) {
				if (es == VDSK_EXT_DATA) {
					uint64_t phys = le64toh(layers[l].ext[i].phys_offset) + (virt_off - ev);
					lseek(layers[l].fd, (off_t)phys, SEEK_SET);
					(void)read(layers[l].fd, buf, len);
					return;
				}
				if (es == VDSK_EXT_ZERO)
					return; /* already zeroed */
				break; /* VDSK_EXT_PARENT */
			}
		}
	}
}

static int run_cmd(char *const argv[])
{
	pid_t pid = fork();
	int status = 0;

	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		execvp(argv[0], argv);
		perror("execvp");
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0) {
		perror("waitpid");
		return 1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return 1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s create       <image.vdsk> <size_bytes>\n"
		"  %s create-delta <parent.vdsk> <delta.vdsk> [--force]\n"
		"  %s verify-chain  <leaf.vdsk> <parent1.vdsk> [...]\n"
		"  %s flatten-chain <out-base.vdsk> <leaf.vdsk> <parent1.vdsk> [...] [--force]\n"
		"  %s add-extent   <delta.vdsk> <virt_off> <phys_off> <len> <state>\n"
		"  %s list-extents <delta.vdsk>\n"
		"  %s resolve      <delta.vdsk> <virt_off> <len>\n"
		"  %s flatten      <leaf.vdsk> <parent.vdsk> <out-base.vdsk> [--force]\n"
		"  %s compact      <base.vdsk> [out-base.vdsk] [--force]\n"
		"  %s export       <image.vdsk> [<parent1.vdsk> ...] <out.raw>\n"
		"  %s seal-golden  <base.vdsk>\n"
		"  %s leaf-attach  <dm_name> <leaf.vdsk> <parent1.vdsk> [...]\n"
		"  %s leaf-detach  <dm_name>\n"
		"  %s snap-create  <base.vdsk> <snap.vdsk> [--force]\n"
		"  %s snap-revert  <snap.vdsk> <base.vdsk> [--force]\n"
		"  %s snap-commit  <leaf_snap.vdsk> [<parent1.vdsk> ...] <base.vdsk> [--force]\n"
		"  %s info         <image.vdsk>\n"
		"  %s dm-create    <dm_name> <backing_dev> <sectors> [offset_sectors]\n"
		"  %s dm-remove    <dm_name>\n"
		"  %s -V | --version\n",
		prog, prog, prog, prog, prog, prog, prog, prog, prog, prog,
		prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage(argv[0]);
		return 1;
	}
	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		usage(argv[0]);
		return 0;
	}
	if (strcmp(argv[1], "-V") == 0 || strcmp(argv[1], "--version") == 0) {
		printf("vdsk-dm %s\n", VDSK_DM_VERSION);
		return 0;
	}

	if (strcmp(argv[1], "create") == 0 && argc == 4) {
		uint64_t vsize = parse_u64(argv[3], "size_bytes");
		struct vdsk_header_v1 hdr;
		int fd, rfd;

		if (vsize == 0) {
			fprintf(stderr, "size_bytes must be > 0\n");
			return 1;
		}
		memset(&hdr, 0, sizeof(hdr));
		memcpy(hdr.magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN);
		hdr.version = htole32(VDSK_VERSION_1);
		hdr.header_size = htole32(VDSK_HEADER_SIZE);
		hdr.payload_offset = htole64(VDSK_DEFAULT_ALIGN);
		hdr.virtual_size = htole64(vsize);
		hdr.sector_size = htole32(512);
		hdr.flags = htole64(VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD);
		rfd = open("/dev/urandom", O_RDONLY);
		if (rfd >= 0) {
			(void)read_full(rfd, hdr.image_uuid, VDSK_UUID_LEN);
			close(rfd);
		}

		fd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0) {
			perror(argv[2]);
			return 1;
		}
		if (hdr_flush(fd, &hdr, 1) < 0 ||
		    ftruncate(fd, VDSK_DEFAULT_ALIGN) < 0 ||
		    hdr_flush(fd, &hdr, 0) < 0) {
			perror("write/fdatasync");
			close(fd);
			return 1;
		}
		close(fd);
		printf("Created VDSK v1 %s (virtual_size=%llu payload_offset=%u)\n",
		       argv[2], (unsigned long long)vsize, VDSK_DEFAULT_ALIGN);
		return 0;
	}

	if (strcmp(argv[1], "create-delta") == 0 && (argc == 4 || argc == 5)) {
		int force = (argc == 5 && strcmp(argv[4], "--force") == 0);
		struct vdsk_header_v1 phdr, dhdr;
		int dfd, rfd;

		if (load_hdr(argv[2], &phdr) < 0) {
			perror(argv[2]);
			return 1;
		}
		if ((le64toh(phdr.flags) & VDSK_FLAG_DIRTY) && !force) {
			fprintf(stderr, "Parent %s has VDSK_FLAG_DIRTY set (use --force)\n", argv[2]);
			return 5;
		}

		memset(&dhdr, 0, sizeof(dhdr));
		memcpy(dhdr.magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN);
		dhdr.version = htole32(VDSK_VERSION_1);
		dhdr.header_size = htole32(VDSK_HEADER_SIZE);
		dhdr.image_type = htole32(VDSK_TYPE_DELTA);
		dhdr.payload_offset = htole64(VDSK_DEFAULT_ALIGN);
		dhdr.virtual_size = phdr.virtual_size;
		dhdr.sector_size = phdr.sector_size;
		dhdr.flags = htole64(VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD | VDSK_FLAG_EXTENT_INDEX);
		rfd = open("/dev/urandom", O_RDONLY);
		if (rfd >= 0) {
			(void)read_full(rfd, dhdr.image_uuid, VDSK_UUID_LEN);
			close(rfd);
		}
		memcpy(dhdr.parent_uuid, phdr.image_uuid, VDSK_UUID_LEN);
		hdr_digest(&phdr, dhdr.parent_digest);
		dhdr.index_offset = htole64(VDSK_HEADER_SIZE);
		dhdr.index_entries = 0;

		dfd = open(argv[3], O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (dfd < 0) {
			perror(argv[3]);
			return 1;
		}
		if (hdr_flush(dfd, &dhdr, 1) < 0 ||
		    ftruncate(dfd, VDSK_DEFAULT_ALIGN) < 0 ||
		    hdr_flush(dfd, &dhdr, 0) < 0) {
			perror("write/fdatasync delta");
			close(dfd);
			return 1;
		}
		close(dfd);
		printf("Created DELTA VDSK %s (parent=%s)\n", argv[3], argv[2]);
		return 0;
	}

	if (strcmp(argv[1], "verify-chain") == 0 && argc >= 4) {
		struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
		int rc = chain_load((const char *const *)&argv[2], argc - 2, 1, layers);
		if (rc != 0)
			return rc;
		chain_free(layers, argc - 2);
		printf("Chain verified (%d layers): OK\n", argc - 2);
		return 0;
	}

	if (strcmp(argv[1], "flatten-chain") == 0 && argc >= 5) {
		int force = (strcmp(argv[argc - 1], "--force") == 0);
		int n_layers = force ? (argc - 4) : (argc - 3);
		struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
		struct vdsk_header_v1 ohdr;
		uint64_t vsize, poff, done = 0;
		uint8_t buf[65536];
		int ofd, rc;

		if (n_layers < 2) {
			usage(argv[0]);
			return 1;
		}
		rc = chain_load((const char *const *)&argv[3], n_layers, force, layers);
		if (rc != 0)
			return rc;

		vsize = le64toh(layers[0].hdr.virtual_size);
		poff = VDSK_DEFAULT_ALIGN;
		memset(&ohdr, 0, sizeof(ohdr));
		memcpy(ohdr.magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN);
		ohdr.version = htole32(VDSK_VERSION_1);
		ohdr.header_size = htole32(VDSK_HEADER_SIZE);
		ohdr.image_type = htole32(VDSK_TYPE_BASE);
		ohdr.payload_offset = htole64(poff);
		ohdr.virtual_size = layers[0].hdr.virtual_size;
		ohdr.sector_size = layers[0].hdr.sector_size;
		ohdr.flags = htole64(VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD);

		ofd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (ofd < 0 || hdr_flush(ofd, &ohdr, 1) < 0 ||
		    ftruncate(ofd, (off_t)(poff + vsize)) < 0 ||
		    lseek(ofd, (off_t)poff, SEEK_SET) < 0) {
			if (ofd >= 0) close(ofd);
			chain_free(layers, n_layers);
			return 1;
		}
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			chain_read_slice(layers, n_layers, done, buf, chunk);
			if (write_full(ofd, buf, chunk) < 0) {
				close(ofd);
				chain_free(layers, n_layers);
				return 1;
			}
			done += chunk;
		}
		hdr_flush(ofd, &ohdr, 0);
		close(ofd);
		chain_free(layers, n_layers);
		printf("Flattened %d-layer chain -> %s\n", n_layers, argv[2]);
		return 0;
	}

	if (strcmp(argv[1], "add-extent") == 0 && argc == 7) {
		struct vdsk_header_v1 hdr;
		struct vdsk_extent_entry_v1 ext;
		uint64_t idx_off, cnt, i;
		uint64_t voff = parse_u64(argv[3], "virt_off");
		uint64_t poff = parse_u64(argv[4], "phys_off");
		uint64_t elen = parse_u64(argv[5], "len");
		uint32_t estate = (uint32_t)parse_u64(argv[6], "state");
		uint32_t aunit;
		int fd = open(argv[2], O_RDWR);

		if (fd < 0) {
			perror(argv[2]);
			return 1;
		}
		if (read_full(fd, &hdr, sizeof(hdr)) < 0 ||
		    le32toh(hdr.image_type) != VDSK_TYPE_DELTA) {
			fprintf(stderr, "Not a DELTA VDSK: %s\n", argv[2]);
			close(fd);
			return 1;
		}
		aunit = le32toh(hdr.alloc_unit);
		if (elen == 0 || estate > 2 || (estate == 1 && poff == 0) ||
		    (aunit && ((voff % aunit) || (elen % aunit)))) {
			fprintf(stderr, "Invalid extent parameters\n");
			close(fd);
			return 1;
		}
		idx_off = le64toh(hdr.index_offset);
		cnt = le64toh(hdr.index_entries);
		if (idx_off + (cnt + 1) * sizeof(ext) > le64toh(hdr.payload_offset)) {
			fprintf(stderr, "Extent table full\n");
			close(fd);
			return 1;
		}
		if (lseek(fd, (off_t)idx_off, SEEK_SET) < 0) {
			perror("lseek");
			close(fd);
			return 1;
		}
		for (i = 0; i < cnt; i++) {
			struct vdsk_extent_entry_v1 prev;
			uint64_t pv, pl;
			if (read_full(fd, &prev, sizeof(prev)) < 0) {
				close(fd);
				return 1;
			}
			pv = le64toh(prev.virt_offset);
			pl = le64toh(prev.length);
			if (voff < pv + pl && pv < voff + elen) {
				fprintf(stderr, "Overlapping extent at virt=%llu\n", (unsigned long long)voff);
				close(fd);
				return 1;
			}
		}
		if (hdr_flush(fd, &hdr, 1) < 0) {
			close(fd);
			return 1;
		}
		memset(&ext, 0, sizeof(ext));
		ext.virt_offset = htole64(voff);
		ext.phys_offset = htole64(poff);
		ext.length = htole64(elen);
		ext.state = htole32(estate);
		if (lseek(fd, (off_t)(idx_off + cnt * sizeof(ext)), SEEK_SET) < 0 ||
		    write_full(fd, &ext, sizeof(ext)) < 0 ||
		    fdatasync(fd) < 0) {
			close(fd);
			return 1;
		}
		hdr.index_entries = htole64(cnt + 1);
		if (hdr_flush(fd, &hdr, 0) < 0) {
			close(fd);
			return 1;
		}
		close(fd);
		printf("Added extent #%llu to %s\n", (unsigned long long)cnt, argv[2]);
		return 0;
	}

	if (strcmp(argv[1], "list-extents") == 0 && argc == 3) {
		struct vdsk_header_v1 hdr;
		struct vdsk_extent_entry_v1 ext;
		uint64_t idx_off, cnt, i;
		int fd = open(argv[2], O_RDONLY);

		if (fd < 0) {
			perror(argv[2]);
			return 1;
		}
		if (read_full(fd, &hdr, sizeof(hdr)) < 0) {
			close(fd);
			return 1;
		}
		if (le64toh(hdr.flags) & VDSK_FLAG_DIRTY)
			printf("WARNING: dirty=1\n");
		idx_off = le64toh(hdr.index_offset);
		cnt = le64toh(hdr.index_entries);
		lseek(fd, (off_t)idx_off, SEEK_SET);
		for (i = 0; i < cnt; i++) {
			if (read_full(fd, &ext, sizeof(ext)) < 0) {
				close(fd);
				return 1;
			}
			printf("[%llu] virt=%llu phys=%llu len=%llu state=%u\n",
			       (unsigned long long)i,
			       (unsigned long long)le64toh(ext.virt_offset),
			       (unsigned long long)le64toh(ext.phys_offset),
			       (unsigned long long)le64toh(ext.length),
			       le32toh(ext.state));
		}
		close(fd);
		return 0;
	}

	if (strcmp(argv[1], "resolve") == 0 && argc == 5) {
		struct vdsk_header_v1 hdr;
		uint64_t voff = parse_u64(argv[3], "virt_off");
		uint64_t len = parse_u64(argv[4], "len");
		uint64_t cnt, idx_off, i;
		int fd = open(argv[2], O_RDONLY);
		const char *src = "parent";

		if (fd < 0 || read_full(fd, &hdr, sizeof(hdr)) < 0) {
			if (fd >= 0) close(fd);
			return 1;
		}
		idx_off = le64toh(hdr.index_offset);
		cnt = le64toh(hdr.index_entries);
		lseek(fd, (off_t)idx_off, SEEK_SET);
		for (i = 0; i < cnt; i++) {
			struct vdsk_extent_entry_v1 ext;
			uint64_t ev, el;
			uint32_t es;
			if (read_full(fd, &ext, sizeof(ext)) < 0)
				break;
			ev = le64toh(ext.virt_offset);
			el = le64toh(ext.length);
			es = le32toh(ext.state);
			if (voff >= ev && voff + len <= ev + el) {
				src = (es == VDSK_EXT_DATA) ? "delta:DATA" :
				      (es == VDSK_EXT_ZERO) ? "delta:ZERO" : "parent";
				break;
			}
		}
		close(fd);
		printf("%s\n", src);
		return 0;
	}

	if (strcmp(argv[1], "flatten") == 0 && (argc == 5 || argc == 6)) {
		int force = (argc == 6 && strcmp(argv[5], "--force") == 0);
		struct vdsk_header_v1 lhdr, phdr, ohdr;
		int lfd, pfd, ofd;
		uint64_t vsize, poff, done = 0;
		uint64_t l_idx_off, l_cnt;
		uint8_t buf[65536];

		if (load_hdr(argv[2], &lhdr) < 0 || load_hdr(argv[3], &phdr) < 0) {
			fprintf(stderr, "Invalid leaf or parent header\n");
			return 1;
		}
		if (((le64toh(lhdr.flags) | le64toh(phdr.flags)) & VDSK_FLAG_DIRTY) && !force) {
			fprintf(stderr, "Dirty flag set on leaf/parent (use --force)\n");
			return 5;
		}
		lfd = open(argv[2], O_RDONLY);
		pfd = open(argv[3], O_RDONLY);
		ofd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (lfd < 0 || pfd < 0 || ofd < 0) {
			perror("open");
			if (lfd >= 0) close(lfd);
			if (pfd >= 0) close(pfd);
			if (ofd >= 0) close(ofd);
			return 1;
		}
		vsize = le64toh(lhdr.virtual_size);
		poff = VDSK_DEFAULT_ALIGN;
		memset(&ohdr, 0, sizeof(ohdr));
		memcpy(ohdr.magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN);
		ohdr.version = htole32(VDSK_VERSION_1);
		ohdr.header_size = htole32(VDSK_HEADER_SIZE);
		ohdr.image_type = htole32(VDSK_TYPE_BASE);
		ohdr.payload_offset = htole64(poff);
		ohdr.virtual_size = lhdr.virtual_size;
		ohdr.sector_size = lhdr.sector_size;
		ohdr.flags = htole64(VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD);
		if (hdr_flush(ofd, &ohdr, 1) < 0 || ftruncate(ofd, (off_t)(poff + vsize)) < 0) {
			close(lfd); close(pfd); close(ofd);
			return 1;
		}
		l_idx_off = le64toh(lhdr.index_offset);
		l_cnt = le64toh(lhdr.index_entries);
		lseek(ofd, (off_t)poff, SEEK_SET);
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			uint32_t state = VDSK_EXT_PARENT;
			uint64_t phys = 0, i;

			lseek(lfd, (off_t)l_idx_off, SEEK_SET);
			for (i = 0; i < l_cnt; i++) {
				struct vdsk_extent_entry_v1 ext;
				uint64_t ev, el;
				if (read_full(lfd, &ext, sizeof(ext)) < 0) break;
				ev = le64toh(ext.virt_offset);
				el = le64toh(ext.length);
				if (done >= ev && done < ev + el) {
					state = le32toh(ext.state);
					phys = le64toh(ext.phys_offset) + (done - ev);
					break;
				}
			}
			memset(buf, 0, chunk);
			if (state == VDSK_EXT_DATA) {
				lseek(lfd, (off_t)phys, SEEK_SET);
				(void)read(lfd, buf, chunk);
			} else if (state == VDSK_EXT_PARENT) {
				lseek(pfd, (off_t)(le64toh(phdr.payload_offset) + done), SEEK_SET);
				(void)read(pfd, buf, chunk);
			}
			if (write_full(ofd, buf, chunk) < 0) {
				close(lfd); close(pfd); close(ofd);
				return 1;
			}
			done += chunk;
		}
		hdr_flush(ofd, &ohdr, 0);
		close(lfd); close(pfd); close(ofd);
		printf("Flattened %s + %s -> %s\n", argv[2], argv[3], argv[4]);
		return 0;
	}

	if (strcmp(argv[1], "export") == 0 && argc >= 4) {
		const char *out_path = argv[argc - 1];
		int n_layers = argc - 3;
		struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
		int out_fd, rc;
		uint64_t vsize, done = 0;
		uint8_t buf[65536];

		if (n_layers == 1) {
			struct vdsk_header_v1 hdr;
			int in_fd;
			uint64_t poff;
			if (load_hdr(argv[2], &hdr) < 0) {
				perror(argv[2]);
				return 1;
			}
			if (le32toh(hdr.image_type) != VDSK_TYPE_BASE) {
				fprintf(stderr, "vdsk-dm: export of DELTA image requires parent chain: export <leaf.vdsk> <parent1.vdsk> [...] <out.raw>\n");
				return 1;
			}
			in_fd = open(argv[2], O_RDONLY);
			out_fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
			if (in_fd < 0 || out_fd < 0) {
				if (in_fd >= 0) close(in_fd);
				if (out_fd >= 0) close(out_fd);
				return 1;
			}
			vsize = le64toh(hdr.virtual_size);
			poff = le64toh(hdr.payload_offset);
			lseek(in_fd, (off_t)poff, SEEK_SET);
			while (done < vsize) {
				size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
				ssize_t n = read(in_fd, buf, chunk);
				if (n < 0 && errno == EINTR) continue;
				if (n <= 0) memset(buf, 0, chunk);
				else if ((size_t)n < chunk) memset(buf + n, 0, chunk - (size_t)n);
				if (write_full(out_fd, buf, chunk) < 0) {
					close(in_fd); close(out_fd);
					return 1;
				}
				done += chunk;
			}
			fdatasync(out_fd);
			close(in_fd);
			close(out_fd);
			printf("Exported %s -> %s (%llu bytes)\n", argv[2], out_path, (unsigned long long)vsize);
			return 0;
		}

		rc = chain_load((const char *const *)&argv[2], n_layers, 1, layers);
		if (rc != 0)
			return rc;
		out_fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (out_fd < 0) {
			perror(out_path);
			chain_free(layers, n_layers);
			return 1;
		}
		vsize = le64toh(layers[0].hdr.virtual_size);
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			chain_read_slice(layers, n_layers, done, buf, chunk);
			if (write_full(out_fd, buf, chunk) < 0) {
				close(out_fd);
				chain_free(layers, n_layers);
				return 1;
			}
			done += chunk;
		}
		fdatasync(out_fd);
		close(out_fd);
		chain_free(layers, n_layers);
		printf("Exported chain (%d layers) %s -> %s (%llu bytes)\n",
		       n_layers, argv[2], out_path, (unsigned long long)vsize);
		return 0;
	}

	if (strcmp(argv[1], "seal-golden") == 0 && argc == 3) {
		struct vdsk_header_v1 hdr;
		int fd = open(argv[2], O_RDWR);
		if (fd < 0) { perror(argv[2]); return 1; }
		if (load_hdr(argv[2], &hdr) < 0) { close(fd); return 1; }
		if (le32toh(hdr.image_type) != VDSK_TYPE_BASE) {
			fprintf(stderr, "vdsk-dm: seal-golden requires VDSK_TYPE_BASE\n");
			close(fd);
			return 1;
		}
		if (le64toh(hdr.flags) & VDSK_FLAG_DIRTY) {
			fprintf(stderr, "vdsk-dm: refusing to seal DIRTY image\n");
			close(fd);
			return 5;
		}
		uint64_t fl = le64toh(hdr.flags) | VDSK_FLAG_READONLY;
		hdr.flags = htole64(fl);
		hdr.generation = htole64(le64toh(hdr.generation) + 1);
		if (hdr_flush(fd, &hdr, 0) < 0) { close(fd); return 1; }
		fchmod(fd, 0444);
		close(fd);
		printf("Sealed golden BASE %s (flags=0x%llx gen=%llu)\n",
		       argv[2], (unsigned long long)fl,
		       (unsigned long long)le64toh(hdr.generation));
		return 0;
	}

	if (strcmp(argv[1], "snap-create") == 0 && (argc == 4 || argc == 5)) {
		struct vdsk_header_v1 bhdr;
		int force = (argc == 5 && strcmp(argv[4], "--force") == 0);
		if (load_hdr(argv[2], &bhdr) < 0) { perror(argv[2]); return 1; }
		if (le32toh(bhdr.image_type) != VDSK_TYPE_BASE) {
			fprintf(stderr, "vdsk-dm: Mode 1 leaf-chain images do not support live snapshots; use flatten-chain/export\n");
			return 6;
		}
		if (le64toh(bhdr.flags) & VDSK_FLAG_READONLY) {
			fprintf(stderr, "vdsk-dm: refusing snap-create on read-only golden BASE\n");
			return 6;
		}
		if ((le64toh(bhdr.flags) & VDSK_FLAG_DIRTY) && !force) {
			fprintf(stderr, "vdsk-dm: base image is DIRTY (use --force)\n");
			return 5;
		}
		char *cmd[] = { argv[0], "create-delta", argv[2], argv[3], force ? "--force" : NULL, NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "snap-revert") == 0 && (argc == 4 || argc == 5)) {
		int force = (argc == 5 && strcmp(argv[4], "--force") == 0);
		struct vdsk_chain_layer layers[2];
		int rc = chain_load((const char *const *)&argv[2], 2, force, layers);
		if (rc != 0) return rc;
		if (le64toh(layers[1].hdr.flags) & VDSK_FLAG_READONLY) {
			fprintf(stderr, "vdsk-dm: refusing snap-revert onto read-only golden BASE\n");
			chain_free(layers, 2);
			return 6;
		}
		int bfd = open(argv[3], O_RDWR);
		if (bfd < 0) { perror(argv[3]); chain_free(layers, 2); return 1; }
		uint64_t vsize = le64toh(layers[0].hdr.virtual_size);
		uint64_t poff = le64toh(layers[1].hdr.payload_offset);
		layers[1].hdr.flags = htole64(le64toh(layers[1].hdr.flags) | VDSK_FLAG_DIRTY);
		layers[1].hdr.generation = htole64(le64toh(layers[1].hdr.generation) + 1);
		if (hdr_flush(bfd, &layers[1].hdr, 0) < 0) { close(bfd); chain_free(layers, 2); return 1; }
		lseek(bfd, (off_t)poff, SEEK_SET);
		uint8_t buf[65536];
		uint64_t done = 0;
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			chain_read_slice(layers, 2, done, buf, chunk);
			if (write_full(bfd, buf, chunk) < 0) {
				close(bfd); chain_free(layers, 2); return 1;
			}
			done += chunk;
		}
		fdatasync(bfd);
		layers[1].hdr.flags = htole64(le64toh(layers[1].hdr.flags) & ~VDSK_FLAG_DIRTY);
		if (hdr_flush(bfd, &layers[1].hdr, 0) < 0) { close(bfd); chain_free(layers, 2); return 1; }
		close(bfd);
		chain_free(layers, 2);
		printf("Reverted %s -> %s\n", argv[2], argv[3]);
		return 0;
	}

	if (strcmp(argv[1], "snap-commit") == 0 && argc >= 4) {
		int force = (strcmp(argv[argc - 1], "--force") == 0);
		int end_idx = force ? argc - 1 : argc;
		const char *base_path = argv[end_idx - 1];
		int n_layers = end_idx - 2;
		struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
		if (n_layers < 2) {
			fprintf(stderr, "vdsk-dm: snap-commit requires <leaf_snap.vdsk> [<parent1.vdsk> ...] <base.vdsk>\n");
			return 1;
		}
		int rc = chain_load((const char *const *)&argv[2], n_layers, force, layers);
		if (rc != 0) return rc;
		if (le64toh(layers[n_layers - 1].hdr.flags) & VDSK_FLAG_READONLY) {
			fprintf(stderr, "vdsk-dm: refusing snap-commit into read-only golden BASE\n");
			chain_free(layers, n_layers);
			return 6;
		}
		int bfd = open(base_path, O_RDWR);
		if (bfd < 0) { perror(base_path); chain_free(layers, n_layers); return 1; }
		uint64_t vsize = le64toh(layers[0].hdr.virtual_size);
		uint64_t poff = le64toh(layers[n_layers - 1].hdr.payload_offset);
		layers[n_layers - 1].hdr.flags = htole64(le64toh(layers[n_layers - 1].hdr.flags) | VDSK_FLAG_DIRTY);
		layers[n_layers - 1].hdr.generation = htole64(le64toh(layers[n_layers - 1].hdr.generation) + 1);
		if (hdr_flush(bfd, &layers[n_layers - 1].hdr, 0) < 0) { close(bfd); chain_free(layers, n_layers); return 1; }
		lseek(bfd, (off_t)poff, SEEK_SET);
		uint8_t buf[65536];
		uint64_t done = 0;
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			chain_read_slice(layers, n_layers, done, buf, chunk);
			if (write_full(bfd, buf, chunk) < 0) {
				close(bfd); chain_free(layers, n_layers); return 1;
			}
			done += chunk;
		}
		fdatasync(bfd);
		layers[n_layers - 1].hdr.flags = htole64(le64toh(layers[n_layers - 1].hdr.flags) & ~VDSK_FLAG_DIRTY);
		if (hdr_flush(bfd, &layers[n_layers - 1].hdr, 0) < 0) { close(bfd); chain_free(layers, n_layers); return 1; }
		close(bfd);
		chain_free(layers, n_layers);
		printf("Committed %d-layer snapshot chain into %s (gen=%llu)\n",
		       n_layers, base_path,
		       (unsigned long long)le64toh(layers[n_layers - 1].hdr.generation));
		return 0;
	}

	if (strcmp(argv[1], "leaf-attach") == 0 && argc >= 5) {
		const char *dm_name = argv[2];
		int n_layers = argc - 3;
		struct vdsk_chain_layer layers[VDSK_MAX_CHAIN_DEPTH];
		int rc = chain_load((const char *const *)&argv[3], n_layers, 0, layers);
		if (rc != 0) return rc;
		if (le32toh(layers[0].hdr.image_type) != VDSK_TYPE_DELTA) {
			fprintf(stderr, "vdsk-dm: leaf-attach requires a DELTA leaf; use dm-create for BASE\n");
			chain_free(layers, n_layers);
			return 1;
		}
		char raw_path[256];
		snprintf(raw_path, sizeof(raw_path), "/tmp/.vdsk_leaf_%s.raw", dm_name);
		int out_fd = open(raw_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (out_fd < 0) { perror(raw_path); chain_free(layers, n_layers); return 1; }
		uint64_t vsize = le64toh(layers[0].hdr.virtual_size);
		uint64_t done = 0;
		uint8_t buf[65536];
		while (done < vsize) {
			size_t chunk = (vsize - done) > sizeof(buf) ? sizeof(buf) : (size_t)(vsize - done);
			chain_read_slice(layers, n_layers, done, buf, chunk);
			if (write_full(out_fd, buf, chunk) < 0) {
				close(out_fd); chain_free(layers, n_layers); return 1;
			}
			done += chunk;
		}
		fdatasync(out_fd);
		close(out_fd);
		chain_free(layers, n_layers);

		char loop_cmd[320];
		snprintf(loop_cmd, sizeof(loop_cmd), "losetup --find --show %s", raw_path);
		FILE *fp = popen(loop_cmd, "r");
		if (!fp) { perror("popen losetup"); return 1; }
		char loop_dev[128] = {0};
		if (!fgets(loop_dev, sizeof(loop_dev), fp)) { pclose(fp); return 1; }
		pclose(fp);
		loop_dev[strcspn(loop_dev, "\r\n")] = 0;
		char sec_str[32];
		snprintf(sec_str, sizeof(sec_str), "%llu", (unsigned long long)(vsize / 512ULL));
		char *dm_cmd[] = { argv[0], "dm-create", (char *)dm_name, loop_dev, sec_str, "0", NULL };
		rc = run_cmd(dm_cmd);
		if (rc == 0)
			printf("Attached Mode 1 leaf chain (%d layers) -> /dev/mapper/%s (backing=%s)\n",
			       n_layers, dm_name, loop_dev);
		return rc;
	}

	if (strcmp(argv[1], "leaf-detach") == 0 && argc == 3) {
		const char *dm_name = argv[2];
		char raw_path[256];
		snprintf(raw_path, sizeof(raw_path), "/tmp/.vdsk_leaf_%s.raw", dm_name);
		char *rm_cmd[] = { argv[0], "dm-remove", (char *)dm_name, NULL };
		int rc = run_cmd(rm_cmd);
		char det_cmd[320];
		snprintf(det_cmd, sizeof(det_cmd), "losetup -j %s | cut -d: -f1 | xargs -r losetup -d", raw_path);
		(void)system(det_cmd);
		unlink(raw_path);
		return rc;
	}

	if (strcmp(argv[1], "compact") == 0 && (argc == 3 || argc == 4 || argc == 5)) {
		int force = (argc >= 4 && strcmp(argv[argc - 1], "--force") == 0);
		int in_place = (argc == 3 || (argc == 4 && force));
		char tmp_out[512];
		const char *out_path = in_place ? tmp_out : argv[3];
		struct vdsk_header_v1 hdr;
		struct stat st;
		int in_fd, out_fd;
		uint64_t poff, copy_len;
		uint8_t buf[65536];

		if (load_hdr(argv[2], &hdr) < 0) {
			perror(argv[2]);
			return 1;
		}
		if (in_place) {
			if (le32toh(hdr.image_type) != VDSK_TYPE_BASE) {
				fprintf(stderr, "vdsk-dm: in-place compact requires VDSK_TYPE_BASE\n");
				return 1;
			}
			if (le64toh(hdr.flags) & VDSK_FLAG_READONLY) {
				fprintf(stderr, "vdsk-dm: refusing in-place compact on READONLY golden BASE\n");
				return 6;
			}
			if (le64toh(hdr.flags) & VDSK_FLAG_DIRTY) {
				fprintf(stderr, "vdsk-dm: refusing in-place compact on DIRTY BASE\n");
				return 5;
			}
			char lchk[512];
			snprintf(lchk, sizeof(lchk), "losetup -j '%s' 2>/dev/null", argv[2]);
			FILE *lfp = popen(lchk, "r");
			if (lfp) {
				char lbuf[64] = {0};
				if (fgets(lbuf, sizeof(lbuf), lfp) && lbuf[0] != '\0') {
					pclose(lfp);
					fprintf(stderr, "vdsk-dm: %s has active loop mapping; detach first\n", argv[2]);
					return 1;
				}
				pclose(lfp);
			}
			snprintf(tmp_out, sizeof(tmp_out), "%s.compact.tmp", argv[2]);
		}
		in_fd = open(argv[2], O_RDONLY);
		if (in_fd < 0 || fstat(in_fd, &st) < 0) {
			if (in_fd >= 0) close(in_fd);
			return 1;
		}
		if (in_place && st.st_nlink > 1 && !force) {
			fprintf(stderr, "vdsk-dm: %s has %lu hardlinks; refusing in-place compact (use --force to break links)\n",
				argv[2], (unsigned long)st.st_nlink);
			close(in_fd);
			return 1;
		}
		if (in_place && flock(in_fd, LOCK_EX | LOCK_NB) < 0) {
			perror("flock");
			close(in_fd);
			return 1;
		}
		if (in_place)
			unlink(out_path);
		poff = le64toh(hdr.payload_offset);
		copy_len = ((uint64_t)st.st_size > poff) ? ((uint64_t)st.st_size - poff) : 0;
		out_fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL | (in_place ? O_NOFOLLOW : 0), 0644);
		if (out_fd < 0) {
			close(in_fd);
			perror(out_path);
			return 1;
		}
		hdr.flags = htole64(le64toh(hdr.flags) | VDSK_FLAG_PACKED);
		if (hdr_flush(out_fd, &hdr, 1) < 0 ||
		    ftruncate(out_fd, (off_t)poff) < 0 ||
		    lseek(in_fd, (off_t)poff, SEEK_SET) < 0 ||
		    lseek(out_fd, (off_t)poff, SEEK_SET) < 0) {
			close(in_fd);
			close(out_fd);
			if (in_place) unlink(out_path);
			return 1;
		}
		while (copy_len > 0) {
			size_t chunk = copy_len > sizeof(buf) ? sizeof(buf) : (size_t)copy_len;
			if (read_full(in_fd, buf, chunk) < 0 || write_full(out_fd, buf, chunk) < 0) {
				close(in_fd);
				close(out_fd);
				if (in_place) unlink(out_path);
				return 1;
			}
			copy_len -= chunk;
		}
		if (hdr_flush(out_fd, &hdr, 0) < 0) {
			close(in_fd);
			close(out_fd);
			if (in_place) unlink(out_path);
			return 1;
		}
		if (in_place) {
			if (fchown(out_fd, st.st_uid, st.st_gid) < 0) {
				if (errno == EPERM) {
					fprintf(stderr, "vdsk-dm: warning: fchown skipped (EPERM)\n");
				} else {
					perror("fchown");
					close(in_fd);
					close(out_fd);
					unlink(out_path);
					return 1;
				}
			}
			if (fchmod(out_fd, st.st_mode & 07777) < 0) {
				perror("fchmod");
				close(in_fd);
				close(out_fd);
				unlink(out_path);
				return 1;
			}
		}
		close(in_fd);
		close(out_fd);
		if (in_place && rename(out_path, argv[2]) < 0) {
			perror("rename");
			unlink(out_path);
			return 1;
		}
		printf("Compacted %s -> %s\n", argv[2], in_place ? argv[2] : out_path);
		return 0;
	}

	if (strcmp(argv[1], "info") == 0 && argc == 3) {
		struct vdsk_header_v1 hdr;
		if (load_hdr(argv[2], &hdr) < 0) {
			fprintf(stderr, "Invalid VDSK v1 header: %s\n", argv[2]);
			return 1;
		}
		if (le64toh(hdr.flags) & VDSK_FLAG_DIRTY)
			printf("WARNING: dirty=1\n");
		printf("version=%u header_size=%u payload_offset=%llu virtual_size=%llu sector_size=%u flags=0x%llx gen=%llu crc32c=0x%08x\n",
		       le32toh(hdr.version), le32toh(hdr.header_size),
		       (unsigned long long)le64toh(hdr.payload_offset),
		       (unsigned long long)le64toh(hdr.virtual_size),
		       le32toh(hdr.sector_size),
		       (unsigned long long)le64toh(hdr.flags),
		       (unsigned long long)le64toh(hdr.generation),
		       le32toh(hdr.header_crc32c));
		return 0;
	}

	if (strcmp(argv[1], "dm-create") == 0 && (argc == 5 || argc == 6)) {
		uint64_t sectors = parse_u64(argv[4], "sectors");
		uint64_t off_sec = 0;
		char table[512];

		if (argc == 6) {
			off_sec = parse_u64(argv[5], "offset_sectors");
		} else {
			struct vdsk_header_v1 hdr;
			if (load_hdr(argv[3], &hdr) == 0) {
				uint64_t poff = le64toh(hdr.payload_offset);
				uint32_t ssz = le32toh(hdr.sector_size) ? le32toh(hdr.sector_size) : 512;
				off_sec = poff / ssz;
			} else {
				off_sec = VDSK_DEFAULT_ALIGN / 512ULL;
			}
		}
		if (sectors == 0) {
			fprintf(stderr, "vdsk-dm: sectors must be > 0\n");
			return 1;
		}
		if (off_sec > UINT64_MAX - sectors) {
			fprintf(stderr, "vdsk-dm: sector range overflow\n");
			return 1;
		}
		int bfd = open(argv[3], O_RDONLY);
		if (bfd >= 0) {
			struct stat bst;
			uint64_t dev_bytes = 0;
			if (fstat(bfd, &bst) == 0) {
				if (S_ISBLK(bst.st_mode)) {
					if (ioctl(bfd, BLKGETSIZE64, &dev_bytes) != 0)
						dev_bytes = 0;
				} else if (S_ISREG(bst.st_mode)) {
					dev_bytes = (uint64_t)bst.st_size;
				}
			}
			close(bfd);
			if (dev_bytes > 0) {
				uint64_t dev_sec = dev_bytes / 512ULL;
				uint64_t need_sec = off_sec + sectors;
				if (dev_sec < need_sec) {
					fprintf(stderr,
						"vdsk-dm: backing '%s' too small: %llu sectors < required %llu (offset=%llu + len=%llu)\n",
						argv[3], (unsigned long long)dev_sec,
						(unsigned long long)need_sec,
						(unsigned long long)off_sec,
						(unsigned long long)sectors);
					return 1;
				}
			}
		}
		snprintf(table, sizeof(table), "0 %llu linear %s %llu",
			 (unsigned long long)sectors, argv[3], (unsigned long long)off_sec);
		char *cmd[] = { "dmsetup", "create", argv[2], "--table", table, NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "dm-remove") == 0 && argc == 3) {
		char *cmd[] = { "dmsetup", "remove", argv[2], NULL };
		return run_cmd(cmd);
	}

	usage(argv[0]);
	return 1;
}
