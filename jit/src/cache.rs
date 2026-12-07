//! Persistent ASLR-safe on-device relocatable JIT code cache (`<userdir>/jit_cache/`).
//!
//! Format: append-only binary log `<cache_dir>/mewjit-v1-<arch>-<pe_sha16>.bin`.
//! Each record stores the unpatched relocatable machine code + `(offset, helper_id)` table.
//! On reload, `patch_relocs` fills in current-process helper addresses so cached code is
//! 100% ASLR-safe across restarts, and truncated tail records are safely ignored.

use crate::arena::{CodeTable, WxArena};
use crate::cpu::SeNtFn64;
use crate::lower::{patch_relocs, CompiledCode};
use crate::memory::HELPER_COUNT;
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::PathBuf;
use std::sync::Mutex;

pub const CACHE_MAGIC: &[u8; 8] = b"OLJIT01\0";
pub const CACHE_VERSION: u32 = 1;
const RECORD_MAGIC: u32 = 0x5245_4331; // "REC1"

pub const FLAG_EH: u32 = 4;

pub fn host_arch_name() -> &'static str {
    if cfg!(target_arch = "aarch64") {
        "aarch64"
    } else if cfg!(target_arch = "x86_64") {
        "x86_64"
    } else {
        "other"
    }
}

pub fn cache_filename(arch: &str, pe_sha16: &str) -> String {
    format!("oljit-v{CACHE_VERSION}-{arch}-{pe_sha16}.bin")
}

pub fn write_header<W: Write>(w: &mut W, pe_size: u64) -> std::io::Result<()> {
    let mut hdr = [0u8; 24];
    hdr[0..8].copy_from_slice(CACHE_MAGIC);
    hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
    hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
    hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
    w.write_all(&hdr)
}

pub fn encode_record(va: u64, flags: u32, unpatched: &CompiledCode) -> Vec<u8> {
    let mut buf = Vec::with_capacity(24 + unpatched.relocs.len() * 8 + unpatched.bytes.len());
    buf.extend_from_slice(&RECORD_MAGIC.to_le_bytes());
    buf.extend_from_slice(&va.to_le_bytes());
    buf.extend_from_slice(&flags.to_le_bytes());
    buf.extend_from_slice(&(unpatched.bytes.len() as u32).to_le_bytes());
    buf.extend_from_slice(&(unpatched.relocs.len() as u32).to_le_bytes());
    for &(off, id) in &unpatched.relocs {
        buf.extend_from_slice(&off.to_le_bytes());
        buf.extend_from_slice(&id.to_le_bytes());
        buf.extend_from_slice(&0u16.to_le_bytes());
    }
    buf.extend_from_slice(&unpatched.bytes);
    buf
}

/// Load a precompiled relocatable AOT bundle directly from a memory buffer (e.g. APK asset mmap)
/// into `arena` and `nt_table`. Any function not present in the bundle seamlessly falls back to
/// on-demand Lazy JIT compilation.
pub fn load_aot_bytes(
    data: &[u8],
    expected_pe_size: u64,
    arena: &WxArena,
    nt_table: &CodeTable,
    skip_vas: &[u64],
) -> usize {
    if data.len() < 24 {
        return 0;
    }
    if &data[0..8] != CACHE_MAGIC
        || u32::from_le_bytes(data[8..12].try_into().unwrap()) != CACHE_VERSION
        || u32::from_le_bytes(data[12..16].try_into().unwrap()) != HELPER_COUNT as u32
        || u64::from_le_bytes(data[16..24].try_into().unwrap()) != expected_pe_size
    {
        return 0;
    }

    let mut pos = 24usize;
    let mut loaded = 0usize;
    let mut relocs: Vec<(u32, u16)> = Vec::new();
    let mut code_buf: Vec<u8> = Vec::new();

    while pos + 24 <= data.len() {
        let rmagic = u32::from_le_bytes(data[pos..pos + 4].try_into().unwrap());
        if rmagic != RECORD_MAGIC {
            break;
        }
        let va = u64::from_le_bytes(data[pos + 4..pos + 12].try_into().unwrap());
        let flags = u32::from_le_bytes(data[pos + 12..pos + 16].try_into().unwrap());
        let code_len = u32::from_le_bytes(data[pos + 16..pos + 20].try_into().unwrap()) as usize;
        let reloc_count = u32::from_le_bytes(data[pos + 20..pos + 24].try_into().unwrap()) as usize;
        if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
            break;
        }
        let rel_bytes = reloc_count.saturating_mul(8);
        let rec_end = match pos.checked_add(24).and_then(|p| p.checked_add(rel_bytes)).and_then(|p| p.checked_add(code_len)) {
            Some(end) if end <= data.len() => end,
            _ => break,
        };

        let rel_slice = &data[pos + 24..pos + 24 + rel_bytes];
        let code_slice = &data[pos + 24 + rel_bytes..rec_end];
        pos = rec_end;

        if skip_vas.contains(&va) || nt_table.get_tagged(va).is_some() {
            continue;
        }

        relocs.clear();
        relocs.reserve(reloc_count);
        for i in 0..reloc_count {
            let off = u32::from_le_bytes(rel_slice[i * 8..i * 8 + 4].try_into().unwrap());
            let id = u16::from_le_bytes(rel_slice[i * 8 + 4..i * 8 + 6].try_into().unwrap());
            relocs.push((off, id));
        }

        code_buf.clear();
        code_buf.extend_from_slice(code_slice);
        if patch_relocs(&mut code_buf, &relocs).is_err() {
            break;
        }
        let Ok(ptr) = arena.emit(&code_buf) else {
            break;
        };
        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
        let has_eh = (flags & FLAG_EH) != 0;
        nt_table.insert_tagged(va, func, has_eh);
        loaded += 1;
    }

    loaded
}

