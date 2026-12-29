// SPDX-License-Identifier: GPL-2.0
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vdloop_uapi.h"
#include "vdi_format.h"
#include "vhdx_format.h"
#include "vmdk_format.h"

static unsigned long long parse_u64(const char *s, const char *name)
{
	char *end = NULL;
	unsigned long long val;

	errno = 0;
	val = strtoull(s, &end, 0);
	if (errno || !end || *end != '\0') {
		fprintf(stderr, "Invalid %s: %s\n", name, s);
		exit(1);
	}
	return val;
}

#define VDLOSETUP_VERSION "0.4.2"

static enum vdloop_format detect_format(const char *path, const char *fmt_arg)
{
	if (fmt_arg) {
		if (strcmp(fmt_arg, "raw") == 0) return VDLOOP_FMT_RAW;
		if (strcmp(fmt_arg, "vdi") == 0) return VDLOOP_FMT_VDI;
		if (strcmp(fmt_arg, "qcow2") == 0) return VDLOOP_FMT_QCOW2;
		if (strcmp(fmt_arg, "vmdk") == 0) return VDLOOP_FMT_VMDK;
		if (strcmp(fmt_arg, "vhdx") == 0 || strcmp(fmt_arg, "vpc") == 0)
			return VDLOOP_FMT_VHDX;
		fprintf(stderr, "Unknown format: %s\n", fmt_arg);
		exit(1);
	}
	const char *ext = strrchr(path, '.');
	if (ext) {
		if (strcasecmp(ext, ".vdi") == 0) return VDLOOP_FMT_VDI;
		if (strcasecmp(ext, ".qcow2") == 0) return VDLOOP_FMT_QCOW2;
		if (strcasecmp(ext, ".vmdk") == 0) return VDLOOP_FMT_VMDK;
		if (strcasecmp(ext, ".vhdx") == 0 || strcasecmp(ext, ".vpc") == 0)
			return VDLOOP_FMT_VHDX;
	}
	return VDLOOP_FMT_RAW;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s [options] <vdloop_dev> <image>\n"
		"  %s -d <vdloop_dev>\n"
		"  %s -s <vdloop_dev>\n"
		"\n"
		"Options:\n"
		"  -a, --all                  list all used devices\n"
		"  -d, --detach <dev>         detach a vdloop device\n"
		"  -C, --compact <dev>        compact a vdloop image in-place\n"
		"  -f, --find                 find first unused device\n"
		"  -s, --status <dev>         show device status\n"
		"  -F, --format <fmt>         image format (raw|vdi|qcow2|vmdk|vhdx|vpc)\n"
		"  -o, --offset <num>         start at byte offset <num> into image\n"
		"      --sizelimit <num>      limit device to <num> bytes\n"
		"  -b, --sector-size <num>    logical sector size (512 or 4096)\n"
		"  -P, --partscan             enable partition scanning\n"
		"  -r, --read-only            set up a read-only device\n"
		"  -v, --verbose              verbose mode\n"
		"  -h, --help                 display this help\n"
		"  -V, --version              display version\n",
		prog, prog, prog);
}

