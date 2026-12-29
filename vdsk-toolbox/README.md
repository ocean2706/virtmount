# `vdsk-toolbox`

Unified Rust CLI for `VDSK v1` containers (zero external crates).

## Build & Test

```bash
make
make test
```

## Commands

- `create <image.vdsk> <size_bytes>`
- `import-from-raw <in.raw> <out.vdsk>` / `export-to-raw <image.vdsk> <out.raw>`
- `info <image.vdsk>`
- `compact <base.vdsk>` (`VDSK_FLAG_PACKED`, `du == ls`)
- `seal-golden <base.vdsk>` (`VDSK_FLAG_READONLY`, `0444`)
- `create-delta <parent.vdsk> <delta.vdsk> [--force]` / `verify-chain <leaf> <p1> [...]`
- `snap-create <base.vdsk> <snap.vdsk> [--force]`
- `dm-create <dm_name> <backing_dev> <sectors> [offset_sectors]` / `dm-remove <dm_name>`
- `ublk-attach <image> [--id N]` / `ublk-detach <dev_id>`