pub struct DiskCache {
    path: PathBuf,
    writer: Mutex<Option<File>>,
}

impl DiskCache {
    pub fn open_and_load(
        cache_dir: &str,
        pe_sha16: &str,
        pe_size: u64,
        arena: &WxArena,
        nt_table: &CodeTable,
        skip_vas: &[u64],
    ) -> (Option<Self>, usize) {
        if cache_dir.is_empty() {
            return (None, 0);
        }
        let dir = PathBuf::from(cache_dir);
        if fs::create_dir_all(&dir).is_err() {
            return (None, 0);
        }
        let path = dir.join(cache_filename(host_arch_name(), pe_sha16));

        let mut loaded = 0usize;
        let mut valid_len = 0u64;
        let mut header_ok = false;

        if let Ok(mut f) = File::open(&path) {
            let mut hdr = [0u8; 24];
            if f.read_exact(&mut hdr).is_ok()
                && &hdr[0..8] == CACHE_MAGIC
                && u32::from_le_bytes(hdr[8..12].try_into().unwrap()) == CACHE_VERSION
                && u32::from_le_bytes(hdr[12..16].try_into().unwrap()) == HELPER_COUNT as u32
                && u64::from_le_bytes(hdr[16..24].try_into().unwrap()) == pe_size
            {
                header_ok = true;
                valid_len = 24;
                let mut rec_hdr = [0u8; 24];
                while f.read_exact(&mut rec_hdr).is_ok() {
                    let rmagic = u32::from_le_bytes(rec_hdr[0..4].try_into().unwrap());
                    if rmagic != RECORD_MAGIC {
                        break;
                    }
                    let va = u64::from_le_bytes(rec_hdr[4..12].try_into().unwrap());
                    let flags = u32::from_le_bytes(rec_hdr[12..16].try_into().unwrap());
                    let code_len = u32::from_le_bytes(rec_hdr[16..20].try_into().unwrap()) as usize;
                    let reloc_count = u32::from_le_bytes(rec_hdr[20..24].try_into().unwrap()) as usize;
                    if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
                        break;
                    }
                    let mut rel_buf = vec![0u8; reloc_count * 8];
                    if f.read_exact(&mut rel_buf).is_err() {
                        break;
                    }
                    let mut code_buf = vec![0u8; code_len];
                    if f.read_exact(&mut code_buf).is_err() {
                        break;
                    }
                    let mut relocs = Vec::with_capacity(reloc_count);
                    for i in 0..reloc_count {
                        let off = u32::from_le_bytes(rel_buf[i * 8..i * 8 + 4].try_into().unwrap());
                        let id = u16::from_le_bytes(rel_buf[i * 8 + 4..i * 8 + 6].try_into().unwrap());
                        relocs.push((off, id));
                    }
                    if !skip_vas.contains(&va) && nt_table.get_tagged(va).is_none() {
                        if patch_relocs(&mut code_buf, &relocs).is_err() {
                            break;
                        }
                        // Startup cache load is single-threaded: pack tightly into 4 MiB RX slabs.
                        let Ok(ptr) = arena.emit(&code_buf) else {
                            break;
                        };
                        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                        let has_eh = (flags & FLAG_EH) != 0;
                        nt_table.insert_tagged(va, func, has_eh);
                        loaded += 1;
                    }
                    valid_len += 24 + (reloc_count as u64) * 8 + (code_len as u64);
                }
            }
        }

        let writer = if header_ok {
            let mut f = OpenOptions::new().read(true).write(true).open(&path).ok();
            if let Some(ref mut file) = f {
                let _ = file.set_len(valid_len);
                let _ = file.seek(SeekFrom::End(0));
            }
            f
        } else {
            let mut f = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&path)
                .ok();
            if let Some(ref mut file) = f {
                if write_header(file, pe_size).is_err() {
                    f = None;
                }
            }
            f
        };

        eprintln!(
            "[jit] cache path={} loaded={} bytes={}",
            path.display(),
            loaded,
            valid_len
        );

        (
            Some(Self {
                path,
                writer: Mutex::new(writer),
            }),
            loaded,
        )
    }

    pub fn append(&self, va: u64, flags: u32, unpatched: &CompiledCode) {
        let Ok(mut guard) = self.writer.lock() else {
            return;
        };
        let Some(ref mut f) = *guard else {
            return;
        };
        let buf = encode_record(va, flags, unpatched);
        if f.write_all(&buf).is_err() {
            *guard = None;
        }
    }

    pub fn path(&self) -> &PathBuf {
        &self.path
    }
}
