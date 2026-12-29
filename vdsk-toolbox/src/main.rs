// SPDX-License-Identifier: MPL-2.0
//! vdsk-toolbox - Unified Rust CLI for VDSK v1 lifecycle, golden images,
//! snapshots, raw import/export, compaction, and ublk attach/detach.

use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::PermissionsExt;
use std::process::{self, Command};

const VERSION: &str = "0.9.5";
const VDSK_MAGIC: &[u8; 8] = b"VDSK0001";
const VDSK_HEADER_SIZE: usize = 4096;
const VDSK_DEFAULT_ALIGN: u64 = 4 * 1024 * 1024;
const VDSK_CRC_SPAN: usize = 256;

const VDSK_TYPE_BASE: u32 = 0;
const VDSK_TYPE_DELTA: u32 = 1;
const VDSK_MAX_CHAIN_DEPTH: usize = 64;
const VDSK_FLAG_THIN: u64 = 1 << 0;
const VDSK_FLAG_DIRTY: u64 = 1 << 1;
const VDSK_FLAG_READONLY: u64 = 1 << 2;
const VDSK_FLAG_EXTENT_INDEX: u64 = 1 << 3;
const VDSK_FLAG_ALIGNED_PAYLOAD: u64 = 1 << 4;
const VDSK_FLAG_PACKED: u64 = 1 << 5;

const VDSK_EXT_PARENT: u32 = 0;
const VDSK_EXT_DATA: u32 = 1;
const VDSK_EXT_ZERO: u32 = 2;

fn sha256(data: &[u8]) -> [u8; 32] {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ];
    let mut s: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let mut msg = data.to_vec();
    let bit_len = (data.len() as u64) * 8;
    msg.push(0x80);
    while (msg.len() % 64) != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());
    for chunk in msg.chunks_exact(64) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes(chunk[i * 4..i * 4 + 4].try_into().unwrap());
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = s;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = h.wrapping_add(s1).wrapping_add(ch).wrapping_add(K[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            h = g; g = f; f = e; e = d.wrapping_add(t1);
            d = c; c = b; b = a; a = t1.wrapping_add(t2);
        }
        s[0] = s[0].wrapping_add(a); s[1] = s[1].wrapping_add(b);
        s[2] = s[2].wrapping_add(c); s[3] = s[3].wrapping_add(d);
        s[4] = s[4].wrapping_add(e); s[5] = s[5].wrapping_add(f);
        s[6] = s[6].wrapping_add(g); s[7] = s[7].wrapping_add(h);
    }
    let mut out = [0u8; 32];
    for (i, v) in s.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&v.to_be_bytes());
    }
    out
}

fn hdr_digest(h: &[u8; VDSK_HEADER_SIZE]) -> [u8; 32] {
    let mut tmp = *h;
    put_u32_le(&mut tmp, 0xA4, 0);
    sha256(&tmp)
}

fn gen_uuid() -> [u8; 16] {
    let mut u = [0u8; 16];
    if let Ok(mut f) = File::open("/dev/urandom") {
        let _ = f.read_exact(&mut u);
    }
    u[6] = (u[6] & 0x0f) | 0x40;
    u[8] = (u[8] & 0x3f) | 0x80;
    u
}

fn cmd_create(path: &str, vsize: u64) -> io::Result<()> {
    if vsize == 0 {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "size must be > 0"));
    }
    let mut h = make_header(vsize);
    let uuid = gen_uuid();
    h[0x38..0x48].copy_from_slice(&uuid);
    update_crc(&mut h);
    let mut f = OpenOptions::new().write(true).create_new(true).open(path)?;
    f.write_all(&h)?;
    f.set_len(VDSK_DEFAULT_ALIGN)?;
    f.sync_data()?;
    println!("Created VDSK v1 {path} (virtual_size={vsize} payload_offset={VDSK_DEFAULT_ALIGN})");
    Ok(())
}

