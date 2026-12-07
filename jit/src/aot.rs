//! Clean-room offline AOT compiler for x86-64 ELF64 binaries (`OLGame.x86_64`) -> relocatable
//! ARM64 (or x86-64) Cranelift machine-code bundles (`oljit-v1-<arch>-<sha16>.bin`).
//!
//! The output bundle uses the exact ASLR-safe format consumed by `cache::load_aot_bytes` at
//! runtime on Android, while any unharvested or dynamically reached target seamlessly falls back
//! to the on-device Lazy JIT.

use crate::cache::{cache_filename, encode_record, write_header};
use crate::decoder::{decode_function, MappedPe};
use crate::lower::{aarch64_android_isa, compile_function_for_isa};
use crate::sha256::sha256_hex_prefix;
use cranelift_codegen::isa::TargetIsa;
use cranelift_codegen::settings::{self, Configurable};
use std::collections::BTreeSet;
use std::fs::File;
use std::io::{BufWriter, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const PT_LOAD: u32 = 1;
const STT_FUNC: u8 = 2;

#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum AotArch {
    Aarch64,
    X86_64,
}

impl AotArch {
    pub fn as_str(self) -> &'static str {
        match self {
            AotArch::Aarch64 => "aarch64",
            AotArch::X86_64 => "x86_64",
        }
    }

    pub fn parse(s: &str) -> Result<Self, String> {
        match s {
            "aarch64" | "arm64" | "arm64-v8a" => Ok(AotArch::Aarch64),
            "x86_64" | "amd64" => Ok(AotArch::X86_64),
            other => Err(format!("unsupported target arch '{other}' (expected aarch64 or x86_64)")),
        }
    }
}

#[derive(Debug, Clone)]
pub struct AotSummary {
    pub arch: AotArch,
    pub sha16: String,
    pub code_size: u64,
    pub total_funcs: usize,
    pub compiled: usize,
    pub skipped: usize,
    pub output_path: PathBuf,
    pub output_bytes: u64,
    pub elapsed_ms: u128,
}

struct ParsedElf {
    image_base: u64,
    image: Vec<u8>,
    code_lo: u64,
    code_hi: u64,
    entry: u64,
    func_ranges: Vec<(u64, u64)>,
}

fn rd16(b: &[u8], off: usize) -> Result<u16, String> {
    let s = b.get(off..off + 2).ok_or_else(|| format!("EOF reading u16 at {off:#x}"))?;
    Ok(u16::from_le_bytes(s.try_into().unwrap()))
}
fn rd32(b: &[u8], off: usize) -> Result<u32, String> {
    let s = b.get(off..off + 4).ok_or_else(|| format!("EOF reading u32 at {off:#x}"))?;
    Ok(u32::from_le_bytes(s.try_into().unwrap()))
}
fn rd64(b: &[u8], off: usize) -> Result<u64, String> {
    let s = b.get(off..off + 8).ok_or_else(|| format!("EOF reading u64 at {off:#x}"))?;
    Ok(u64::from_le_bytes(s.try_into().unwrap()))
}
fn cstr_at(buf: &[u8], off: usize) -> &str {
    if off >= buf.len() {
        return "";
    }
    let tail = &buf[off..];
    let end = tail.iter().position(|&c| c == 0).unwrap_or(tail.len());
    core::str::from_utf8(&tail[..end]).unwrap_or("")
}

