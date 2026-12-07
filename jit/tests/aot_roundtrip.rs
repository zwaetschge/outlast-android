use oljit::aot::{compile_elf_to_aot, AotArch};
use oljit::cache::CACHE_MAGIC;
use oljit::cpu::{SeCpu, SE_OK};
use oljit::{ol_jit_aot_count, ol_jit_init_elf, w64_jit_call, w64_jit_stats};

const R_RAX: usize = 0;
const R_RSP: usize = 4;
const R_RSI: usize = 6;
const R_RDI: usize = 7;
use std::ffi::CString;
use std::path::PathBuf;

/// Build a minimal valid Linux x86-64 ELF64 binary with 3 tiny functions in `.text`:
///   fn0 (offset 0x00, len 4): lea eax, [rdi + rsi]; ret        (8d 04 37 c3)
///   fn1 (offset 0x10, len 4): mov eax, edi; sub eax, esi; ret  (89 f8 29 f0 c3)
///   fn2 (offset 0x20, len 4): mov eax, edi; imul eax, esi; ret (89 f8 0f af c6 c3)
/// Only fn0 & fn1 are listed in `.symtab` so fn2 tests Lazy-JIT fallback for unharvested targets.
fn build_synthetic_elf64() -> (Vec<u8>, u64, u64, u64, u64, u64) {
    let base: u64 = 0x0040_0000;
    let text_off: usize = 0x1000;
    let text_va: u64 = base + text_off as u64;
    let text_sz: usize = 0x40;

    let mut code = vec![0x90u8; text_sz];
    // fn0 at +0x00: lea eax, [rdi + rsi]; ret
    code[0x00..0x04].copy_from_slice(&[0x8d, 0x04, 0x37, 0xc3]);
    // fn1 at +0x10: mov eax, edi; sub eax, esi; ret
    code[0x10..0x15].copy_from_slice(&[0x89, 0xf8, 0x29, 0xf0, 0xc3]);
    // fn2 at +0x20 (unharvested): mov eax, edi; imul eax, esi; ret
    code[0x20..0x26].copy_from_slice(&[0x89, 0xf8, 0x0f, 0xaf, 0xc6, 0xc3]);

    // Section string table
    let mut shstr = Vec::new();
    shstr.push(0);
    let idx_text = shstr.len() as u32;
    shstr.extend_from_slice(b".text\0");
    let idx_symtab = shstr.len() as u32;
    shstr.extend_from_slice(b".symtab\0");
    let idx_strtab = shstr.len() as u32;
    shstr.extend_from_slice(b".strtab\0");
    let idx_shstrtab = shstr.len() as u32;
    shstr.extend_from_slice(b".shstrtab\0");

    // Symbol string table
    let mut strtab = Vec::new();
    strtab.push(0);
    let n_fn0 = strtab.len() as u32;
    strtab.extend_from_slice(b"fn_add\0");
    let n_fn1 = strtab.len() as u32;
    strtab.extend_from_slice(b"fn_sub\0");

    // .symtab: null + fn0 + fn1 (each 24 bytes)
    let mut symtab = vec![0u8; 24 * 3];
    // sym 1: fn0
    symtab[24..28].copy_from_slice(&n_fn0.to_le_bytes());
    symtab[28] = 0x12; // STB_GLOBAL | STT_FUNC
    symtab[30..32].copy_from_slice(&1u16.to_le_bytes()); // shndx = .text
    symtab[32..40].copy_from_slice(&(text_va + 0x00).to_le_bytes());
    symtab[40..48].copy_from_slice(&4u64.to_le_bytes());
    // sym 2: fn1
    symtab[48..52].copy_from_slice(&n_fn1.to_le_bytes());
    symtab[52] = 0x12;
    symtab[54..56].copy_from_slice(&1u16.to_le_bytes());
    symtab[56..64].copy_from_slice(&(text_va + 0x10).to_le_bytes());
    symtab[64..72].copy_from_slice(&5u64.to_le_bytes());

    let symtab_off = 0x1200usize;
    let strtab_off = 0x1300usize;
    let shstr_off = 0x1400usize;
    let shdr_off = 0x1500usize;
    let total_sz = shdr_off + 5 * 64;

    let mut file = vec![0u8; total_sz];
    // ELF64 header
    file[0..4].copy_from_slice(b"\x7fELF");
    file[4] = 2; // ELFCLASS64
    file[5] = 1; // ELFDATA2LSB
    file[6] = 1; // EV_CURRENT
    file[16..18].copy_from_slice(&2u16.to_le_bytes()); // ET_EXEC
    file[18..20].copy_from_slice(&62u16.to_le_bytes()); // EM_X86_64
    file[20..24].copy_from_slice(&1u32.to_le_bytes());
    file[24..32].copy_from_slice(&text_va.to_le_bytes()); // e_entry = fn0
    file[32..40].copy_from_slice(&64u64.to_le_bytes()); // e_phoff
    file[40..48].copy_from_slice(&(shdr_off as u64).to_le_bytes()); // e_shoff
    file[52..54].copy_from_slice(&64u16.to_le_bytes()); // e_ehsize
    file[54..56].copy_from_slice(&56u16.to_le_bytes()); // e_phentsize
    file[56..58].copy_from_slice(&1u16.to_le_bytes()); // e_phnum
    file[58..60].copy_from_slice(&64u16.to_le_bytes()); // e_shentsize
    file[60..62].copy_from_slice(&5u16.to_le_bytes()); // e_shnum
    file[62..64].copy_from_slice(&4u16.to_le_bytes()); // e_shstrndx

    // 1 PT_LOAD covering 0x0..0x2000 at base
    let ph = 64;
    file[ph..ph + 4].copy_from_slice(&1u32.to_le_bytes()); // PT_LOAD
    file[ph + 4..ph + 8].copy_from_slice(&5u32.to_le_bytes()); // PF_R | PF_X
    file[ph + 8..ph + 16].copy_from_slice(&0u64.to_le_bytes()); // p_offset
    file[ph + 16..ph + 24].copy_from_slice(&base.to_le_bytes()); // p_vaddr
    file[ph + 24..ph + 32].copy_from_slice(&base.to_le_bytes()); // p_paddr
    file[ph + 32..ph + 40].copy_from_slice(&(0x1100u64).to_le_bytes()); // p_filesz
    file[ph + 40..ph + 48].copy_from_slice(&(0x2000u64).to_le_bytes()); // p_memsz
    file[ph + 48..ph + 56].copy_from_slice(&(0x1000u64).to_le_bytes()); // p_align

    // Payload sections
    file[text_off..text_off + text_sz].copy_from_slice(&code);
    file[symtab_off..symtab_off + symtab.len()].copy_from_slice(&symtab);
    file[strtab_off..strtab_off + strtab.len()].copy_from_slice(&strtab);
    file[shstr_off..shstr_off + shstr.len()].copy_from_slice(&shstr);

    // Helper to write Elf64_Shdr
    let write_shdr = |buf: &mut [u8], idx: usize, name: u32, ty: u32, addr: u64, off: usize, sz: usize| {
        let o = shdr_off + idx * 64;
        buf[o..o + 4].copy_from_slice(&name.to_le_bytes());
        buf[o + 4..o + 8].copy_from_slice(&ty.to_le_bytes());
        buf[o + 16..o + 24].copy_from_slice(&addr.to_le_bytes());
        buf[o + 24..o + 32].copy_from_slice(&(off as u64).to_le_bytes());
        buf[o + 32..o + 40].copy_from_slice(&(sz as u64).to_le_bytes());
    };
    write_shdr(&mut file, 1, idx_text, 1, text_va, text_off, text_sz);
    write_shdr(&mut file, 2, idx_symtab, 2, 0, symtab_off, symtab.len());
    write_shdr(&mut file, 3, idx_strtab, 3, 0, strtab_off, strtab.len());
    write_shdr(&mut file, 4, idx_shstrtab, 3, 0, shstr_off, shstr.len());

    (file, base, text_va, text_va + 0x10, text_va + 0x20, text_va + text_sz as u64)
}

