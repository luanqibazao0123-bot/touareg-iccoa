#!/usr/bin/env python3
"""Compile and run optional/cluster C11 host unit tests against the checked-in 160x64 RGB565 fixtures."""
import glob
import os
import pathlib
import platform
import shutil
import subprocess
import sys

TESTS_DIR = pathlib.Path(__file__).resolve().parent
ROOT = TESTS_DIR.parent


def find_host_cc() -> list[str]:
    env_cc = os.environ.get("ICCOA_HOST_CC")
    if env_cc:
        return env_cc.split()

    is_win = platform.system().lower().startswith("win")
    zig = shutil.which("zig")
    if zig:
        return [zig, "cc", "-target", "x86_64-windows-gnu"] if is_win else [zig, "cc"]

    if is_win:
        local_app = os.environ.get("LOCALAPPDATA", "")
        if local_app:
            for pat in (
                os.path.join(local_app, "uv", "cache", "archive-v0", "*", "ziglang", "zig.exe"),
                os.path.join(local_app, "uv", "cache", "archive-v0", "*", "Lib", "site-packages", "ziglang", "zig.exe"),
            ):
                hits = sorted(glob.glob(pat))
                if hits:
                    return [hits[0], "cc", "-target", "x86_64-windows-gnu"]
        uvx = shutil.which("uvx") or os.path.join(os.path.expanduser("~"), ".local", "bin", "uvx.exe")
        if uvx and os.path.exists(uvx):
            return [uvx, "--from", "ziglang", "python-zig", "cc", "-target", "x86_64-windows-gnu"]

    for cand in ("gcc", "clang", r"C:\Program Files\LLVM\bin\clang.exe"):
        found = shutil.which(cand) if not os.path.isabs(cand) else (cand if os.path.exists(cand) else None)
        if found:
            return [found]
    raise RuntimeError("No working C11 compiler found (set ICCOA_HOST_CC or install zig/gcc/clang)")


def main() -> int:
    fixtures_dir = TESTS_DIR / "fixtures"
    if not fixtures_dir.is_dir() or not any(fixtures_dir.glob("*.rgb565")):
        raise FileNotFoundError(f"Missing RGB565 test fixtures in {fixtures_dir}")

    cc = find_host_cc()
    print("[HOST CC]", " ".join(cc))
    ext = ".exe" if platform.system().lower().startswith("win") else ""
    out_dir = ROOT / "out" / "host"
    out_dir.mkdir(parents=True, exist_ok=True)
    exe = out_dir / f"test_iccoa_crop{ext}"

    cmd = cc + [
        "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-D_CRT_SECURE_NO_WARNINGS",
        str(TESTS_DIR / "test_iccoa_crop.c"),
        str(ROOT / "src" / "cl_render" / "iccoa_crop.c"),
        "-o", str(exe),
        "-lm",
    ]
    subprocess.check_call(cmd)
    subprocess.check_call([
        str(exe),
        str(ROOT / "iccoa_crop.conf"),
        str(fixtures_dir),
        str(ROOT / "hicar_crop.conf"),
    ])
    return 0


if __name__ == "__main__":
    sys.exit(main())
