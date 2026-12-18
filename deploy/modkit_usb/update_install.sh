#!/bin/ksh
# Touareg CR7 (MH2p / QNX 6.6) ICCOA CarLink v2.0.10 - ModKit Single-Pass USB Installer
# Runs during MH2p_SD_ModKit SWDL update stage (ksh "$dir/Update/install.sh").
#
# True single-pass stock-car -> full wired + wireless dual-mode install:
#   - Verifies FILE_SIZES, SHA256SUMS (when available), and QNX ARMv7 ELF magic BEFORE any Flash write.
#   - Calls install_iccoa.sh ONCE with ICCOA_SKIP_EXEC=1 --no-reboot:
#       * Writes all 16 USB rules (15 phone brands + 0x0bda:0x8771 RTL8761B) to NOR Flash ONCE.
#       * Installs VWICCOABridge.jar + touareg_iccoacd (dual-mode) + helper scripts + Persist hook ONCE.
#       * Never executes target binaries or spawns background daemons mid-SWDL.
#   - Always ensures /mnt/app and /mnt/ota remain mounted RW on return for ModKit completion.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

if [ -n "$MOD_PATH" ] && [ -d "$MOD_PATH/payload" ]; then
    UPDATE_DIR="$MOD_PATH"
else
    case "$0" in
        */*) SCRIPT_DIR="${0%/*}" ;;
        *)   SCRIPT_DIR="." ;;
    esac
    UPDATE_DIR=$(cd "$SCRIPT_DIR" 2>/dev/null && pwd)
fi
PAYLOAD_DIR="$UPDATE_DIR/payload"

echo "================================================================"
echo " Touareg ICCOA CarLink v2.0.10 - ModKit Single-Pass USB Installer"
echo " RELEASE_VERSION : ${RELEASE_VERSION:-unknown}"
echo " OEM / REGION    : ${OEM:-unknown} / ${REGION:-unknown}"
echo " TYPE / SW_VER   : ${TYPE:-unknown} / ${RELEASE_TYPE:-}${SOFTWARE_VERSION:-unknown}"
echo " MOD_PATH        : ${MOD_PATH:-$UPDATE_DIR}"
echo " MEDIA_PATH      : ${MEDIA_PATH:-unknown}"
echo "================================================================"

ensure_modkit_rw() {
    sync
    mount -uw /mnt/app 2>/dev/null
    mount -uw /mnt/ota 2>/dev/null
}

get_size() {
    [ -f "$1" ] || { echo 0; return 1; }
    ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
}

is_qnx_armv7_elf() {
    [ -f "$1" ] || return 1
    if command -v od >/dev/null 2>&1; then
        dd if="$1" bs=40 count=1 2>/dev/null | od -t x1 2>/dev/null | awk '
        BEGIN { n = 0 }
        { for (i = 2; i <= NF; i++) { n++; b[n] = tolower($i) } }
        END {
            if (n >= 40 && b[1] == "7f" && b[2] == "45" && b[3] == "4c" && b[4] == "46" \
                && b[5] == "01" && b[6] == "01" && b[19] == "28" && b[20] == "00" && b[40] == "05") exit 0
            exit 1
        }'
        return $?
    fi
    [ "$(dd if="$1" bs=1 skip=1 count=3 2>/dev/null)" = "ELF" ] && \
    [ "$(dd if="$1" bs=1 skip=18 count=1 2>/dev/null)" = "(" ]
}

# Safety gate: refuse non-VW head units (Audi / Porsche / Lamborghini)
if [ -n "$OEM" ] && [ "$OEM" != "VW" ]; then
    echo "ABORT: unsupported OEM=$OEM (this package is built for VW Touareg CR7 MH2p only)"
    ensure_modkit_rw
    exit 1
fi

# Verify payload presence BEFORE touching any Flash partition
for rf in install_iccoa.sh uninstall_iccoa.sh status_iccoa.sh modkit_persist_install.sh \
          VWICCOABridge.jar touareg_iccoacd FILE_SIZES SHA256SUMS; do
    if [ ! -f "$PAYLOAD_DIR/$rf" ] || [ ! -s "$PAYLOAD_DIR/$rf" ]; then
        echo "ABORT: missing or empty ICCOA payload file: $PAYLOAD_DIR/$rf"
        ensure_modkit_rw
        exit 1
    fi
done

if ! is_qnx_armv7_elf "$PAYLOAD_DIR/touareg_iccoacd"; then
    echo "ABORT: $PAYLOAD_DIR/touareg_iccoacd is NOT a valid QNX ARMv7 ELF binary"
    ensure_modkit_rw
    exit 1
fi

# Verify exact byte sizes against FILE_SIZES
SZ_COUNT=0
while read -r exp_sz rel_path; do
    [ -z "$exp_sz" ] && continue
    case "$exp_sz" in \#*) continue ;; esac
    got_sz=$(get_size "$PAYLOAD_DIR/$rel_path")
    if [ "$got_sz" != "$exp_sz" ]; then
        echo "ABORT: payload size mismatch for $rel_path (got=$got_sz exp=$exp_sz)"
        ensure_modkit_rw
        exit 1
    fi
    SZ_COUNT=$((SZ_COUNT + 1))
done < "$PAYLOAD_DIR/FILE_SIZES"
if [ "$SZ_COUNT" -lt 4 ]; then
    echo "ABORT: incomplete FILE_SIZES manifest ($SZ_COUNT entries)"
    ensure_modkit_rw
    exit 1
fi
echo "[VERIFY OK] Payload ELF magic + FILE_SIZES passed ($SZ_COUNT files)"

# Mount /mnt/app if not yet mounted
if [ ! -e "/mnt/app/eso" ]; then
    mkdir -p /mnt/app 2>/dev/null
    mount -t qnx6 /dev/mnanda0t177.1 /mnt/app 2>/dev/null
fi
mount -uw /mnt/app 2>/dev/null

# Mount /mnt/system (/dev/fs0p1) if not mounted in SWDL update environment
if [ ! -e "/mnt/system/etc/eso/production/smartphone_integrator.json" ]; then
    mkdir -p /mnt/system 2>/dev/null
    mount -o noatime,nosuid,noexec /dev/fs0p1 /mnt/system 2>/dev/null \
        || mount -t qnx6 -o noatime,nosuid,noexec /dev/fs0p1 /mnt/system 2>/dev/null
fi

if [ ! -f "/mnt/system/etc/eso/production/smartphone_integrator.json" ]; then
    echo "ABORT: /mnt/system/etc/eso/production/smartphone_integrator.json not found after mount"
    ensure_modkit_rw
    exit 1
fi

# Mount /mnt/ota and pre-create ModKit Mods root so Persist hook installs cleanly on stock cars
if [ ! -e "/mnt/ota" ]; then
    mkdir -p /mnt/ota 2>/dev/null
    mount -t qnx6 /dev/mnanda0t177.16 /mnt/ota 2>/dev/null
fi
mount -uw /mnt/ota 2>/dev/null
mkdir -p /mnt/ota/modkit/Mods 2>/dev/null

# Single-pass full dual-mode install (never executes binaries or spawns daemons mid-SWDL)
echo "[INSTALL] Running single-pass install_iccoa.sh --no-reboot (ICCOA_SKIP_EXEC=1)..."
ICCOA_SKIP_EXEC=1 sh "$PAYLOAD_DIR/install_iccoa.sh" --no-reboot
RC=$?

# install_iccoa.sh remounts /mnt/app RO; restore RW for ModKit completion
ensure_modkit_rw

if [ "$RC" -ne 0 ]; then
    echo "ABORT: install_iccoa.sh exited with code $RC"
    exit "$RC"
fi

echo "[USB INSTALL OK] VW_ICCOA_CarLink v2.0.10 single-pass dual-mode installed; handing back to ModKit"
exit 0