#[test]
fn aot_cross_compile_aarch64_and_host_fallback() {
    let (elf, base, fn0, fn1, fn2, code_hi) = build_synthetic_elf64();
    let tmp = PathBuf::from(format!("/tmp/ol_aot_test_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&tmp);
    std::fs::create_dir_all(&tmp).unwrap();

    // 1. Cross-compile ELF64 -> ARM64 AOT bundle (exact Android target)
    let arm_sum = compile_elf_to_aot(&elf, &tmp, AotArch::Aarch64, 2, None).unwrap();
    assert_eq!(arm_sum.total_funcs, 2);
    assert_eq!(arm_sum.compiled, 2);
    assert_eq!(arm_sum.skipped, 0);
    assert!(arm_sum.output_path.file_name().unwrap().to_str().unwrap().starts_with("oljit-v1-aarch64-"));
    let arm_bytes = std::fs::read(&arm_sum.output_path).unwrap();
    assert_eq!(&arm_bytes[0..8], CACHE_MAGIC);

    // 2. Compile host-arch AOT bundle, preload via OL_AOT_FILE, execute AOT funcs + Lazy fallback
    let host_arch = if cfg!(target_arch = "aarch64") {
        AotArch::Aarch64
    } else {
        AotArch::X86_64
    };
    let host_sum = compile_elf_to_aot(&elf, &tmp, host_arch, 2, None).unwrap();
    assert_eq!(host_sum.compiled, 2);

    // Build mapped image slice matching PT_LOAD (0x2000 bytes)
    let mut mapped = vec![0u8; 0x2000];
    mapped[0..0x1100].copy_from_slice(&elf[0..0x1100]);
    let ranges = [fn0, fn0 + 4, fn1, fn1 + 5];
    let cache_dir = tmp.join("cache");
    std::env::set_var("OL_AOT_FILE", &host_sum.output_path);
    let cdir_c = CString::new(cache_dir.to_str().unwrap()).unwrap();
    let rc = unsafe {
        ol_jit_init_elf(
            base,
            mapped.as_ptr(),
            mapped.len(),
            fn0,
            code_hi,
            ranges.as_ptr(),
            2,
            cdir_c.as_ptr(),
        )
    };
    std::env::remove_var("OL_AOT_FILE");
    assert_eq!(rc, 0);
    assert_eq!(ol_jit_aot_count(), 2, "expected 2 AOT-preloaded functions");

    // Prepare guest stack with sentinel return address 0
    let mut stack = vec![0u64; 256];
    let sp = unsafe { stack.as_mut_ptr().add(200) } as u64;
    let mut cpu: SeCpu = unsafe { core::mem::zeroed() };

    // Call AOT-precompiled fn0(19, 23) == 42 -> must NOT invoke Lazy JIT
    cpu.r[R_RSP] = sp;
    cpu.r[R_RDI] = 19;
    cpu.r[R_RSI] = 23;
    let r0 = unsafe { w64_jit_call(&mut cpu, fn0) };
    assert_eq!(r0, SE_OK);
    assert_eq!(cpu.r[R_RAX], 42);

    // Call AOT-precompiled fn1(100, 37) == 63 -> must NOT invoke Lazy JIT
    cpu.r[R_RSP] = sp;
    cpu.r[R_RDI] = 100;
    cpu.r[R_RSI] = 37;
    let r1 = unsafe { w64_jit_call(&mut cpu, fn1) };
    assert_eq!(r1, SE_OK);
    assert_eq!(cpu.r[R_RAX], 63);

    let (mut comp, mut cached) = (0u64, 0u64);
    w64_jit_stats(&mut comp, &mut cached);
    assert_eq!(comp, 0, "AOT-preloaded functions should execute with 0 lazy compilations");

    // Call unharvested fn2(6, 7) == 42 -> must seamlessly fall back to Lazy JIT!
    cpu.r[R_RSP] = sp;
    cpu.r[R_RDI] = 6;
    cpu.r[R_RSI] = 7;
    let r2 = unsafe { w64_jit_call(&mut cpu, fn2) };
    assert_eq!(r2, SE_OK);
    assert_eq!(cpu.r[R_RAX], 42);

    w64_jit_stats(&mut comp, &mut cached);
    assert_eq!(comp, 1, "unharvested function must trigger exactly 1 lazy fallback compile");

    let _ = std::fs::remove_dir_all(&tmp);
}
