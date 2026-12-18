#!/usr/bin/env python3
"""
Build & cryptographically audit standalone stock-car single-USB ModKit flash packages
for VW Touareg CR7 (MH2p / QNX 6.6):
  1. dist/touareg_iccoa_usb_v2.0.8.zip           (One-USB Install / Upgrade package)
  2. dist/touareg_iccoa_uninstall_usb_v2.0.8.zip (One-USB Lossless Uninstall package)

Bundles unmodified upstream LawPaul/MH2p_SD_ModKit (CC BY-NC-SA 4.0) Data/ + Meta/
alongside pure ICCOA CarLink v2.0.8 dual-mode payloads (GPL-2.0) with strict SHA-1,
Unix LF, QNX ELF ABI, Java 1.4 bytecode, shell syntax, and privacy verification gates.

v2.0.8 USB flow is two-stage (stock car -> full dual-mode):
  update_install.sh -> install_iccoa.sh (base: jar + binary + rules + bundle + persist)
                     -> install_v20_wireless.sh (dual-mode: binary + RTL8761B BLE rule)
The v2.0.8 wireless installer self-verifies its payload via FILE_SIZES + SHA256SUMS
manifests generated here (touareg_iccoacd + install_v20_wireless.sh + rollback_v20_wireless.sh
+ status_iccoa.sh). VWICCOABridge.jar remains Bundle-Version 1.9.3 (v2.0.8 is zero-touch on it).
"""

import argparse
import hashlib
import io
import json
import os
import re
import struct
import subprocess
import sys
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DIST_DIR = os.path.join(ROOT, "dist")
VERSION = "2.0.8"
# VWICCOABridge.jar is NOT bumped for v2.0.8 (install_v20_wireless.sh is zero-touch on it);
# it stays at Bundle-Version 1.9.3. The package file names carry VERSION, the JAR check uses this.
JAR_BUNDLE_VERSION = "1.9.3"

OUT_INSTALL_ZIP = os.path.join(DIST_DIR, f"touareg_iccoa_usb_v{VERSION}.zip")
OUT_UNINSTALL_ZIP = os.path.join(DIST_DIR, f"touareg_iccoa_uninstall_usb_v{VERSION}.zip")

FORBIDDEN_PRIVACY_PATTERNS = [
    (re.compile(rb"(?i)C:\\Users\\|/Users/Administrator|C:/Users/|Administrator"), "Local Windows/user path"),
    (re.compile(rb"(?i)\.gemini|antigravity"), "Local agent workspace path"),
    (re.compile(rb"(?i)BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY"), "Private key material"),
]
MAC_RE = re.compile(rb"(?<![0-9A-Fa-f:])([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})(?![0-9A-Fa-f:])")
BENIGN_MACS = {b"00:00:00:00:00:00", b"ff:ff:ff:ff:ff:ff", b"FF:FF:FF:FF:FF:FF", b"AA:BB:CC:DD:EE:FF"}


def sha1_bytes(data: bytes) -> str:
    return hashlib.sha1(data).hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def verify_unix_lf(label: str, data: bytes) -> None:
    if not data:
        raise RuntimeError(f"Empty text file: {label}")
    if b"\r" in data:
        raise RuntimeError(f"CR (0x0d) detected in {label}; QNX/ModKit scripts & manifests must be pure Unix LF")


def verify_qnx_elf(label: str, data: bytes) -> None:
    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise RuntimeError(f"Not a valid ELF binary: {label}")
    if data[4] != 1 or data[5] != 1:
        raise RuntimeError(f"Expected ELF32 LE: {label}")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_flags = struct.unpack_from("<I", data, 36)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    if e_machine != 40 or e_flags != 0x05000200:
        raise RuntimeError(f"{label}: bad ARM/QNX flags (machine={e_machine}, flags=0x{e_flags:08x})")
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
                d_tag, _ = struct.unpack_from("<II", data, pos)
                pos += 8
                if d_tag == 0:
                    break
                if d_tag == 4:
                    has_dt_hash = True
    if interp != "/usr/lib/ldqnx.so.2" or not has_dt_hash:
        raise RuntimeError(f"{label}: invalid QNX dynamic headers (interp={interp!r}, dt_hash={has_dt_hash})")


