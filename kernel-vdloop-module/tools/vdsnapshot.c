// SPDX-License-Identifier: GPL-2.0
/*
 * vdsnapshot.c - Snapshot management tool for vdloop images
 *
 * TODO: Implement snapshot creation and management for:
 *   - VDI (.vdi)
 *   - VMDK (.vmdk)
 *   - VHD / VHDX / VPC (.vhd, .vhdx, .vpc - treated as one single format)
 */

#include <stdio.h>

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "vdsnapshot: not implemented yet (TODO)\n");
	return 1;
}
