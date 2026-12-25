#!/usr/bin/env python3
"""
Build and run all 7 Windows native C11 test suites + CLI smoke for touareg-iccoa v2.0:
  1. test_crypto_pb     (CRC-16/ARC, UCar 20B + ACK, PB3 22 msgs, mbedTLS P-256/GCM/AUTH)
  2. test_mpegts_audio  (MPEG-TS PAT/PMT/PES len=0/AUD, FAAD2 2.11 4x ADTS, Dual-bus mixer, HUD)
  3. test_e2e_s26u      (Full SM-S9480 S26U 3.2.00.38 Wired E2E over memory AOA Bulk pipe)
  4. test_cluster_shm   (Display 4 Cluster SHM V2 lock-free H.264 bypass & multi-brand detect)
  5. test_ble_hci       (RTL8761B 0BDA:8771 EPATCH 0xFC20 + ICCOA 0xFCFB ADV + UnionShare GATT)
  6. test_wifi_bus      (bcm0 SoftAP + PF RAM merger/30s keepalive + 7-port iccoa_chan_bus)
  7. test_e2e_wireless  (Full Wireless S26U UDP/TCP RTSP + Dual-Mode 50ms Hot-Switch + Interlocks)

Uses strict -std=c11 -Wall -Wextra -Werror on all project C sources and tests.
Auto-discovers zig cc (self-contained Clang + MinGW-UCRT on Windows) or system clang/gcc.
"""

import glob
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SRC_DIR = os.path.join(ROOT, "src")
TEST_DIR = os.path.join(ROOT, "tests")
MBED_DIR = os.path.join(ROOT, "third_party", "mbedtls")
FAAD_DIR = os.path.join(ROOT, "third_party", "faad2")
BUILD_DIR = os.path.join(ROOT, "build", "host")
OBJ_DIR = os.path.join(BUILD_DIR, "obj")


def find_host_cc():
    # 1. Explicit env override
    env_cc = os.environ.get("ICCOA_HOST_CC")
    if env_cc:
        return env_cc.split()

    # 2. zig on PATH
    zig = shutil.which("zig")
    if zig:
        return [zig, "cc", "-target", "x86_64-windows-gnu"]

    # 3. Cached zig.exe inside uv cache (instant, zero network)
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        patterns = [
            os.path.join(local_app, "uv", "cache", "archive-v0", "*", "ziglang", "zig.exe"),
            os.path.join(local_app, "uv", "cache", "archive-v0", "*", "Lib", "site-packages", "ziglang", "zig.exe"),
        ]
        for pat in patterns:
            hits = sorted(glob.glob(pat))
            if hits:
                return [hits[0], "cc", "-target", "x86_64-windows-gnu"]

    # 4. uvx --from ziglang python-zig
    uvx = shutil.which("uvx") or os.path.join(os.path.expanduser("~"), ".local", "bin", "uvx.exe")
    if uvx and os.path.exists(uvx):
        return [uvx, "--from", "ziglang", "python-zig", "cc", "-target", "x86_64-windows-gnu"]

    # 5. Fallback to gcc / clang on PATH
    for cand in ("gcc", "clang", r"C:\Program Files\LLVM\bin\clang.exe"):
        found = shutil.which(cand) if not os.path.isabs(cand) else (cand if os.path.exists(cand) else None)
        if found:
            return [found]

    raise RuntimeError("No working Windows C11 compiler found (zig / gcc / clang)")


def compile_one(args):
    cmd, label = args
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"Compile failed for {label}:\n{p.stdout}\n{p.stderr}")
    return label


def compile_parallel(jobs):
    workers = int(os.environ.get("ICCOA_CC_JOBS", "2"))
    with ThreadPoolExecutor(max_workers=max(1, min(workers, os.cpu_count() or 2))) as ex:
        for _ in ex.map(compile_one, jobs):
            pass


