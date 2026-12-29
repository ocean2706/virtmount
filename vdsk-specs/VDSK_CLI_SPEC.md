<!-- SPDX-License-Identifier: CC0-1.0 -->
# vdloop — VDSK v1 CLI Specification (Draft)

* **License:** Reference implementation `MPL-2.0` (no third-party patent grant); spec `CC0-1.0`.
* **Target:** Offline inspection, migration, versioning, `discard`/`TRIM`, compaction, and chain flattening for `.vdsk` containers backed by `RAW`, `LV`, `RBD`, `NBD`, or `CephFS`.

---

## 1. Command Synopsis

```text
vdloop <subcommand> [global-options] [subcommand-options] <args>