//! Host AOT cross-compiler CLI for Outlast (`OLGame.x86_64` -> ARM64/x86-64 AOT bundle).
//!
//! Usage:
//!   ol-aot <path/to/OLGame.x86_64> --out <dir_or_file.bin> [--arch aarch64|x86_64] [--jobs N]

use oljit::aot::{compile_elf_to_aot, AotArch};
use std::path::PathBuf;
use std::process::ExitCode;

fn usage() {
    eprintln!(
        "Usage: ol-aot <path/to/OLGame.x86_64> --out <dir_or_file.bin> [--arch aarch64|x86_64] [--jobs N] [--max-funcs N]"
    );
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() || args.iter().any(|a| a == "-h" || a == "--help") {
        usage();
        return ExitCode::from(if args.is_empty() { 2 } else { 0 });
    }

    let mut elf_path: Option<PathBuf> = None;
    let mut out_path: Option<PathBuf> = None;
    let mut arch = AotArch::Aarch64;
    let mut jobs = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    let mut max_funcs: Option<usize> = None;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--out" | "-o" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("error: --out requires a path");
                    return ExitCode::from(2);
                }
                out_path = Some(PathBuf::from(&args[i]));
            }
            "--arch" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("error: --arch requires a value");
                    return ExitCode::from(2);
                }
                match AotArch::parse(&args[i]) {
                    Ok(a) => arch = a,
                    Err(e) => {
                        eprintln!("error: {e}");
                        return ExitCode::from(2);
                    }
                }
            }
            "--jobs" | "-j" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("error: --jobs requires a number");
                    return ExitCode::from(2);
                }
                jobs = args[i].parse().unwrap_or(jobs).max(1);
            }
            "--max-funcs" => {
                i += 1;
                if i >= args.len() {
                    eprintln!("error: --max-funcs requires a number");
                    return ExitCode::from(2);
                }
                max_funcs = args[i].parse().ok();
            }
            arg if arg.starts_with('-') => {
                eprintln!("error: unknown option '{arg}'");
                usage();
                return ExitCode::from(2);
            }
            arg => {
                if elf_path.is_none() {
                    elf_path = Some(PathBuf::from(arg));
                } else {
                    eprintln!("error: unexpected positional argument '{arg}'");
                    usage();
                    return ExitCode::from(2);
                }
            }
        }
        i += 1;
    }

    let Some(elf) = elf_path else {
        eprintln!("error: missing <path/to/OLGame.x86_64>");
        usage();
        return ExitCode::from(2);
    };
    let out = out_path.unwrap_or_else(|| PathBuf::from("."));

    let elf_bytes = match std::fs::read(&elf) {
        Ok(b) => b,
        Err(e) => {
            eprintln!("error: failed to read {}: {e}", elf.display());
            return ExitCode::from(1);
        }
    };

    eprintln!(
        "[ol-aot] compiling {} ({:.1} MiB) -> {} using {} threads",
        elf.display(),
        (elf_bytes.len() as f64) / (1024.0 * 1024.0),
        arch.as_str(),
        jobs
    );

    match compile_elf_to_aot(&elf_bytes, &out, arch, jobs, max_funcs) {
        Ok(s) => {
            println!(
                "[ol-aot] done: compiled={}/{} skipped={} sha16={} size={:.2} MiB time={:.2}s -> {}",
                s.compiled,
                s.total_funcs,
                s.skipped,
                s.sha16,
                (s.output_bytes as f64) / (1024.0 * 1024.0),
                (s.elapsed_ms as f64) / 1000.0,
                s.output_path.display()
            );
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("error: AOT compilation failed: {e}");
            ExitCode::from(1)
        }
    }
}