fn cmd_create_delta(parent_path: &str, delta_path: &str, force: bool) -> io::Result<()> {
    let ph = load_hdr(parent_path)?;
    let pflags = get_u64_le(&ph, 0x30);
    if (pflags & VDSK_FLAG_DIRTY) != 0 && !force {
        eprintln!("vdsk-toolbox: parent is DIRTY (use --force)");
        process::exit(5);
    }
    let vsize = get_u64_le(&ph, 0x20);
    let mut h = make_header(vsize);
    put_u32_le(&mut h, 0x10, VDSK_TYPE_DELTA);
    put_u64_le(&mut h, 0x30, VDSK_FLAG_THIN | VDSK_FLAG_EXTENT_INDEX | VDSK_FLAG_ALIGNED_PAYLOAD);
    let uuid = gen_uuid();
    h[0x38..0x48].copy_from_slice(&uuid);
    h[0x48..0x58].copy_from_slice(&ph[0x38..0x48]);
    let pdig = hdr_digest(&ph);
    h[0x58..0x78].copy_from_slice(&pdig);
    put_u64_le(&mut h, 0x80, VDSK_HEADER_SIZE as u64);
    update_crc(&mut h);
    let mut f = OpenOptions::new().write(true).create_new(true).open(delta_path)?;
    f.write_all(&h)?;
    f.set_len(VDSK_DEFAULT_ALIGN)?;
    f.sync_data()?;
    println!("Created DELTA VDSK {delta_path} (parent={parent_path})");
    Ok(())
}

fn cmd_verify_chain(paths: &[String]) -> io::Result<()> {
    if paths.len() < 2 || paths.len() > VDSK_MAX_CHAIN_DEPTH {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid chain length"));
    }
    let mut hdrs = Vec::with_capacity(paths.len());
    for p in paths {
        hdrs.push(load_hdr(p)?);
    }
    for i in 1..hdrs.len() {
        for j in 0..i {
            if hdrs[j][0x38..0x48] == hdrs[i][0x38..0x48] {
                eprintln!("vdsk-toolbox: cycle detected at hop {i}");
                process::exit(4);
            }
        }
        let pdig = hdr_digest(&hdrs[i]);
        if hdrs[i - 1][0x48..0x58] != hdrs[i][0x38..0x48] || hdrs[i - 1][0x58..0x78] != pdig {
            eprintln!("vdsk-toolbox: chain mismatch at hop {} -> {i}", i - 1);
            process::exit(4);
        }
    }
    println!("Chain verified ({} layers): OK", hdrs.len());
    Ok(())
}

fn cmd_snap_create(base_path: &str, snap_path: &str, force: bool) -> io::Result<()> {
    let bh = load_hdr(base_path)?;
    if get_u32_le(&bh, 0x10) != VDSK_TYPE_BASE || (get_u64_le(&bh, 0x30) & VDSK_FLAG_READONLY) != 0 {
        eprintln!("vdsk-toolbox: snap-create requires writable VDSK_TYPE_BASE");
        process::exit(6);
    }
    cmd_create_delta(base_path, snap_path, force)
}

fn cmd_dm_create(dm_name: &str, backing: &str, sectors: u64, off_sec: u64) -> ! {
    let table = format!("0 {sectors} linear {backing} {off_sec}");
    delegate_cmd("dmsetup", &["create".into(), dm_name.into(), "--table".into(), table])
}

fn cmd_dm_remove(dm_name: &str) -> ! {
    delegate_cmd("dmsetup", &["remove".into(), dm_name.into()])
}

fn crc32c(data: &[u8]) -> u32 {
    let mut crc: u32 = 0xFFFF_FFFF;
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            crc = (crc >> 1) ^ if (crc & 1) != 0 { 0x82F6_3B78 } else { 0 };
        }
    }
    !crc
}

fn put_u32_le(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}

fn put_u64_le(b: &mut [u8], off: usize, v: u64) {
    b[off..off + 8].copy_from_slice(&v.to_le_bytes());
}

fn get_u32_le(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}

fn get_u64_le(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(b[off..off + 8].try_into().unwrap())
}

fn make_header(vsize: u64) -> [u8; VDSK_HEADER_SIZE] {
    let mut h = [0u8; VDSK_HEADER_SIZE];
    h[0..8].copy_from_slice(VDSK_MAGIC);
    put_u32_le(&mut h, 0x08, 1);
    put_u32_le(&mut h, 0x0C, VDSK_HEADER_SIZE as u32);
    put_u32_le(&mut h, 0x10, VDSK_TYPE_BASE);
    put_u64_le(&mut h, 0x18, VDSK_DEFAULT_ALIGN);
    put_u64_le(&mut h, 0x20, vsize);
    put_u32_le(&mut h, 0x28, 512);
    put_u64_le(&mut h, 0x30, VDSK_FLAG_THIN | VDSK_FLAG_ALIGNED_PAYLOAD);
    put_u64_le(&mut h, 0x78, 1); /* generation */
    put_u32_le(&mut h, 0xA0, 1); /* CRC32C */
    update_crc(&mut h);
    h
}

fn update_crc(h: &mut [u8; VDSK_HEADER_SIZE]) {
    put_u32_le(h, 0xA4, 0);
    let c = crc32c(&h[0..VDSK_CRC_SPAN]);
    put_u32_le(h, 0xA4, c);
}

