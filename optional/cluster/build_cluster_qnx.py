#!/usr/bin/env python3
"""
build_cluster_qnx.py — Cross-compile optional Display 4 Cluster Render Engine v1.8
(out/cl_render and out/clusterd) for VW Touareg CR7 (QNX 6.6 ARMv7-A softfp) using
LLVM Clang + ld.lld + QNX 6.6 sysroot.

Environment overrides (auto-detected if omitted):
  LLVM_BIN             Path to directory containing clang / ld.lld
  QNX_SYSROOT          Path to QNX 6.6 sysroot (containing sdp/target/qnx6 or armle-v7/lib)
  CLUSTER_SCREEN_INC   Path to QNX Screen / EGL / GLESv2 headers
  CLUSTER_OFFICIAL_DIR Optional path to upstream v24.3.2 cl_render & clusterd for strict ABI/symbol audit
"""
import hashlib
import os
import pathlib
import shutil
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent.parent
WORKSPACE = REPO_ROOT.parent
SRC_ROOT = ROOT / "src"
SRC_CL = SRC_ROOT / "cl_render"
SRC_CD = SRC_ROOT / "clusterd"
OUT = ROOT / "out"
OBJ = OUT / "obj"

FALLBACK_SCREEN_SYMS = [
    "screen_blit", "screen_create_context", "screen_create_event", "screen_create_pixmap",
    "screen_create_pixmap_buffer", "screen_create_window", "screen_create_window_buffers",
    "screen_destroy_context", "screen_destroy_event", "screen_destroy_pixmap",
    "screen_destroy_window", "screen_flush_blits", "screen_get_buffer_property_iv",
    "screen_get_buffer_property_pv", "screen_get_context_property_iv",
    "screen_get_context_property_pv", "screen_get_display_property_iv",
    "screen_get_event", "screen_get_event_property_iv", "screen_get_pixmap_property_pv",
    "screen_get_window_property_iv", "screen_get_window_property_pv", "screen_post_window",
    "screen_set_pixmap_property_iv", "screen_set_window_property_cv",
    "screen_set_window_property_iv", "screen_set_window_property_pv",
]
FALLBACK_EGL_SYMS = [
    "eglChooseConfig", "eglCreateContext", "eglCreateWindowSurface", "eglDestroyContext",
    "eglDestroySurface", "eglGetDisplay", "eglGetError", "eglInitialize", "eglMakeCurrent",
    "eglSwapBuffers", "eglSwapInterval", "eglTerminate",
]
FALLBACK_GLES_SYMS = [
    "glActiveTexture", "glAttachShader", "glBindBuffer", "glBindFramebuffer", "glBindTexture",
    "glBlendFunc", "glBlendFuncSeparate", "glBufferData", "glClear", "glClearColor",
    "glCompileShader", "glCreateProgram", "glCreateShader", "glDeleteBuffers",
    "glDeleteFramebuffers", "glDeleteProgram", "glDeleteShader", "glDeleteTextures",
    "glDisable", "glDisableVertexAttribArray", "glDrawArrays", "glEnable",
    "glEnableVertexAttribArray", "glFinish", "glFlush", "glFramebufferTexture2D",
    "glGenBuffers", "glGenFramebuffers", "glGenTextures", "glGetAttribLocation",
    "glGetError", "glGetProgramInfoLog", "glGetProgramiv", "glGetShaderInfoLog",
    "glGetShaderiv", "glGetUniformLocation", "glLinkProgram", "glPixelStorei",
    "glReadPixels", "glScissor", "glShaderSource", "glTexImage2D", "glTexParameteri",
    "glTexSubImage2D", "glUniform1f", "glUniform1i", "glUniform2f", "glUniform3f",
    "glUniform4f", "glUniformMatrix4fv", "glUseProgram", "glVertexAttribPointer", "glViewport",
]


