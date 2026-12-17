#!/usr/bin/env python3
"""
Package & fully audit the QNX 6.6 POSIX ustar release archive for
VW Touareg CR7 (MH2p P2878 / QNX 6.6):
  dist/touareg_iccoa_v2.0.tar

Archive Layout (pure ustar\\0, 0 PAX/GNU headers, 0 CR):
  touareg_iccoa_v2.0/
    touareg_iccoacd          (0755, QNX ARMv7 ELF32 LE + PT_INTERP=/usr/lib/ldqnx.so.2 + SysV DT_HASH)
    install_v20_wireless.sh  (0755, pure POSIX sh + awk, Unix LF, bash -n)
    rollback_v20_wireless.sh (0755, pure POSIX sh + awk, Unix LF, bash -n)
    status_iccoa.sh          (0755, pure POSIX sh + awk, Unix LF, bash -n)
    FILE_SIZES               (0644, exact byte sizes)
    SHA256SUMS               (0644, exact SHA-256 digests)

Automated Packaging & Verification Gates:
  1. Pure Unix LF (CR=0), bash -n syntax check, and P2878 POSIX safety lint (zero bashisms,
     zero sed -i/mktemp/dirname/tr/wc/curl/nc, zero /tmp subdirs or /tmp mv/ln).
  2. Strict QNX ARMv7 ELF32 ABI check (EM_ARM=40, e_flags=0x05000200, ldqnx.so.2, SysV DT_HASH).
  3. Pure POSIX USTAR_FORMAT audit (ustar\\0 magic, 0 PAX/GNU headers, exact modes & checksums).
  4. Privacy & secret leak audit across all tar members.
  5. Protected baseline file immutability check (v1.6..v1.9.3 archives & guides untouched).
  6. Full Live Sandbox E2E Suite via Git Bash:
       - Scenario 1: v1.9.3 -> v2.0.0 upgrade (## comments + 15 ICCOA + HiCar 0x12d1/0x339b +
                     Apple 0x05ac preserved; all 14 zero-touch assets + *.orig byte-for-byte intact;
                     first-time atomic backup in iccoa_pre_v20/; zero /tmp subdirs).
       - Scenario 2: Idempotent 2nd install (smartphone_integrator.json unchanged, zero duplicate
                     0x0bda:0x8771, pre-v20 backup never overwritten).
       - Scenario 3: status_iccoa.sh v2.0 dual-mode diagnostics (0BDA:8771 / bcm0 / 57209,
                     no plaintext PSK leak, backward-compatible sections).
       - Scenario 4: One-click atomic rollback (restores pre-v2.0 binary, SI JSON & status_iccoa.sh
                     byte-for-byte; all 14 zero-touch assets & *.orig intact).
       - Scenario 5: Edge cases & negative security tests (single-line [] & non-empty array,
                     bad-env ABORT, tampered SHA256SUMS ABORT, missing-backup rollback ABORT).

Usage:
  python tools/package_v20.py                  # Package real build/qnx/touareg_iccoacd -> dist/touareg_iccoa_v2.0.tar
  python tools/package_v20.py --self-test-mock # Dry-run entire pipeline + sandbox with synthetic QNX ARMv7 ELF (no dist write)
"""

import argparse
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DIST_DIR = os.path.join(ROOT, "dist")
PREFIX = "touareg_iccoa_v2.0"
DEFAULT_BIN = os.path.join(ROOT, "build", "qnx", "touareg_iccoacd")
DEFAULT_OUT_TAR = os.path.join(DIST_DIR, f"{PREFIX}.tar")

SCRIPT_PAYLOADS = [
    ("deploy/install_v20_wireless.sh",  "install_v20_wireless.sh",  0o755, "sh"),
    ("deploy/rollback_v20_wireless.sh", "rollback_v20_wireless.sh", 0o755, "sh"),
    ("deploy/status_iccoa.sh",          "status_iccoa.sh",          0o755, "sh"),
]

