// SPDX-License-Identifier: MPL-2.0
//! vdublk-rust - Native Rust userspace ublk server for VDSK v1, VDI, VMDK, and VHDX.
//! Uses direct io_uring syscalls (no external crates).

#![allow(non_camel_case_types)]

use std::env;
use std::ffi::CString;
use std::fs::{File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom};
use std::os::unix::fs::MetadataExt;
use std::os::unix::io::AsRawFd;
use std::process;
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;

const VERSION: &str = "0.9.5";
const VDSK_MAGIC: &[u8; 8] = b"VDSK0001";
const VDSK_HEADER_SIZE: usize = 4096;
const VDSK_CRC_SPAN: usize = 256;
const VDSK_TYPE_DELTA: u32 = 1;
const VDSK_FLAG_READONLY: u64 = 1 << 2;

const QUEUE_DEPTH: u32 = 64;
const MAX_IO_SIZE: usize = 1024 * 1024;
const UBLK_CTRL_DEV: &str = "/dev/ublk-control";

/* Linux x86_64 syscall numbers */
const SYS_IO_URING_SETUP: i64 = 425;
const SYS_IO_URING_ENTER: i64 = 426;

const IORING_SETUP_SQE128: u32 = 1 << 10;
const IORING_ENTER_GETEVENTS: u32 = 1 << 0;
const IORING_OFF_SQ_RING: i64 = 0;
const IORING_OFF_CQ_RING: i64 = 0x8000_000;
const IORING_OFF_SQES: i64 = 0x1000_0000;
const IORING_OP_URING_CMD: u8 = 46;

/* ublk ioctl-encoded commands (from <linux/ublk_cmd.h>) */
const UBLK_U_CMD_ADD_DEV: u32 = 0xC020_7504;
const UBLK_U_CMD_DEL_DEV: u32 = 0xC020_7505;
const UBLK_U_CMD_START_DEV: u32 = 0xC020_7507;
const UBLK_U_CMD_STOP_DEV: u32 = 0xC020_7508;
const UBLK_U_CMD_SET_PARAMS: u32 = 0xC020_7509;
const UBLK_U_IO_FETCH_REQ: u32 = 0xC010_7520;
const UBLK_U_IO_COMMIT_AND_FETCH_REQ: u32 = 0xC010_7521;

const UBLK_F_URING_CMD_COMP_IN_TASK: u64 = 1 << 1;
const UBLK_F_CMD_IOCTL_ENCODE: u64 = 1 << 6;
const UBLK_PARAM_TYPE_BASIC: u32 = 1 << 0;
const UBLK_PARAM_TYPE_DISCARD: u32 = 1 << 1;
const UBLK_ATTR_READ_ONLY: u32 = 1 << 0;

const UBLK_IO_OP_READ: u32 = 0;
const UBLK_IO_OP_WRITE: u32 = 1;
const UBLK_IO_OP_FLUSH: u32 = 2;
const UBLK_IO_OP_DISCARD: u32 = 3;
const UBLK_IO_OP_WRITE_ZEROES: u32 = 5;
const UBLK_IO_RES_ABORT: i32 = -19; /* -ENODEV */

const PROT_READ: i32 = 1;
const PROT_WRITE: i32 = 2;
const MAP_SHARED: i32 = 1;
const MAP_POPULATE: i32 = 0x8000;
const MAP_FAILED: *mut u8 = !0usize as *mut u8;
const O_RDWR: i32 = 2;
const POLLIN: i16 = 0x001;
const POLLERR: i16 = 0x008;
const POLLNVAL: i16 = 0x020;
const EINTR: i32 = 4;
const EIO: i32 = 5;
const EOPNOTSUPP: i32 = 95;
const SIGINT: i32 = 2;
const SIGTERM: i32 = 15;

static G_STOP: AtomicBool = AtomicBool::new(false);
static G_ABORT: AtomicBool = AtomicBool::new(false);

extern "C" fn on_sig(_sig: i32) {
    G_STOP.store(true, Ordering::SeqCst);
}

#[repr(C)]
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}

#[repr(C)]
#[derive(Default)]
struct IoSqringOffsets {
    head: u32,
    tail: u32,
    ring_mask: u32,
    ring_entries: u32,
    flags: u32,
    dropped: u32,
    array: u32,
    resv1: u32,
    user_addr: u64,
}