def verify_java14_jar(label: str, data: bytes) -> int:
    cls_count = 0
    saw_ver = False
    with zipfile.ZipFile(io.BytesIO(data), "r") as zf:
        for info in zf.infolist():
            if "osgi" in info.filename.lower() or "test" in info.filename.lower():
                raise RuntimeError(f"{label}: unexpected JAR entry {info.filename}")
            if info.filename == "META-INF/MANIFEST.MF":
                mf = zf.read(info.filename).decode("utf-8", "replace")
                if f"Bundle-Version: {JAR_BUNDLE_VERSION}" in mf:
                    saw_ver = True
            if info.filename.endswith(".class"):
                raw = zf.read(info.filename)
                if len(raw) < 8 or raw[:4] != b"\xca\xfe\xba\xbe":
                    raise RuntimeError(f"{label}: invalid class magic in {info.filename}")
                _minor, major = struct.unpack_from(">HH", raw, 4)
                if major > 48:
                    raise RuntimeError(f"{label}: {info.filename} major={major} (> 48)")
                cls_count += 1
    if cls_count < 1 or not saw_ver:
        raise RuntimeError(f"{label}: invalid JAR (classes={cls_count}, ver_ok={saw_ver})")
    return cls_count


def load_and_verify_modkit(modkit_dir: str) -> tuple[dict[str, bytes], bytes]:
    """Load unmodified Data/ + Meta/ + LICENSE.md from LawPaul/MH2p_SD_ModKit and verify every signed SHA-1."""
    files: dict[str, bytes] = {}
    for top in ("Data", "Meta"):
        base = os.path.join(modkit_dir, top)
        if not os.path.isdir(base):
            raise FileNotFoundError(f"Missing {top}/ inside MH2p_SD_ModKit dir: {modkit_dir}")
        for r, _, fns in os.walk(base):
            for fn in sorted(fns):
                full = os.path.join(r, fn)
                rel = os.path.relpath(full, modkit_dir).replace("\\", "/")
                raw = open(full, "rb").read()
                if rel.endswith((".sh", ".txt", ".mnf", ".cks")):
                    verify_unix_lf(f"MH2p_SD_ModKit/{rel}", raw)
                files[rel] = raw

    if len(files) != 15:
        raise RuntimeError(f"Expected 15 Data/+Meta/ files in MH2p_SD_ModKit, found {len(files)}")

    # Cryptographically verify every file listed in ExceptionList installer.txt
    el_inst_key = "Data/ExceptionList.fec_2017327-0730/0/installer.txt"
    el_inst = json.loads(files[el_inst_key].decode("utf-8"))
    for op in el_inst["Operations"]:
        for entry in op["Files"]:
            k = f"Data/ExceptionList.fec_2017327-0730/0/{entry['Source']}"
            raw = files[k]
            if len(raw) != entry["FileSize"] or sha1_bytes(raw) != entry["CheckSum"][0]:
                raise RuntimeError(
                    f"SWDL SHA-1/size mismatch on {k}: got ({len(raw)}, {sha1_bytes(raw)}) "
                    f"want ({entry['FileSize']}, {entry['CheckSum'][0]})"
                )

    # Cryptographically verify MMX2P_POSTSCRIPT modkit.sh
    ps_inst_key = "Data/MMX2P_POSTSCRIPT.script_2021623-0210/0/installer.txt"
    ps_inst = json.loads(files[ps_inst_key].decode("utf-8"))
    for sc in ps_inst["Scripts"]:
        k = f"Data/MMX2P_POSTSCRIPT.script_2021623-0210/0/{sc['Path']}"
        raw = files[k]
        if len(raw) != sc["Length"] or sha1_bytes(raw) != sc["CheckSum"][0]:
            raise RuntimeError(
                f"SWDL script SHA-1/size mismatch on {k}: got ({len(raw)}, {sha1_bytes(raw)}) "
                f"want ({sc['Length']}, {sc['CheckSum'][0]})"
            )

    sig_key = "Meta/auto.mnf_cks_S.sig"
    if sig_key not in files or len(files[sig_key]) < 500 or b"[ECU-Signature]" not in files[sig_key]:
        raise RuntimeError(f"Invalid or missing SWDL signature {sig_key}")
    verify_unix_lf(f"MH2p_SD_ModKit/{sig_key}", files[sig_key])

    mk_lic_path = os.path.join(modkit_dir, "LICENSE.md")
    if not os.path.isfile(mk_lic_path):
        raise FileNotFoundError(f"Missing LICENSE.md in {modkit_dir}")
    mk_lic = open(mk_lic_path, "rb").read()
    return files, mk_lic


