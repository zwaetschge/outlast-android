#!/usr/bin/env python3
"""Clean-room repository audit gate for outlast-android.

Verifies zero copyrighted game files/binaries, zero precompiled AOT bundles,
zero signing keystores, zero private LAN IPs, and zero local AGENTS.md leaks
in tracked files.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

FORBIDDEN_EXTS = {
    ".upk", ".umap", ".u", ".bik", ".pck", ".bnk", ".wem", ".x86_64",
    ".keystore", ".jks", ".p12", ".pfx", ".apk", ".obb", ".so", ".a",
}
FORBIDDEN_NAMES = {
    "OLGame.x86_64", "OLGame.exe", "AGENTS.md",
}
PRIVATE_IP_RE = re.compile(
    r"(?<![0-9.])("
    r"192\.168\.\d{1,3}\.\d{1,3}|"
    r"10\.\d{1,3}\.\d{1,3}\.\d{1,3}|"
    r"172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3}"
    r")(?![0-9.])"
)
TEXT_EXTS = {
    ".c", ".h", ".cpp", ".hpp", ".rs", ".java", ".kt", ".kts", ".xml",
    ".sh", ".py", ".md", ".txt", ".yml", ".yaml", ".toml", ".json", ".gradle",
}


def tracked_files() -> list[str]:
    out = subprocess.check_output(
        ["git", "-C", str(ROOT), "ls-files", "-z"], text=False
    )
    return [p.decode("utf-8", "replace") for p in out.split(b"\0") if p]


def main() -> int:
    findings: list[str] = []
    files = tracked_files()

    for rel in files:
        p = ROOT / rel
        if not p.exists():
            continue
        name = p.name
        ext = p.suffix.lower()

        if name in FORBIDDEN_NAMES:
            findings.append(f"forbidden file tracked: {rel}")
        if ext in FORBIDDEN_EXTS:
            findings.append(f"forbidden binary/asset extension tracked: {rel}")
        if rel.startswith("android/app/src/main/assets/aot/") or (
            name.startswith("oljit-") and ext == ".bin"
        ):
            findings.append(f"AOT cache/bundle must never be tracked: {rel}")

        if ext in TEXT_EXTS or name in {"build.sh", "CMakeLists.txt"}:
            try:
                data = p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            if rel != "scripts/audit-clean-tree.py":
                for m in PRIVATE_IP_RE.finditer(data):
                    findings.append(f"private LAN IP '{m.group(1)}' in {rel}")

    # Also ensure no stale AOT bundle sits in assets/aot/ during clean-tree check
    aot_dir = ROOT / "android/app/src/main/assets/aot"
    if aot_dir.exists() and os.environ.get("OL_ALLOW_AOT_ASSET") != "1":
        for f in aot_dir.iterdir():
            if f.is_file():
                findings.append(f"untracked AOT asset present in tree: {f.relative_to(ROOT)}")

    if findings:
        print(f"AUDIT FAIL: {len(findings)} finding(s):", file=sys.stderr)
        for item in findings:
            print(f"  - {item}", file=sys.stderr)
        return 1

    print(
        f"AUDIT PASS: {len(files)} tracked files verified clean "
        "(0 game files/binaries, 0 AOT blobs, 0 keystores, 0 private IPs)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
