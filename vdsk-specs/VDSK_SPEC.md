<!-- SPDX-License-Identifier: CC0-1.0 -->
# VDSK v1 — Virtual Disk Container Specification

* **Extension:** `.vdsk`
* **Byte Order:** Little-endian for all multi-byte integers
* **Code / Header License:** `MPL-2.0` (file-level weak copyleft; contributors grant patent rights only for their own contributions, with no third-party patent grant)
* **Specification License:** `CC0-1.0`
* **Scope:** Container layout, thin-disk reclamation policy, `du == ls` compaction invariants, and two-mode lifecycle (`vdsk-dm` / `vdloop`).

---

## 1. Two-Form Architecture

VDSK v1 separates standalone recovery/archive images from overlay/chain operations under a single `4 KiB` (`4096`-byte) primary header:

1. **`BASE` Form (`image_type = 0`, `VDSK_TYPE_BASE`):** Standalone image storing guest disk bytes starting at an aligned `payload_offset` (default `4 MiB` = `4194304` bytes).
   * Stripping bytes `[0 .. payload_offset)` via `dd` remains available as a last-resort recovery fallback to obtain a raw `.img`:
     ```bash
     dd if=disk.vdsk of=disk.img bs=4M skip=1
     ```
2. **`DELTA` Form (`image_type = 1`, `VDSK_TYPE_DELTA`):** Working/overlay image referencing a parent `BASE` or `DELTA` image via `parent_uuid` and `parent_digest` (SHA-256 of the parent header with `header_crc32c` zeroed). Includes an Extent Index Table supporting `PARENT` (`0`) pass-through, local `DATA` (`1`) allocation, and explicit `ZERO` (`2`) discard barriers.

---

## 2. Physical Layout

### `BASE` Image
```text
[ 0x000000 .. 0x000FFF ]  Primary Header (4 KiB)
[ 0x001000 .. pad_end  ]  Reserved / Alignment Padding (zero-filled)
[ payload_offset .. EOF]  Payload Region (aligned raw guest disk bytes)
```

### `DELTA` Image
```text
[ 0x000000 .. 0x000FFF ]  Primary Header (4 KiB, index_offset = 4096)
[ 0x001000 .. pad_end  ]  Extent Index Table (32-byte entries, up to payload_offset)
[ payload_offset .. EOF]  Local Allocated DATA Extents
```

---

## 3. `du == ls` Scope & Invariants

* **Apparent Size (`ls` / `virtual_size`) vs. Allocated Blocks (`du`):** `virtual_size` is the logical guest disk capacity; `du` reflects host filesystem blocks actually allocated to the `.vdsk` file.
* **Compacted `BASE` Only:** The `du == ls` invariant (payload packed contiguously up to the high-water mark with internal holes eliminated, marked by `VDSK_FLAG_PACKED = 0x20`) applies **only** to compacted `BASE` images produced by `vdsk-dm compact`.
* **Non-Compacted Forms:** `du == ls` is **not** a universal invariant for `DELTA` overlays, uncompacted/sparse `BASE` files, or temporary/staging exports.
* **Block-Layer Boundary:** `losetup` + `dm-linear` alone map a contiguous byte range starting at `payload_offset` (`8192` sectors); they cannot enforce `du == ls` or resolve `DELTA` extent chains.

---

## 4. Thin-Disk Reclamation Policy (Discard vs. Trim/Optimize)

Linux/QEMU `BLKDISCARD` / `UNMAP` requests do not distinguish guest file-delete discards from optimizer/`fstrim` sweeps by opcode. Classification is therefore **policy-driven** by range size, contiguity, or explicit invocation:

1. **Small / Scattered Discards (typical file deletes):**
   * Do **not** autoshrink or rewrite file tails/headers on every request.
   * Record unallocated or zeroed ranges in `DELTA` extent metadata (`VDSK_EXT_ZERO` barriers) to avoid metadata/tail churn.
2. **Large / Contiguous Trim or Explicit `compact`:**
   * Coalesce freed extents, repack payload contiguously up to the high-water mark, truncate the `BASE` target, and set `VDSK_FLAG_PACKED` (`du == ls`).
   * **Safety Gates:** Enforce `alloc_unit` / `sector_size` alignment, set `VDSK_FLAG_DIRTY` (`0x2`) before mutating, `fdatasync()` payload before header, and clear `VDSK_FLAG_DIRTY` only after both `fdatasync()` calls succeed.

---

## 5. Two-Mode Lifecycle & Guards