def write_zip_entry(zf: zipfile.ZipFile, arcname: str, data: bytes, is_exec: bool = False) -> None:
    zi = zipfile.ZipInfo(arcname)
    zi.date_time = (2026, 12, 11, 0, 0, 0)
    zi.compress_type = zipfile.ZIP_DEFLATED
    mode = 0o100755 if is_exec else 0o100644
    zi.external_attr = (mode & 0xFFFF) << 16
    zf.writestr(zi, data)


def scan_privacy(label: str, blob: bytes, check_mac: bool, findings: list) -> None:
    for rx, desc in FORBIDDEN_PRIVACY_PATTERNS:
        hit = rx.search(blob)
        if hit:
            findings.append(f"{label}: {desc} ({hit.group(0)!r})")
    if check_mac:
        for mm in MAC_RE.finditer(blob):
            if mm.group(1) not in BENIGN_MACS:
                findings.append(f"{label}: potential MAC {mm.group(1)!r}")


def audit_zip(zip_path: str, expected_modkit: dict[str, bytes]) -> str:
    findings = []
    with zipfile.ZipFile(zip_path, "r") as zf:
        names = set(zf.namelist())
        for k, want in expected_modkit.items():
            if k not in names:
                raise RuntimeError(f"{zip_path}: missing signed ModKit file {k}")
            got = zf.read(k)
            if got != want:
                raise RuntimeError(f"{zip_path}: byte mismatch on signed ModKit file {k}")
        for info in zf.infolist():
            fn = info.filename
            if "__MACOSX" in fn or fn.endswith(".DS_Store") or "/._" in fn or fn.startswith("._"):
                raise RuntimeError(f"{zip_path}: forbidden macOS metadata file {fn}")
            if fn.endswith("/"):
                continue
            blob = zf.read(fn)
            if fn.endswith((".sh", ".conf", ".mnf", ".cks")) or fn.endswith("installer.txt"):
                verify_unix_lf(f"{os.path.basename(zip_path)}!{fn}", blob)
            if fn.startswith(("Mods/", "未选模块/")) or fn.endswith((".txt", ".md")):
                is_text = fn.endswith((".sh", ".conf", ".txt", ".md"))
                scan_privacy(f"{os.path.basename(zip_path)}!{fn}", blob, is_text, findings)
                if fn.endswith(".jar"):
                    with zipfile.ZipFile(io.BytesIO(blob), "r") as jf:
                        for ji in jf.infolist():
                            scan_privacy(f"{fn}!{ji.filename}", jf.read(ji.filename), False, findings)
    if findings:
        raise RuntimeError(f"Privacy audit FAILED on {zip_path}:\n  " + "\n  ".join(findings))
    return sha256_bytes(open(zip_path, "rb").read())


