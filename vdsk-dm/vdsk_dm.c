// SPDX-License-Identifier: MPL-2.0
/*
 * vdsk_dm.c - Userspace VDSK v1 & Device-Mapper (dmsetup) tool,
 * independent of vdloop.ko.
 */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vdsk_format.h"

#define VDSK_DM_VERSION "0.2.0"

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
		"  %s create    <image.vdsk> <size_bytes>\n"
		"  %s info      <image.vdsk>\n"
		"  %s dm-create <dm_name> <backing_dev> <sectors> [offset_sectors]\n"
		"  %s dm-remove <dm_name>\n"
		"  %s -V | --version\n",
		prog, prog, prog, prog, prog);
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
		int fd;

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
		hdr.header_crc32c = htole32(crc32c_sw(&hdr, VDSK_CRC_SPAN_BYTES));

		fd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0) {
			perror(argv[2]);
			return 1;
		}
		if (write_full(fd, &hdr, sizeof(hdr)) < 0 || ftruncate(fd, VDSK_DEFAULT_ALIGN) < 0 || fdatasync(fd) < 0) {
			perror("write/fdatasync");
			close(fd);
			return 1;
		}
		close(fd);
		printf("Created VDSK v1 %s (virtual_size=%llu payload_offset=%u)\n",
		       argv[2], (unsigned long long)vsize, VDSK_DEFAULT_ALIGN);
		return 0;
	}

	if (strcmp(argv[1], "info") == 0 && argc == 3) {
		struct vdsk_header_v1 hdr;
		uint32_t expected_crc, actual_crc;
		int fd = open(argv[2], O_RDONLY);

		if (fd < 0) {
			perror(argv[2]);
			return 1;
		}
		if (read_full(fd, &hdr, sizeof(hdr)) < 0) {
			perror("read");
			close(fd);
			return 1;
		}
		close(fd);
		if (memcmp(hdr.magic, VDSK_MAGIC_STR, VDSK_MAGIC_LEN) != 0 ||
		    le32toh(hdr.version) != VDSK_VERSION_1 ||
		    le32toh(hdr.header_size) != VDSK_HEADER_SIZE) {
			fprintf(stderr, "Invalid VDSK v1 header: %s\n", argv[2]);
			return 1;
		}
		expected_crc = le32toh(hdr.header_crc32c);
		hdr.header_crc32c = 0;
		actual_crc = crc32c_sw(&hdr, VDSK_CRC_SPAN_BYTES);
		if (expected_crc != actual_crc) {
			fprintf(stderr, "VDSK header CRC32C mismatch (expected 0x%08x, got 0x%08x)\n",
				expected_crc, actual_crc);
			return 1;
		}
		printf("version=%u header_size=%u payload_offset=%llu virtual_size=%llu sector_size=%u flags=0x%llx crc32c=0x%08x\n",
		       le32toh(hdr.version), le32toh(hdr.header_size),
		       (unsigned long long)le64toh(hdr.payload_offset),
		       (unsigned long long)le64toh(hdr.virtual_size),
		       le32toh(hdr.sector_size),
		       (unsigned long long)le64toh(hdr.flags),
		       expected_crc);
		return 0;
	}

	if (strcmp(argv[1], "dm-create") == 0 && (argc == 5 || argc == 6)) {
		uint64_t sectors = parse_u64(argv[4], "sectors");
		uint64_t off_sec = (argc == 6) ? parse_u64(argv[5], "offset_sectors")
					       : (VDSK_DEFAULT_ALIGN / 512ULL);
		char table[512];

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
