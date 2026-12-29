/* SPDX-License-Identifier: MPL-2.0 */
/*
 * VDSK v1 - Virtual Disk Container Format Header
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Contributors grant patent rights solely for their own contributions;
 * this header grants no third-party patent rights.
 */

#ifndef VDSK_FORMAT_H
#define VDSK_FORMAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VDSK_MAGIC_STR          "VDSK0001"
#define VDSK_MAGIC_LEN          8U
#define VDSK_VERSION_1          1U
#define VDSK_HEADER_SIZE        4096U
#define VDSK_DEFAULT_ALIGN      (4U * 1024U * 1024U) /* 4 MiB */
#define VDSK_UUID_LEN           16U
#define VDSK_DIGEST_LEN         32U
#define VDSK_CRC_SPAN_BYTES     256U /* 0x000..0x0FF per spec */
#define VDSK_HEADER_RESERVED    (VDSK_HEADER_SIZE - 0x0A8U)

/* Image types */
enum vdsk_image_type {
    VDSK_TYPE_BASE  = 0U, /* Standalone raw-equivalent image */
    VDSK_TYPE_DELTA = 1U  /* Overlay/chain image with extent index */
};

/* Origin provenance hints (informational only) */
enum vdsk_origin_type {
    VDSK_ORIGIN_RAW   = 0U,
    VDSK_ORIGIN_LV    = 1U,
    VDSK_ORIGIN_RBD   = 2U,
    VDSK_ORIGIN_NBD   = 3U,
    VDSK_ORIGIN_CEPH  = 4U,
    VDSK_ORIGIN_OTHER = 5U
};

/* Checksum algorithm identifiers */
enum vdsk_checksum_algo {
    VDSK_CSUM_NONE    = 0U,
    VDSK_CSUM_CRC32C  = 1U,
    VDSK_CSUM_BLAKE3  = 2U
};

/* Extent index states (DELTA images only) */
enum vdsk_extent_state {
    VDSK_EXT_PARENT = 0U, /* Pass-through to parent image */
    VDSK_EXT_DATA   = 1U, /* Payload stored in this DELTA file */
    VDSK_EXT_ZERO   = 2U  /* Explicit discard / hole barrier */
};

/* Header flags bitmask (uint64_t, little-endian) */
enum vdsk_flags {
    VDSK_FLAG_THIN            = (1ULL << 0), /* Thin / logical-extent semantics */
    VDSK_FLAG_DIRTY           = (1ULL << 1), /* Set on write open; cleared on clean close */
    VDSK_FLAG_READONLY        = (1ULL << 2), /* Must be opened read-only */
    VDSK_FLAG_EXTENT_INDEX    = (1ULL << 3), /* Extent index table present & valid */
    VDSK_FLAG_ALIGNED_PAYLOAD = (1ULL << 4), /* payload_offset aligned to alloc_unit */
    VDSK_FLAG_PACKED          = (1ULL << 5)  /* BASE payload repacked contiguously (du == ls) */
};

#if defined(__GNUC__) || defined(__clang__)
#define VDSK_PACKED_STRUCT struct __attribute__((__packed__))
#elif defined(_MSC_VER)
#define VDSK_PACKED_STRUCT __pragma(pack(push, 1)) struct
#else
#error "Unsupported compiler for packed wire structures"
#endif

/* Primary Header (4096 bytes, little-endian on disk) */
VDSK_PACKED_STRUCT vdsk_header_v1 {
    uint8_t  magic[VDSK_MAGIC_LEN];          /* 0x000: "VDSK0001" */
    uint32_t version;                        /* 0x008: 1 */
    uint32_t header_size;                    /* 0x00C: 4096 */
    uint32_t image_type;                     /* 0x010: enum vdsk_image_type */
    uint32_t origin_type;                    /* 0x014: enum vdsk_origin_type */
    uint64_t payload_offset;                 /* 0x018: byte offset to payload (default 4 MiB) */
    uint64_t virtual_size;                   /* 0x020: logical disk size in bytes */
    uint32_t sector_size;                    /* 0x028: 512 or 4096 */
    uint32_t alloc_unit;                     /* 0x02C: alignment/extent unit (0 = FS block) */
    uint64_t flags;                          /* 0x030: enum vdsk_flags bitmask */
    uint8_t  image_uuid[VDSK_UUID_LEN];      /* 0x038: RFC 4122 UUID */
    uint8_t  parent_uuid[VDSK_UUID_LEN];     /* 0x048: 0 for BASE */
    uint8_t  parent_digest[VDSK_DIGEST_LEN]; /* 0x058: SHA-256 or BLAKE3 of parent header */
    uint64_t generation;                     /* 0x078: monotonic commit counter */
    uint64_t index_offset;                   /* 0x080: extent table offset (0 for BASE) */
    uint64_t index_entries;                  /* 0x088: extent table entry count (0 for BASE) */
    uint64_t created_ns;                     /* 0x090: UTC Unix timestamp (ns) */
    uint64_t modified_ns;                    /* 0x098: UTC Unix timestamp (ns) */
    uint32_t checksum_algo;                  /* 0x0A0: enum vdsk_checksum_algo */
    uint32_t header_crc32c;                  /* 0x0A4: CRC32C over 0x000..0x0FF (field zeroed) */
    uint8_t  reserved[VDSK_HEADER_RESERVED]; /* 0x0A8: zero-filled */
};

/* Extent Index Entry (32 bytes, DELTA images only, little-endian on disk) */
VDSK_PACKED_STRUCT vdsk_extent_entry_v1 {
    uint64_t virt_offset; /* 0x00: guest offset (multiple of alloc_unit) */
    uint64_t phys_offset; /* 0x08: file payload offset (0 for PARENT/ZERO) */
    uint64_t length;      /* 0x10: extent length (multiple of alloc_unit) */
    uint32_t state;       /* 0x18: enum vdsk_extent_state */
    uint32_t reserved;    /* 0x1C: zero-filled */
};

#if defined(_MSC_VER)
__pragma(pack(pop))
#endif
#undef VDSK_PACKED_STRUCT

/* Compile-time layout assertions (C11 / C++11+) */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct vdsk_header_v1) == VDSK_HEADER_SIZE,
               "vdsk_header_v1 must be exactly 4096 bytes");
_Static_assert(sizeof(struct vdsk_extent_entry_v1) == 32U,
               "vdsk_extent_entry_v1 must be exactly 32 bytes");
#elif defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(struct vdsk_header_v1) == VDSK_HEADER_SIZE,
              "vdsk_header_v1 must be exactly 4096 bytes");
static_assert(sizeof(struct vdsk_extent_entry_v1) == 32U,
              "vdsk_extent_entry_v1 must be exactly 32 bytes");
#endif

#ifdef __cplusplus
}
#endif

#endif /* VDSK_FORMAT_H */