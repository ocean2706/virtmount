// SPDX-License-Identifier: GPL-2.0
/*
 * vdsnapshot.c - Snapshot management tool for vdloop images
 * Supports VMDK backing chains (qemu-img -b) and host CoW (--reflink=auto)
 * snapshots for VDI, VHDX, and VHD/VPC.
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define VDSNAPSHOT_VERSION "0.4.2"

static const char *detect_fmt(const char *path)
{
	const char *ext = strrchr(path, '.');

	if (!ext)
		return NULL;
	if (strcasecmp(ext, ".vdi") == 0)
		return "vdi";
	if (strcasecmp(ext, ".vmdk") == 0)
		return "vmdk";
	if (strcasecmp(ext, ".vhdx") == 0)
		return "vhdx";
	if (strcasecmp(ext, ".vhd") == 0 || strcasecmp(ext, ".vpc") == 0)
		return "vpc";
	return NULL;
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
		"  %s create <base_image> <snapshot_image>\n"
		"  %s info   <image>\n"
		"  %s commit <snapshot_image>   (vmdk only)\n"
		"  %s check  <image>\n"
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
		printf("vdsnapshot %s\n", VDSNAPSHOT_VERSION);
		return 0;
	}

	if (strcmp(argv[1], "create") == 0) {
		const char *base_fmt, *snap_fmt;
		char base_abs[PATH_MAX];

		if (argc != 4) {
			usage(argv[0]);
			return 1;
		}
		if (access(argv[2], R_OK) != 0) {
			perror(argv[2]);
			return 1;
		}
		if (access(argv[3], F_OK) == 0) {
			fprintf(stderr, "vdsnapshot: target already exists: %s\n", argv[3]);
			return 1;
		}
		if (!realpath(argv[2], base_abs)) {
			perror("realpath");
			return 1;
		}
		base_fmt = detect_fmt(base_abs);
		snap_fmt = detect_fmt(argv[3]);
		if (!base_fmt || !snap_fmt || strcmp(base_fmt, snap_fmt) != 0) {
			fprintf(stderr, "vdsnapshot: base and snapshot must have matching supported extensions (.vdi, .vmdk, .vhdx, .vhd, .vpc)\n");
			return 1;
		}
		if (strcmp(base_fmt, "vmdk") == 0) {
			char *cmd[] = {
				"qemu-img", "create", "-f", "vmdk",
				"-b", base_abs, "-F", "vmdk", argv[3], NULL
			};
			return run_cmd(cmd);
		} else {
			char *cmd[] = { "cp", "--reflink=auto", base_abs, argv[3], NULL };
			return run_cmd(cmd);
		}
	}

	if (strcmp(argv[1], "info") == 0 && argc == 3) {
		char *cmd[] = { "qemu-img", "info", "--backing-chain", argv[2], NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "commit") == 0 && argc == 3) {
		const char *fmt = detect_fmt(argv[2]);
		if (!fmt || strcmp(fmt, "vmdk") != 0) {
			fprintf(stderr, "vdsnapshot: commit is only supported for .vmdk backing-chain snapshots\n");
			return 1;
		}
		char *cmd[] = { "qemu-img", "commit", "-f", "vmdk", argv[2], NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "check") == 0 && argc == 3) {
		char *cmd[] = { "qemu-img", "check", argv[2], NULL };
		return run_cmd(cmd);
	}

	usage(argv[0]);
	return 1;
}
