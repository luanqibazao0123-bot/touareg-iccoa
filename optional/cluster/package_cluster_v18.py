#!/usr/bin/env python3
"""
Package optional QNX 6.6 POSIX ustar Display 4 Cluster Engine v1.8 archive:
  dist/touareg_cluster_v1.8.tar

Contents (100% pure POSIX ustar\\0, zero PAX/GNU headers, pure Unix LF, 0 host path leaks):
  - touareg_cluster_v1.8/cl_render                (0755, QNX 6.6 ARMv7 ELF)
  - touareg_cluster_v1.8/clusterd                 (0755, QNX 6.6 ARMv7 ELF)
  - touareg_cluster_v1.8/iccoa_crop.conf          (0644, pure LF)
  - touareg_cluster_v1.8/hicar_crop.conf          (0644, pure LF)
  - touareg_cluster_v1.8/install_cluster_v18.sh   (0755, pure POSIX sh, supports --no-reboot / --force)
  - touareg_cluster_v1.8/rollback_cluster_v18.sh  (0755, pure POSIX sh)
  - touareg_cluster_v1.8/SHA256SUMS               (0644, pure LF)
  - touareg_cluster_v1.8/FILE_SIZES               (0644, pure LF)

Also executes end-to-end sandbox install + idempotent re-run + cluster_map.conf auto-enable
+ rollback regression checks via POSIX sh.
"""
import hashlib
import io
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

CLUSTER_ROOT = pathlib.Path(__file__).resolve().parent
REPO_ROOT = CLUSTER_ROOT.parent.parent
DIST_DIR = REPO_ROOT / "dist"
PREFIX = "touareg_cluster_v1.8"
OUT_TAR = DIST_DIR / f"{PREFIX}.tar"

PAYLOADS = [
    (CLUSTER_ROOT / "out" / "cl_render",                  "cl_render",               0o755, "elf"),
    (CLUSTER_ROOT / "out" / "clusterd",                   "clusterd",                0o755, "elf"),
    (CLUSTER_ROOT / "iccoa_crop.conf",                    "iccoa_crop.conf",         0o644, "conf"),
    (CLUSTER_ROOT / "hicar_crop.conf",                    "hicar_crop.conf",         0o644, "conf"),
    (CLUSTER_ROOT / "deploy" / "install_cluster_v18.sh",  "install_cluster_v18.sh",  0o755, "sh"),
    (CLUSTER_ROOT / "deploy" / "rollback_cluster_v18.sh", "rollback_cluster_v18.sh", 0o755, "sh"),
]

LEAK_TOKENS = (b"C:\\Users", b"C:/Users", b"Administrator", b"antigravity")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: pathlib.Path) -> str:
    return sha256_bytes(path.read_bytes())


def verify_unix_lf(name: str, data: bytes) -> None:
    if not data:
        raise RuntimeError(f"Empty text file: {name}")
    if b"\r" in data:
        raise RuntimeError(f"CR (0x0d) detected in {name}; QNX scripts/configs must be pure Unix LF")


def verify_zero_leaks(name: str, data: bytes) -> None:
    hits = [t.decode("ascii", "replace") for t in LEAK_TOKENS if t in data]
    if hits:
        raise RuntimeError(f"Privacy/host-path leak in {name}: {hits}")