#[repr(C)]
#[derive(Default)]
struct IoCqringOffsets {
    head: u32,
    tail: u32,
    ring_mask: u32,
    ring_entries: u32,
    overflow: u32,
    cqes: u32,
    flags: u32,
    resv1: u32,
    user_addr: u64,
}

#[repr(C)]
#[derive(Default)]
struct IoUringParams {
    sq_entries: u32,
    cq_entries: u32,
    flags: u32,
    sq_thread_cpu: u32,
    sq_thread_idle: u32,
    features: u32,
    wq_fd: u32,
    resv: [u32; 3],
    sq_off: IoSqringOffsets,
    cq_off: IoCqringOffsets,
}

#[repr(C)]
struct IoUringCqe {
    user_data: u64,
    res: i32,
    flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct UblksrvCtrlCmd {
    dev_id: u32,
    queue_id: u16,
    len: u16,
    addr: u64,
    data: [u64; 1],
    dev_path_len: u16,
    pad: u16,
    reserved: u32,
}

#[repr(C)]
#[derive(Default)]
struct UblksrvCtrlDevInfo {
    nr_hw_queues: u16,
    queue_depth: u16,
    state: u16,
    pad0: u16,
    max_io_buf_bytes: u32,
    dev_id: u32,
    ublksrv_pid: i32,
    pad1: u32,
    flags: u64,
    ublksrv_flags: u64,
    owner_uid: u32,
    owner_gid: u32,
    reserved1: u64,
    reserved2: u64,
}

#[repr(C)]
#[derive(Default)]
struct UblkParamBasic {
    attrs: u32,
    logical_bs_shift: u8,
    physical_bs_shift: u8,
    io_opt_shift: u8,
    io_min_shift: u8,
    max_sectors: u32,
    chunk_sectors: u32,
    dev_sectors: u64,
    virt_boundary_mask: u64,
}

#[repr(C)]
#[derive(Default)]
struct UblkParamDiscard {
    discard_alignment: u32,
    discard_granularity: u32,
    max_discard_sectors: u32,
    max_write_zeroes_sectors: u32,
    max_discard_segments: u16,
    reserved0: u16,
}

#[repr(C)]
#[derive(Default)]
struct UblkParams {
    len: u32,
    types: u32,
    basic: UblkParamBasic,
    discard: UblkParamDiscard,
}

#[repr(C)]
struct UblksrvIoDesc {
    op_flags: u32,
    nr_sectors: u32,
    start_sector: u64,
    addr: u64,
}

#[repr(C)]
struct UblksrvIoCmd {
    q_id: u16,
    tag: u16,
    result: i32,
    addr: u64,
}

extern "C" {
    fn syscall(num: i64, ...) -> i64;
    fn open(path: *const i8, oflag: i32, ...) -> i32;
    fn close(fd: i32) -> i32;
    fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, off: i64) -> *mut u8;
    fn munmap(addr: *mut u8, len: usize) -> i32;
    fn poll(fds: *mut PollFd, nfds: usize, timeout: i32) -> i32;
    fn signal(sig: i32, handler: extern "C" fn(i32)) -> usize;
    fn getpid() -> i32;
    fn pread(fd: i32, buf: *mut u8, count: usize, offset: i64) -> isize;
    fn pwrite(fd: i32, buf: *const u8, count: usize, offset: i64) -> isize;
    fn fdatasync(fd: i32) -> i32;
}

struct UblkRing {
    ring_fd: i32,
    sq_ptr: *mut u8,
    cq_ptr: *mut u8,
    sqes: *mut u8,
    sq_sz: usize,
    cq_sz: usize,
    sqe_sz: usize,
    sq_tail: *mut u32,
    sq_mask: *const u32,
    sq_array: *mut u32,
    cq_head: *mut u32,
    cq_tail: *const u32,
    cq_mask: *const u32,
    cqes: *const IoUringCqe,
}

