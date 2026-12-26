/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _VDLOOP_UAPI_H
#define _VDLOOP_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define VDLOOP_UAPI_VERSION 1
#define VDLOOP_MAX_PATH     4096

enum vdloop_format {
	VDLOOP_FMT_RAW   = 0,
	VDLOOP_FMT_VDI   = 1,
	VDLOOP_FMT_QCOW2 = 2,
	VDLOOP_FMT_VMDK  = 3,
	VDLOOP_FMT_VHDX  = 4,
};

struct vdloop_config {
	__u32 version;      /* Must be VDLOOP_UAPI_VERSION */
	__u32 format;       /* enum vdloop_format */
	__u32 flags;        /* Read-only, etc. */
	__u32 sector_size;  /* 512 or 4096 */
	__u64 offset;       /* Optional byte offset */
	__u64 size_limit;   /* 0 = full image */
	__s32 fd;           /* Backing image file descriptor */
	__s32 reserved;
};

#define VDLOOP_IOCTL_MAGIC  0xB7
#define VDLOOP_SET_FD       _IOW(VDLOOP_IOCTL_MAGIC, 0x00, struct vdloop_config)
#define VDLOOP_CLR_FD       _IO(VDLOOP_IOCTL_MAGIC, 0x01)
#define VDLOOP_GET_STATUS   _IOR(VDLOOP_IOCTL_MAGIC, 0x02, struct vdloop_config)
#define VDLOOP_COMPACT      _IO(VDLOOP_IOCTL_MAGIC, 0x03)

#define VDLOOP_CTL_ADD      _IO(VDLOOP_IOCTL_MAGIC, 0x80)
#define VDLOOP_CTL_REMOVE   _IO(VDLOOP_IOCTL_MAGIC, 0x81)
#define VDLOOP_CTL_GET_FREE _IO(VDLOOP_IOCTL_MAGIC, 0x82)

#endif /* _VDLOOP_UAPI_H */
