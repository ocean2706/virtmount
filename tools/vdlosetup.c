// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vdloop_uapi.h"
#include "vdi_format.h"
#include "vhdx_format.h"
#include "vmdk_format.h"

static enum vdloop_format detect_format(const char *path, const char *fmt_arg)
{
	if (fmt_arg) {
		if (strcmp(fmt_arg, "raw") == 0) return VDLOOP_FMT_RAW;
		if (strcmp(fmt_arg, "vdi") == 0) return VDLOOP_FMT_VDI;
		if (strcmp(fmt_arg, "qcow2") == 0) return VDLOOP_FMT_QCOW2;
		if (strcmp(fmt_arg, "vmdk") == 0) return VDLOOP_FMT_VMDK;
		if (strcmp(fmt_arg, "vhdx") == 0) return VDLOOP_FMT_VHDX;
		fprintf(stderr, "Unknown format: %s\n", fmt_arg);
		exit(1);
	}
	const char *ext = strrchr(path, '.');
	if (ext) {
		if (strcasecmp(ext, ".vdi") == 0) return VDLOOP_FMT_VDI;
		if (strcasecmp(ext, ".qcow2") == 0) return VDLOOP_FMT_QCOW2;
		if (strcasecmp(ext, ".vmdk") == 0) return VDLOOP_FMT_VMDK;
		if (strcasecmp(ext, ".vhdx") == 0 || strcasecmp(ext, ".vpc") == 0) return VDLOOP_FMT_VHDX;
	}
	return VDLOOP_FMT_RAW;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s [-r] [--format raw|vdi|qcow2|vmdk|vhdx] <vdloop_dev> <image>\n"
		"  %s -d <vdloop_dev>\n"
		"  %s -s <vdloop_dev>\n",
		prog, prog, prog);
}

int main(int argc, char **argv)
{
	int detach = 0, status = 0, ro = 0;
	const char *fmt_arg = NULL;

	static struct option long_opts[] = {
		{"detach", no_argument, 0, 'd'},
		{"status", no_argument, 0, 's'},
		{"read-only", no_argument, 0, 'r'},
		{"format", required_argument, 0, 'f'},
		{"help", no_argument, 0, 'h'},
		{0, 0, 0, 0}
	};

	int c;
	while ((c = getopt_long(argc, argv, "dsrf:h", long_opts, NULL)) != -1) {
		switch (c) {
		case 'd': detach = 1; break;
		case 's': status = 1; break;
		case 'r': ro = 1; break;
		case 'f': fmt_arg = optarg; break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 1;
		}
	}

	if (optind >= argc) {
		usage(argv[0]);
		return 1;
	}

	const char *dev_path = argv[optind++];
	int dev_fd = open(dev_path, O_RDWR);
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
		printf("version=%u format=%u flags=0x%x sector_size=%u\n",
		       cfg.version, cfg.format, cfg.flags, cfg.sector_size);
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
		.flags = ro ? 1 : 0,
		.sector_size = 512,
		.fd = img_fd,
	};

	if (ioctl(dev_fd, VDLOOP_SET_FD, &cfg) < 0) {
		perror("VDLOOP_SET_FD");
		close(img_fd);
		close(dev_fd);
		return 1;
	}

	close(img_fd);
	close(dev_fd);
	return 0;
}