def find_tool(env_name: str, exe_name: str) -> str:
    env_val = os.environ.get(env_name)
    if env_val and os.path.isfile(env_val):
        return env_val
    llvm_bin = os.environ.get("LLVM_BIN")
    if llvm_bin:
        for cand in (pathlib.Path(llvm_bin) / exe_name, pathlib.Path(llvm_bin) / f"{exe_name}.exe"):
            if cand.is_file():
                return str(cand)
    found = shutil.which(exe_name)
    if found:
        return found
    for default_dir in (r"C:\Program Files\LLVM\bin", "/usr/bin", "/usr/local/bin"):
        for cand in (pathlib.Path(default_dir) / exe_name, pathlib.Path(default_dir) / f"{exe_name}.exe"):
            if cand.is_file():
                return str(cand)
    raise FileNotFoundError(f"Required tool not found: {exe_name} (set LLVM_BIN or {env_name})")


def resolve_qnx_target() -> pathlib.Path:
    env_sr = os.environ.get("QNX_SYSROOT")
    candidates = []
    if env_sr:
        p = pathlib.Path(env_sr)
        candidates.extend([p / "sdp" / "target" / "qnx6", p / "target" / "qnx6", p])
    candidates.extend([
        REPO_ROOT / "qnx-sysroot" / "sdp" / "target" / "qnx6",
        WORKSPACE / "touareg-m-dash" / "qnx-sysroot" / "sdp" / "target" / "qnx6",
    ])
    for c in candidates:
        if (c / "armle-v7" / "lib" / "libc.so.3").is_file():
            return c
    raise FileNotFoundError("QNX 6.6 ARMv7 sysroot not found; set QNX_SYSROOT")


def resolve_screen_inc(qnx_target: pathlib.Path) -> pathlib.Path:
    env_inc = os.environ.get("CLUSTER_SCREEN_INC")
    candidates = []
    if env_inc:
        candidates.append(pathlib.Path(env_inc))
    candidates.extend([
        REPO_ROOT / "qnx-sysroot" / "screen_inc",
        WORKSPACE / "touareg-m-dash" / "work" / "screen_inc",
        qnx_target / "usr" / "include",
    ])
    for c in candidates:
        if (c / "screen" / "screen.h").is_file() or (c / "EGL" / "egl.h").is_file():
            return c
    raise FileNotFoundError("QNX Screen/EGL headers not found; set CLUSTER_SCREEN_INC")


def resolve_official_dir() -> pathlib.Path | None:
    env_dir = os.environ.get("CLUSTER_OFFICIAL_DIR")
    candidates = []
    if env_dir:
        candidates.append(pathlib.Path(env_dir))
    candidates.extend([
        WORKSPACE / "Touareg_HiCar_Research" / "work" / "repos" / "touareg-cn-carplay-mods" / "USB" / "未选模块" / "VW_HUD_3_CarPlayCluster" / "Update",
    ])
    for c in candidates:
        if (c / "cl_render").is_file() and (c / "clusterd").is_file():
            return c
    return None


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    h.update(path.read_bytes())
    return h.hexdigest()


def inspect_elf(path: pathlib.Path) -> dict:
    data = path.read_bytes()
    assert data[:4] == b"\x7fELF", f"Not an ELF file: {path}"
    (
        e_type, e_machine, _e_ver, _e_entry, e_phoff, e_shoff,
        e_flags, _e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx
    ) = struct.unpack_from("<HHIIIIIHHHHHH", data, 16)

    pt_interp = ""
    for i in range(e_phnum):
        po = e_phoff + i * e_phentsize
        p_type, p_offset, _v, _p, p_filesz, _m, _f, _a = struct.unpack_from("<IIIIIIII", data, po)
        if p_type == 3:
            pt_interp = data[p_offset:p_offset + p_filesz].rstrip(b"\x00").decode("utf-8", "replace")

    shstr_off, shstr_sz = struct.unpack_from("<II", data, e_shoff + e_shstrndx * e_shentsize + 16)
    shstr = data[shstr_off:shstr_off + shstr_sz]

    def gstr(tbl: bytes, off: int) -> str:
        end = tbl.find(b"\x00", off)
        return tbl[off:end].decode("utf-8", "replace")

    secs = {}
    for i in range(e_shnum):
        so = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize = (
            struct.unpack_from("<IIIIIIIIII", data, so)
        )
        secs[gstr(shstr, sh_name)] = (sh_type, sh_offset, sh_size, sh_link, sh_entsize)

    _, dyn_off, dyn_sz, _, _ = secs[".dynamic"]
    _, dynstr_off, dynstr_sz, _, _ = secs[".dynstr"]
    dynstr = data[dynstr_off:dynstr_off + dynstr_sz]

    needed = []
    has_dt_hash = False
    has_dt_gnuhash = False
    for o in range(dyn_off, dyn_off + dyn_sz, 8):
        tag, val = struct.unpack_from("<II", data, o)
        if tag == 0:
            break
        if tag == 1:
            needed.append(gstr(dynstr, val))
        elif tag == 4:
            has_dt_hash = True
        elif tag == 0x6FFFFEF5:
            has_dt_gnuhash = True

    _, sym_off, sym_sz, _, sym_es = secs[".dynsym"]
    undef = set()
    for o in range(sym_off, sym_off + sym_sz, sym_es):
        st_name, _, _, _, _, st_shndx = struct.unpack_from("<IIIBBH", data, o)
        if st_shndx == 0 and st_name != 0:
            undef.add(gstr(dynstr, st_name))

    return {
        "size": len(data),
        "sha256": sha256_file(path),
        "type": e_type,
        "machine": e_machine,
        "flags": e_flags,
        "interp": pt_interp,
        "has_hash": (".hash" in secs) and has_dt_hash,
        "has_gnuhash": (".gnu.hash" in secs) and has_dt_gnuhash,
        "needed": needed,
        "undef": undef,
    }