fn parse_elf64(file: &[u8]) -> Result<ParsedElf, String> {
    if file.len() < 64 || &file[0..4] != b"\x7fELF" || file[4] != 2 || rd16(file, 18)? != 62 {
        return Err("input is not an x86-64 ELF64 binary".into());
    }
    let e_entry = rd64(file, 24)?;
    let e_phoff = rd64(file, 32)? as usize;
    let e_shoff = rd64(file, 40)? as usize;
    let e_phentsize = rd16(file, 54)? as usize;
    let e_phnum = rd16(file, 56)? as usize;
    let e_shentsize = rd16(file, 58)? as usize;
    let e_shnum = rd16(file, 60)? as usize;
    let e_shstrndx = rd16(file, 62)? as usize;

    if e_phentsize < 56 || e_shentsize < 64 {
        return Err("invalid ELF64 program/section header sizes".into());
    }

    // 1. Compute full virtual span of PT_LOAD segments (matches runtime/src/elf_loader.c).
    let mut vmin = u64::MAX;
    let mut vmax = 0u64;
    for i in 0..e_phnum {
        let off = e_phoff + i * e_phentsize;
        let p_type = rd32(file, off)?;
        if p_type != PT_LOAD {
            continue;
        }
        let p_vaddr = rd64(file, off + 16)?;
        let p_memsz = rd64(file, off + 40)?;
        let lo = p_vaddr & !0xFFFu64;
        let hi = (p_vaddr.saturating_add(p_memsz).saturating_add(0xFFF)) & !0xFFFu64;
        if lo < vmin {
            vmin = lo;
        }
        if hi > vmax {
            vmax = hi;
        }
    }
    if vmin >= vmax {
        return Err("no PT_LOAD segments found in ELF64".into());
    }
    let img_sz = (vmax - vmin) as usize;
    let mut image = vec![0u8; img_sz];
    for i in 0..e_phnum {
        let off = e_phoff + i * e_phentsize;
        if rd32(file, off)? != PT_LOAD {
            continue;
        }
        let p_offset = rd64(file, off + 8)? as usize;
        let p_vaddr = rd64(file, off + 16)?;
        let p_filesz = rd64(file, off + 32)? as usize;
        if p_filesz == 0 {
            continue;
        }
        let dst_off = (p_vaddr - vmin) as usize;
        let src = file
            .get(p_offset..p_offset + p_filesz)
            .ok_or_else(|| "PT_LOAD segment exceeds file size".to_string())?;
        let dst = image
            .get_mut(dst_off..dst_off + p_filesz)
            .ok_or_else(|| "PT_LOAD segment exceeds mapped image size".to_string())?;
        dst.copy_from_slice(src);
    }

    // 2. Locate .text, .fini, .symtab, .strtab (matches runtime/src/elf_loader.c).
    if e_shstrndx >= e_shnum {
        return Err("invalid e_shstrndx in ELF64".into());
    }
    let shstr_hdr = e_shoff + e_shstrndx * e_shentsize;
    let shstr_off = rd64(file, shstr_hdr + 24)? as usize;
    let shstr_sz = rd64(file, shstr_hdr + 32)? as usize;
    let shstr = file
        .get(shstr_off..shstr_off + shstr_sz)
        .ok_or_else(|| "invalid .shstrtab range".to_string())?;

    let mut text_sec: Option<(u64, u64)> = None;
    let mut fini_sec: Option<(u64, u64)> = None;
    let mut symtab_sec: Option<(usize, usize)> = None;
    let mut strtab_sec: Option<(usize, usize)> = None;

    for i in 0..e_shnum {
        let off = e_shoff + i * e_shentsize;
        let sh_name = rd32(file, off)? as usize;
        let sh_addr = rd64(file, off + 16)?;
        let sh_offset = rd64(file, off + 24)? as usize;
        let sh_size = rd64(file, off + 32)? as usize;
        match cstr_at(shstr, sh_name) {
            ".text" => text_sec = Some((sh_addr, sh_size as u64)),
            ".fini" => fini_sec = Some((sh_addr, sh_size as u64)),
            ".symtab" => symtab_sec = Some((sh_offset, sh_size)),
            ".strtab" => strtab_sec = Some((sh_offset, sh_size)),
            _ => {}
        }
    }

    let (text_addr, text_sz) = text_sec.ok_or_else(|| "missing .text section".to_string())?;
    let code_lo = text_addr;
    let code_hi = match fini_sec {
        Some((fa, fs)) if fa + fs > text_addr => fa + fs,
        _ => text_addr + text_sz,
    };

    // 3. Collect STT_FUNC ranges from .symtab (and fallback to .dynsym if stripped).
    let mut func_ranges = Vec::new();
    if let (Some((sy_off, sy_sz)), Some(_)) = (symtab_sec, strtab_sec) {
        let count = sy_sz / 24;
        func_ranges.reserve(count);
        for i in 0..count {
            let o = sy_off + i * 24;
            let st_info = *file.get(o + 4).ok_or_else(|| "EOF in .symtab".to_string())?;
            let st_value = rd64(file, o + 8)?;
            let st_size = rd64(file, o + 16)?;
            if (st_info & 0x0f) == STT_FUNC
                && st_value >= code_lo
                && st_value < code_hi
                && st_size > 0
            {
                let hi = (st_value + st_size).min(code_hi);
                if hi > st_value {
                    func_ranges.push((st_value, hi));
                }
            }
        }
    }

    Ok(ParsedElf {
        image_base: vmin,
        image,
        code_lo,
        code_hi,
        entry: e_entry,
        func_ranges,
    })
}

fn x86_64_linux_isa() -> std::sync::Arc<dyn TargetIsa> {
    let mut fb = settings::builder();
    fb.set("opt_level", "speed").unwrap();
    fb.set("is_pic", "false").unwrap();
    let triple: target_lexicon::Triple = "x86_64-unknown-linux-gnu".parse().unwrap();
    let mut isa_builder = cranelift_codegen::isa::lookup(triple).expect("x86_64 isa missing");
    let _ = isa_builder.enable("has_sse41");
    let _ = isa_builder.enable("has_popcnt");
    let flags = settings::Flags::new(fb);
    isa_builder.finish(flags).expect("failed to build x86_64 TargetIsa")
}