impl UblkRing {
    fn init(entries: u32, flags: u32) -> io::Result<Self> {
        let mut p = IoUringParams {
            flags,
            ..Default::default()
        };
        let ring_fd = unsafe { syscall(SYS_IO_URING_SETUP, entries, &mut p as *mut IoUringParams) };
        if ring_fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let ring_fd = ring_fd as i32;
        let sq_sz = p.sq_off.array as usize + p.sq_entries as usize * 4;
        let cq_sz = p.cq_off.cqes as usize + p.cq_entries as usize * std::mem::size_of::<IoUringCqe>();
        let sqe_sz = p.sq_entries as usize * if (flags & IORING_SETUP_SQE128) != 0 { 128 } else { 64 };
        unsafe {
            let sq_ptr = mmap(ptr::null_mut(), sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQ_RING);
            let cq_ptr = mmap(ptr::null_mut(), cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_CQ_RING);
            let sqes = mmap(ptr::null_mut(), sqe_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQES);
            if sq_ptr == MAP_FAILED || cq_ptr == MAP_FAILED || sqes == MAP_FAILED {
                if sq_ptr != MAP_FAILED { munmap(sq_ptr, sq_sz); }
                if cq_ptr != MAP_FAILED { munmap(cq_ptr, cq_sz); }
                if sqes != MAP_FAILED { munmap(sqes, sqe_sz); }
                close(ring_fd);
                return Err(io::Error::last_os_error());
            }
            Ok(Self {
                ring_fd,
                sq_ptr,
                cq_ptr,
                sqes,
                sq_sz,
                cq_sz,
                sqe_sz,
                sq_tail: sq_ptr.add(p.sq_off.tail as usize) as *mut u32,
                sq_mask: sq_ptr.add(p.sq_off.ring_mask as usize) as *const u32,
                sq_array: sq_ptr.add(p.sq_off.array as usize) as *mut u32,
                cq_head: cq_ptr.add(p.cq_off.head as usize) as *mut u32,
                cq_tail: cq_ptr.add(p.cq_off.tail as usize) as *const u32,
                cq_mask: cq_ptr.add(p.cq_off.ring_mask as usize) as *const u32,
                cqes: cq_ptr.add(p.cq_off.cqes as usize) as *const IoUringCqe,
            })
        }
    }

    fn submit_uring_cmd(&self, fd: i32, cmd_op: u32, user_data: u64, payload: &[u8]) {
        unsafe {
            let tail = *self.sq_tail;
            let idx = tail & *self.sq_mask;
            let sqe = self.sqes.add(idx as usize * 128);
            ptr::write_bytes(sqe, 0, 128);
            *sqe = IORING_OP_URING_CMD;
            ptr::write_unaligned(sqe.add(4) as *mut i32, fd);
            ptr::write_unaligned(sqe.add(8) as *mut u32, cmd_op);
            ptr::write_unaligned(sqe.add(32) as *mut u64, user_data);
            ptr::copy_nonoverlapping(payload.as_ptr(), sqe.add(48), payload.len().min(80));
            *self.sq_array.add(idx as usize) = idx;
            std::sync::atomic::fence(Ordering::SeqCst);
            *self.sq_tail = tail.wrapping_add(1);
        }
    }

    fn enter(&self, to_submit: u32, min_complete: u32, flags: u32) -> io::Result<i32> {
        let r = unsafe {
            syscall(
                SYS_IO_URING_ENTER,
                self.ring_fd,
                to_submit,
                min_complete,
                flags,
                ptr::null::<u8>(),
                0usize,
            )
        };
        if r < 0 {
            Err(io::Error::last_os_error())
        } else {
            Ok(r as i32)
        }
    }
}

impl Drop for UblkRing {
    fn drop(&mut self) {
        unsafe {
            if !self.sq_ptr.is_null() && self.sq_ptr != MAP_FAILED { munmap(self.sq_ptr, self.sq_sz); }
            if !self.cq_ptr.is_null() && self.cq_ptr != MAP_FAILED { munmap(self.cq_ptr, self.cq_sz); }
            if !self.sqes.is_null() && self.sqes != MAP_FAILED { munmap(self.sqes, self.sqe_sz); }
            if self.ring_fd >= 0 { close(self.ring_fd); }
        }
    }
}