def verify_elf_abi(label: str, built_path: pathlib.Path, expected_needed: list[str], official_path: pathlib.Path | None) -> dict:
    ours = inspect_elf(built_path)
    print(f"\n=== ELF ABI & SYMBOL AUDIT: {label} ===")
    print(f"  ours     : {ours['size']:,} B | sha256={ours['sha256']}")

    checks = [
        ("e_type",    ours["type"] == 2,                         f"{ours['type']} (ET_EXEC)"),
        ("e_machine", ours["machine"] == 40,                     f"{ours['machine']} (ARM)"),
        ("e_flags",   ours["flags"] == 0x05000200,               f"0x{ours['flags']:08x}"),
        ("PT_INTERP", ours["interp"] == "/usr/lib/ldqnx.so.2",   f"{ours['interp']}"),
        ("DT_HASH",   ours["has_hash"] is True,                  f"{ours['has_hash']} (gnu_hash={ours['has_gnuhash']})"),
        ("DT_NEEDED", ours["needed"] == expected_needed,         f"{ours['needed']}"),
    ]
    for name, ok, desc in checks:
        print(f"  [{'PASS' if ok else 'FAIL'}] {name:10s}: {desc}")
        assert ok, f"{label}: ABI check failed on {name}: {desc}"

    if official_path and official_path.is_file():
        off = inspect_elf(official_path)
        print(f"  official : {off['size']:,} B | sha256={off['sha256']}")
        extra = sorted(ours["undef"] - off["undef"])
        print(f"  undef count : ours={len(ours['undef'])} vs official={len(off['undef'])}")
        print(f"  extra undef : {extra}")
        assert len(extra) == 0, f"{label}: unexpected extra undefined symbols: {extra}"
        print(f"  [PASS] {label}: 100% ABI MATCH & 0 EXTRA UNDEFINED SYMBOLS!")
    else:
        print(f"  [PASS] {label}: standalone QNX 6.6 ELF ABI checks passed (undef={len(ours['undef'])})")
    return ours


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    OBJ.mkdir(parents=True, exist_ok=True)

    clang = find_tool("CLANG", "clang")
    lld = find_tool("LLD", "ld.lld")
    qnx_target = resolve_qnx_target()
    screen_inc = resolve_screen_inc(qnx_target)
    official_dir = resolve_official_dir()

    res_dir = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
    lib_dir = qnx_target / "armle-v7" / "lib"
    usr_lib_dir = qnx_target / "armle-v7" / "usr" / "lib"
    inc_dir = qnx_target / "usr" / "include"

    prefix_maps = [
        f"-ffile-prefix-map={str(ROOT)}=.",
        f"-ffile-prefix-map={str(REPO_ROOT)}=/work",
        f"-ffile-prefix-map={str(qnx_target)}=/sdk",
        f"-ffile-prefix-map={str(screen_inc)}=/sdk/screen_inc",
        f"-ffile-prefix-map={res_dir}=/clang",
    ]

    cf = [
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
        "-nostdinc",
        "-I" + str(SRC_ROOT / "common"),
        "-isystem", os.path.join(res_dir, "include"),
        "-isystem", str(screen_inc),
        "-isystem", str(inc_dir),
        "-fno-stack-protector",
        "-Wno-format",
    ] + prefix_maps

    # 1. Generate QNX stub shared libraries matching cl_render SONAMEs
    if official_dir:
        off_cl = inspect_elf(official_dir / "cl_render")
        screen_syms = sorted(s for s in off_cl["undef"] if s.startswith("screen_"))
        egl_syms = sorted(s for s in off_cl["undef"] if s.startswith("egl"))
        gles_syms = sorted(s for s in off_cl["undef"] if s.startswith("gl")) or FALLBACK_GLES_SYMS
    else:
        screen_syms = FALLBACK_SCREEN_SYMS
        egl_syms = FALLBACK_EGL_SYMS
        gles_syms = FALLBACK_GLES_SYMS

    stubs = {
        "libscreen.so.1": screen_syms,
        "libEGL.so.1": egl_syms,
        "libz.so.2": ["uncompress"],
        "libGLESv2.so.2": gles_syms,
    }
    for soname, syms in stubs.items():
        cfile = OBJ / (soname + ".c")
        ofile = OBJ / (soname + ".o")
        sofile = OBJ / soname
        cfile.write_text("".join(f"void {s}(void) {{}}\n" for s in syms), encoding="utf-8")
        subprocess.check_call([clang] + cf + ["-c", str(cfile), "-o", str(ofile)])
        subprocess.check_call([
            lld, "-m", "armelf_linux_eabi", "--hash-style=both",
            "-shared", "-soname", soname, "-o", str(sofile), str(ofile),
        ])

    # 2. Compile QuickJS
    qjs_cf = [
        "--target=armv7a-none-eabi",
        "-mfloat-abi=softfp",
        "-mfpu=neon",
        "-mthumb",
        "-fPIC",
        "-Os",
        "-fwrapv",
        "-DNDEBUG",
        "-DQJS_NO_ATOMICS",
        '-DCONFIG_VERSION="2026-06-04"',
        "-D__QNX__",
        "-D__QNXNTO__",
        "-D__ARM__",
        "-D__LITTLEENDIAN__",
        "-nostdinc",
        "-I" + str(SRC_CL / "qnx_math_clean"),
        "-I" + str(SRC_ROOT / "common"),
        "-I" + str(SRC_CL / "quickjs"),
        "-isystem", os.path.join(res_dir, "include"),
        "-isystem", str(screen_inc),
        "-isystem", str(inc_dir),
        "-fno-stack-protector",
        "-Wno-format",
        "-w",
    ] + prefix_maps
    qjs_objs = []
    for f in ("quickjs", "dtoa", "libregexp", "libunicode", "cutils"):
        obj = OBJ / f"qjs_{f}.o"
        print(f"[CC] quickjs/{f}.c")
        subprocess.check_call([clang] + qjs_cf + ["-c", str(SRC_CL / "quickjs" / f"{f}.c"), "-o", str(obj)])
        qjs_objs.append(str(obj))

    # 3. Compile iccoa_crop.c (-Wall -Wextra -Werror), cluster.c, shim.c
    iccoa_crop_o = OBJ / "iccoa_crop.o"
    cluster_o = OBJ / "cluster.o"
    shim_o = OBJ / "shim.o"

    print("[CC] cl_render/iccoa_crop.c (-Wall -Wextra -Werror)")
    subprocess.check_call([
        clang] + cf + [
        "-DNDEBUG", "-fvisibility=hidden",
        "-Wall", "-Wextra", "-Werror",
        "-I" + str(SRC_CL),
        "-c", str(SRC_CL / "iccoa_crop.c"),
        "-o", str(iccoa_crop_o),
    ])

    print("[CC] cl_render/cluster.c (with v23_gles.c)")
    subprocess.check_call([
        clang] + cf + [
        "-DNDEBUG", "-DQJS_NO_ATOMICS",
        "-I" + str(SRC_CL / "qnx_math_clean"),
        "-DUSE_SCREEN_BLIT", "-DUSE_DASH",
        "-I" + str(SRC_CL),
        "-include", str(SRC_CL / "glchar.h"),
        "-w", "-c", str(SRC_CL / "cluster.c"),
        "-o", str(cluster_o),
    ])

    print("[CC] cl_render/shim.c")
    subprocess.check_call([
        clang] + cf + [
        "-fvisibility=hidden",
        "-c", str(SRC_CL / "shim.c"),
        "-o", str(shim_o),
    ])

    # 4. Link cl_render
    cl_out = OUT / "cl_render"
    print("[LD] out/cl_render")
    subprocess.check_call([
        lld, "-m", "armelf_linux_eabi",
        "--hash-style=both",
        "--no-as-needed",
        "--no-rosegment",
        "-z", "norelro",
        "-z", "max-page-size=65536",
        "--strip-all",
        "-o", str(cl_out),
        "--dynamic-linker=/usr/lib/ldqnx.so.2",
        str(lib_dir / "crt1.o"),
        str(lib_dir / "crti.o"),
        str(lib_dir / "crtbegin.o"),
        "-L" + str(lib_dir), "-L" + str(usr_lib_dir),
        str(cluster_o), str(iccoa_crop_o), str(shim_o),
    ] + qjs_objs + [
        str(OBJ / "libscreen.so.1"),
        str(OBJ / "libEGL.so.1"),
        str(OBJ / "libz.so.2"),
        str(OBJ / "libGLESv2.so.2"),
        str(lib_dir / "libm.so.2"),
        str(lib_dir / "libc.so.3"),
        str(lib_dir / "crtend.o"),
        str(lib_dir / "crtn.o"),
    ])

    # 5. Compile and link clusterd
    cd_o = OBJ / "clusterd.o"
    cd_out = OUT / "clusterd"
    print("[CC] clusterd/clusterd.c")
    subprocess.check_call([
        clang] + cf + [
        "-fvisibility=hidden",
        "-I" + str(SRC_CL),
        "-c", str(SRC_CD / "clusterd.c"),
        "-o", str(cd_o),
    ])

    print("[LD] out/clusterd")
    subprocess.check_call([
        lld, "-m", "armelf_linux_eabi",
        "--hash-style=both",
        "--no-rosegment",
        "-z", "norelro",
        "-z", "max-page-size=65536",
        "--strip-all",
        "-o", str(cd_out),
        "--dynamic-linker=/usr/lib/ldqnx.so.2",
        str(lib_dir / "crt1.o"),
        str(lib_dir / "crti.o"),
        str(lib_dir / "crtbegin.o"),
        "-L" + str(lib_dir), "-L" + str(usr_lib_dir),
        str(cd_o),
        str(lib_dir / "libc.so.3"),
        str(lib_dir / "crtend.o"),
        str(lib_dir / "crtn.o"),
    ])

    # 6. Strict ELF & Symbol Audit
    verify_elf_abi(
        "cl_render", cl_out,
        ["libscreen.so.1", "libEGL.so.1", "libz.so.2", "libGLESv2.so.2", "libm.so.2", "libc.so.3"],
        (official_dir / "cl_render") if official_dir else None,
    )
    verify_elf_abi(
        "clusterd", cd_out,
        ["libc.so.3"],
        (official_dir / "clusterd") if official_dir else None,
    )

    # 7. Verify zero host path leakage in stripped ELF binaries
    leak_tokens = (b"C:\\Users", b"C:/Users", b"Administrator", b"antigravity")
    for label, bin_path in (("cl_render", cl_out), ("clusterd", cd_out)):
        raw = bin_path.read_bytes()
        hits = [tok.decode("ascii", "replace") for tok in leak_tokens if tok in raw]
        assert not hits, f"{label}: host path leak detected: {hits}"
        print(f"  [PASS] {label}: 0 host path leaks verified")

    print("\n[ALL PASS] optional/cluster QNX 6.6 ARMv7 build & ELF ABI audit succeeded!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
