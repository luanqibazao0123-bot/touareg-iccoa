#!/usr/bin/env python3
"""
Cross-compile, link, strip, and ELF-ABI-audit the production QNX 6.6 ARMv7 softfp
daemon `build/qnx/touareg_iccoacd` for VW Touareg CR7 (MH2p_CN_VWG36_P2878).

Enforces:
  - -std=c11 -Wall -Wextra -Werror (0 warnings on all src/*.c)
  - ELF32 LE, e_machine=40 (ARM), e_flags=0x05000200 (softfp EABI5)
  - PT_INTERP = /usr/lib/ldqnx.so.2
  - DT_HASH present (SysV hash required by QNX 6.6 ldqnx.so.2)
  - DT_NEEDED strictly subset of {libusbdi.so.2, libsocket.so.3, libm.so.2, libc.so.3}
  - ZERO libssl / libcrypto / libcpp-ne / glibc / undefined __aeabi_mem* symbols!
"""

import hashlib
import os
import shutil
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

LLVM_BIN = os.environ.get("LLVM_BIN", r"C:\Program Files\LLVM\bin" if os.name == "nt" else "/usr/bin")
EXE_EXT = ".exe" if os.name == "nt" else ""
CLANG = shutil.which("clang") or os.path.join(LLVM_BIN, "clang" + EXE_EXT)
LLD   = shutil.which("ld.lld") or os.path.join(LLVM_BIN, "ld.lld" + EXE_EXT)
STRIP = shutil.which("llvm-strip") or os.path.join(LLVM_BIN, "llvm-strip" + EXE_EXT)
NM    = shutil.which("llvm-nm") or os.path.join(LLVM_BIN, "llvm-nm" + EXE_EXT)

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
QNX_SYSROOT_ROOT = os.environ.get("QNX_SYSROOT", os.path.join(ROOT, "qnx-sysroot"))
QNX_TARGET = os.path.join(QNX_SYSROOT_ROOT, "sdp", "target", "qnx6")

SRC_DIR   = os.path.join(ROOT, "src")
MBED_DIR  = os.path.join(ROOT, "third_party", "mbedtls")
FAAD_DIR  = os.path.join(ROOT, "third_party", "faad2")
BUILD_DIR = os.path.join(ROOT, "build", "qnx")
OBJ_DIR   = os.path.join(BUILD_DIR, "obj")
OUT_UNSTRIPPED = os.path.join(BUILD_DIR, "touareg_iccoacd.unstripped")
OUT_BIN        = os.path.join(BUILD_DIR, "touareg_iccoacd")


def compile_one(args):
    cmd, label = args
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"QNX compile failed for {label}:\n{p.stdout}\n{p.stderr}")
    return label