def verify_qnx_elf(name: str, data: bytes) -> None:
    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise RuntimeError(f"Not an ELF file: {name}")
    if data[4] != 1 or data[5] != 1:
        raise RuntimeError(f"Expected ELF32 little-endian in {name}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_flags = struct.unpack_from("<I", data, 36)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    if e_type != 2 or e_machine != 40 or e_flags != 0x05000200:
        raise RuntimeError(f"{name}: bad ELF header type={e_type} mach={e_machine} flags=0x{e_flags:08x}")

    interp = None
    has_dt_hash = False
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, _v, _p, p_filesz = struct.unpack_from("<IIIII", data, off)
        if p_type == 3:
            interp = data[p_offset:p_offset + p_filesz].rstrip(b"\x00").decode("ascii", "replace")
        elif p_type == 2:
            pos, end = p_offset, p_offset + p_filesz
            while pos + 8 <= end:
                d_tag, _d_val = struct.unpack_from("<II", data, pos)
                pos += 8
                if d_tag == 0:
                    break
                if d_tag == 4:
                    has_dt_hash = True
    if interp != "/usr/lib/ldqnx.so.2":
        raise RuntimeError(f"{name}: bad PT_INTERP={interp!r}")
    if not has_dt_hash:
        raise RuntimeError(f"{name}: missing SysV DT_HASH")


def find_sh() -> str | None:
    for cand in (
        r"C:\Program Files\Git\bin\sh.exe",
        r"C:\Program Files\Git\bin\bash.exe",
        r"C:\Program Files (x86)\Git\bin\sh.exe",
    ):
        if os.path.isfile(cand):
            return cand
    return shutil.which("sh") or shutil.which("bash")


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


def run_sandbox_install_rollback_test(sh_bin: str, tar_path: pathlib.Path) -> None:
    print("\n================ SANDBOX INSTALL + ROLLBACK TEST ================")
    tmp_dir = pathlib.Path(tempfile.mkdtemp(prefix="cl18_sbx_"))
    try:
        app_root = tmp_dir / "mnt_app"
        persist_root = tmp_dir / "mnt_persist_new"
        tmp_root = tmp_dir / "tmp"
        extract_dir = tmp_dir / "extract"
        cl_dir = app_root / "eso/bin/apps/cluster"
        iccoa_dir = app_root / "eso/bin/apps/touareg_iccoa"
        hicar_dir = app_root / "eso/bin/apps/touareg_hicar"
        themes_dir = cl_dir / "themes_user"
        lsd_dir = app_root / "eso/hmi/lsd"
        for d in (cl_dir, iccoa_dir, hicar_dir, themes_dir, lsd_dir, persist_root, tmp_root, extract_dir):
            d.mkdir(parents=True, exist_ok=True)

        # Seed fake pre-v18 running ELF binaries + default standalone cluster_map.conf (enabled=0)
        old_cl_bytes = b"\x7fELF" + b"OLD_CL_RENDER_BASE" + b"\x00" * 64
        old_cd_bytes = b"\x7fELF" + b"OLD_CLUSTERD_BASE" + b"\x00" * 64
        (cl_dir / "cl_render").write_bytes(old_cl_bytes)
        (cl_dir / "clusterd").write_bytes(old_cd_bytes)

        orig_cm = b"# Default standalone\nenabled=0\nkeep_video_in_bg=0\n"
        (iccoa_dir / "cluster_map.conf").write_bytes(orig_cm)

        protected = {
            cl_dir / "dash.conf": b"amap_turn=0\ntank_l=90\n",
            cl_dir / "cl.conf": b"va=2\n",
            cl_dir / "cl_render.orig": b"\x7fELF_FACTORY_ORIG",
            themes_dir / "my_theme.js": b"// custom theme\n",
            lsd_dir / "bundles.properties": b"osgi.bundles=kept\n",
            app_root / "eso/bin/apps/smartphone_integrator.json": b"{\"keep\":true}\n",
            app_root / "eso/hmi/icon_on_mirrorlink": b"1\n",
            tmp_root / "v23_theme_select": b"2\n",
        }
        for p, content in protected.items():
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(content)

        with tarfile.open(tar_path, "r") as tf:
            tf.extractall(extract_dir)
        pkg_dir = extract_dir / PREFIX

        env = os.environ.copy()
        env["CL18_APP_ROOT"] = app_root.as_posix()
        env["CL18_PERSIST_ROOT"] = persist_root.as_posix()
        env["CL18_TMP_ROOT"] = tmp_root.as_posix()
        env["CL18_SKIP_MOUNT"] = "1"
        env["CL18_SKIP_RESTART"] = "1"

        # 1. First install (--no-reboot)
        inst_sh = (pkg_dir / "install_cluster_v18.sh").as_posix()
        r1 = subprocess.run([sh_bin, inst_sh, "--no-reboot"], env=env, capture_output=True, text=True)
        if r1.returncode != 0:
            raise RuntimeError(f"Sandbox install #1 failed:\nSTDOUT:\n{r1.stdout}\nSTDERR:\n{r1.stderr}")
        assert "INSTALL_CLUSTER_V18_OK" in r1.stdout, "Missing INSTALL_CLUSTER_V18_OK"

        new_cl = (CLUSTER_ROOT / "out/cl_render").read_bytes()
        new_cd = (CLUSTER_ROOT / "out/clusterd").read_bytes()
        assert (cl_dir / "cl_render").read_bytes() == new_cl, "cl_render not updated"
        assert (cl_dir / "clusterd").read_bytes() == new_cd, "clusterd not updated"
        assert (cl_dir / "iccoa_crop.conf").exists(), "iccoa_crop.conf not installed"
        assert (hicar_dir / "hicar_crop.conf").exists(), "hicar_crop.conf not installed"
        assert b"enabled=1" in (iccoa_dir / "cluster_map.conf").read_bytes(), "cluster_map.conf not enabled"

        bak_dir = persist_root / "backup/cluster_pre_v18"
        assert (bak_dir / "cl_render").read_bytes() == old_cl_bytes, "backup cl_render mismatch"
        assert (bak_dir / "clusterd").read_bytes() == old_cd_bytes, "backup clusterd mismatch"
        assert (bak_dir / "cluster_map.conf.pre_v18").read_bytes() == orig_cm, "backup cluster_map.conf mismatch"
        assert (bak_dir / "rollback_cluster_v18.sh").exists(), "rollback script missing in backup dir"

        # 2. Customize both crop configs and re-run installer -> must preserve backups & user configs!
        user_ic = b"[global]\nmode=safe_fill\n"
        user_hc = b"[global]\ncrop_left_px=142\n"
        (cl_dir / "iccoa_crop.conf").write_bytes(user_ic)
        (hicar_dir / "hicar_crop.conf").write_bytes(user_hc)
        r2 = subprocess.run([sh_bin, inst_sh, "--no-reboot"], env=env, capture_output=True, text=True)
        if r2.returncode != 0:
            raise RuntimeError(f"Sandbox install #2 failed:\nSTDOUT:\n{r2.stdout}\nSTDERR:\n{r2.stderr}")
        assert (bak_dir / "cl_render").read_bytes() == old_cl_bytes, "Re-run overwrote pre-v18 cl_render backup!"
        assert (bak_dir / "clusterd").read_bytes() == old_cd_bytes, "Re-run overwrote pre-v18 clusterd backup!"
        assert (cl_dir / "iccoa_crop.conf").read_bytes() == user_ic, "Re-run overwrote user iccoa_crop.conf!"
        assert (hicar_dir / "hicar_crop.conf").read_bytes() == user_hc, "Re-run overwrote user hicar_crop.conf!"

        for p, content in protected.items():
            assert p.read_bytes() == content, f"Protected file modified during install: {p}"

        # 3. Rollback from backup dir (--no-reboot)
        rb_sh = (bak_dir / "rollback_cluster_v18.sh").as_posix()
        r3 = subprocess.run([sh_bin, rb_sh, "--no-reboot"], env=env, capture_output=True, text=True)
        if r3.returncode != 0:
            raise RuntimeError(f"Sandbox rollback failed:\nSTDOUT:\n{r3.stdout}\nSTDERR:\n{r3.stderr}")
        assert "ROLLBACK_CLUSTER_V18_OK" in r3.stdout, "Missing ROLLBACK_CLUSTER_V18_OK"
        assert (cl_dir / "cl_render").read_bytes() == old_cl_bytes, "Rollback did not restore cl_render"
        assert (cl_dir / "clusterd").read_bytes() == old_cd_bytes, "Rollback did not restore clusterd"
        assert (iccoa_dir / "cluster_map.conf").read_bytes() == orig_cm, "Rollback did not restore cluster_map.conf"
        for p, content in protected.items():
            assert p.read_bytes() == content, f"Protected file modified during rollback: {p}"

        print("  [PASS] Sandbox install #1, cluster_map auto-enable, idempotent re-install #2,")
        print("         backup & user-config preservation, protected asset immutability, and rollback ALL PASSED!")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def main() -> int:
    DIST_DIR.mkdir(parents=True, exist_ok=True)
    sh_bin = find_sh()

    existing_dist = {}
    for p in DIST_DIR.iterdir():
        if p.is_file() and p.resolve() != OUT_TAR.resolve():
            existing_dist[p] = (p.stat().st_size, sha256_file(p))

    loaded = []
    sha_lines = []
    size_lines = []

    print("================ PRE-PACKAGE VALIDATION ================")
    for src_abs, arc_rel, mode, kind in PAYLOADS:
        if not src_abs.is_file():
            raise FileNotFoundError(f"Missing required artifact: {src_abs}")
        data = src_abs.read_bytes()
        if not data:
            raise RuntimeError(f"Empty artifact: {src_abs}")
        mtime = int(src_abs.stat().st_mtime)
        digest = sha256_bytes(data)

        verify_zero_leaks(arc_rel, data)
        if kind in ("sh", "conf"):
            verify_unix_lf(arc_rel, data)
            if kind == "sh" and sh_bin:
                r = subprocess.run([sh_bin, "-n", str(src_abs)], capture_output=True, text=True)
                if r.returncode != 0:
                    raise RuntimeError(f"sh -n syntax check failed on {arc_rel}: {r.stderr}")
        elif kind == "elf":
            verify_qnx_elf(arc_rel, data)

        print(f"  [PASS] {arc_rel:28s} mode=0{mode:03o}  {len(data):10,d} B  sha256={digest}")
        loaded.append((arc_rel, data, mode, mtime, digest, kind))
        sha_lines.append(f"{digest}  {arc_rel}")
        size_lines.append(f"{len(data)} {arc_rel}")

    sha_manifest = ("\n".join(sha_lines) + "\n").encode("utf-8")
    size_manifest = ("\n".join(size_lines) + "\n").encode("utf-8")
    now_ts = int(time.time())

    tmp_tar = OUT_TAR.with_suffix(".tar.tmp")
    try:
        with tarfile.open(tmp_tar, "w", format=tarfile.USTAR_FORMAT) as tf:
            add_ustar_dir(tf, PREFIX, now_ts)
            for arc_rel, data, mode, mtime, _digest, _kind in loaded:
                add_ustar_bytes(tf, f"{PREFIX}/{arc_rel}", data, mode, mtime)
            add_ustar_bytes(tf, f"{PREFIX}/SHA256SUMS", sha_manifest, 0o644, now_ts)
            add_ustar_bytes(tf, f"{PREFIX}/FILE_SIZES", size_manifest, 0o644, now_ts)
        os.replace(tmp_tar, OUT_TAR)
    finally:
        if tmp_tar.exists():
            tmp_tar.unlink()

    print("\n================ POST-PACKAGE USTAR AUDIT ================")
    with tarfile.open(OUT_TAR, "r") as tf:
        members = tf.getmembers()
        with open(OUT_TAR, "rb") as raw_fp:
            for m in members:
                raw_fp.seek(m.offset)
                hdr = raw_fp.read(512)
                if hdr[257:263] != b"ustar\x00":
                    raise RuntimeError(f"Non-ustar header on {m.name}: {hdr[257:263]!r}")
                if m.type in (tarfile.XHDTYPE, tarfile.XGLTYPE):
                    raise RuntimeError(f"PAX extended header found on {m.name}")
                if m.isfile():
                    blob = tf.extractfile(m).read()
                    verify_zero_leaks(m.name, blob)
                    if m.name.endswith((".sh", ".conf", "SHA256SUMS", "FILE_SIZES")):
                        verify_unix_lf(m.name, blob)
                    if m.name.endswith((".sh", "/cl_render", "/clusterd")):
                        if (m.mode & 0o777) != 0o755:
                            raise RuntimeError(f"{m.name} mode 0{m.mode:03o} != 0755")

        sums_text = tf.extractfile(f"{PREFIX}/SHA256SUMS").read().decode("utf-8")
        checked = 0
        for line in sums_text.splitlines():
            if not line.strip():
                continue
            exp_hex, rel = line.split(None, 1)
            rel = rel.strip()
            blob = tf.extractfile(f"{PREFIX}/{rel}").read()
            got_hex = sha256_bytes(blob)
            if got_hex != exp_hex:
                raise RuntimeError(f"Tar SHA256SUMS mismatch for {rel}: {got_hex} != {exp_hex}")
            checked += 1
        assert checked == len(PAYLOADS), f"Expected {len(PAYLOADS)} entries, got {checked}"

    for p, (old_sz, old_sha) in existing_dist.items():
        assert (p.stat().st_size, sha256_file(p)) == (old_sz, old_sha), f"Modified existing dist file: {p}"

    if sh_bin:
        run_sandbox_install_rollback_test(sh_bin, OUT_TAR)
    else:
        print("[WARN] No POSIX sh found on host to run sandbox install/rollback test")

    tar_sz = OUT_TAR.stat().st_size
    tar_sha = sha256_file(OUT_TAR)
    print("\n================ FINAL PACKAGE SUMMARY ================")
    print(f"  Archive    : {OUT_TAR}")
    print(f"  Size       : {tar_sz:,d} bytes")
    print(f"  SHA-256    : {tar_sha}")
    print(f"  Members    : {len(members)} total (1 dir + {len(PAYLOADS)} payload files + SHA256SUMS + FILE_SIZES)")
    print("  USTAR      : PASS (100% POSIX ustar\\0, zero PAX/GNU headers)")
    print("  LF & Leaks : PASS (0 CR bytes, 0 host path leaks)")
    print(f"  Untouched  : PASS ({len(existing_dist)} existing dist files untouched)")
    print("=======================================================")
    return 0


if __name__ == "__main__":
    sys.exit(main())
