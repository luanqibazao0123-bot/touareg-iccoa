#!/bin/ksh
# Touareg CR7 (MH2p / QNX 6.6) ICCOA CarLink v2.0.8 - ModKit USB Update Installer
# Runs during MH2p_SD_ModKit SWDL update stage (ksh "$dir/Update/install.sh").
# Two-stage stock-car -> full dual-mode install:
#   Stage A: install_iccoa.sh        (base: VWICCOABridge.jar + touareg_iccoacd +
#                                     smartphone_integrator rules + bundles.properties
#                                     slot + ModKit Persist hook)
#   Stage B: install_v20_wireless.sh (dual-mode: v2.0.8 touareg_iccoacd + RTL8761B
#                                     0x0bda:0x8771 BLE rule + bcm0 5GHz Wi-Fi handoff)
# Strict QNX 6.6 / ModKit safety rules:
#   1. Pure POSIX QNX ksh only, Unix LF, zero bashisms, zero /tmp subdirectories.
#   2. Never triggers gem-reset mid-SWDL (passes --no-reboot to both installers).
#   3. Always ensures /mnt/app and /mnt/ota remain mounted RW on return so
#      modkit_install.sh can finish patching servicemgrmibhigh and Persist hooks.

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
echo " Touareg ICCOA CarLink v2.0.8 - ModKit USB Installer"
echo " RELEASE_VERSION : ${RELEASE_VERSION:-unknown}"
echo " OEM / REGION    : ${OEM:-unknown} / ${REGION:-unknown}"
echo " TYPE / SW_VER   : ${TYPE:-unknown} / ${RELEASE_TYPE:-}${SOFTWARE_VERSION:-unknown}"
echo " MOD_PATH        : ${MOD_PATH:-$UPDATE_DIR}"
echo " MEDIA_PATH      : ${MEDIA_PATH:-unknown}"
echo "================================================================"

# Ensure /mnt/app and /mnt/ota stay RW before any early exit
ensure_modkit_rw() {
    sync
    mount -uw /mnt/app 2>/dev/null
    mount -uw /mnt/ota 2>/dev/null
}

# Safety gate: refuse non-VW head units (Audi / Porsche / Lamborghini)
if [ -n "$OEM" ] && [ "$OEM" != "VW" ]; then
    echo "ABORT: unsupported OEM=$OEM (this package is built for VW Touareg CR7 MH2p only)"
    ensure_modkit_rw
    exit 1
fi

# Verify payload presence (base + dual-mode wireless)
if [ ! -f "$PAYLOAD_DIR/install_iccoa.sh" ] || [ ! -f "$PAYLOAD_DIR/install_v20_wireless.sh" ] || \
   [ ! -f "$PAYLOAD_DIR/rollback_v20_wireless.sh" ] || [ ! -f "$PAYLOAD_DIR/status_iccoa.sh" ] || \
   [ ! -f "$PAYLOAD_DIR/VWICCOABridge.jar" ] || [ ! -f "$PAYLOAD_DIR/touareg_iccoacd" ] || \
   [ ! -f "$PAYLOAD_DIR/FILE_SIZES" ] || [ ! -f "$PAYLOAD_DIR/SHA256SUMS" ]; then
    echo "ABORT: missing ICCOA payload files in $PAYLOAD_DIR"
    ensure_modkit_rw
    exit 1
fi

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

# Mount /mnt/ota and pre-create ModKit Mods root so install_iccoa.sh installs Persist cleanly on stock cars
if [ ! -e "/mnt/ota" ]; then
    mkdir -p /mnt/ota 2>/dev/null
    mount -t qnx6 /dev/mnanda0t177.16 /mnt/ota 2>/dev/null
fi
mount -uw /mnt/ota 2>/dev/null
mkdir -p /mnt/ota/modkit/Mods 2>/dev/null

# Stage A: base wired install (jar + binary + smartphone_integrator rules + bundle slot + Persist)
echo "[STAGE A] Running base installer install_iccoa.sh --no-reboot ..."
sh "$PAYLOAD_DIR/install_iccoa.sh" --no-reboot
RC=$?

# install_iccoa.sh remounts /mnt/app RO; restore RW before Stage B & final ModKit handoff
ensure_modkit_rw

if [ "$RC" -ne 0 ]; then
    echo "ABORT: install_iccoa.sh exited with code $RC"
    exit "$RC"
fi

# Stage B: dual-mode wireless upgrade (v2.0.8 binary + RTL8761B BLE rule + 5GHz Wi-Fi handoff)
echo "[STAGE B] Running dual-mode wireless installer install_v20_wireless.sh --no-reboot ..."
sh "$PAYLOAD_DIR/install_v20_wireless.sh" --no-reboot
RC=$?

# install_v20_wireless.sh remounts /mnt/system & /mnt/app RO; restore RW for ModKit finish
ensure_modkit_rw

if [ "$RC" -ne 0 ]; then
    echo "ABORT: install_v20_wireless.sh exited with code $RC"
    exit "$RC"
fi

echo "[USB INSTALL OK] VW_ICCOA_CarLink v2.0.8 dual-mode installed; handing back to ModKit"
exit 0