fn load_hdr(path: &str) -> io::Result<[u8; VDSK_HEADER_SIZE]> {
    let mut f = File::open(path)?;
    let mut h = [0u8; VDSK_HEADER_SIZE];
    f.read_exact(&mut h)?;
    if &h[0..8] != VDSK_MAGIC || get_u32_le(&h, 0x08) != 1 || get_u32_le(&h, 0x0C) != VDSK_HEADER_SIZE as u32 {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "invalid VDSK header"));
    }
    let stored = get_u32_le(&h, 0xA4);
    let mut tmp = [0u8; VDSK_CRC_SPAN];
    tmp.copy_from_slice(&h[0..VDSK_CRC_SPAN]);
    tmp[0xA4..0xA8].fill(0);
    if crc32c(&tmp) != stored {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "CRC32C mismatch"));
    }
    Ok(h)
}

fn cmd_import_from_raw(raw_path: &str, vdsk_path: &str) -> io::Result<()> {
    let mut in_f = File::open(raw_path)?;
    let vsize = in_f.metadata()?.len();
    let mut out_f = OpenOptions::new().write(true).create_new(true).open(vdsk_path)?;
    let h = make_header(vsize);
    out_f.write_all(&h)?;
    out_f.seek(SeekFrom::Start(VDSK_DEFAULT_ALIGN))?;
    io::copy(&mut in_f, &mut out_f)?;
    out_f.sync_data()?;
    println!("Imported {raw_path} -> {vdsk_path} ({vsize} bytes)");
    Ok(())
}

fn cmd_export_to_raw(vdsk_path: &str, raw_path: &str) -> io::Result<()> {
    let h = load_hdr(vdsk_path)?;
    let poff = get_u64_le(&h, 0x18);
    let vsize = get_u64_le(&h, 0x20);
    let mut in_f = File::open(vdsk_path)?;
    in_f.seek(SeekFrom::Start(poff))?;
    let mut out_f = OpenOptions::new().write(true).create_new(true).open(raw_path)?;
    let mut limited = in_f.take(vsize);
    io::copy(&mut limited, &mut out_f)?;
    out_f.sync_data()?;
    println!("Exported {vdsk_path} -> {raw_path} ({vsize} bytes)");
    Ok(())
}

fn cmd_info(path: &str) -> io::Result<()> {
    let h = load_hdr(path)?;
    let flags = get_u64_le(&h, 0x30);
    if (flags & VDSK_FLAG_DIRTY) != 0 {
        println!("WARNING: dirty=1");
    }
    println!(
        "version={} header_size={} payload_offset={} virtual_size={} sector_size={} flags=0x{:x} gen={} crc32c=0x{:08x}",
        get_u32_le(&h, 0x08),
        get_u32_le(&h, 0x0C),
        get_u64_le(&h, 0x18),
        get_u64_le(&h, 0x20),
        get_u32_le(&h, 0x28),
        flags,
        get_u64_le(&h, 0x78),
        get_u32_le(&h, 0xA4),
    );
    Ok(())
}

fn cmd_seal_golden(path: &str) -> io::Result<()> {
    let mut h = load_hdr(path)?;
    let flags = get_u64_le(&h, 0x30);
    if (flags & VDSK_FLAG_DIRTY) != 0 {
        return Err(io::Error::new(io::ErrorKind::Other, "refusing to seal DIRTY image"));
    }
    let next_gen = get_u64_le(&h, 0x78) + 1;
    put_u64_le(&mut h, 0x30, flags | VDSK_FLAG_READONLY);
    put_u64_le(&mut h, 0x78, next_gen);
    update_crc(&mut h);
    let mut f = OpenOptions::new().write(true).open(path)?;
    f.seek(SeekFrom::Start(0))?;
    f.write_all(&h)?;
    f.sync_data()?;
    let mut perms = f.metadata()?.permissions();
    perms.set_mode(0o444);
    fs::set_permissions(path, perms)?;
    println!("Sealed golden BASE {path}");
    Ok(())
}