fn ublk_ctrl_cmd(ctrl_fd: i32, cmd_op: u32, cmd: &UblksrvCtrlCmd) -> io::Result<()> {
    let ring = UblkRing::init(4, IORING_SETUP_SQE128)?;
    let bytes = unsafe {
        std::slice::from_raw_parts(cmd as *const UblksrvCtrlCmd as *const u8, std::mem::size_of::<UblksrvCtrlCmd>())
    };
    ring.submit_uring_cmd(ctrl_fd, cmd_op, 0, bytes);
    loop {
        match ring.enter(1, 1, IORING_ENTER_GETEVENTS) {
            Ok(_) => break,
            Err(e) if e.raw_os_error() == Some(EINTR) => continue,
            Err(e) => return Err(e),
        }
    }
    unsafe {
        let chead = *ring.cq_head;
        let res = (*ring.cqes.add((chead & *ring.cq_mask) as usize)).res;
        *ring.cq_head = chead.wrapping_add(1);
        if res < 0 {
            return Err(io::Error::from_raw_os_error(-res));
        }
    }
    Ok(())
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
        let mut rtbl = [0u8; 4096];
        file.seek(SeekFrom::Start(0x3_0000))?;
        file.read_exact(&mut rtbl)?;
        const META_GUID: [u8; 16] = [
            0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b,
            0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e,
        ];
        const VDISK_SIZE_GUID: [u8; 16] = [
            0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48,
            0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8,
        ];
        let rcnt = read_u32_le(&rtbl, 8).min(127) as usize;
        let mut meta_off = 0u64;
        for i in 0..rcnt {
            let e = &rtbl[16 + i * 32..16 + (i + 1) * 32];
            if &e[0..16] == META_GUID.as_slice() {
                meta_off = read_u64_le(e, 16);
                break;
            }
        }
        let mut vsize = file.metadata()?.size();
        if meta_off != 0 {
            let mut mtbl = [0u8; 4096];
            file.seek(SeekFrom::Start(meta_off))?;
            file.read_exact(&mut mtbl)?;
            let mcnt = u16::from_le_bytes(mtbl[10..12].try_into().unwrap()).min(127) as usize;
            for i in 0..mcnt {
                let e = &mtbl[32 + i * 32..32 + (i + 1) * 32];
                if &e[0..16] == VDISK_SIZE_GUID.as_slice() {
                    let ioff = read_u32_le(e, 16) as u64;
                    let mut vbuf = [0u8; 8];
                    file.seek(SeekFrom::Start(meta_off + ioff))?;
                    file.read_exact(&mut vbuf)?;
                    vsize = u64::from_le_bytes(vbuf);
                    break;
                }
            }
        }
        return Ok(ImageState {
            backend: Backend::Vhdx,
            file,
            virtual_size: vsize,
            payload_offset: 0,
            readonly: true,
        });
    }

    Err(io::Error::new(io::ErrorKind::InvalidData, "unknown image format"))
}

