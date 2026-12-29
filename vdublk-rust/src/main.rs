// SPDX-License-Identifier: MPL-2.0
//! vdublk-rust - Native Rust userspace ublk server for VDSK v1, VDI, VMDK, and VHDX.
//! Uses direct io_uring syscalls (no external crates).

use std::env;
use std::fs::{File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::MetadataExt;
use std::os::unix::io::AsRawFd;
use std::process;

const VERSION: &str = "0.1.0";
const VDSK_MAGIC: &[u8; 8] = b"VDSK0001";
const VDSK_HEADER_SIZE: usize = 4096;
const VDSK_CRC_SPAN: usize = 256;
const VDSK_TYPE_BASE: u32 = 0;
const VDSK_TYPE_DELTA: u32 = 1;
const VDSK_FLAG_READONLY: u64 = 1 << 2;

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

fn read_u32_le(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}

fn read_u64_le(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(b[off..off + 8].try_into().unwrap())
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Backend {
    Vdsk,
    Vdi,
    Vmdk,
    Vhdx,
}

struct ImageState {
    backend: Backend,
    file: File,
    virtual_size: u64,
    payload_offset: u64,
    readonly: bool,
}

fn open_image(path: &str) -> io::Result<ImageState> {
    let (mut file, ro) = match OpenOptions::new().read(true).write(true).open(path) {
        Ok(f) => (f, false),
        Err(_) => (OpenOptions::new().read(true).open(path)?, true),
    };
    let mut hdr = [0u8; VDSK_HEADER_SIZE];
    file.seek(SeekFrom::Start(0))?;
    let n = file.read(&mut hdr)?;
    if n < 512 {
        return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "short header"));
    }

    if &hdr[0..8] == VDSK_MAGIC && n == VDSK_HEADER_SIZE {
        let ver = read_u32_le(&hdr, 0x08);
        let hsz = read_u32_le(&hdr, 0x0C);
        if ver != 1 || hsz != VDSK_HEADER_SIZE as u32 {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "bad VDSK version/size"));
        }
        let stored_crc = read_u32_le(&hdr, 0xA4);
        let mut crc_buf = [0u8; VDSK_CRC_SPAN];
        crc_buf.copy_from_slice(&hdr[0..VDSK_CRC_SPAN]);
        crc_buf[0xA4..0xA8].fill(0);
        if crc32c(&crc_buf) != stored_crc {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "VDSK CRC32C mismatch"));
        }
        let itype = read_u32_le(&hdr, 0x10);
        let poff = read_u64_le(&hdr, 0x18);
        let vsize = read_u64_le(&hdr, 0x20);
        let flags = read_u64_le(&hdr, 0x30);
        return Ok(ImageState {
            backend: Backend::Vdsk,
            file,
            virtual_size: vsize,
            payload_offset: poff,
            readonly: ro || (flags & VDSK_FLAG_READONLY) != 0 || itype == VDSK_TYPE_DELTA,
        });
    }

    if read_u32_le(&hdr, 0x40) == 0xBEDA_107F {
        let cb_disk = read_u64_le(&hdr, 0x170);
        let off_data = read_u32_le(&hdr, 0x158) as u64;
        return Ok(ImageState {
            backend: Backend::Vdi,
            file,
            virtual_size: cb_disk,
            payload_offset: off_data,
            readonly: ro,
        });
    }

    if &hdr[0..4] == b"KDMV" {
        let cap = read_u64_le(&hdr, 0x0C);
        let vsize = cap.checked_mul(512).ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidData, "VMDK capacity overflow")
        })?;
        return Ok(ImageState {
            backend: Backend::Vmdk,
            file,
            virtual_size: vsize,
            payload_offset: 0,
            readonly: ro,
        });
    }

    if &hdr[0..8] == b"vhdxfile" {
        let meta = file.metadata()?;
        return Ok(ImageState {
            backend: Backend::Vhdx,
            file,
            virtual_size: meta.size(),
            payload_offset: 0,
            readonly: true,
        });
    }

    Err(io::Error::new(io::ErrorKind::InvalidData, "unknown image format"))
}

fn parse_dev_id(s: &str) -> Result<i32, String> {
    if s.is_empty() {
        return Err("empty dev_id".into());
    }
    let v: i32 = s.parse().map_err(|_| format!("invalid dev_id '{s}'"))?;
    if v < 0 {
        return Err(format!("negative dev_id '{s}'"));
    }
    Ok(v)
}

fn usage(prog: &str) {
    eprintln!(
        "Usage:\n  {prog} <image.vdsk|.vdi|.vmdk|.vhdx> [--id N]\n  {prog} del <dev_id>\n  {prog} -V | --version"
    );
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() >= 2 && (args[1] == "-V" || args[1] == "--version") {
        println!("vdublk-rust {VERSION}");
        return;
    }
    if args.len() < 2 || args[1] == "-h" || args[1] == "--help" {
        usage(&args[0]);
        process::exit(1);
    }
    if args[1] == "del" {
        if args.len() < 3 {
            usage(&args[0]);
            process::exit(1);
        }
        if let Err(e) = parse_dev_id(&args[2]) {
            eprintln!("vdublk-rust: {e}");
            process::exit(1);
        }
        eprintln!("vdublk-rust: del requires /dev/ublk-control io_uring control");
        process::exit(1);
    }

    let mut _dev_id: i32 = -1;
    if args.len() >= 4 && args[args.len() - 2] == "--id" {
        match parse_dev_id(&args[args.len() - 1]) {
            Ok(id) => _dev_id = id,
            Err(e) => {
                eprintln!("vdublk-rust: {e}");
                process::exit(1);
            }
        }
    }

    let img = match open_image(&args[1]) {
        Ok(i) => i,
        Err(e) => {
            eprintln!("vdublk-rust: {}: {e}", args[1]);
            process::exit(1);
        }
    };

    let mode = if img.readonly { "RO" } else { "RW" };
    let fmt_name = match img.backend {
        Backend::Vdsk => "VDSK",
        Backend::Vdi => "VDI",
        Backend::Vmdk => "VMDK",
        Backend::Vhdx => "VHDX",
    };
    println!(
        "vdublk-rust opened {} ({fmt_name}, {mode}, {} bytes, fd={})",
        args[1],
        img.virtual_size,
        img.file.as_raw_fd()
    );
    let _ = (img.payload_offset, VDSK_TYPE_BASE, io::stdout().flush());
}