fn cmd_compact(path: &str) -> io::Result<()> {
    let mut h = load_hdr(path)?;
    let flags = get_u64_le(&h, 0x30);
    if (flags & VDSK_FLAG_READONLY) != 0 || (flags & VDSK_FLAG_DIRTY) != 0 {
        return Err(io::Error::new(io::ErrorKind::Other, "cannot compact READONLY or DIRTY image"));
    }
    let poff = get_u64_le(&h, 0x18);
    let tmp = format!("{path}.compact.tmp");
    let mut in_f = File::open(path)?;
    let mut out_f = OpenOptions::new().write(true).create(true).truncate(true).open(&tmp)?;
    let next_gen = get_u64_le(&h, 0x78) + 1;
    put_u64_le(&mut h, 0x30, flags | VDSK_FLAG_PACKED);
    put_u64_le(&mut h, 0x78, next_gen);
    update_crc(&mut h);
    out_f.write_all(&h)?;
    in_f.seek(SeekFrom::Start(poff))?;
    out_f.seek(SeekFrom::Start(poff))?;
    io::copy(&mut in_f, &mut out_f)?;
    out_f.sync_data()?;
    fs::rename(&tmp, path)?;
    println!("Compacted {path}");
    Ok(())
}

fn resolve_vdublk_bin() -> String {
    if let Ok(exe) = env::current_exe() {
        if let Some(p) = exe.parent().and_then(|p| p.parent()).and_then(|p| p.parent()).and_then(|p| p.parent()) {
            let cand = p.join("vdublk-rust/target/release/vdublk-rust");
            if cand.exists() {
                return cand.to_string_lossy().into_owned();
            }
        }
    }
    "vdublk-rust".into()
}

fn delegate_cmd(bin: &str, args: &[String]) -> ! {
    let st = Command::new(bin).args(args).status().unwrap_or_else(|e| {
        eprintln!("vdsk-toolbox: failed to run {bin}: {e}");
        process::exit(1);
    });
    process::exit(st.code().unwrap_or(1));
}

fn usage(prog: &str) {
    eprintln!(
        "Usage: {prog} <command> [args]\n\
         Commands:\n  \
           create          <image.vdsk> <size_bytes>\n  \
           create-delta    <parent.vdsk> <delta.vdsk> [--force]\n  \
           verify-chain    <leaf.vdsk> <parent1.vdsk> [...]\n  \
           import-from-raw <in.raw> <out.vdsk>\n  \
           export-to-raw   <image.vdsk> <out.raw>\n  \
           info            <image.vdsk>\n  \
           seal-golden     <base.vdsk>\n  \
           compact         <base.vdsk>\n  \
           snap-create     <base.vdsk> <snap.vdsk> [--force]\n  \
           dm-create       <dm_name> <backing_dev> <sectors> [offset_sectors]\n  \
           dm-remove       <dm_name>\n  \
           ublk-attach     <image> [--id N]\n  \
           ublk-detach     <dev_id>\n  \
           -V | --version"
    );
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 || args[1] == "-h" || args[1] == "--help" {
        usage(&args[0]);
        process::exit(1);
    }
    if args[1] == "-V" || args[1] == "--version" {
        println!("vdsk-toolbox {VERSION}");
        return;
    }

    let res = match args[1].as_str() {
        "create" if args.len() == 4 => cmd_create(&args[2], args[3].parse().unwrap_or(0)),
        "create-delta" if args.len() == 4 || (args.len() == 5 && args[4] == "--force") => {
            cmd_create_delta(&args[2], &args[3], args.len() == 5)
        }
        "verify-chain" if args.len() >= 4 => cmd_verify_chain(&args[2..]),
        "import-from-raw" if args.len() == 4 => cmd_import_from_raw(&args[2], &args[3]),
        "export-to-raw" if args.len() == 4 => cmd_export_to_raw(&args[2], &args[3]),
        "info" if args.len() == 3 => cmd_info(&args[2]),
        "seal-golden" if args.len() == 3 => cmd_seal_golden(&args[2]),
        "compact" if args.len() == 3 => cmd_compact(&args[2]),
        "snap-create" if args.len() == 4 || (args.len() == 5 && args[4] == "--force") => {
            cmd_snap_create(&args[2], &args[3], args.len() == 5)
        }
        "dm-create" if args.len() == 5 || args.len() == 6 => {
            let sec: u64 = args[4].parse().unwrap_or(0);
            let off: u64 = if args.len() == 6 { args[5].parse().unwrap_or(8192) } else { 8192 };
            cmd_dm_create(&args[2], &args[3], sec, off)
        }
        "dm-remove" if args.len() == 3 => cmd_dm_remove(&args[2]),
        "ublk-attach" => {
            let bin = resolve_vdublk_bin();
            delegate_cmd(&bin, &args[2..])
        }
        "ublk-detach" if args.len() == 3 => {
            let bin = resolve_vdublk_bin();
            delegate_cmd(&bin, &["del".into(), args[2].clone()])
        }
        _ => {
            usage(&args[0]);
            process::exit(1);
        }
    };

    if let Err(e) = res {
        eprintln!("vdsk-toolbox: {e}");
        process::exit(1);
    }
}
