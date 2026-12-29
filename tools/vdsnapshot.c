// SPDX-License-Identifier: GPL-2.0
/*
 * vdsnapshot.c - Snapshot management tool for vdloop images
 * Supports VDI (.vdi), VMDK (.vmdk), and VHD/VHDX/VPC (.vhd, .vhdx, .vpc).
 */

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
	if (strcasecmp(ext, ".vhdx") == 0 ||
	    strcasecmp(ext, ".vhd") == 0 ||
	    strcasecmp(ext, ".vpc") == 0)
		return "vhdx";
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
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s create <base_image> <snapshot_image>\n"
		"  %s info   <image>\n"
		"  %s commit <snapshot_image>\n"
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
		const char *fmt;
		if (argc != 4) {
			usage(argv[0]);
			return 1;
		}
		fmt = detect_fmt(argv[2]);
		if (!fmt)
			fmt = detect_fmt(argv[3]);
		if (!fmt) {
			fprintf(stderr, "vdsnapshot: unsupported extension (use .vdi, .vmdk, .vhd, .vhdx, .vpc)\n");
			return 1;
		}
		char *cmd[] = {
			"qemu-img", "create", "-f", (char *)fmt,
			"-b", argv[2], "-F", (char *)fmt, argv[3], NULL
		};
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "info") == 0 && argc == 3) {
		char *cmd[] = { "qemu-img", "info", "--backing-chain", argv[2], NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "commit") == 0 && argc == 3) {
		char *cmd[] = { "qemu-img", "commit", argv[2], NULL };
		return run_cmd(cmd);
	}

	if (strcmp(argv[1], "check") == 0 && argc == 3) {
		char *cmd[] = { "qemu-img", "check", argv[2], NULL };
		return run_cmd(cmd);
	}

	usage(argv[0]);
	return 1;
}
