<!-- SPDX-License-Identifier: CC0-1.0 -->
# VDSK v1 — Virtual Disk Container Specification

* **Extension:** `.vdsk`
* **Byte Order:** Little-endian for all multi-byte integers
* **Code / Header License:** `MPL-2.0` (file-level weak copyleft; contributors grant patent rights only for their own contributions, with no third-party patent grant)
* **Specification License:** `CC0-1.0`
* **Scope:** Offline inspection, migration, versioning, staging, `discard`/`TRIM`, and compaction via `vdloop`. Not intended for live hypervisor hot-path attach.

---

## 1. Two-Form Architecture

VDSK v1 separates standalone recovery/archive images from overlay/chain operations under a single 4 KiB header:

1. **`BASE` Form (`image_type = 0`):** Standalone image storing guest disk bytes starting at an aligned `payload_offset` (default `4 MiB`).
   * Managed primarily through `vdloop` (`import`, `export`, `compact`).
   * When compacted by `vdloop compact`, internal holes are eliminated and the payload is packed up to the high-water mark so allocated disk usage (`du`) matches apparent file size (`ls`).
   * Stripping bytes `[0 .. payload_offset)` via `dd` remains available as a last-resort recovery fallback to obtain a raw `.img`:
     ```bash
     dd if=disk.vdsk of=disk.img bs=4M skip=1
     ```
2. **`DELTA` Form (`image_type = 1`):** Working/overlay image referencing a parent `BASE` or `DELTA` image via `parent_uuid` and `parent_digest`. Includes an Extent Index Table supporting `PARENT` pass-through, local `DATA` allocation, and explicit `ZERO` (discard) barriers. Flattening/compacting a `DELTA` chain produces a new `BASE` image.

---

## 2. Physical Layout

### `BASE` Image
```text
[ 0x000000 .. 0x000FFF ]  Primary Header (4 KiB)
[ 0x001000 .. pad_end  ]  Reserved / Alignment Padding (zero-filled)
[ payload_offset .. EOF]  Payload Region (aligned raw guest disk bytes)