def main():
    os.makedirs(OBJ_DIR, exist_ok=True)
    cc_cmd = find_host_cc()
    print(f"[HOST CC] Using compiler: {' '.join(cc_cmd)}")
    t0 = time.time()

    common_inc = [
        f"-I{SRC_DIR}",
        f"-I{MBED_DIR}",
        f"-I{os.path.join(MBED_DIR, 'include')}",
        f"-I{os.path.join(MBED_DIR, 'library')}",
        f"-I{os.path.join(FAAD_DIR, 'include')}",
        f"-I{os.path.join(FAAD_DIR, 'libfaad')}",
    ]

    # 1. mbedTLS 3.6.2 (20 sources)
    mbed_lib = os.path.join(MBED_DIR, "library")
    mbed_srcs = sorted(f for f in os.listdir(mbed_lib) if f.endswith(".c"))
    mbed_objs = []
    jobs = []
    for fn in mbed_srcs:
        sp = os.path.join(mbed_lib, fn)
        op = os.path.join(OBJ_DIR, "mbed_" + fn[:-2] + ".o")
        mbed_objs.append(op)
        if not os.path.exists(op) or os.path.getmtime(sp) > os.path.getmtime(op):
            cmd = cc_cmd + [
                "-O2", "-std=c11",
                '-DMBEDTLS_CONFIG_FILE="mbedtls_config_qnx.h"',
                "-D_CRT_SECURE_NO_WARNINGS",
                "-w",
            ] + common_inc + ["-c", sp, "-o", op]
            jobs.append((cmd, f"mbedtls/{fn}"))

    # 2. FAAD2 2.11 (37 sources, excluding drm_dec.c)
    faad_lib = os.path.join(FAAD_DIR, "libfaad")
    faad_srcs = sorted(f for f in os.listdir(faad_lib) if f.endswith(".c") and f != "drm_dec.c")
    faad_objs = []
    for fn in faad_srcs:
        sp = os.path.join(faad_lib, fn)
        op = os.path.join(OBJ_DIR, "faad_" + fn[:-2] + ".o")
        faad_objs.append(op)
        if not os.path.exists(op) or os.path.getmtime(sp) > os.path.getmtime(op):
            cmd = cc_cmd + [
                "-O2", "-std=gnu99",
                "-DHAVE_STDINT_H", "-DHAVE_INTTYPES_H", "-DHAVE_STRING_H",
                "-DHAVE_STDLIB_H", "-DHAVE_MEMCPY", "-DHAVE_MEMORY_H",
                '-DPACKAGE_VERSION="2.11"', "-DSTDC_HEADERS",
                "-D_CRT_SECURE_NO_WARNINGS",
                "-w",
            ] + common_inc + ["-c", sp, "-o", op]
            jobs.append((cmd, f"faad2/{fn}"))

    # 3. All project C11 modules (strict -Wall -Wextra -Werror)
    src_modules = [
        "iccoa_aeabi.c",
        "iccoa_crc_pb.c",
        "iccoa_crypto.c",
        "iccoa_mpegts.c",
        "iccoa_nvdec.c",
        "iccoa_audio.c",
        "iccoa_vehicle.c",
        "iccoa_usb_aoa.c",
        "iccoa_ble_hci.c",
        "iccoa_wifi_ap.c",
        "iccoa_chan_bus.c",
        "iccoa_cluster_shm.c",
        "iccoa_session.c",
        "main.c",
    ]
    src_objs = {}
    strict_flags = cc_cmd + [
        "-O2", "-std=c11",
        "-Wall", "-Wextra", "-Werror",
        '-DMBEDTLS_CONFIG_FILE="mbedtls_config_qnx.h"',
        "-D_CRT_SECURE_NO_WARNINGS",
    ] + common_inc

    for fn in src_modules:
        sp = os.path.join(SRC_DIR, fn)
        op = os.path.join(OBJ_DIR, fn[:-2] + ".o")
        src_objs[fn] = op
        cmd = strict_flags + ["-c", sp, "-o", op]
        jobs.append((cmd, f"src/{fn}"))

    # Test sources (all 7 suites)
    test_names = [
        "test_crypto_pb",
        "test_mpegts_audio",
        "test_e2e_s26u",
        "test_cluster_shm",
        "test_ble_hci",
        "test_wifi_bus",
        "test_e2e_wireless",
    ]
    test_objs = {}
    for tn in test_names:
        sp = os.path.join(TEST_DIR, tn + ".c")
        op = os.path.join(OBJ_DIR, tn + ".o")
        test_objs[tn] = op
        cmd = strict_flags + ["-c", sp, "-o", op]
        jobs.append((cmd, f"tests/{tn}.c"))

    print(f"[HOST CC] Compiling {len(jobs)} translation units (strict -Wall -Wextra -Werror on src/ & tests/)...")
    compile_parallel(jobs)

    win_libs = ["-lws2_32", "-ladvapi32", "-lm"]

    links = [
        ("test_crypto_pb", [
            test_objs["test_crypto_pb"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_crc_pb.c"],
            src_objs["iccoa_crypto.c"],
        ] + mbed_objs),
        ("test_mpegts_audio", [
            test_objs["test_mpegts_audio"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_nvdec.c"],
            src_objs["iccoa_audio.c"],
            src_objs["iccoa_vehicle.c"],
        ] + faad_objs),
        ("test_e2e_s26u", [
            test_objs["test_e2e_s26u"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_crc_pb.c"],
            src_objs["iccoa_crypto.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_nvdec.c"],
            src_objs["iccoa_audio.c"],
            src_objs["iccoa_vehicle.c"],
            src_objs["iccoa_usb_aoa.c"],
            src_objs["iccoa_wifi_ap.c"],
            src_objs["iccoa_chan_bus.c"],
            src_objs["iccoa_cluster_shm.c"],
            src_objs["iccoa_session.c"],
        ] + mbed_objs + faad_objs),
        ("test_cluster_shm", [
            test_objs["test_cluster_shm"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_crc_pb.c"],
            src_objs["iccoa_crypto.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_nvdec.c"],
            src_objs["iccoa_audio.c"],
            src_objs["iccoa_vehicle.c"],
            src_objs["iccoa_usb_aoa.c"],
            src_objs["iccoa_wifi_ap.c"],
            src_objs["iccoa_chan_bus.c"],
            src_objs["iccoa_cluster_shm.c"],
            src_objs["iccoa_session.c"],
        ] + mbed_objs + faad_objs),
        ("test_ble_hci", [
            test_objs["test_ble_hci"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_ble_hci.c"],
        ]),
        ("test_wifi_bus", [
            test_objs["test_wifi_bus"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_usb_aoa.c"],
            src_objs["iccoa_wifi_ap.c"],
            src_objs["iccoa_chan_bus.c"],
        ]),
        ("test_e2e_wireless", [
            test_objs["test_e2e_wireless"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_crc_pb.c"],
            src_objs["iccoa_crypto.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_nvdec.c"],
            src_objs["iccoa_audio.c"],
            src_objs["iccoa_vehicle.c"],
            src_objs["iccoa_usb_aoa.c"],
            src_objs["iccoa_ble_hci.c"],
            src_objs["iccoa_wifi_ap.c"],
            src_objs["iccoa_chan_bus.c"],
            src_objs["iccoa_cluster_shm.c"],
            src_objs["iccoa_session.c"],
        ] + mbed_objs + faad_objs),
        ("touareg_iccoacd_host", [
            src_objs["main.c"],
            src_objs["iccoa_aeabi.c"],
            src_objs["iccoa_crc_pb.c"],
            src_objs["iccoa_crypto.c"],
            src_objs["iccoa_mpegts.c"],
            src_objs["iccoa_nvdec.c"],
            src_objs["iccoa_audio.c"],
            src_objs["iccoa_vehicle.c"],
            src_objs["iccoa_usb_aoa.c"],
            src_objs["iccoa_ble_hci.c"],
            src_objs["iccoa_wifi_ap.c"],
            src_objs["iccoa_chan_bus.c"],
            src_objs["iccoa_cluster_shm.c"],
            src_objs["iccoa_session.c"],
        ] + mbed_objs + faad_objs),
    ]

    exes = []
    for name, objs in links:
        exe = os.path.join(BUILD_DIR, name + ".exe")
        print(f"[HOST LD] Linking {name}.exe ...")
        subprocess.check_call(cc_cmd + ["-O2", "-o", exe] + objs + win_libs, cwd=ROOT)
        exes.append((name, exe))

    print(f"[HOST BUILD OK] Built all 7 tests + host CLI smoke binary in {time.time() - t0:.2f}s\n")

    for name, exe in exes:
        print("=" * 68, flush=True)
        if name == "touareg_iccoacd_host":
            print(f"[CLI SMOKE] {name} --version", flush=True)
            print("=" * 68, flush=True)
            p = subprocess.run([exe, "--version"], cwd=ROOT, capture_output=True, text=True)
            print(p.stdout, end="", flush=True)
            if p.stderr:
                print(p.stderr, end="", file=sys.stderr, flush=True)
            if p.returncode == 0 and "v2.0.13" not in p.stdout:
                print("\n[FAIL] --version output missing 'v2.0.13'", file=sys.stderr, flush=True)
                return 1
        else:
            print(f"[RUN SUITE] {name}", flush=True)
            print("=" * 68, flush=True)
            p = subprocess.run([exe], cwd=ROOT)
        if p.returncode != 0:
            print(f"\n[FAIL] {name} exited with code {p.returncode}", file=sys.stderr, flush=True)
            return p.returncode
        print(flush=True)

    print("=" * 68)
    print("ALL 7 WINDOWS HOST C11 TEST SUITES + CLI SMOKE PASSED 100%!")
    print("=" * 68)
    return 0


if __name__ == "__main__":
    sys.exit(main())
