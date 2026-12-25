# Resolved Issues

## 1. Intermittent Partition Table & Ext4 Metadata Corruption (Fixed)
- **Symptom:** After attaching a `.vdi` image, partitioning with `sgdisk`, and formatting `ext4`, re-attaching sometimes showed no partition table or `EXT4-fs error: ext4_init_orphan_info: orphan file block 1: bad magic`.
- **Root Cause:** `vdloop_handle_rq()` dispatched `blk-mq` requests onto a `WQ_UNBOUND` workqueue without holding `lo->lock`, allowing concurrent `vdi_write()` calls to race on `st->hdr.blocks_allocated` and `st->bmap`.
- **Fix:** Serialized `fmt_ops` I/O inside `vdloop_handle_rq()` with `mutex_lock(&lo->lock)` / `mutex_unlock(&lo->lock)`, and persisted `hdr.blocks_allocated` on every new block allocation.

## 2. Kernel Oops (`vfs_fsync(NULL)`) on `vdlosetup -d` (Fixed)
- **Symptom:** `vdlosetup -d /dev/vdloop0` was killed with `BUG: kernel NULL pointer dereference` in `vfs_fsync()`.
- **Root Cause:** `vdloop_clr_fd()` set `lo->backing_file = NULL` before calling `lo->fmt_ops->flush(lo)`.
- **Fix:** Drained `flush_workqueue(lo->wq)` first and called `vfs_fsync(filp, 0)` on the saved `filp` before `fput(filp)`.

## 3. Linux 7.3 Kernel API & Workqueue Warnings (Fixed)
- **`BLK_MQ_F_SHOULD_MERGE` undeclared:** Removed obsolete flag from `tag_set.flags`.
- **`alloc_workqueue` warning:** Added `WQ_UNBOUND` (`WQ_MEM_RECLAIM | WQ_UNBOUND`).
- **`add_disk()` `-EINVAL`:** Set `lo->disk->minors = 16` for partition support.