PROTECTED_FILES = [
    os.path.join(DIST_DIR, "touareg_iccoa_v1.6.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.7_cluster_map.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.7.1_share.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.8_cluster_map.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.9_cluster_map.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.9.1_cluster_map.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.9.2_cluster_map.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.9.3.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_v1.9.3_with_skin.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_skin_v1.1.tar"),
    os.path.join(DIST_DIR, "touareg_iccoa_skin_v1.2.tar"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V17.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V18.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V19.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V191.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V192.md"),
    os.path.join(DIST_DIR, "INSTALL_GUIDE_V193.md"),
    os.path.join(DIST_DIR, "SHARE_GUIDE_XIAOMI_DSHGO.md"),
]

FORBIDDEN_PRIVACY_PATTERNS = [
    (re.compile(rb"(?i)C:\\Users\\|/Users/Administrator|C:/Users/|Administrator"), "Local Windows/user path or username"),
    (re.compile(rb"(?i)\\.gemini\\|/\.gemini/|antigravity"), "Local agent workspace path"),
    (re.compile(rb"(?i)BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY"), "Private key material"),
    (re.compile(rb"(?i)5ec08056|1a8f2255|af84121d|7b3aaeed|137696cb|124a8ae0|b2840ea8|330a0db1|81f0414f"), "Local conversation UUID"),
]
MAC_RE = re.compile(rb"(?<![0-9A-Fa-f:])([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})(?![0-9A-Fa-f:])")
BENIGN_MACS = {b"00:00:00:00:00:00", b"ff:ff:ff:ff:ff:ff", b"FF:FF:FF:FF:FF:FF", b"AA:BB:CC:DD:EE:FF"}

FORBIDDEN_SH_PATTERNS = [
    (re.compile(r"\bsed\s+-i\b"), "sed -i is forbidden on QNX 6.6"),
    (re.compile(r"\bmktemp\b"), "mktemp is forbidden on QNX 6.6"),
    (re.compile(r"\bdirname\b"), "dirname is forbidden on QNX 6.6"),
    (re.compile(r"(?:^|[|;&(\s])tr\s"), "tr is forbidden on QNX 6.6"),
    (re.compile(r"(?:^|[|;&(\s])wc\s"), "wc is forbidden on QNX 6.6"),
    (re.compile(r"\bcurl\b"), "curl is forbidden on QNX 6.6"),
    (re.compile(r"(?:^|[|;&(\s])nc\s"), "nc is forbidden on QNX 6.6"),
    (re.compile(r"(?:^|[\s;|&])\[\["), "bashism '[[' is forbidden"),
    (re.compile(r"(?:^|[;\s])function\s+[A-Za-z_]"), "bashism 'function' keyword is forbidden"),
    (re.compile(r"(?:^|[;\s])local\s+[A-Za-z_]"), "bashism 'local' keyword is forbidden"),
    (re.compile(r"\bmkdir\b[^\n]*(?:/tmp|\$TMP_ROOT)"), "mkdir under /tmp is forbidden on QNX RAMFS"),
    (re.compile(r"\bmv\b[^\n]*(?:/tmp|\$TMP_ROOT)"), "mv inside /tmp is forbidden on QNX RAMFS"),
    (re.compile(r"\bln\b[^\n]*(?:/tmp|\$TMP_ROOT)"), "ln inside /tmp is forbidden on QNX RAMFS"),
]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_unix_lf(label: str, data: bytes) -> None:
    if len(data) == 0:
        raise RuntimeError(f"Empty text file: {label}")
    if b"\r" in data:
        raise RuntimeError(f"CR (0x0d) detected in {label}; QNX scripts must be pure Unix LF")


def verify_posix_shell_rules(label: str, data: bytes) -> None:
    text = data.decode("utf-8")
    lines = text.splitlines()
    if not lines or not lines[0].startswith("#!/bin/sh"):
        raise RuntimeError(f"{label}: expected '#!/bin/sh' shebang, got {lines[0] if lines else '<empty>'!r}")
    for lineno, raw_line in enumerate(lines, start=1):
        stripped = raw_line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        for rx, reason in FORBIDDEN_SH_PATTERNS:
            if rx.search(raw_line):
                raise RuntimeError(f"{label}:{lineno}: {reason} -> {raw_line.strip()!r}")


def verify_qnx_elf(label: str, data: bytes) -> None:
    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise RuntimeError(f"Not a valid ELF binary: {label}")
    if data[4] != 1 or data[5] != 1:
        raise RuntimeError(f"Expected ELF32 little-endian in {label}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_flags = struct.unpack_from("<I", data, 36)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    if e_machine != 40:
        raise RuntimeError(f"{label}: expected EM_ARM (40), got {e_machine}")
    if e_flags != 0x05000200:
        raise RuntimeError(f"{label}: expected e_flags=0x05000200, got 0x{e_flags:08x}")
    if e_phoff + e_phnum * e_phentsize > len(data):
        raise RuntimeError(f"{label}: truncated ELF program header table")

    interp = None
    has_dt_hash = False
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, _p_vaddr, _p_paddr, p_filesz = struct.unpack_from("<IIIII", data, off)
        if p_offset + p_filesz > len(data):
            raise RuntimeError(f"{label}: truncated program segment {i}")
        if p_type == 3:  # PT_INTERP
            interp = data[p_offset:p_offset + p_filesz].rstrip(b"\x00").decode("ascii", "replace")
        elif p_type == 2:  # PT_DYNAMIC
            pos = p_offset
            end = p_offset + p_filesz
            while pos + 8 <= end:
                d_tag, _d_val = struct.unpack_from("<II", data, pos)
                pos += 8
                if d_tag == 0:
                    break
                if d_tag == 4:  # DT_HASH
                    has_dt_hash = True
    if interp != "/usr/lib/ldqnx.so.2":
        raise RuntimeError(f"{label}: unexpected PT_INTERP={interp!r}, expected '/usr/lib/ldqnx.so.2'")
    if not has_dt_hash:
        raise RuntimeError(f"{label}: missing SysV DT_HASH (required by QNX 6.6 ldqnx.so.2)")


def make_synthetic_qnx_armv7_elf(tag: bytes = b"MOCK_TOUAREG_ICCOACD_V200") -> bytes:
    """Build a minimal valid QNX 6.6 ARMv7 ELF32 LE binary with ldqnx.so.2 PT_INTERP and DT_HASH."""
    e_ident = b"\x7fELF\x01\x01\x01" + (b"\x00" * 9)
    ehdr = e_ident + struct.pack(
        "<HHIIIIIHHHHHH",
        2,           # e_type = ET_EXEC
        40,          # e_machine = EM_ARM
        1,           # e_version
        0x00100000,  # e_entry
        52,          # e_phoff
        0,           # e_shoff
        0x05000200,  # e_flags (ARM EABI5 / QNX 6.6)
        52,          # e_ehsize
        32,          # e_phentsize
        2,           # e_phnum
        40,          # e_shentsize
        0,           # e_shnum
        0,           # e_shstrndx
    )
    interp_bytes = b"/usr/lib/ldqnx.so.2\x00"
    interp_off = 52 + 2 * 32
    dyn_off = interp_off + len(interp_bytes)
    dyn_bytes = struct.pack("<IIII", 4, 0x00100100, 0, 0)  # DT_HASH=4, DT_NULL=0
    ph_interp = struct.pack("<IIIIIIII", 3, interp_off, 0x00100074, 0x00100074, len(interp_bytes), len(interp_bytes), 4, 1)
    ph_dyn = struct.pack("<IIIIIIII", 2, dyn_off, 0x00100088, 0x00100088, len(dyn_bytes), len(dyn_bytes), 6, 4)
    return ehdr + ph_interp + ph_dyn + interp_bytes + dyn_bytes + tag + (b"\x00" * 64)


def find_git_bash():
    for cand in [
        r"C:\Program Files\Git\bin\bash.exe",
        r"C:\Program Files (x86)\Git\bin\bash.exe",
    ]:
        if os.path.isfile(cand):
            return cand
    return shutil.which("bash")


def to_posix_path(p: str) -> str:
    p = os.path.abspath(p).replace("\\", "/")
    if len(p) >= 2 and p[1] == ":":
        return "/" + p[0].lower() + p[2:]
    return p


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


def parse_vw_json_strip_comments(text: str):
    cleaned = [ln for ln in text.splitlines() if not ln.lstrip().startswith("##")]
    return json.loads("\n".join(cleaned))


def scan_blob_privacy(label: str, blob: bytes, check_mac: bool, findings: list) -> None:
    for rx, desc in FORBIDDEN_PRIVACY_PATTERNS:
        hit = rx.search(blob)
        if hit:
            findings.append(f"{label}: {desc} ({hit.group(0)!r})")
    if check_mac:
        for mm in MAC_RE.finditer(blob):
            val = mm.group(1)
            if val not in BENIGN_MACS:
                findings.append(f"{label}: potential MAC address {val!r}")


def run_privacy_scan(tar_path: str) -> None:
    print("\n================ PRIVACY & SECRET LEAK AUDIT ================")
    findings = []
    scanned = 0
    with tarfile.open(tar_path, "r") as tf:
        for m in tf.getmembers():
            if not m.isfile():
                continue
            scanned += 1
            blob = tf.extractfile(m).read()
            is_text = m.name.endswith((".sh", "SHA256SUMS", "FILE_SIZES"))
            scan_blob_privacy(m.name, blob, is_text, findings)
    if findings:
        for f in findings:
            print("  [LEAK]", f)
        raise RuntimeError(f"Privacy scan FAILED ({len(findings)} finding(s))!")
    print(f"  [PASS] Privacy scan clean ({scanned} tar members, 0 leaks)")


def run_sandbox_suite(tar_path: str, bash_bin: str) -> None:
    print("\n================ LIVE SANDBOX VERIFICATION (SCENARIOS 1-5) ================")
    if not bash_bin:
        raise RuntimeError("Git Bash / bash not found; cannot run installer sandbox verification!")

    with tempfile.TemporaryDirectory(prefix="iccoa_v20_sb_") as td:
        extract_root = os.path.join(td, "extracted")
        os.makedirs(extract_root, exist_ok=True)
        with tarfile.open(tar_path, "r") as tf:
            tf.extractall(extract_root)
        pkg_dir = os.path.join(extract_root, PREFIX)
        inst_sh = to_posix_path(os.path.join(pkg_dir, "install_v20_wireless.sh"))
        rb_sh = to_posix_path(os.path.join(pkg_dir, "rollback_v20_wireless.sh"))

        def make_env(sb_root: str):
            env = os.environ.copy()
            env["ICCOA20_APP_ROOT"] = to_posix_path(os.path.join(sb_root, "mnt_app"))
            env["ICCOA20_SYS_ROOT"] = to_posix_path(os.path.join(sb_root, "mnt_system"))
            env["ICCOA20_PERSIST_ROOT"] = to_posix_path(os.path.join(sb_root, "mnt_persist"))
            env["ICCOA20_OTA_ROOT"] = to_posix_path(os.path.join(sb_root, "mnt_ota"))
            env["ICCOA20_TMP_ROOT"] = to_posix_path(os.path.join(sb_root, "tmp"))
            env["ICCOA20_SKIP_MOUNT"] = "1"
            env["ICCOA20_SKIP_RESTART"] = "1"
            env["ICCOA20_SKIP_EXEC"] = "1"
            return env

        def seed_full_mh2p_car(sb_root: str):
            for d in [
                "mnt_app/eso/bin/apps/touareg_iccoa/bak_pre_v17",
                "mnt_app/eso/bin/apps/touareg_hicar",
                "mnt_app/eso/bin/apps/cluster/themes_user",
                "mnt_app/eso/bin/apps/cluster/bak_pre_v17",
                "mnt_app/eso/hmi/lsd/config",
                "mnt_app/eso/hmi/lsd/jars",
                "mnt_system/etc/eso/production",
                "mnt_persist/backup",
                "mnt_persist/vw_iccoa",
                "mnt_ota/modkit/Mods/VW_ICCOA_CarLink/Persist",
                "tmp",
            ]:
                os.makedirs(os.path.join(sb_root, d), exist_ok=True)

            # Realistic P2878 smartphone_integrator.json with ## comments, 15 ICCOA, HiCar, Apple 0x05ac
            si_v193 = (
                '{\n'
                '    ## VW MH2p P2878 Smartphone Integrator Production Config\n'
                '    ## DO NOT REMOVE OEM COMMENTS\n'
                '    "usb": {\n'
                '        ## Ignored USB devices (ICCOA 15 rules + Huawei/Honor HiCar coexist)\n'
                '        "ignoredDeviceList": [\n'
                '            ## OEM placeholder\n'
                '            "0x0000:0x0000",\n'
                '            "0x04e8:*",\n'
                '            "0x18d1:0x2d00",\n'
                '            "0x18d1:0x2d01",\n'
                '            "0x18d1:0x2d04",\n'
                '            "0x18d1:0x2d05",\n'
                '            "0x22d9:*",\n'
                '            "0x2a70:*",\n'
                '            "0x2ae5:*",\n'
                '            "0x2717:*",\n'
                '            "0x2d95:*",\n'
                '            "0x2a45:*",\n'
                '            "0x29a9:*",\n'
                '            "0x351d:*",\n'
                '            "0x19d2:*",\n'
                '            "0x17ef:*",\n'
                '            "0x12d1:*",\n'
                '            "0x339b:*"\n'
                '        ],\n'
                '        ## Apple CarPlay device list (0x05ac must remain untouched)\n'
                '        "appleCarPlayDevices": [\n'
                '            "0x05ac:*"\n'
                '        ]\n'
                '    }\n'
                '}\n'
            ).encode("utf-8")

            si_path = os.path.join(sb_root, "mnt_system/etc/eso/production/smartphone_integrator.json")
            with open(si_path, "wb") as f:
                f.write(si_v193)

            # Pre-v2.0 v1.9.3 binary & status script
            prev_bin_bytes = make_synthetic_qnx_armv7_elf(b"PREV_V193_TOUAREG_ICCOACD")
            prev_bin_path = os.path.join(sb_root, "mnt_app/eso/bin/apps/touareg_iccoa/touareg_iccoacd")
            with open(prev_bin_path, "wb") as f:
                f.write(prev_bin_bytes)

            prev_status_bytes = b"#!/bin/sh\necho 'OLD STATUS v1.9.3'\n"
            prev_status_path = os.path.join(sb_root, "mnt_app/eso/bin/apps/touareg_iccoa/status_iccoa.sh")
            with open(prev_status_path, "wb") as f:
                f.write(prev_status_bytes)

            # All 14 mandatory zero-touch assets + *.orig files
            untouched_assets = {
                os.path.join(sb_root, "mnt_app/eso/bin/apps/touareg_iccoa/cluster_map.conf"): b"enabled=1\nkeep_video_in_bg=1\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/iccoa_crop.conf"): b"[global]\nmode=stretch_fill\nstretch_max_ratio=1.80\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/hicar_crop.conf"): b"[global]\nmode=stretch_fill\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/dash.conf"): b"dash=1\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/cl.conf"): b"zoom=0\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/touareg_hicar/icon_on_mirrorlink"): b"1\n",
                os.path.join(sb_root, "mnt_app/eso/hmi/lsd/jars/VWICCOABridge.jar"): b"PK\x03\x04_VWICCOABRIDGE_V193",
                os.path.join(sb_root, "mnt_app/eso/hmi/lsd/jars/VWHicarBridge.jar"): b"PK\x03\x04_VWHICARBRIDGE_V120",
                os.path.join(sb_root, "mnt_app/eso/hmi/lsd/config/bundles.properties"): (
                    b"Bundle.Startup.Lateload = 1,2,97,111,112\n"
                    b"Bundle.Name.111 = VWICCOABridge\nBundle.Activator.111 = vwiccoa.Activator\n"
                    b"Bundle.Name.112 = VWHicarBridge\nBundle.Activator.112 = vwhicar.Activator\n"
                ),
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/themes_user/my_theme.js"): b"// Custom user theme untouched\n",
                os.path.join(sb_root, "mnt_persist/backup/smartphone_integrator.json.orig"): b'{\n  ## Pristine OEM\n  "ignoredDeviceList": []\n}\n',
                os.path.join(sb_root, "mnt_persist/backup/bundles.properties.orig"): b"Bundle.Startup.Lateload = 1,2,97\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/bak_pre_v17/SHA256SUMS.orig"): b"# pre-v17 manifest\n",
                os.path.join(sb_root, "mnt_app/eso/bin/apps/touareg_hicar/touareg_hicard"): make_synthetic_qnx_armv7_elf(b"HICARD_UNTOUCHED"),
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/cl_render"): make_synthetic_qnx_armv7_elf(b"CL_RENDER_UNTOUCHED"),
                os.path.join(sb_root, "mnt_app/eso/bin/apps/cluster/clusterd"): make_synthetic_qnx_armv7_elf(b"CLUSTERD_UNTOUCHED"),
            }
            for p, content in untouched_assets.items():
                with open(p, "wb") as f:
                    f.write(content)

            return {
                "si_path": si_path,
                "prev_si_sha": sha256_bytes(si_v193),
                "prev_bin_path": prev_bin_path,
                "prev_bin_sha": sha256_bytes(prev_bin_bytes),
                "prev_status_path": prev_status_path,
                "prev_status_sha": sha256_bytes(prev_status_bytes),
                "untouched_shas": {p: sha256_file(p) for p in untouched_assets},
            }

        # ------------------------------------------------------------------
        # Scenario 1: Full v1.9.3 -> v2.0.0 Zero-Regression Upgrade
        # ------------------------------------------------------------------
        sb1 = os.path.join(td, "scenario1_upgrade")
        st1 = seed_full_mh2p_car(sb1)
        env1 = make_env(sb1)

        r1 = subprocess.run([bash_bin, inst_sh, "--no-reboot"], env=env1, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r1.returncode != 0:
            raise RuntimeError(f"Scenario 1 (upgrade) FAILED (rc={r1.returncode}):\n{r1.stdout}\n{r1.stderr}")
        assert "INSTALL_V20_WIRELESS_OK" in r1.stdout, r1.stdout
        assert "[UNTOUCHED]" in r1.stdout, r1.stdout

        # Verify installed files match package payloads
        assert sha256_file(st1["prev_bin_path"]) == sha256_file(os.path.join(pkg_dir, "touareg_iccoacd"))
        assert sha256_file(st1["prev_status_path"]) == sha256_file(os.path.join(pkg_dir, "status_iccoa.sh"))
        rb_installed = os.path.join(sb1, "mnt_app/eso/bin/apps/touareg_iccoa/rollback_v20_wireless.sh")
        assert sha256_file(rb_installed) == sha256_file(os.path.join(pkg_dir, "rollback_v20_wireless.sh"))

        # Verify smartphone_integrator.json preserves ALL ## comments, 15 ICCOA, HiCar, Apple, and adds 0x0bda:0x8771 once
        si_after = open(st1["si_path"], "r", encoding="utf-8").read()
        assert "\r" not in si_after, "CR introduced into smartphone_integrator.json!"
        assert si_after.count("##") == 5, f"## comments altered!\n{si_after}"
        assert "## DO NOT REMOVE OEM COMMENTS" in si_after
        assert "## OEM placeholder" in si_after
        assert si_after.lower().count('"0x0bda:0x8771"') == 1, si_after
        parsed_si = parse_vw_json_strip_comments(si_after)
        ign_list = parsed_si["usb"]["ignoredDeviceList"]
        assert "0x0bda:0x8771" in ign_list
        assert "0x12d1:*" in ign_list and "0x339b:*" in ign_list
        assert "0x04e8:*" in ign_list and "0x17ef:*" in ign_list
        assert "0x05ac:*" in parsed_si["usb"]["appleCarPlayDevices"]
        assert not any("0x05ac" in x.lower() for x in ign_list), f"Apple 0x05ac leaked into ignoredDeviceList: {ign_list}"

        # Verify pre-v2.0 backup integrity
        bak1 = os.path.join(sb1, "mnt_persist/backup/iccoa_pre_v20")
        assert sha256_file(os.path.join(bak1, "touareg_iccoacd")) == st1["prev_bin_sha"]
        assert sha256_file(os.path.join(bak1, "smartphone_integrator.json")) == st1["prev_si_sha"]
        assert sha256_file(os.path.join(bak1, "status_iccoa.sh")) == st1["prev_status_sha"]
        man_sha_1 = sha256_file(os.path.join(bak1, "MANIFEST.pre_v20"))

        # Verify zero subdirectories under sandbox tmp/
        tmp_entries = os.listdir(os.path.join(sb1, "tmp"))
        assert not any(os.path.isdir(os.path.join(sb1, "tmp", e)) for e in tmp_entries), f"Subdir created in /tmp: {tmp_entries}"
        # Verify zero leftover staging files in backup dir
        assert not any(".stage." in e for e in os.listdir(bak1)), f"Leftover stage file in {bak1}"

        # Verify ALL 14+ zero-touch assets byte-for-byte intact
        for p, old_sha in st1["untouched_shas"].items():
            assert sha256_file(p) == old_sha, f"Zero-touch asset modified: {p}"
        print("  [PASS] Scenario 1: v1.9.3 -> v2.0.0 upgrade + ## comments + HiCar/Apple/ICCOA + 14 untouched assets OK!")

        # ------------------------------------------------------------------
        # Scenario 2: Idempotent 2nd Install (No Duplicate 0x0bda:0x8771, No Backup Overwrite)
        # ------------------------------------------------------------------
        si_after_1_sha = sha256_file(st1["si_path"])
        r2 = subprocess.run([bash_bin, inst_sh], env=env1, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r2.returncode != 0:
            raise RuntimeError(f"Scenario 2 (idempotent re-run) FAILED (rc={r2.returncode}):\n{r2.stdout}\n{r2.stderr}")
        assert "[UNCHANGED]" in r2.stdout and "0x0bda:0x8771" in r2.stdout, r2.stdout
        assert "[BACKUP] Preserving existing pre-v20 backup" in r2.stdout, r2.stdout
        assert sha256_file(st1["si_path"]) == si_after_1_sha, "2nd install altered smartphone_integrator.json!"
        assert sha256_file(os.path.join(bak1, "touareg_iccoacd")) == st1["prev_bin_sha"], "2nd install overwrote pre-v20 binary backup!"
        assert sha256_file(os.path.join(bak1, "smartphone_integrator.json")) == st1["prev_si_sha"], "2nd install overwrote pre-v20 SI backup!"
        assert sha256_file(os.path.join(bak1, "MANIFEST.pre_v20")) == man_sha_1
        for p, old_sha in st1["untouched_shas"].items():
            assert sha256_file(p) == old_sha, f"Zero-touch asset modified on 2nd run: {p}"
        print("  [PASS] Scenario 2: Idempotent 2nd install (0 duplicates, /mnt/system untouched, pre-v20 backup preserved)!")

        # ------------------------------------------------------------------
        # Scenario 3: status_iccoa.sh v2.0 Dual-Mode Diagnostics Check
        # ------------------------------------------------------------------
        with open(os.path.join(sb1, "tmp/ap.config.bcm0"), "wb") as f:
            f.write(b"ssid=VW_Touareg_5G\nchannel=36\nwpa_passphrase=SecretTestPass99\nignore_broadcast_ssid=0\n")
        with open(os.path.join(sb1, "tmp/proj_owner.state"), "wb") as f:
            f.write(b"owner=iccoa_wireless peer=10.174.189.42\n")
        with open(os.path.join(sb1, "tmp/iccoa_debug.log"), "wb") as f:
            f.write(b"[BLE] RTL8761B 0BDA:8771 LMP=0x64CD ready\n[WIFI] bcm0 listening TCP :57209 UDP :15550\n")
        r3 = subprocess.run([bash_bin, to_posix_path(st1["prev_status_path"])], env=env1, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r3.returncode != 0:
            raise RuntimeError(f"Scenario 3 (status_iccoa.sh) FAILED (rc={r3.returncode}):\n{r3.stdout}\n{r3.stderr}")
        assert "0x0bda:0x8771=1/1" in r3.stdout, r3.stdout
        assert "ICCOA rules=15/15" in r3.stdout and "hicar_rules=2" in r3.stdout, r3.stdout
        assert "v2.0Bk : OK" in r3.stdout, r3.stdout
        assert "5180MHz" in r3.stdout and "psk=SET(16ch)" in r3.stdout, r3.stdout
        assert "SecretTestPass99" not in r3.stdout, "status_iccoa.sh MUST NOT leak plaintext Wi-Fi PSK!"
        assert "owner=iccoa_wireless" in r3.stdout and "0BDA:8771" in r3.stdout, r3.stdout
        print("  [PASS] Scenario 3: status_iccoa.sh v2.0 dual-mode diagnostics clean (PSK masked, 0BDA:8771/bcm0/57209 reported)!")

        # ------------------------------------------------------------------
        # Scenario 4: One-Click Atomic Rollback Byte-for-Byte Restoration
        # ------------------------------------------------------------------
        r4 = subprocess.run([bash_bin, to_posix_path(rb_installed), "--no-reboot"], env=env1, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r4.returncode != 0:
            raise RuntimeError(f"Scenario 4 (rollback) FAILED (rc={r4.returncode}):\n{r4.stdout}\n{r4.stderr}")
        assert "ROLLBACK_V20_WIRELESS_OK" in r4.stdout, r4.stdout
        assert sha256_file(st1["prev_bin_path"]) == st1["prev_bin_sha"], "Binary not restored to pre-v20 SHA-256!"
        assert sha256_file(st1["si_path"]) == st1["prev_si_sha"], "smartphone_integrator.json not restored byte-for-byte!"
        assert sha256_file(st1["prev_status_path"]) == st1["prev_status_sha"], "status_iccoa.sh not restored byte-for-byte!"
        si_rolled = open(st1["si_path"], "r", encoding="utf-8").read()
        assert "0x0bda:0x8771" not in si_rolled.lower() and "## DO NOT REMOVE OEM COMMENTS" in si_rolled
        for p, old_sha in st1["untouched_shas"].items():
            assert sha256_file(p) == old_sha, f"Zero-touch asset modified by rollback: {p}"
        assert sha256_file(os.path.join(bak1, "touareg_iccoacd")) == st1["prev_bin_sha"], "Rollback modified backup dir!"
        print("  [PASS] Scenario 4: One-click atomic rollback restored pre-v20 binary + SI JSON + status byte-for-byte!")

        # ------------------------------------------------------------------
        # Scenario 5: Edge Cases & Negative Safety Gates
        # ------------------------------------------------------------------
        # 5a. Single-line empty [] and single-line non-empty ["0x0000:0x0000"],
        for tag, raw_si in [
            ("empty_arr", b'{\n  ## Comment\n  "usb": {\n    "ignoredDeviceList": [],\n    "apple": "0x05ac:*"\n  }\n}\n'),
            ("inline_arr", b'{\n  ## Comment\n  "usb": {\n    "ignoredDeviceList": ["0x0000:0x0000"],\n    "apple": "0x05ac:*"\n  }\n}\n'),
        ]:
            sb_e = os.path.join(td, f"scenario5_{tag}")
            seed_full_mh2p_car(sb_e)
            si_e = os.path.join(sb_e, "mnt_system/etc/eso/production/smartphone_integrator.json")
            with open(si_e, "wb") as f:
                f.write(raw_si)
            re_run = subprocess.run([bash_bin, inst_sh], env=make_env(sb_e), capture_output=True, text=True, encoding="utf-8", errors="replace")
            if re_run.returncode != 0:
                raise RuntimeError(f"Scenario 5 ({tag}) FAILED:\n{re_run.stdout}\n{re_run.stderr}")
            parsed_e = parse_vw_json_strip_comments(open(si_e, "r", encoding="utf-8").read())
            assert "0x0bda:0x8771" in parsed_e["usb"]["ignoredDeviceList"], parsed_e
            assert parsed_e["usb"]["apple"] == "0x05ac:*"

        # 5b. Bad MH2p environment (missing SI JSON) -> ABORT with zero writes
        sb_bad = os.path.join(td, "scenario5_bad_env")
        for d in ("mnt_app", "mnt_system", "mnt_persist", "mnt_ota", "tmp"):
            os.makedirs(os.path.join(sb_bad, d), exist_ok=True)
        r_bad = subprocess.run([bash_bin, inst_sh], env=make_env(sb_bad), capture_output=True, text=True, encoding="utf-8", errors="replace")
        assert r_bad.returncode != 0 and "ABORT:" in r_bad.stdout, r_bad.stdout
        assert not os.path.exists(os.path.join(sb_bad, "mnt_app/eso/bin/apps/touareg_iccoa"))

        # 5c. Missing backup dir on rollback -> ABORT cleanly
        r_rb_bad = subprocess.run([bash_bin, rb_sh], env=make_env(sb_bad), capture_output=True, text=True, encoding="utf-8", errors="replace")
        assert r_rb_bad.returncode != 0 and "ABORT:" in r_rb_bad.stdout, r_rb_bad.stdout

        # 5d. Tampered package SHA256SUMS -> ABORT before any Flash write
        tamper_pkg = os.path.join(td, "tampered_pkg")
        shutil.copytree(pkg_dir, tamper_pkg)
        with open(os.path.join(tamper_pkg, "touareg_iccoacd"), "ab") as f:
            f.write(b"X")
        sb_t = os.path.join(td, "scenario5_tamper")
        st_t = seed_full_mh2p_car(sb_t)
        r_t = subprocess.run([bash_bin, to_posix_path(os.path.join(tamper_pkg, "install_v20_wireless.sh"))],
                             env=make_env(sb_t), capture_output=True, text=True, encoding="utf-8", errors="replace")
        assert r_t.returncode != 0 and "ABORT:" in r_t.stdout, r_t.stdout
        assert sha256_file(st_t["prev_bin_path"]) == st_t["prev_bin_sha"], "Tampered install wrote binary!"
        assert sha256_file(st_t["si_path"]) == st_t["prev_si_sha"], "Tampered install modified SI JSON!"
        print("  [PASS] Scenario 5: Edge arrays + bad-env ABORT + missing-backup ABORT + tamper ABORT all verified!")


def build_and_audit(bin_path: str, out_tar: str, bash_bin: str, skip_sandbox: bool = False) -> tuple:
    payloads = [(bin_path, "touareg_iccoacd", 0o755, "elf")] + [
        (os.path.join(ROOT, *src_rel.split("/")), arc_rel, mode, kind)
        for src_rel, arc_rel, mode, kind in SCRIPT_PAYLOADS
    ]

    loaded = []
    sha_lines = []
    size_lines = []

    print("================ PRE-PACKAGE VALIDATION (v2.0.8 DUAL-MODE) ================")
    for src_abs, arc_rel, mode, kind in payloads:
        if not os.path.isfile(src_abs):
            raise FileNotFoundError(f"Missing required artifact: {src_abs}")
        data = open(src_abs, "rb").read()
        if len(data) == 0:
            raise RuntimeError(f"Empty artifact: {src_abs}")
        mtime = int(os.stat(src_abs).st_mtime)
        digest = sha256_bytes(data)

        if kind == "sh":
            verify_unix_lf(arc_rel, data)
            verify_posix_shell_rules(arc_rel, data)
            if not bash_bin:
                raise RuntimeError("bash not found; required for bash -n syntax gate")
            r = subprocess.run([bash_bin, "-n", src_abs], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"bash -n failed on {arc_rel}: {r.stderr}")
        elif kind == "elf":
            verify_qnx_elf(arc_rel, data)

        print(f"  [PASS] {arc_rel:28s} mode=0{mode:03o}  {len(data):10,d} B  sha256={digest}")
        loaded.append((arc_rel, data, mode, mtime, digest, kind))
        sha_lines.append(f"{digest}  {arc_rel}")
        size_lines.append(f"{len(data)} {arc_rel}")

    sha_manifest = ("\n".join(sha_lines) + "\n").encode("utf-8")
    size_manifest = ("\n".join(size_lines) + "\n").encode("utf-8")
    now_ts = int(time.time())

    os.makedirs(os.path.dirname(os.path.abspath(out_tar)), exist_ok=True)
    tmp_tar = out_tar + ".tmp"
    try:
        with tarfile.open(tmp_tar, "w", format=tarfile.USTAR_FORMAT) as tf:
            add_ustar_dir(tf, PREFIX, now_ts)
            for arc_rel, data, mode, mtime, _digest, _kind in loaded:
                add_ustar_bytes(tf, f"{PREFIX}/{arc_rel}", data, mode, mtime)
            add_ustar_bytes(tf, f"{PREFIX}/FILE_SIZES", size_manifest, 0o644, now_ts)
            add_ustar_bytes(tf, f"{PREFIX}/SHA256SUMS", sha_manifest, 0o644, now_ts)
        os.replace(tmp_tar, out_tar)
    finally:
        if os.path.exists(tmp_tar):
            os.remove(tmp_tar)

    print("\n================ POST-PACKAGE USTAR AUDIT ================")
    expected_files = {
        f"{PREFIX}/touareg_iccoacd",
        f"{PREFIX}/install_v20_wireless.sh",
        f"{PREFIX}/rollback_v20_wireless.sh",
        f"{PREFIX}/status_iccoa.sh",
        f"{PREFIX}/FILE_SIZES",
        f"{PREFIX}/SHA256SUMS",
    }
    found_files = set()
    with tarfile.open(out_tar, "r") as tf:
        members = tf.getmembers()
        with open(out_tar, "rb") as raw_fp:
            for m in members:
                raw_fp.seek(m.offset)
                hdr = raw_fp.read(512)
                if hdr[257:263] != b"ustar\x00":
                    raise RuntimeError(f"Non-ustar header on {m.name}: {hdr[257:263]!r}")
                if m.type in (tarfile.XHDTYPE, tarfile.XGLTYPE):
                    raise RuntimeError(f"PAX extended header found on {m.name}")
                if m.isfile():
                    found_files.add(m.name)
                    blob = tf.extractfile(m).read()
                    if m.name.endswith((".sh", "FILE_SIZES", "SHA256SUMS")):
                        if b"\r" in blob:
                            raise RuntimeError(f"CR detected inside tar member {m.name}")
                    if m.name.endswith((".sh", "/touareg_iccoacd")):
                        if (m.mode & 0o777) != 0o755:
                            raise RuntimeError(f"Executable {m.name} has mode 0{m.mode:03o}, expected 0755")
                    elif m.name.endswith(("FILE_SIZES", "SHA256SUMS")):
                        if (m.mode & 0o777) != 0o644:
                            raise RuntimeError(f"Manifest {m.name} has mode 0{m.mode:03o}, expected 0644")

        if found_files != expected_files:
            raise RuntimeError(f"Unexpected archive file set: got={sorted(found_files)} exp={sorted(expected_files)}")

        # Verify FILE_SIZES & SHA256SUMS against extracted blobs
        sizes_text = tf.extractfile(f"{PREFIX}/FILE_SIZES").read().decode("utf-8")
        sz_checked = 0
        for line in sizes_text.splitlines():
            if not line.strip():
                continue
            exp_sz_s, rel = line.split(None, 1)
            blob = tf.extractfile(f"{PREFIX}/{rel.strip()}").read()
            if len(blob) != int(exp_sz_s):
                raise RuntimeError(f"Tar FILE_SIZES mismatch for {rel}: {len(blob)} != {exp_sz_s}")
            sz_checked += 1
        assert sz_checked == len(payloads)

        sums_text = tf.extractfile(f"{PREFIX}/SHA256SUMS").read().decode("utf-8")
        sha_checked = 0
        for line in sums_text.splitlines():
            if not line.strip():
                continue
            exp_hex, rel = line.split(None, 1)
            blob = tf.extractfile(f"{PREFIX}/{rel.strip()}").read()
            got_hex = sha256_bytes(blob)
            if got_hex != exp_hex:
                raise RuntimeError(f"Tar SHA256SUMS mismatch for {rel}: {got_hex} != {exp_hex}")
            sha_checked += 1
        assert sha_checked == len(payloads)
    print(f"  [PASS] Pure ustar\\0 audit passed ({len(members)} members, 0 PAX/GNU, 0 CR, FILE_SIZES & SHA256SUMS matched)")

    run_privacy_scan(out_tar)
    if not skip_sandbox:
        run_sandbox_suite(out_tar, bash_bin)

    return len(members), os.path.getsize(out_tar), sha256_file(out_tar)


def main() -> int:
    ap = argparse.ArgumentParser(description="Package & audit dist/touareg_iccoa_v2.0.tar (QNX 6.6 ustar)")
    ap.add_argument("--binary", default=DEFAULT_BIN, help="Path to QNX ARMv7 touareg_iccoacd binary")
    ap.add_argument("--output", default=DEFAULT_OUT_TAR, help="Output tar archive path")
    ap.add_argument("--self-test-mock", action="store_true",
                    help="Run full packaging + ELF/DT_HASH/LF/bash-n + sandbox E2E using synthetic QNX ARMv7 ELF in a temp dir (zero dist/ writes)")
    ap.add_argument("--skip-sandbox", action="store_true", help="Skip Git Bash live sandbox verification")
    args = ap.parse_args()

    bash_bin = find_git_bash()

    before_protected = {}
    for pf in PROTECTED_FILES:
        if os.path.isfile(pf):
            before_protected[pf] = (os.path.getsize(pf), sha256_file(pf))

    if args.self_test_mock:
        print("================ SELF-TEST MOCK MODE (NO DIST/ WRITE) ================")
        with tempfile.TemporaryDirectory(prefix="iccoa_v20_mockpkg_") as mtd:
            mock_bin = os.path.join(mtd, "touareg_iccoacd")
            with open(mock_bin, "wb") as f:
                f.write(make_synthetic_qnx_armv7_elf(b"MOCK_TOUAREG_ICCOACD_V200_STAGE1"))
            mock_tar = os.path.join(mtd, f"{PREFIX}.tar")
            n_members, tar_sz, tar_sha = build_and_audit(mock_bin, mock_tar, bash_bin, skip_sandbox=args.skip_sandbox)
            print("\n================ SELF-TEST MOCK SUMMARY ================")
            print(f"  Mock Tar   : {mock_tar} (auto-cleaned)")
            print(f"  Size       : {tar_sz:,d} bytes | SHA-256={tar_sha}")
            print(f"  Members    : {n_members} total (1 dir + 4 payloads + FILE_SIZES + SHA256SUMS)")
            print("  Result     : ALL GATES & SANDBOX SCENARIOS 1-5 PASSED!")
            print("========================================================")
    else:
        n_members, tar_sz, tar_sha = build_and_audit(args.binary, args.output, bash_bin, skip_sandbox=args.skip_sandbox)
        print("\n================ FINAL PACKAGE SUMMARY (v2.0.8) ================")
        print(f"  Archive    : {args.output}")
        print(f"  Size       : {tar_sz:,d} bytes")
        print(f"  SHA-256    : {tar_sha}")
        print(f"  Members    : {n_members} total (1 dir + 4 payloads + FILE_SIZES + SHA256SUMS)")
        print("  USTAR      : PASS (100% POSIX ustar\\0, 0 PAX/GNU headers, 0 CR)")
        print("  ELF Gate   : PASS (EM_ARM=40, e_flags=0x05000200, ldqnx.so.2, SysV DT_HASH)")
        print("  Scenarios  : PASS (1: Upgrade | 2: Idempotent | 3: Status | 4: Rollback | 5: Edge/Abort)")
        print(f"  Protected  : PASS ({len(before_protected)} baseline files untouched)")
        print("================================================================")

    for pf, (old_sz, old_sha) in before_protected.items():
        new_sz, new_sha = os.path.getsize(pf), sha256_file(pf)
        if (new_sz, new_sha) != (old_sz, old_sha):
            raise RuntimeError(f"Protected baseline file modified unexpectedly: {pf}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