def main() -> int:
    ap = argparse.ArgumentParser(description=f"Build standalone single-USB ModKit packages for Touareg ICCOA v{VERSION}")
    ap.add_argument("--modkit-dir", required=True, help="Path to clean LF checkout of LawPaul/MH2p_SD_ModKit")
    ap.add_argument("--bin", default=os.path.join(ROOT, "build", "qnx", "touareg_iccoacd"), help="Path to QNX touareg_iccoacd ELF")
    ap.add_argument("--jar", default=os.path.join(ROOT, "java_bridge", "dist", "VWICCOABridge.jar"), help="Path to Java 1.4 VWICCOABridge.jar")
    ap.add_argument("--no-cluster-optional", action="store_true", help="Omit optional Display 4 cluster module from 未选模块/")
    args = ap.parse_args()

    os.makedirs(DIST_DIR, exist_ok=True)
    bash_bin = None
    for cand in (r"C:\Program Files\Git\bin\bash.exe", "/bin/sh"):
        if os.path.isfile(cand):
            bash_bin = cand
            break

    print(f"================ PACKAGING STANDALONE USB MODKIT v{VERSION} ================")
    modkit_files, modkit_license = load_and_verify_modkit(args.modkit_dir)
    print(f"  [PASS] MH2p_SD_ModKit signed base verified (15 files, all SWDL SHA-1 exact match)")

    # Load and verify ICCOA scripts & binaries
    sh_paths = {
        "update_install.sh":         os.path.join(ROOT, "deploy", "modkit_usb", "update_install.sh"),
        "update_uninstall.sh":       os.path.join(ROOT, "deploy", "modkit_usb", "update_uninstall.sh"),
        "install_iccoa.sh":          os.path.join(ROOT, "deploy", "install_iccoa.sh"),
        "uninstall_iccoa.sh":        os.path.join(ROOT, "deploy", "uninstall_iccoa.sh"),
        "status_iccoa.sh":           os.path.join(ROOT, "deploy", "status_iccoa.sh"),
        "modkit_persist_install.sh": os.path.join(ROOT, "deploy", "modkit_persist_install.sh"),
        "install_v20_wireless.sh":   os.path.join(ROOT, "deploy", "install_v20_wireless.sh"),
        "rollback_v20_wireless.sh":  os.path.join(ROOT, "deploy", "rollback_v20_wireless.sh"),
    }
    sh_bytes: dict[str, bytes] = {}
    for name, path in sh_paths.items():
        raw = open(path, "rb").read()
        verify_unix_lf(path, raw)
        if bash_bin:
            r = subprocess.run([bash_bin, "-n", path], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"Shell syntax check failed on {path}:\n{r.stderr}")
        sh_bytes[name] = raw
        print(f"  [PASS] {name:28s} {len(raw):9,d} B  LF+syntax OK")

    conf_bytes = open(os.path.join(ROOT, "deploy", "cluster_map.conf"), "rb").read()
    verify_unix_lf("deploy/cluster_map.conf", conf_bytes)

    bin_bytes = open(args.bin, "rb").read()
    verify_qnx_elf(args.bin, bin_bytes)
    print(f"  [PASS] {'touareg_iccoacd':28s} {len(bin_bytes):9,d} B  QNX ARMv7 ELF OK")

    jar_bytes = open(args.jar, "rb").read()
    cls_cnt = verify_java14_jar(args.jar, jar_bytes)
    print(f"  [PASS] {'VWICCOABridge.jar':28s} {len(jar_bytes):9,d} B  Java 1.4 ({cls_cnt} classes) OK")

    # Generate self-verifying manifests consumed by install_v20_wireless.sh Step 0 gate.
    # install_v20_wireless.sh resolves these against its own $SRC (the payload dir),
    # so entries are bare file names. Format matches package_v20.py: "<size> <name>" /
    # "<sha256>  <name>". touareg_iccoacd here is the v2.0.8 dual-mode binary.
    v20_manifest_payloads = [
        ("touareg_iccoacd",         bin_bytes),
        ("install_v20_wireless.sh", sh_bytes["install_v20_wireless.sh"]),
        ("rollback_v20_wireless.sh", sh_bytes["rollback_v20_wireless.sh"]),
        ("status_iccoa.sh",          sh_bytes["status_iccoa.sh"]),
    ]
    file_sizes_bytes = ("\n".join(f"{len(data)} {name}" for name, data in v20_manifest_payloads) + "\n").encode("utf-8")
    sha256sums_bytes = ("\n".join(f"{sha256_bytes(data)}  {name}" for name, data in v20_manifest_payloads) + "\n").encode("utf-8")
    print(f"  [PASS] {'FILE_SIZES/SHA256SUMS':28s} generated ({len(v20_manifest_payloads)} v2.0.8 payload entries)")

    gpl_license = open(os.path.join(ROOT, "LICENSE"), "rb").read()
    readme_usb_raw = open(os.path.join(ROOT, "deploy", "modkit_usb", "README_USB_CN.txt"), "rb").read()
    # UTF-8 with BOM + CRLF for Windows Notepad friendliness (non-QNX doc file)
    readme_usb_win = b"\xef\xbb\xbf" + readme_usb_raw.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")

    logs_readme = (
        "Flashing logs (_ModKit_Update.log and VW_ICCOA_CarLink.log) will be written here\n"
        "automatically by MH2p_SD_ModKit when you plug the USB drive into the Touareg head unit.\n"
    ).encode("utf-8")

    # Optional Display 4 Cluster Engine v1.8.1 under 未选模块/VW_ICCOA_Cluster/
    cl_dir = os.path.join(ROOT, "optional", "cluster")
    cl_bin_render = os.path.join(cl_dir, "out", "cl_render")
    cl_bin_daemon = os.path.join(cl_dir, "out", "clusterd")
    include_cluster = (not args.no_cluster_optional) and os.path.isfile(cl_bin_render) and os.path.isfile(cl_bin_daemon)
    cl_entries: list[tuple[str, bytes, bool]] = []
    if include_cluster:
        cl_upd_sh = os.path.join(cl_dir, "deploy", "modkit_update_cluster.sh")
        cl_inst_sh = os.path.join(cl_dir, "deploy", "install_cluster_v18.sh")
        cl_rb_sh = os.path.join(cl_dir, "deploy", "rollback_cluster_v18.sh")
        cl_ic_conf = os.path.join(cl_dir, "iccoa_crop.conf")
        cl_hc_conf = os.path.join(cl_dir, "hicar_crop.conf")
        for sp in (cl_upd_sh, cl_inst_sh, cl_rb_sh):
            raw_s = open(sp, "rb").read()
            verify_unix_lf(sp, raw_s)
            if bash_bin:
                r = subprocess.run([bash_bin, "-n", sp], capture_output=True, text=True)
                if r.returncode != 0:
                    raise RuntimeError(f"Shell syntax check failed on {sp}:\n{r.stderr}")
        cl_render_b = open(cl_bin_render, "rb").read()
        cl_daemon_b = open(cl_bin_daemon, "rb").read()
        verify_qnx_elf(cl_bin_render, cl_render_b)
        verify_qnx_elf(cl_bin_daemon, cl_daemon_b)
        cl_ic_b = open(cl_ic_conf, "rb").read()
        cl_hc_b = open(cl_hc_conf, "rb").read()
        verify_unix_lf(cl_ic_conf, cl_ic_b)
        verify_unix_lf(cl_hc_conf, cl_hc_b)
        cl_inst_b = open(cl_inst_sh, "rb").read()
        cl_rb_b = open(cl_rb_sh, "rb").read()
        cl_upd_b = open(cl_upd_sh, "rb").read()

        cl_manifest = [
            ("cl_render",               cl_render_b),
            ("clusterd",                cl_daemon_b),
            ("iccoa_crop.conf",         cl_ic_b),
            ("hicar_crop.conf",         cl_hc_b),
            ("install_cluster_v18.sh",  cl_inst_b),
            ("rollback_cluster_v18.sh", cl_rb_b),
        ]
        cl_sizes_b = ("\n".join(f"{len(d)} {n}" for n, d in cl_manifest) + "\n").encode("utf-8")
        cl_sha_b = ("\n".join(f"{sha256_bytes(d)}  {n}" for n, d in cl_manifest) + "\n").encode("utf-8")
        cl_pfx = "未选模块/VW_ICCOA_Cluster/Update"
        cl_entries = [
            (f"{cl_pfx}/install.sh",                      cl_upd_b,    True),
            (f"{cl_pfx}/payload/cl_render",               cl_render_b, True),
            (f"{cl_pfx}/payload/clusterd",                cl_daemon_b, True),
            (f"{cl_pfx}/payload/iccoa_crop.conf",         cl_ic_b,     False),
            (f"{cl_pfx}/payload/hicar_crop.conf",         cl_hc_b,     False),
            (f"{cl_pfx}/payload/install_cluster_v18.sh",  cl_inst_b,   True),
            (f"{cl_pfx}/payload/rollback_cluster_v18.sh", cl_rb_b,     True),
            (f"{cl_pfx}/payload/FILE_SIZES",              cl_sizes_b,  False),
            (f"{cl_pfx}/payload/SHA256SUMS",              cl_sha_b,    False),
        ]
        print(f"  [PASS] {'未选模块/VW_ICCOA_Cluster':28s} bundled ({len(cl_entries)} files, default oem_dial)")

    # 1. Build One-USB Install / Upgrade ZIP
    with zipfile.ZipFile(OUT_INSTALL_ZIP, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for rel, data in sorted(modkit_files.items()):
            write_zip_entry(zf, rel, data, is_exec=rel.endswith(".sh") or rel.endswith("/fecswap"))
        write_zip_entry(zf, "Logs/README.txt", logs_readme)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/install.sh", sh_bytes["update_install.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/uninstall.sh", sh_bytes["update_uninstall.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/install_iccoa.sh", sh_bytes["install_iccoa.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/uninstall_iccoa.sh", sh_bytes["uninstall_iccoa.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/status_iccoa.sh", sh_bytes["status_iccoa.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/modkit_persist_install.sh", sh_bytes["modkit_persist_install.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/install_v20_wireless.sh", sh_bytes["install_v20_wireless.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/rollback_v20_wireless.sh", sh_bytes["rollback_v20_wireless.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/FILE_SIZES", file_sizes_bytes)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/SHA256SUMS", sha256sums_bytes)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/cluster_map.conf", conf_bytes)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/touareg_iccoacd", bin_bytes, is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/VWICCOABridge.jar", jar_bytes)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Persist/install.sh", sh_bytes["modkit_persist_install.sh"], is_exec=True)
        for arc, blob, is_ex in cl_entries:
            write_zip_entry(zf, arc, blob, is_exec=is_ex)
        write_zip_entry(zf, "使用说明.txt", readme_usb_win)
        write_zip_entry(zf, "LICENSE_MH2P_SD_MODKIT.md", modkit_license)
        write_zip_entry(zf, "LICENSE_GPL2.txt", gpl_license)

    # 2. Build One-USB Lossless Uninstall ZIP
    uninstall_readme = (
        "========================================================================\n"
        f" 大众途锐 CR7（MH2p）ICCOA CarLink v{VERSION} 单 U 盘一键无损卸载包\n"
        "========================================================================\n\n"
        "使用方法：\n"
        "1. 准备容量 <= 32 GB 的 FAT32 U 盘，将本压缩包内所有文件直接解压至 U 盘第一层根目录\n"
        "   （确保第一层能直接看到 Data、Meta、Mods、Logs）。\n"
        "2. 启动车辆，将 U 盘插入前排中控下方或扶手箱的数据 USB 口。\n"
        "3. 等待约 10 秒车机自动进入刷机界面并完成卸载恢复，提示移除介质后拔出 U 盘即可恢复原厂配置。\n\n"
        "说明：\n"
        "- 默认保留 /mnt/persist_new/vw_iccoa 手机配对密钥（下次重装免重新配对）。\n"
        "- 如希望连同配对密钥一并彻底清除，请在 Mods/VW_ICCOA_CarLink/ 文件夹内新建一个名为 purge_keys.txt 的空文件再插车刷一次。\n"
        "- v2.0.8 双模版会保留两条无害信息：smartphone_integrator.json 中的 0x0bda:0x8771 蓝牙规则\n"
        "  （仅让车机忽略 RTL8761B 蓝牙棒，不影响任何原厂功能）以及 /mnt/persist_new/backup/iccoa_pre_v20/\n"
        "  的升级前备份（供日后一键回滚）。如需彻底清除，可在卸载后用车机端脚本手动删除。\n"
    ).encode("utf-8")
    uninstall_readme_win = b"\xef\xbb\xbf" + uninstall_readme.replace(b"\n", b"\r\n")

    with zipfile.ZipFile(OUT_UNINSTALL_ZIP, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for rel, data in sorted(modkit_files.items()):
            write_zip_entry(zf, rel, data, is_exec=rel.endswith(".sh") or rel.endswith("/fecswap"))
        write_zip_entry(zf, "Logs/README.txt", logs_readme)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/uninstall.txt", b"uninstall\n")
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/uninstall.sh", sh_bytes["update_uninstall.sh"], is_exec=True)
        write_zip_entry(zf, "Mods/VW_ICCOA_CarLink/Update/payload/uninstall_iccoa.sh", sh_bytes["uninstall_iccoa.sh"], is_exec=True)
        write_zip_entry(zf, "一键卸载说明.txt", uninstall_readme_win)
        write_zip_entry(zf, "LICENSE_MH2P_SD_MODKIT.md", modkit_license)
        write_zip_entry(zf, "LICENSE_GPL2.txt", gpl_license)

    sha_inst = audit_zip(OUT_INSTALL_ZIP, modkit_files)
    sha_un = audit_zip(OUT_UNINSTALL_ZIP, modkit_files)

    print("================ STANDALONE USB PACKAGES READY ================")
    print(f"  Install ZIP   : {OUT_INSTALL_ZIP}")
    print(f"    Size        : {os.path.getsize(OUT_INSTALL_ZIP):,d} bytes")
    print(f"    SHA-256     : {sha_inst}")
    print(f"  Uninstall ZIP : {OUT_UNINSTALL_ZIP}")
    print(f"    Size        : {os.path.getsize(OUT_UNINSTALL_ZIP):,d} bytes")
    print(f"    SHA-256     : {sha_un}")
    print("  Audit         : PASS (SWDL SHA-1, LF, QNX ELF, Java 1.4, 0 privacy leaks)")
    print("===============================================================")
    return 0


if __name__ == "__main__":
    sys.exit(main())