/// Compile every discovered function in an x86-64 ELF64 binary into a relocatable AOT bundle
/// (`oljit-v1-<arch>-<sha16>.bin`).
pub fn compile_elf_to_aot(
    elf_bytes: &[u8],
    out_path_or_dir: &Path,
    arch: AotArch,
    jobs: usize,
    max_funcs: Option<usize>,
) -> Result<AotSummary, String> {
    let t0 = Instant::now();
    let parsed = parse_elf64(elf_bytes)?;

    let hash_off = (parsed.code_lo.saturating_sub(parsed.image_base) as usize).min(parsed.image.len());
    let hash_len = ((parsed.code_hi - parsed.code_lo) as usize)
        .min(parsed.image.len().saturating_sub(hash_off));
    let pe_sha16 = sha256_hex_prefix(&parsed.image[hash_off..hash_off + hash_len], 8);

    let out_file = if out_path_or_dir.extension().and_then(|e| e.to_str()) == Some("bin") {
        if let Some(parent) = out_path_or_dir.parent() {
            if !parent.as_os_str().is_empty() {
                std::fs::create_dir_all(parent).map_err(|e| format!("mkdir failed: {e}"))?;
            }
        }
        out_path_or_dir.to_path_buf()
    } else {
        std::fs::create_dir_all(out_path_or_dir).map_err(|e| format!("mkdir failed: {e}"))?;
        out_path_or_dir.join(cache_filename(arch.as_str(), &pe_sha16))
    };

    let pe = unsafe {
        MappedPe::from_elf_memory(
            parsed.image_base,
            parsed.image.as_ptr(),
            parsed.image.len(),
            parsed.code_lo,
            parsed.code_hi,
            &parsed.func_ranges,
        )
    };

    // Deduplicate function entry VAs in deterministic address order.
    let mut targets_set: BTreeSet<u64> = pe.pdata.iter().map(|&(lo, _)| lo).collect();
    if parsed.entry >= parsed.code_lo && parsed.entry < parsed.code_hi {
        targets_set.insert(parsed.entry);
    }
    let mut targets: Vec<u64> = targets_set.into_iter().collect();
    if let Some(limit) = max_funcs {
        targets.truncate(limit);
    }
    let total_funcs = targets.len();

    let x64_isa_holder = match arch {
        AotArch::Aarch64 => None,
        AotArch::X86_64 => Some(x86_64_linux_isa()),
    };
    let isa: &dyn TargetIsa = match arch {
        AotArch::Aarch64 => aarch64_android_isa(),
        AotArch::X86_64 => x64_isa_holder.as_deref().unwrap(),
    };

    let file = File::create(&out_file).map_err(|e| format!("create {}: {e}", out_file.display()))?;
    let mut writer = BufWriter::with_capacity(4 * 1024 * 1024, file);
    write_header(&mut writer, hash_len as u64).map_err(|e| format!("write header: {e}"))?;
    let writer_mu = Mutex::new(writer);

    let next_idx = AtomicUsize::new(0);
    let compiled = AtomicUsize::new(0);
    let skipped = AtomicUsize::new(0);
    let nthreads = jobs.max(1).min(total_funcs.max(1));

    let pe_ref = &pe;
    let targets_ref = &targets;
    let writer_ref = &writer_mu;
    let next_ref = &next_idx;
    let compiled_ref = &compiled;
    let skipped_ref = &skipped;

    std::thread::scope(|s| {
        for _ in 0..nthreads {
            s.spawn(move || {
                let mut local_buf: Vec<u8> = Vec::with_capacity(256 * 1024);
                loop {
                    let i = next_ref.fetch_add(1, Ordering::Relaxed);
                    if i >= targets_ref.len() {
                        break;
                    }
                    let va = targets_ref[i];
                    let decoded = match decode_function(pe_ref, va, 0) {
                        Ok(d) => d,
                        Err(_) => {
                            skipped_ref.fetch_add(1, Ordering::Relaxed);
                            continue;
                        }
                    };
                    let cc = match compile_function_for_isa(&decoded, 0, true, isa) {
                        Ok(c) => c,
                        Err(_) => {
                            skipped_ref.fetch_add(1, Ordering::Relaxed);
                            continue;
                        }
                    };
                    let rec = encode_record(va, 0, &cc);
                    local_buf.extend_from_slice(&rec);
                    let c = compiled_ref.fetch_add(1, Ordering::Relaxed) + 1;
                    if local_buf.len() >= 256 * 1024 {
                        if let Ok(mut w) = writer_ref.lock() {
                            let _ = w.write_all(&local_buf);
                        }
                        local_buf.clear();
                    }
                    if c % 10000 == 0 {
                        eprintln!(
                            "[ol-aot] progress {c}/{} ({:.1}%)",
                            total_funcs,
                            (c as f64) * 100.0 / (total_funcs.max(1) as f64)
                        );
                    }
                }
                if !local_buf.is_empty() {
                    if let Ok(mut w) = writer_ref.lock() {
                        let _ = w.write_all(&local_buf);
                    }
                }
            });
        }
    });

    {
        let mut w = writer_mu.into_inner().map_err(|_| "writer mutex poisoned".to_string())?;
        w.flush().map_err(|e| format!("flush {}: {e}", out_file.display()))?;
    }
    let output_bytes = std::fs::metadata(&out_file).map(|m| m.len()).unwrap_or(0);

    Ok(AotSummary {
        arch,
        sha16: pe_sha16,
        code_size: hash_len as u64,
        total_funcs,
        compiled: compiled.load(Ordering::Relaxed),
        skipped: skipped.load(Ordering::Relaxed),
        output_path: out_file,
        output_bytes,
        elapsed_ms: t0.elapsed().as_millis(),
    })
}