fn handle_io(img: &ImageState, iod: &UblksrvIoDesc, buf: *mut u8) -> i32 {
    let op = iod.op_flags & 0xff;
    let off = iod.start_sector.saturating_mul(512);
    let len = iod.nr_sectors.saturating_mul(512);
    let fd = img.file.as_raw_fd();

    match op {
        UBLK_IO_OP_READ => {
            if off > img.virtual_size || (len as u64) > img.virtual_size - off {
                return -EIO;
            }
            let r = unsafe { pread(fd, buf, len as usize, (img.payload_offset + off) as i64) };
            if r < 0 { return -EIO; }
            if (r as u32) < len {
                unsafe { ptr::write_bytes(buf.add(r as usize), 0, (len - r as u32) as usize); }
            }
            len as i32
        }
        UBLK_IO_OP_WRITE => {
            if img.readonly || off > img.virtual_size || (len as u64) > img.virtual_size - off {
                return -EIO;
            }
            let w = unsafe { pwrite(fd, buf, len as usize, (img.payload_offset + off) as i64) };
            if w != len as isize { -EIO } else { len as i32 }
        }
        UBLK_IO_OP_FLUSH => {
            if !img.readonly && unsafe { fdatasync(fd) } < 0 { -EIO } else { 0 }
        }
        UBLK_IO_OP_DISCARD | UBLK_IO_OP_WRITE_ZEROES => {
            if img.backend != Backend::Vdsk { -EOPNOTSUPP } else { 0 }
        }
        _ => -EOPNOTSUPP,
    }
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

    unsafe {
        signal(SIGINT, on_sig);
        signal(SIGTERM, on_sig);
    }

    let c_ctrl = CString::new(UBLK_CTRL_DEV).unwrap();
    if args[1] == "del" {
        if args.len() < 3 {
            usage(&args[0]);
            process::exit(1);
        }
        let dev_id = parse_dev_id(&args[2]).unwrap_or_else(|e| {
            eprintln!("vdublk-rust: {e}");
            process::exit(1);
        });
        let cfd = unsafe { open(c_ctrl.as_ptr(), O_RDWR) };
        if cfd < 0 {
            eprintln!("vdublk-rust: {}: {}", UBLK_CTRL_DEV, io::Error::last_os_error());
            process::exit(1);
        }
        let cmd = UblksrvCtrlCmd { dev_id: dev_id as u32, queue_id: 0xffff, ..Default::default() };
        let _ = ublk_ctrl_cmd(cfd, UBLK_U_CMD_STOP_DEV, &cmd);
        let rc = ublk_ctrl_cmd(cfd, UBLK_U_CMD_DEL_DEV, &cmd);
        unsafe { close(cfd); }
        if let Err(e) = rc {
            eprintln!("vdublk-rust: DEL_DEV: {e}");
            process::exit(1);
        }
        return;
    }

    let mut dev_id: i32 = -1;
    if args.len() >= 4 && args[args.len() - 2] == "--id" {
        dev_id = parse_dev_id(&args[args.len() - 1]).unwrap_or_else(|e| {
            eprintln!("vdublk-rust: {e}");
            process::exit(1);
        });
    }

    let img = open_image(&args[1]).unwrap_or_else(|e| {
        eprintln!("vdublk-rust: {}: {e}", args[1]);
        process::exit(1);
    });

    let ctrl_fd = unsafe { open(c_ctrl.as_ptr(), O_RDWR) };
    if ctrl_fd < 0 {
        eprintln!("vdublk-rust: {}: {}", UBLK_CTRL_DEV, io::Error::last_os_error());
        process::exit(1);
    }

    let mut info = UblksrvCtrlDevInfo {
        nr_hw_queues: 1,
        queue_depth: QUEUE_DEPTH as u16,
        max_io_buf_bytes: MAX_IO_SIZE as u32,
        dev_id: dev_id as u32,
        ublksrv_pid: unsafe { getpid() },
        flags: UBLK_F_URING_CMD_COMP_IN_TASK | UBLK_F_CMD_IOCTL_ENCODE,
        ..Default::default()
    };
    let add_cmd = UblksrvCtrlCmd {
        dev_id: dev_id as u32,
        queue_id: 0xffff,
        len: std::mem::size_of::<UblksrvCtrlDevInfo>() as u16,
        addr: &mut info as *mut UblksrvCtrlDevInfo as u64,
        ..Default::default()
    };
    if let Err(e) = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_ADD_DEV, &add_cmd) {
        eprintln!("vdublk-rust: ADD_DEV: {e}");
        unsafe { close(ctrl_fd); }
        process::exit(1);
    }
    let dev_id = info.dev_id;

    let mut params = UblkParams {
        len: std::mem::size_of::<UblkParams>() as u32,
        types: UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD,
        basic: UblkParamBasic {
            attrs: if img.readonly { UBLK_ATTR_READ_ONLY } else { 0 },
            logical_bs_shift: 9,
            physical_bs_shift: 9,
            io_opt_shift: 12,
            io_min_shift: 9,
            max_sectors: (MAX_IO_SIZE / 512) as u32,
            dev_sectors: img.virtual_size / 512,
            ..Default::default()
        },
        discard: UblkParamDiscard {
            discard_alignment: 4096,
            discard_granularity: 4096,
            max_discard_sectors: (MAX_IO_SIZE / 512) as u32,
            max_write_zeroes_sectors: (MAX_IO_SIZE / 512) as u32,
            max_discard_segments: 1,
            ..Default::default()
        },
    };
    let p_cmd = UblksrvCtrlCmd {
        dev_id,
        queue_id: 0xffff,
        len: std::mem::size_of::<UblkParams>() as u16,
        addr: &mut params as *mut UblkParams as u64,
        ..Default::default()
    };
    if let Err(e) = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_SET_PARAMS, &p_cmd) {
        eprintln!("vdublk-rust: SET_PARAMS: {e}");
        let dcmd = UblksrvCtrlCmd { dev_id, queue_id: 0xffff, ..Default::default() };
        let _ = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_DEL_DEV, &dcmd);
        unsafe { close(ctrl_fd); }
        process::exit(1);
    }

    let cdev_path = CString::new(format!("/dev/ublkc{dev_id}")).unwrap();
    let char_fd = unsafe { open(cdev_path.as_ptr(), O_RDWR) };
    let iod_sz = QUEUE_DEPTH as usize * std::mem::size_of::<UblksrvIoDesc>();
    let iods = if char_fd >= 0 {
        unsafe { mmap(ptr::null_mut(), iod_sz, PROT_READ, MAP_SHARED | MAP_POPULATE, char_fd, 0) }
    } else {
        MAP_FAILED
    };
    let ring = UblkRing::init(QUEUE_DEPTH * 2, IORING_SETUP_SQE128).unwrap_or_else(|e| {
        eprintln!("vdublk-rust: ring init: {e}");
        process::exit(1);
    });
    let mut io_bufs = vec![0u8; QUEUE_DEPTH as usize * MAX_IO_SIZE];

    for t in 0..QUEUE_DEPTH {
        let cmd = UblksrvIoCmd {
            q_id: 0,
            tag: t as u16,
            result: 0,
            addr: unsafe { io_bufs.as_mut_ptr().add(t as usize * MAX_IO_SIZE) as u64 },
        };
        let bytes = unsafe {
            std::slice::from_raw_parts(&cmd as *const UblksrvIoCmd as *const u8, std::mem::size_of::<UblksrvIoCmd>())
        };
        ring.submit_uring_cmd(char_fd, UBLK_U_IO_FETCH_REQ, t as u64, bytes);
    }
    let _ = ring.enter(QUEUE_DEPTH, 0, 0);

    let pid = unsafe { getpid() };
    let sthread = thread::spawn(move || -> io::Result<()> {
        let scmd = UblksrvCtrlCmd {
            dev_id,
            queue_id: 0xffff,
            data: [pid as u64],
            ..Default::default()
        };
        let r = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_START_DEV, &scmd);
        if r.is_err() {
            G_ABORT.store(true, Ordering::SeqCst);
        }
        r
    });

    println!("vdublk-rust serving /dev/ublkb{dev_id} ({} bytes)", img.virtual_size);
    let mut pfd = PollFd { fd: ring.ring_fd, events: POLLIN, revents: 0 };
    while !G_STOP.load(Ordering::SeqCst) && !G_ABORT.load(Ordering::SeqCst) {
        let pr = unsafe { poll(&mut pfd as *mut PollFd, 1, 200) };
        if pr <= 0 { continue; }
        if (pfd.revents & (POLLERR | POLLNVAL)) != 0 { break; }
        if ring.enter(0, 1, IORING_ENTER_GETEVENTS).is_err() { continue; }
        unsafe {
            let mut chead = *ring.cq_head;
            let ctail = *ring.cq_tail;
            let mut sub = 0u32;
            while chead != ctail {
                let cqe = &*ring.cqes.add((chead & *ring.cq_mask) as usize);
                let tag = cqe.user_data as u16;
                let buf = io_bufs.as_mut_ptr().add(tag as usize * MAX_IO_SIZE);
                let res = if cqe.res == UBLK_IO_RES_ABORT {
                    G_ABORT.store(true, Ordering::SeqCst);
                    -EIO
                } else {
                    let iod = &*(iods as *const UblksrvIoDesc).add(tag as usize);
                    handle_io(&img, iod, buf)
                };
                let cmd = UblksrvIoCmd { q_id: 0, tag, result: res, addr: buf as u64 };
                let bytes = std::slice::from_raw_parts(&cmd as *const UblksrvIoCmd as *const u8, std::mem::size_of::<UblksrvIoCmd>());
                ring.submit_uring_cmd(char_fd, UBLK_U_IO_COMMIT_AND_FETCH_REQ, tag as u64, bytes);
                sub += 1;
                chead = chead.wrapping_add(1);
            }
            *ring.cq_head = chead;
            if sub > 0 { let _ = ring.enter(sub, 0, 0); }
        }
    }

    let _ = sthread.join();
    let dcmd = UblksrvCtrlCmd { dev_id, queue_id: 0xffff, ..Default::default() };
    let _ = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_STOP_DEV, &dcmd);
    drop(ring);
    unsafe {
        if iods != MAP_FAILED { munmap(iods, iod_sz); }
        if char_fd >= 0 { close(char_fd); }
    }
    let _ = ublk_ctrl_cmd(ctrl_fd, UBLK_U_CMD_DEL_DEV, &dcmd);
    unsafe { close(ctrl_fd); }
}