int main(int argc, char **argv)
{
	int detach = 0, compact = 0, status = 0, ro = 0, find = 0, all = 0, partscan = 0, verbose = 0;
	unsigned long long offset = 0, sizelimit = 0;
	unsigned int sector_size = 512;
	const char *fmt_arg = NULL;

	static struct option long_opts[] = {
		{"all",         no_argument,       0, 'a'},
		{"detach",      no_argument,       0, 'd'},
		{"compact",     no_argument,       0, 'C'},
		{"find",        no_argument,       0, 'f'},
		{"status",      no_argument,       0, 's'},
		{"format",      required_argument, 0, 'F'},
		{"offset",      required_argument, 0, 'o'},
		{"sizelimit",   required_argument, 0, 1000},
		{"sector-size", required_argument, 0, 'b'},
		{"partscan",    no_argument,       0, 'P'},
		{"read-only",   no_argument,       0, 'r'},
		{"verbose",     no_argument,       0, 'v'},
		{"help",        no_argument,       0, 'h'},
		{"version",     no_argument,       0, 'V'},
		{0, 0, 0, 0}
	};

	int c;
	while ((c = getopt_long(argc, argv, "adCfsF:o:b:PrvhV", long_opts, NULL)) != -1) {
		switch (c) {
		case 'a': all = 1; break;
		case 'd': detach = 1; break;
		case 'C': compact = 1; break;
		case 'f': find = 1; break;
		case 's': status = 1; break;
		case 'F': fmt_arg = optarg; break;
		case 'o': offset = parse_u64(optarg, "offset"); break;
		case 1000: sizelimit = parse_u64(optarg, "sizelimit"); break;
		case 'b': {
			unsigned long long ss = parse_u64(optarg, "sector-size");
			if (ss != 512 && ss != 4096) {
				fprintf(stderr, "sector-size must be 512 or 4096\n");
				return 1;
			}
			sector_size = (unsigned int)ss;
			break;
		}
		case 'P': partscan = 1; break;
		case 'r': ro = 1; break;
		case 'v': verbose = 1; break;
		case 'V': printf("vdlosetup %s\n", VDLOSETUP_VERSION); return 0;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 1;
		}
	}

	if (find) {
		int ctl_fd = open("/dev/vdloop-control", O_RDWR);
		if (ctl_fd < 0) {
			perror("open /dev/vdloop-control");
			return 1;
		}
		int idx = ioctl(ctl_fd, VDLOOP_CTL_GET_FREE);
		close(ctl_fd);
		if (idx < 0) {
			perror("VDLOOP_CTL_GET_FREE");
			return 1;
		}
		printf("/dev/vdloop%d\n", idx);
		return 0;
	}

	if (all) {
		DIR *d = opendir("/sys/block");
		struct dirent *ent;

		if (!d) {
			perror("opendir /sys/block");
			return 1;
		}
		while ((ent = readdir(d)) != NULL) {
			char path[280];
			if (strncmp(ent->d_name, "vdloop", 6) != 0)
				continue;
			snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
			int fd = open(path, O_RDONLY);
			if (fd < 0)
				continue;
			struct vdloop_config cfg = {0};
			if (ioctl(fd, VDLOOP_GET_STATUS, &cfg) == 0 && cfg.version != 0) {
				printf("%s: format=%u flags=0x%x sector_size=%u offset=%llu size_limit=%llu\n",
				       path, cfg.format, cfg.flags, cfg.sector_size,
				       (unsigned long long)cfg.offset,
				       (unsigned long long)cfg.size_limit);
			}
			close(fd);
		}
		closedir(d);
		return 0;
	}

	if (optind >= argc) {
		usage(argv[0]);
		return 1;
	}

	const char *dev_path = argv[optind++];
	int dev_fd = open(dev_path, status ? O_RDONLY : O_RDWR);
	if (dev_fd < 0) {
		perror("open device");
		return 1;
	}

	if (detach) {
		if (ioctl(dev_fd, VDLOOP_CLR_FD) < 0) {
			perror("VDLOOP_CLR_FD");
			close(dev_fd);
			return 1;
		}
		if (verbose)
			printf("Detached %s\n", dev_path);
		close(dev_fd);
		return 0;
	}

	if (compact) {
		if (ioctl(dev_fd, VDLOOP_COMPACT) < 0) {
			perror("VDLOOP_COMPACT");
			close(dev_fd);
			return 1;
		}
		if (verbose)
			printf("Compacted %s\n", dev_path);
		close(dev_fd);
		return 0;
	}

	if (status) {
		struct vdloop_config cfg = {0};
		if (ioctl(dev_fd, VDLOOP_GET_STATUS, &cfg) < 0) {
			perror("VDLOOP_GET_STATUS");
			close(dev_fd);
			return 1;
		}
		printf("version=%u format=%u flags=0x%x sector_size=%u offset=%llu size_limit=%llu\n",
		       cfg.version, cfg.format, cfg.flags, cfg.sector_size,
		       (unsigned long long)cfg.offset, (unsigned long long)cfg.size_limit);
		close(dev_fd);
		return 0;
	}

	if (optind >= argc) {
		usage(argv[0]);
		close(dev_fd);
		return 1;
	}

	const char *img_path = argv[optind];
	int img_fd = open(img_path, ro ? O_RDONLY : O_RDWR);
	if (img_fd < 0) {
		perror("open image");
		close(dev_fd);
		return 1;
	}

	struct vdloop_config cfg = {
		.version = VDLOOP_UAPI_VERSION,
		.format = detect_format(img_path, fmt_arg),
		.flags = (ro ? 1U : 0U) | (partscan ? 2U : 0U),
		.sector_size = sector_size,
		.offset = offset,
		.size_limit = sizelimit,
		.fd = img_fd,
	};

	if (ioctl(dev_fd, VDLOOP_SET_FD, &cfg) < 0) {
		perror("VDLOOP_SET_FD");
		close(img_fd);
		close(dev_fd);
		return 1;
	}

	if (verbose)
		printf("Attached %s -> %s (format=%u)\n", img_path, dev_path, cfg.format);

	close(img_fd);
	close(dev_fd);
	return 0;
}
