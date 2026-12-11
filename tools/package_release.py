#!/usr/bin/env python3
"""
Package & verify the standalone pure-ICCOA POSIX ustar release archive for
VW Touareg CR7 (MH2p QNX 6.6):
  dist/touareg_iccoa_v1.9.2.tar

Contains ONLY ICCOA CarLink components (zero external/personal plugins):
  - touareg_iccoacd (QNX 6.6 ARMv7 softfp ELF)
  - VWICCOABridge.jar (Java 1.4 / IBM J9 -jcl:foun11 OSGi bundle)
  - install_iccoa.sh / uninstall_iccoa.sh / status_iccoa.sh / modkit_persist_install.sh
  - cluster_map.conf (enabled=0 standalone center-screen default)
  - SHA256SUMS / FILE_SIZES
"""

import argparse
import hashlib
import io
import os
import re
import struct
import subprocess
import sys
import tarfile
import time
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DIST_DIR = os.path.join(ROOT, "dist")
VERSION = "1.9.2"
PREFIX = f"touareg_iccoa_v{VERSION}"
OUT_TAR = os.path.join(DIST_DIR, f"{PREFIX}.tar")

PAYLOADS = [
    ("deploy/install_iccoa.sh",             "install_iccoa.sh",             0o755, "sh"),
    ("deploy/uninstall_iccoa.sh",           "uninstall_iccoa.sh",           0o755, "sh"),
    ("deploy/status_iccoa.sh",              "status_iccoa.sh",              0o755, "sh"),
    ("deploy/modkit_persist_install.sh",    "modkit_persist_install.sh",    0o755, "sh"),
    ("deploy/cluster_map.conf",             "cluster_map.conf",             0o644, "conf"),
    ("build/qnx/touareg_iccoacd",           "touareg_iccoacd",              0o755, "elf"),
    ("java_bridge/dist/VWICCOABridge.jar",  "VWICCOABridge.jar",            0o644, "jar"),
]

FORBIDDEN_PRIVACY_PATTERNS = [
    (re.compile(rb"(?i)C:\\Users\\|/Users/Administrator|C:/Users/|Administrator"), "Local Windows/user path"),
    (re.compile(rb"(?i)\.gemini|antigravity"), "Local agent workspace path"),
    (re.compile(rb"(?i)BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY"), "Private key material"),
]
MAC_RE = re.compile(rb"(?<![0-9A-Fa-f:])([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})(?![0-9A-Fa-f:])")
BENIGN_MACS = {b"00:00:00:00:00:00", b"ff:ff:ff:ff:ff:ff", b"FF:FF:FF:FF:FF:FF", b"AA:BB:CC:DD:EE:FF"}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def verify_unix_lf(path: str, data: bytes) -> None:
    if not data:
        raise RuntimeError(f"Empty text file: {path}")
    if b"\r" in data:
        raise RuntimeError(f"CR (0x0d) detected in {path}; QNX scripts must be pure Unix LF")