### Mode 1 — Golden -> Leaf Chain (No Live Snapshots on Leaf)
* **Seal Golden:** `vdsk-dm seal-golden <base.vdsk>` verifies `VDSK_TYPE_BASE` and `!VDSK_FLAG_DIRTY`, sets `VDSK_FLAG_READONLY` (`0x4`), bumps `generation`, recomputes `header_crc32c`, `fdatasync()`s, and `chmod 0444`s the file.
* **Leaf Chains:** `create-delta <parent.vdsk> <delta.vdsk>` creates `DELTA` (`image_type = 1`) chains (`golden -> leaf1 -> leaf2`) with `parent_uuid` and `parent_digest` verification.
* **Leaf Boot:** `leaf-attach <dm_name> <leaf.vdsk> <parent1.vdsk> [...]` validates the chain and exposes `/dev/mapper/<dm_name>`.
* **Restriction:** Live snapshot/revert/commit operations (`snap-create`, `snap-revert`, `snap-commit`) are **disallowed** on `DELTA` leaf-chain images and on `VDSK_FLAG_READONLY` golden bases (exit `6`). Materialize a standalone `BASE` via `flatten-chain` or `export` instead.

### Mode 2 — Live Snapshot Session + Commit
* **Working `BASE`:** A writable `VDSK_TYPE_BASE` image (`!(flags & VDSK_FLAG_READONLY)`).
* **Snapshot / Revert / Commit:**
  * `snap-create <base.vdsk> <snap.vdsk>`: Creates a `DELTA` snapshot linked to `<base.vdsk>` (rejects `DIRTY` base with exit `5` unless `--force`).
  * `snap-revert <snap.vdsk> <base.vdsk>`: Restores `<base.vdsk>` payload from `<snap.vdsk>`, setting `VDSK_FLAG_DIRTY` during the write and bumping `generation`.
  * `snap-commit <leaf_snap.vdsk> [<parent1.vdsk> ...] <base.vdsk>`: Merges the resolved snapshot chain into `<base.vdsk>` while preserving `<base.vdsk>`'s `image_uuid`, bumping `generation`, and clearing `VDSK_FLAG_DIRTY` after `fdatasync()`.
* **Stale-Snapshot & Quiesce Guards:** Because `snap-revert` bumps `base.generation`, any pre-revert snapshot fails `parent_digest` verification on `snap-commit` (exit `4`). Live Mode 2 operations against a running QEMU guest require guest/QMP filesystem quiesce (`fsfreeze`) before host-side `BASE` mutation.

---

## 6. Staging, Cleanup, & `export` Behavior

* **`export`:**
  * `export <base.vdsk> <out.raw>` streams `virtual_size` bytes from `payload_offset` (zero-padding past EOF).
  * `export <leaf.vdsk> <parent1.vdsk> [...] <out.raw>` resolves `DATA`, `ZERO`, and `PARENT` extents across the full chain. Single-arg `export` on a `DELTA` image exits `1`.
* **Staging & Loop Cleanup:** `leaf-attach` currently materializes a resolved scratch file (`/tmp/.vdsk_leaf_<dm_name>.raw`) backed by `losetup` + `dm-linear`; guest writes stay in that scratch file until explicitly captured, and `leaf-detach <dm_name>` must be run to remove the DM target, detach `/dev/loop*`, and unlink the scratch file.

