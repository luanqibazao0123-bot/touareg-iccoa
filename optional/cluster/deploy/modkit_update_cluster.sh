#!/bin/ksh
# Touareg CR7 (MH2p / QNX 6.6) Optional Display 4 Cluster Engine v1.8.1 - ModKit USB Installer
# Placed at: 未选模块/VW_ICCOA_Cluster/Update/install.sh
# Usage:
#   - Drag the entire VW_ICCOA_Cluster folder from 未选模块/ into Mods/ on the FAT32 USB drive.
#   - Plug the USB drive into the front data USB port to install automatically (zero SSH!).
#   - To roll back via USB: create an empty file named rollback.txt inside Mods/VW_ICCOA_Cluster/
#     and plug the USB drive in once.
#
# Safety rules:
#   1. Pure POSIX QNX ksh only, pure Unix LF, zero /tmp subdirectories.
#   2. Never triggers gem-reset mid-SWDL (passes --no-reboot & CL18_SKIP_RESTART=1).
#   3. If Display 4 cluster base (VW_HUD_3_CarPlayCluster / VWClusterNav*.jar) is absent,
#      skips cleanly with exit 0 so the main VW_ICCOA_CarLink install is never disrupted.
#   4. Always leaves /mnt/app and /mnt/ota mounted RW for ModKit SWDL completion.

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
MOD_ROOT="${UPDATE_DIR%/*}"

ensure_modkit_rw() {
    sync
    mount -uw /mnt/app 2>/dev/null
    mount -uw /mnt/ota 2>/dev/null
}

echo "================================================================"
echo " Touareg Optional Cluster Engine v1.8.1 - ModKit USB Installer"
echo " OEM / REGION    : ${OEM:-unknown} / ${REGION:-unknown}"
echo " UPDATE_DIR      : $UPDATE_DIR"
echo "================================================================"

if [ -n "$OEM" ] && [ "$OEM" != "VW" ]; then
    echo "ABORT: unsupported OEM=$OEM (VW Touareg CR7 MH2p only)"
    ensure_modkit_rw
    exit 1
fi

if [ ! -e "/mnt/app/eso" ]; then
    mkdir -p /mnt/app 2>/dev/null
    mount -t qnx6 /dev/mnanda0t177.1 /mnt/app 2>/dev/null
fi
mount -uw /mnt/app 2>/dev/null

# Optional USB one-click rollback via rollback.txt
if [ -f "$MOD_ROOT/rollback.txt" ] || [ -f "$UPDATE_DIR/rollback.txt" ]; then
    RB_SH="/mnt/persist_new/backup/cluster_pre_v18/rollback_cluster_v18.sh"
    if [ -f "$RB_SH" ]; then
        echo "[USB ROLLBACK] rollback.txt detected -> running $RB_SH --no-reboot ..."
        CL18_SKIP_RESTART=1 sh "$RB_SH" --no-reboot
        RC=$?
        ensure_modkit_rw
        exit "$RC"
    else
        echo "[USB ROLLBACK] No backup found at $RB_SH; nothing to roll back"
        ensure_modkit_rw
        exit 0
    fi
fi

# Check Display 4 cluster base prerequisite cleanly (never break main ICCOA install)
HAS_BASE=0
if [ -f "/mnt/app/eso/bin/apps/cluster/cl_render" ] && [ -f "/mnt/app/eso/bin/apps/cluster/clusterd" ]; then
    HAS_BASE=1
else
    for _j in /mnt/app/eso/hmi/lsd/jars/VWClusterNav*.jar; do
        if [ -f "$_j" ]; then
            HAS_BASE=1
            break
        fi
    done
fi

if [ "$HAS_BASE" != "1" ]; then
    echo "[SKIP] Display 4 cluster base (VW_HUD_3_CarPlayCluster / VWClusterNav*.jar) not detected."
    echo "       Please install VW_HUD_3_CarPlayCluster from a78c7/touareg-cn-carplay-mods first."
    echo "       Main VW_ICCOA_CarLink center-screen installation is NOT affected."
    ensure_modkit_rw
    exit 0
fi

if [ ! -f "$PAYLOAD_DIR/install_cluster_v18.sh" ] || [ ! -f "$PAYLOAD_DIR/cl_render" ] || \
   [ ! -f "$PAYLOAD_DIR/clusterd" ] || [ ! -f "$PAYLOAD_DIR/iccoa_crop.conf" ] || \
   [ ! -f "$PAYLOAD_DIR/hicar_crop.conf" ] || [ ! -f "$PAYLOAD_DIR/FILE_SIZES" ] || \
   [ ! -f "$PAYLOAD_DIR/SHA256SUMS" ]; then
    echo "ABORT: missing cluster payload files in $PAYLOAD_DIR"
    ensure_modkit_rw
    exit 1
fi

echo "[USB CLUSTER] Installing Display 4 Cluster Engine v1.8.1 (default: OEM dual-dial centered) ..."
CL18_SKIP_RESTART=1 sh "$PAYLOAD_DIR/install_cluster_v18.sh" --no-reboot
RC=$?
ensure_modkit_rw
if [ "$RC" -ne 0 ]; then
    echo "ABORT: install_cluster_v18.sh exited with code $RC"
    exit "$RC"
fi

echo "[USB CLUSTER OK] Display 4 Cluster Engine v1.8.1 installed; handing back to ModKit"
exit 0