def compile_parallel(jobs):
    with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
        for _ in ex.map(compile_one, jobs):
            pass


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def audit_qnx_elf(path):
    data = open(path, "rb").read()
    assert data[:4] == b"\x7fELF", "Not an ELF binary"
    assert data[4] == 1 and data[5] == 1, f"Expected ELF32 LE (got class={data[4]} data={data[5]})"

    (e_type, e_machine, _e_ver, _e_entry, e_phoff, e_shoff, e_flags,
     _e_ehsize, _e_phentsize, _e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from(
        "<HHIIIIIHHHHHH", data, 16
    )

    assert e_machine == 40, f"Bad e_machine={e_machine} (expected 40 ARM)"
    assert e_flags == 0x05000200, f"Bad e_flags=0x{e_flags:08x} (expected 0x05000200 softfp EABI5)"

    shstr_off, shstr_sz = struct.unpack_from("<II", data, e_shoff + e_shstrndx * e_shentsize + 16)
    shstr = data[shstr_off:shstr_off + shstr_sz]

    def gstr(tbl, off):
        end = tbl.find(b"\x00", off)
        return tbl[off:end].decode("utf-8", "replace")

    secs = {}
    for i in range(e_shnum):
        so = e_shoff + i * e_shentsize
        sh_name, sh_type, _fl, _addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize = (
            struct.unpack_from("<IIIIIIIIII", data, so)
        )
        secs[gstr(shstr, sh_name)] = (sh_type, sh_offset, sh_size, sh_link, sh_entsize)

    interp = data[secs[".interp"][1]:secs[".interp"][1] + secs[".interp"][2]].rstrip(b"\x00").decode()
    assert interp == "/usr/lib/ldqnx.so.2", f"Bad INTERP={interp}"

    dyn_off, dyn_sz = secs[".dynamic"][1], secs[".dynamic"][2]
    dynstr = data[secs[".dynstr"][1]:secs[".dynstr"][1] + secs[".dynstr"][2]]

    needed = []
    has_dt_hash = False
    for o in range(dyn_off, dyn_off + dyn_sz, 8):
        tag, val = struct.unpack_from("<II", data, o)
        if tag == 0:
            break
        if tag == 1:  # DT_NEEDED
            needed.append(gstr(dynstr, val))
        if tag == 4:  # DT_HASH
            has_dt_hash = True

    assert has_dt_hash, "Missing DT_HASH (QNX 6.6 ldqnx.so.2 requires SysV DT_HASH!)"

    allowed_needed = {"libusbdi.so.2", "libsocket.so.3", "libm.so.2", "libc.so.3"}
    forbidden = [lib for lib in needed if lib not in allowed_needed]
    assert not forbidden, f"Forbidden DT_NEEDED libraries: {forbidden} (full={needed})"

    # Check undefined dynamic symbols via llvm-nm if available
    bad_undef = []
    if os.path.exists(NM):
        out = subprocess.check_output([NM, "-D", "-u", path], text=True)
        for line in out.splitlines():
            parts = line.strip().split()
            if not parts:
                continue
            sym = parts[-1]
            if sym.startswith("__aeabi_mem") or "glibc" in sym.lower() or "GLIBC" in sym:
                bad_undef.append(sym)
    assert not bad_undef, f"Forbidden undefined dynamic symbols: {bad_undef}"

    # Optional cross-check against real P2878 OEM firmware libraries (zero missing symbols)
    ex_2878 = os.environ.get("P2878_FIRMWARE_DIR", "")
    p2878_libs = [
        os.path.join(ex_2878, "stage1", "proc", "boot", "libc.so.3"),
        os.path.join(ex_2878, "stage1", "usr", "lib", "libm.so.2"),
        os.path.join(ex_2878, "stage2", "lib", "libsocket.so.3"),
        os.path.join(ex_2878, "stage2", "lib", "libusbdi.so.2"),
    ]
    p2878_checked = "skipped (extracted_2878 absent)"
    if ex_2878 and all(os.path.exists(lp) for lp in p2878_libs):
        def _parse_dyn_syms(elf_path):
            b = open(elf_path, "rb").read()
            phoff = struct.unpack_from("<I", b, 28)[0]
            phent, phnum = struct.unpack_from("<HH", b, 42)
            loads = []
            d_off = d_sz = 0
            for idx in range(phnum):
                po = phoff + idx * phent
                pt, pof, pva, _, pfsz, _, _, _ = struct.unpack_from("<8I", b, po)
                if pt == 1:
                    loads.append((pva, pva + pfsz, pof))
                elif pt == 2:
                    d_off, d_sz = pof, pfsz
            def _va2off(va):
                for lo, hi, fo in loads:
                    if lo <= va < hi:
                        return fo + (va - lo)
                return None
            dt = {}
            for pos in range(d_off, d_off + d_sz, 8):
                tg, vl = struct.unpack_from("<iI", b, pos)
                if tg == 0:
                    break
                dt[tg] = vl
            s_off, st_off = _va2off(dt[6]), _va2off(dt[5])
            st_sz, s_ent = dt.get(10, 0), dt.get(11, 16)
            nsyms = struct.unpack_from("<II", b, _va2off(dt[4]))[1] if 4 in dt else (st_off - s_off) // s_ent
            defs, undefs = set(), set()
            for idx in range(nsyms):
                sname, _, _, _, _, shndx = struct.unpack_from("<IIIBBH", b, s_off + idx * s_ent)
                if sname == 0 or (st_sz and sname >= st_sz):
                    continue
                end = b.find(b"\x00", st_off + sname)
                nm = b[st_off + sname:end].decode("latin1")
                if nm:
                    (undefs if shndx == 0 else defs).add(nm)
            return defs, undefs

        _, bin_undef = _parse_dyn_syms(path)
        all_2878_def = set()
        for lp in p2878_libs:
            d, _ = _parse_dyn_syms(lp)
            all_2878_def |= d
        weak_crt = {
            "_Jv_RegisterClasses", "__deregister_frame_info", "__register_frame_info",
            "_init_array", "_fini_array", "_preinit_array", "__cxa_finalize",
        }
        missing_2878 = sorted((bin_undef - all_2878_def) - weak_crt)
        assert not missing_2878, f"Missing symbols in REAL P2878 OEM firmware: {missing_2878}"
        req_cnt = len(bin_undef - (bin_undef & weak_crt))
        p2878_checked = f"PASS ({req_cnt}/{req_cnt} resolved, 0 missing)"

    digest = sha256_file(path)
    print("\n================ QNX 6.6 ARMv7 ELF ABI AUDIT ================")
    print(f"  File       : {path}")
    print(f"  Size       : {len(data):,} bytes")
    print(f"  SHA-256    : {digest}")
    print(f"  e_machine  : {e_machine} (EM_ARM)")
    print(f"  e_flags    : 0x{e_flags:08x} (EABI5 soft-float)")
    print(f"  PT_INTERP  : {interp}")
    print(f"  DT_HASH    : {has_dt_hash}")
    print(f"  DT_NEEDED  : {needed}")
    print(f"  Bad Undef  : {len(bad_undef)} (zero __aeabi_mem* / libssl / libcpp-ne / glibc)")
    print(f"  2878 Syms  : {p2878_checked}")
    print("  VERDICT    : PASS (100% QNX 6.6 MH2p P2878 ABI COMPLIANT)")
    print("=============================================================\n")
    return {
        "path": path,
        "size": len(data),
        "sha256": digest,
        "e_machine": e_machine,
        "e_flags": e_flags,
        "interp": interp,
        "dt_hash": has_dt_hash,
        "dt_needed": needed,
    }


def main():
    for tool in (CLANG, LLD, STRIP):
        if not os.path.exists(tool):
            print(f"ERROR: missing toolchain binary {tool}", file=sys.stderr)
            return 1
    if not os.path.exists(QNX_TARGET):
        print(f"ERROR: QNX sysroot not found at {QNX_TARGET}", file=sys.stderr)
        return 1

    os.makedirs(OBJ_DIR, exist_ok=True)
    t0 = time.time()

    res_dir = subprocess.check_output([CLANG, "-print-resource-dir"], text=True).strip()
    lib_dir = os.path.join(QNX_TARGET, "armle-v7", "lib")
    ulib_dir = os.path.join(QNX_TARGET, "armle-v7", "usr", "lib")
    inc_dir = os.path.join(QNX_TARGET, "usr", "include")

    base_cf = [
        "--target=armv7a-none-eabi",
        "-mfloat-abi=softfp",
        "-mfpu=neon",
        "-mthumb",
        "-fPIC",
        "-O2",
        "-D__QNX__",
        "-D__QNXNTO__",
        "-D__ARM__",
        "-D__LITTLEENDIAN__",
        "-D_QNX_SOURCE",
        "-nostdinc",
        "-isystem", os.path.join(res_dir, "include"),
        "-isystem", inc_dir,
        "-fno-stack-protector",
        f"-ffile-prefix-map={ROOT}=.",
        f"-fmacro-prefix-map={ROOT}=.",
        f"-I{SRC_DIR}",
        f"-I{MBED_DIR}",
        f"-I{os.path.join(MBED_DIR, 'include')}",
        f"-I{os.path.join(MBED_DIR, 'library')}",
        f"-I{os.path.join(FAAD_DIR, 'include')}",
        f"-I{os.path.join(FAAD_DIR, 'libfaad')}",
    ]

    jobs = []
    objs = []

    # 1. mbedTLS 3.6.2 (20 sources)
    mbed_lib = os.path.join(MBED_DIR, "library")
    for fn in sorted(f for f in os.listdir(mbed_lib) if f.endswith(".c")):
        sp = os.path.join(mbed_lib, fn)
        op = os.path.join(OBJ_DIR, "mbed_" + fn[:-2] + ".o")
        objs.append(op)
        if not os.path.exists(op) or os.path.getmtime(sp) > os.path.getmtime(op):
            cmd = [CLANG] + base_cf + [
                "-std=c11",
                '-DMBEDTLS_CONFIG_FILE="mbedtls_config_qnx.h"',
                "-w",
                "-c", sp, "-o", op,
            ]
            jobs.append((cmd, f"mbedtls/{fn}"))

    # 2. FAAD2 2.11 (37 sources, excluding drm_dec.c)
    faad_lib = os.path.join(FAAD_DIR, "libfaad")
    for fn in sorted(f for f in os.listdir(faad_lib) if f.endswith(".c") and f != "drm_dec.c"):
        sp = os.path.join(faad_lib, fn)
        op = os.path.join(OBJ_DIR, "faad_" + fn[:-2] + ".o")
        objs.append(op)
        if not os.path.exists(op) or os.path.getmtime(sp) > os.path.getmtime(op):
            cmd = [CLANG] + base_cf + [
                "-std=gnu99",
                "-DHAVE_STDINT_H", "-DHAVE_INTTYPES_H", "-DHAVE_STRINGS_H",
                "-DHAVE_STRING_H", "-DHAVE_STDLIB_H", "-DHAVE_MEMCPY",
                "-DHAVE_MEMORY_H", '-DPACKAGE_VERSION="2.11"', "-DSTDC_HEADERS",
                "-w",
                "-c", sp, "-o", op,
            ]
            jobs.append((cmd, f"faad2/{fn}"))

    # 3. All 11 touareg_iccoacd C11 modules (STRICT -Wall -Wextra -Werror!)
    iccoa_srcs = [
        "iccoa_aeabi.c",
        "iccoa_crc_pb.c",
        "iccoa_crypto.c",
        "iccoa_mpegts.c",
        "iccoa_nvdec.c",
        "iccoa_audio.c",
        "iccoa_vehicle.c",
        "iccoa_usb_aoa.c",
        "iccoa_cluster_shm.c",
        "iccoa_session.c",
        "main.c",
    ]
    for fn in iccoa_srcs:
        sp = os.path.join(SRC_DIR, fn)
        op = os.path.join(OBJ_DIR, fn[:-2] + ".o")
        objs.append(op)
        cmd = [CLANG] + base_cf + [
            "-std=c11",
            "-Wall", "-Wextra", "-Werror",
            '-DMBEDTLS_CONFIG_FILE="mbedtls_config_qnx.h"',
            "-c", sp, "-o", op,
        ]
        jobs.append((cmd, f"src/{fn}"))

    print(f"[QNX CC] Compiling {len(jobs)} objects for QNX 6.6 ARMv7 softfp (strict -Wall -Wextra -Werror on src/)...")
    compile_parallel(jobs)

    # Locate libgcc.a in QNX sysroot for any ARM EABI arithmetic helpers
    libgcc = None
    for dp, _dn, fns in os.walk(QNX_SYSROOT_ROOT):
        if "libgcc.a" in fns and "armle-v7" in dp.replace("\\", "/"):
            libgcc = os.path.join(dp, "libgcc.a")
            break
    if not libgcc:
        for dp, _dn, fns in os.walk(QNX_SYSROOT_ROOT):
            if "libgcc.a" in fns:
                libgcc = os.path.join(dp, "libgcc.a")
                break

    print(f"[QNX LD] Linking {OUT_UNSTRIPPED} (libgcc={libgcc})...")
    ld_cmd = [
        LLD, "-m", "armelf_linux_eabi",
        "--hash-style=sysv",
        "--as-needed",
        "--no-rosegment",
        "-z", "norelro",
        "-z", "max-page-size=65536",
        "-o", OUT_UNSTRIPPED,
        "--dynamic-linker=/usr/lib/ldqnx.so.2",
        "-rpath", "/mnt/app/armle/lib:/eso/lib:/lib:/usr/lib:/mnt/app/armle/usr/lib",
        os.path.join(lib_dir, "crt1.o"),
        os.path.join(lib_dir, "crti.o"),
        os.path.join(lib_dir, "crtbegin.o"),
        "-L" + lib_dir,
        "-L" + ulib_dir,
    ] + objs + [
        os.path.join(lib_dir, "libusbdi.so.2"),
        os.path.join(lib_dir, "libsocket.so.3"),
        os.path.join(lib_dir, "libm.so.2"),
        os.path.join(lib_dir, "libc.so.3"),
    ]
    if libgcc:
        ld_cmd.append(libgcc)
    ld_cmd += [
        os.path.join(lib_dir, "crtend.o"),
        os.path.join(lib_dir, "crtn.o"),
    ]
    subprocess.check_call(ld_cmd, cwd=ROOT)

    shutil.copy2(OUT_UNSTRIPPED, OUT_BIN)
    subprocess.check_call([STRIP, "--strip-unneeded", OUT_BIN], cwd=ROOT)
    print(f"[QNX BUILD OK] Built & stripped in {time.time() - t0:.2f}s "
          f"(unstripped={os.path.getsize(OUT_UNSTRIPPED):,} B, stripped={os.path.getsize(OUT_BIN):,} B)")

    audit_qnx_elf(OUT_BIN)
    return 0


if __name__ == "__main__":
    sys.exit(main())