```

### `DELTA` Image
```text
[ 0x000000 .. 0x000FFF ]  Primary Header (4 KiB, index_offset = 4096)
[ 0x001000 .. pad_end  ]  Extent Index Table (32-byte entries, up to payload_offset)
[ payload_offset .. EOF]  Local Allocated DATA Extents
```

---

## 3. `du == ls` Scope & Invariants

* **Apparent Size (`ls` / `virtual_size`) vs. Allocated Blocks (`du`):** `virtual_size` is the logical guest disk capacity; `du` reflects host filesystem blocks actually allocated to the `.vdsk` file.
* **Compacted `BASE` Only:** The `du == ls` invariant (payload packed contiguously up to the high-water mark with internal holes eliminated, marked by `VDSK_FLAG_PACKED = 0x20`) applies **only** to compacted `BASE` images produced by `vdsk-dm compact`.
* **Non-Compacted Forms:** `du == ls` is **not** a universal invariant for `DELTA` overlays, uncompacted/sparse `BASE` files, or temporary/staging exports.
* **Block-Layer Boundary:** `losetup` + `dm-linear` alone map a contiguous byte range starting at `payload_offset` (`8192` sectors); they cannot enforce `du == ls` or resolve `DELTA` extent chains.

---

## 4. Thin-Disk Reclamation Policy (Discard vs. Trim/Optimize)

Linux/QEMU `BLKDISCARD` / `UNMAP` requests do not distinguish guest file-delete discards from optimizer/`fstrim` sweeps by opcode. Classification is therefore **policy-driven** by range size, contiguity, or explicit invocation:

1. **Small / Scattered Discards (typical file deletes):**
   * Do **not** autoshrink or rewrite file tails/headers on every request.
   * Record unallocated or zeroed ranges in `DELTA` extent metadata (`VDSK_EXT_ZERO` barriers) to avoid metadata/tail churn.
2. **Large / Contiguous Trim or Explicit `compact`:**
   * Coalesce freed extents, repack payload contiguously up to the high-water mark, truncate the `BASE` target, and set `VDSK_FLAG_PACKED` (`du == ls`).
   * **Safety Gates:** Enforce `alloc_unit` / `sector_size` alignment, set `VDSK_FLAG_DIRTY` (`0x2`) before mutating, `fdatasync()` payload before header, and clear `VDSK_FLAG_DIRTY` only after both `fdatasync()` calls succeed.

---

## 5. Two-Mode Lifecycle & Guards

### Mode 1 — Golden -> Leaf Chain (No Live Snapshots on Leaf)
* **Seal Golden:** `vdsk-dm seal-golden <base.vdsk>` verifies `VDSK_TYPE_BASE` and `!VDSK_FLAG_DIRTY`, sets `VDSK_FLAG_READONLY` (`0x4`), bumps `generation`, recomputes `header_crc32c`, `fdatasync()`s, and `chmod 0444`s the file.
* **Leaf Chains:** `create-delta <parent.vdsk> <delta.vdsk>` creates `DELTA` (`image_type = 1`) chains (`golden -> leaf1 -> leaf2`) with `parent_uuid` and `parent_digest` verification.
* **Leaf Boot:** `leaf-attach <dm_name> <leaf.vdsk> <parent1.vdsk> [...]` validates the chain and exposes `/dev/mapper/<dm_name>`.
* **Restriction:** Live snapshot/revert/commit operations (`snap-create`, `snap-revert`, `snap-commit`) are **disallowed** on `DELTA` leaf-chain images and on `VDSK_FLAG_READONLY` golden bases (exit `6`). Materialize a standalone `BASE` via `flatten-chain` or `export` instead.

### Mode 2 — Live Snapshot Session + Commit
* **Working `BASE`:** A writable `VDSK_TYPE_BASE` image (`!(flags & VDSK_FLAG_READONLY)`).
* **Snapshot / Revert / Commit:**
  * `snap-create <base.vdsk> <snap.vdsk>`: Creates a `DELTA` snapshot linked to `<base.vdsk>` (rejects `DIRTY` base with exit `5` unless `--force`).
  * `snap-revert <snap.vdsk> <base.vdsk>`: Restores `<base.vdsk>` payload from `<snap.vdsk>`, setting `VDSK_FLAG_DIRTY` during the write and bumping `generation`.
  * `snap-commit <leaf_snap.vdsk> [<parent1.vdsk> ...] <base.vdsk>`: Merges the resolved snapshot chain into `<base.vdsk>` while preserving `<base.vdsk>`'s `image_uuid`, bumping `generation`, and clearing `VDSK_FLAG_DIRTY` after `fdatasync()`.
* **Stale-Snapshot & Quiesce Guards:** Because `snap-revert` bumps `base.generation`, any pre-revert snapshot fails `parent_digest` verification on `snap-commit` (exit `4`). Live Mode 2 operations against a running QEMU guest require guest/QMP filesystem quiesce (`fsfreeze`) before host-side `BASE` mutation.

---

## 6. Staging, Cleanup, & `export` Behavior

* **`export`:**
  * `export <base.vdsk> <out.raw>` streams `virtual_size` bytes from `payload_offset` (zero-padding past EOF).
  * `export <leaf.vdsk> <parent1.vdsk> [...] <out.raw>` resolves `DATA`, `ZERO`, and `PARENT` extents across the full chain. Single-arg `export` on a `DELTA` image exits `1`.
* **Staging & Loop Cleanup:** `leaf-attach` currently materializes a resolved scratch file (`/tmp/.vdsk_leaf_<dm_name>.raw`) backed by `losetup` + `dm-linear`; guest writes stay in that scratch file until explicitly captured, and `leaf-detach <dm_name>` must be run to remove the DM target, detach `/dev/loop*`, and unlink the scratch file.