def verify_qnx_elf(path: str, data: bytes) -> None:
    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise RuntimeError(f"Not a valid ELF binary: {path}")
    if data[4] != 1 or data[5] != 1:
        raise RuntimeError(f"Expected ELF32 little-endian in {path}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_flags = struct.unpack_from("<I", data, 36)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    if e_machine != 40:
        raise RuntimeError(f"{path}: expected EM_ARM (40), got {e_machine}")
    if e_flags != 0x05000200:
        raise RuntimeError(f"{path}: expected e_flags=0x05000200, got 0x{e_flags:08x}")
    interp = None
    has_dt_hash = False
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, _va, _pa, p_filesz = struct.unpack_from("<IIIII", data, off)
        if p_type == 3:
            interp = data[p_offset:p_offset + p_filesz].rstrip(b"\x00").decode("ascii", "replace")
        elif p_type == 2:
            pos = p_offset
            end = p_offset + p_filesz
            while pos + 8 <= end:
                d_tag, _d_val = struct.unpack_from("<II", data, pos)
                pos += 8
                if d_tag == 0:
                    break
                if d_tag == 4:
                    has_dt_hash = True
    if interp != "/usr/lib/ldqnx.so.2":
        raise RuntimeError(f"{path}: unexpected PT_INTERP={interp!r}")
    if not has_dt_hash:
        raise RuntimeError(f"{path}: missing SysV DT_HASH")


def verify_java14_jar(path: str) -> int:
    cls_count = 0
    saw_ver = False
    with zipfile.ZipFile(path, "r") as zf:
        for info in zf.infolist():
            if "osgi" in info.filename.lower() or "test" in info.filename.lower():
                raise RuntimeError(f"{path}: unexpected JAR entry {info.filename}")
            if info.filename == "META-INF/MANIFEST.MF":
                mf = zf.read(info.filename).decode("utf-8", "replace")
                if f"Bundle-Version: {VERSION}" in mf:
                    saw_ver = True
            if info.filename.endswith(".class"):
                raw = zf.read(info.filename)
                if len(raw) < 8 or raw[:4] != b"\xca\xfe\xba\xbe":
                    raise RuntimeError(f"{path}: invalid class magic in {info.filename}")
                _minor, major = struct.unpack_from(">HH", raw, 4)
                if major > 48:
                    raise RuntimeError(f"{path}: {info.filename} has major={major} (> 48 / Java 1.4)")
                cls_count += 1
    if cls_count < 1:
        raise RuntimeError(f"{path}: empty JAR")
    if not saw_ver:
        raise RuntimeError(f"{path}: MANIFEST.MF missing Bundle-Version: {VERSION}")
    return cls_count


def add_ustar_dir(tf: tarfile.TarFile, arcname: str, mtime: int) -> None:
    ti = tarfile.TarInfo(name=arcname.rstrip("/") + "/")
    ti.type = tarfile.DIRTYPE
    ti.mode = 0o755
    ti.mtime = mtime
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    tf.addfile(ti)


def add_ustar_bytes(tf: tarfile.TarFile, arcname: str, data: bytes, mode: int, mtime: int) -> None:
    ti = tarfile.TarInfo(name=arcname)
    ti.size = len(data)
    ti.mtime = mtime
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    tf.addfile(ti, io.BytesIO(data))


def scan_privacy(label: str, blob: bytes, check_mac: bool, findings: list) -> None:
    for rx, desc in FORBIDDEN_PRIVACY_PATTERNS:
        hit = rx.search(blob)
        if hit:
            findings.append(f"{label}: {desc} ({hit.group(0)!r})")
    if check_mac:
        for mm in MAC_RE.finditer(blob):
            if mm.group(1) not in BENIGN_MACS:
                findings.append(f"{label}: potential MAC {mm.group(1)!r}")


def main() -> int:
    ap = argparse.ArgumentParser(description=f"Package pure ICCOA {PREFIX}.tar")
    ap.add_argument("--bin", default=None, help="Optional override path to touareg_iccoacd ELF")
    ap.add_argument("--jar", default=None, help="Optional override path to VWICCOABridge.jar")
    args = ap.parse_args()

    os.makedirs(DIST_DIR, exist_ok=True)
    bash_bin = None
    for cand in (r"C:\Program Files\Git\bin\bash.exe", "/bin/sh"):
        if os.path.isfile(cand):
            bash_bin = cand
            break

    loaded = []
    sha_lines = []
    size_lines = []
    print(f"================ PACKAGING PURE ICCOA v{VERSION} ================")
    for src_rel, arc_rel, mode, kind in PAYLOADS:
        if kind == "elf" and args.bin:
            src_abs = os.path.abspath(args.bin)
        elif kind == "jar" and args.jar:
            src_abs = os.path.abspath(args.jar)
        else:
            src_abs = os.path.join(ROOT, *src_rel.split("/"))
        if not os.path.isfile(src_abs):
            raise FileNotFoundError(f"Missing required artifact: {src_abs}")
        data = open(src_abs, "rb").read()
        mtime = int(os.stat(src_abs).st_mtime)
        digest = sha256_bytes(data)

        if kind in ("sh", "conf"):
            verify_unix_lf(src_abs, data)
            if kind == "sh" and bash_bin:
                r = subprocess.run([bash_bin, "-n", src_abs], capture_output=True, text=True)
                if r.returncode != 0:
                    raise RuntimeError(f"sh syntax check failed on {src_rel}: {r.stderr}")
        elif kind == "elf":
            verify_qnx_elf(src_abs, data)
        elif kind == "jar":
            cls_cnt = verify_java14_jar(src_abs)
            print(f"  [JAR OK] {arc_rel} ({cls_cnt} classes, 100% major<=48, Bundle-Version {VERSION})")

        print(f"  [PASS] {arc_rel:28s} mode=0{mode:03o}  {len(data):9,d} B  sha256={digest}")
        loaded.append((arc_rel, data, mode, mtime))
        sha_lines.append(f"{digest}  {arc_rel}")
        size_lines.append(f"{len(data)} {arc_rel}")

    sha_manifest = ("\n".join(sha_lines) + "\n").encode("utf-8")
    size_manifest = ("\n".join(size_lines) + "\n").encode("utf-8")
    now_ts = int(time.time())

    with tarfile.open(OUT_TAR, "w", format=tarfile.USTAR_FORMAT) as tf:
        add_ustar_dir(tf, PREFIX, now_ts)
        for arc_rel, data, mode, mtime in loaded:
            add_ustar_bytes(tf, f"{PREFIX}/{arc_rel}", data, mode, mtime)
        add_ustar_bytes(tf, f"{PREFIX}/SHA256SUMS", sha_manifest, 0o644, now_ts)
        add_ustar_bytes(tf, f"{PREFIX}/FILE_SIZES", size_manifest, 0o644, now_ts)

    findings = []
    with tarfile.open(OUT_TAR, "r") as tf:
        with open(OUT_TAR, "rb") as raw_fp:
            for m in tf.getmembers():
                raw_fp.seek(m.offset)
                if raw_fp.read(512)[257:263] != b"ustar\x00":
                    raise RuntimeError(f"Non-ustar header on {m.name}")
                if m.isfile():
                    blob = tf.extractfile(m).read()
                    is_text = m.name.endswith((".sh", ".conf", "SHA256SUMS", "FILE_SIZES"))
                    scan_privacy(m.name, blob, is_text, findings)
                    if m.name.endswith(".jar"):
                        with zipfile.ZipFile(io.BytesIO(blob), "r") as zf:
                            for zi in zf.infolist():
                                scan_privacy(f"{m.name}!{zi.filename}", zf.read(zi.filename), False, findings)

    if findings:
        raise RuntimeError("Privacy scan FAILED:\n  " + "\n  ".join(findings))

    tar_sha = sha256_bytes(open(OUT_TAR, "rb").read())
    print("================ PURE ICCOA RELEASE SUMMARY ================")
    print(f"  Archive : {OUT_TAR}")
    print(f"  Size    : {os.path.getsize(OUT_TAR):,d} bytes")
    print(f"  SHA-256 : {tar_sha}")
    print("  Audit   : PASS (POSIX ustar, QNX ELF, Java 1.4, 0 privacy leaks)")
    print("============================================================")
    return 0


if __name__ == "__main__":
    sys.exit(main())
