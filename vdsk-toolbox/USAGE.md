# `vdsk-toolbox` Usage Guide

## 1. Create a Fresh `.vdsk` Image

```bash
./target/release/vdsk-toolbox create disk.vdsk 67108864
./target/release/vdsk-toolbox info disk.vdsk
```

## 2. Import from Raw & Export to Raw

```bash
./target/release/vdsk-toolbox import-from-raw alpine.raw alpine.vdsk
./target/release/vdsk-toolbox export-to-raw alpine.vdsk alpine_out.raw
```

## 3. Compact (`du == ls`)

```bash
./target/release/vdsk-toolbox compact alpine.vdsk
./target/release/vdsk-toolbox info alpine.vdsk   # flags=0x31 (VDSK_FLAG_PACKED)
```

## 4. Mode 1 — Golden Image & Leaf Chain

```bash
./target/release/vdsk-toolbox seal-golden alpine.vdsk
./target/release/vdsk-toolbox create-delta alpine.vdsk leaf1.vdsk
./target/release/vdsk-toolbox verify-chain leaf1.vdsk alpine.vdsk
```

## 5. Mode 2 — Snapshot Creation

```bash
./target/release/vdsk-toolbox create work.vdsk 67108864
./target/release/vdsk-toolbox snap-create work.vdsk snap1.vdsk
```

## 6. Attach / Detach via `ublk`

```bash
sudo ./target/release/vdsk-toolbox ublk-attach work.vdsk --id 0
sudo ./target/release/vdsk-toolbox ublk-detach 0
```
