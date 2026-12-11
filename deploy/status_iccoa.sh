#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink Read-Only Diagnostics v1.9.2

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

SI_JSON="/mnt/system/etc/eso/production/smartphone_integrator.json"
BP_FILE="/mnt/app/eso/hmi/lsd/config/bundles.properties"
JAR_PATH="/mnt/app/eso/hmi/lsd/jars/VWICCOABridge.jar"
BIN_PATH="/mnt/app/eso/bin/apps/touareg_iccoa/touareg_iccoacd"
PERSIST_DIR="/mnt/persist_new/vw_iccoa"
BACKUP_DIR="/mnt/persist_new/backup"
MODKIT_ENTRY="/mnt/ota/modkit/modkit_persist.sh"
MODKIT_PERSIST="/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh"
USB_DEV="/dev/io-usb/io-usb"

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

echo "================================================================"
echo " Touareg CR7 ICCOA CarLink v1.9.2 Health & Status"
echo "================================================================"

echo "--- 0. ModKit Root Persist Autostart ---"
[ -f "$MODKIT_ENTRY" ] && echo "  ModKit Entry   : PRESENT ($MODKIT_ENTRY)" || echo "  ModKit Entry   : NOT FOUND ($MODKIT_ENTRY)"
if [ -f "$MODKIT_PERSIST" ]; then
    MP_INFO=$(ls -l "$MODKIT_PERSIST" 2>/dev/null | awk 'NR==1 {print $1 " " $3 ":" $4 " " $5 "B"}')
    echo "  Persist Script : PRESENT ($MODKIT_PERSIST | $MP_INFO)"
else
    echo "  Persist Script : MISSING ($MODKIT_PERSIST)"
fi

if [ -f /tmp/iccoa_root_sup.pid ]; then
    SPID=$(read_pid_file /tmp/iccoa_root_sup.pid)
    if [ -n "$SPID" ] && [ -d "/proc/$SPID" ]; then
        SUP_OWNER=$(ls -ld "/proc/$SPID" 2>/dev/null | awk 'NR==1 {print $3 ":" $4}')
        echo "  Root Supervisor: RUNNING (pid=$SPID owner=${SUP_OWNER:-unknown})"
    else
        echo "  Root Supervisor: DEAD (stale pid=${SPID:-empty})"
    fi
else
    echo "  Root Supervisor: NOT RUNNING (no /tmp/iccoa_root_sup.pid)"
fi
if [ -f /tmp/iccoa_persist_launch.log ]; then
    echo "  Recent persist launch log (/tmp/iccoa_persist_launch.log, last 5 lines):"
    tail -n 5 /tmp/iccoa_persist_launch.log | awk '{print "    " $0}'
fi
if [ -f /tmp/iccoa_root_sup.log ]; then
    echo "  Recent root_sup log (/tmp/iccoa_root_sup.log, last 8 lines):"
    tail -n 8 /tmp/iccoa_root_sup.log | awk '{print "    " $0}'
fi

echo ""
echo "--- 1. Daemon Process, UID & Device Permissions ---"
if [ -f /tmp/iccoa_daemon.pid ]; then
    DPID=$(read_pid_file /tmp/iccoa_daemon.pid)
    if [ -n "$DPID" ] && [ -d "/proc/$DPID" ]; then
        DOWNER=$(ls -ld "/proc/$DPID" 2>/dev/null | awk 'NR==1 {print $3}')
        DGROUP=$(ls -ld "/proc/$DPID" 2>/dev/null | awk 'NR==1 {print $4}')
        if [ "$DOWNER" = "root" ] || [ "$DOWNER" = "0" ]; then
            UID_TAG="OK root"
        else
            UID_TAG="WARN non-root (${DOWNER:-unknown}); /dev/io-usb/io-usb requires root"
        fi
        echo "  touareg_iccoacd : RUNNING (pid=$DPID owner=${DOWNER:-?}:${DGROUP:-?} [$UID_TAG])"
    else
        echo "  touareg_iccoacd : DEAD (stale pid=${DPID:-empty})"
    fi
else
    echo "  touareg_iccoacd : NO PID FILE (/tmp/iccoa_daemon.pid)"
fi
pidin -p touareg_iccoacd 2>/dev/null || pidin ar 2>/dev/null | grep iccoa | grep -v grep

echo "  Permissions check:"
[ -e "$USB_DEV" ] && ls -l "$USB_DEV" 2>/dev/null | awk '{print "    USB dev : " $0}' || echo "    USB dev : MISSING ($USB_DEV)"
[ -d "$PERSIST_DIR" ] && ls -ld "$PERSIST_DIR" 2>/dev/null | awk '{print "    Persist : " $0}' || echo "    Persist : MISSING ($PERSIST_DIR)"
for f in /tmp/iccoa_root_sup.pid /tmp/iccoa_daemon.pid /tmp/iccoa_debug.log; do
    if [ -f "$f" ]; then
        ls -l "$f" 2>/dev/null | awk '{print "    Runtime : " $0}'
    fi
done

echo ""
echo "--- 2. USB Devices (Samsung 0x04e8 / Google AOA 0x18d1:0x2d00..05) ---"
if command -v usb >/dev/null 2>&1; then
    usb -v 2>/dev/null | awk '
    /Device Address|Vendor|Product|Class/ { print "  " $0 }
    ' | head -n 40
else
    echo "  'usb' utility not in PATH"
fi

echo ""
echo "--- 3. Installation & Config Health ---"
[ -f "$BIN_PATH" ] && echo "  Binary : PRESENT ($BIN_PATH)" || echo "  Binary : MISSING ($BIN_PATH)"
[ -f "$JAR_PATH" ] && echo "  Bridge : PRESENT ($JAR_PATH)" || echo "  Bridge : MISSING ($JAR_PATH)"
[ -f "$BACKUP_DIR/smartphone_integrator.json.orig" ] && echo "  SI Bak : OK" || echo "  SI Bak : MISSING"
[ -f "$BACKUP_DIR/bundles.properties.orig" ] && echo "  BP Bak : OK" || echo "  BP Bak : MISSING"

if [ -f "$BP_FILE" ]; then
    SLOT=$(awk '/^Bundle\.Name\.[0-9]+[ \t]*=[ \t]*VWICCOABridge/ {print $0}' "$BP_FILE")
    echo "  OSGi   : ${SLOT:-NOT REGISTERED}"
fi

if [ -f "$SI_JSON" ]; then
    SI_CNT=$(awk '
    BEGIN { in_ign = 0 }
    /"ignoredDeviceList"[ \t]*:[ \t]*\[/ { in_ign = 1; next }
    in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ { in_ign = 0; next }
    in_ign == 1 {
        low = tolower($0)
        if (index(low, "\"0x04e8:*\"") > 0 || index(low, "\"0x18d1:0x2d00\"") > 0 ||
            index(low, "\"0x18d1:0x2d01\"") > 0 || index(low, "\"0x18d1:0x2d04\"") > 0 ||
            index(low, "\"0x18d1:0x2d05\"") > 0 || index(low, "\"0x22d9:*\"") > 0 ||
            index(low, "\"0x2a70:*\"") > 0 || index(low, "\"0x2ae5:*\"") > 0 ||
            index(low, "\"0x2717:*\"") > 0 || index(low, "\"0x2d95:*\"") > 0 ||
            index(low, "\"0x2a45:*\"") > 0 || index(low, "\"0x29a9:*\"") > 0 ||
            index(low, "\"0x351d:*\"") > 0 || index(low, "\"0x19d2:*\"") > 0 ||
            index(low, "\"0x17ef:*\"") > 0) c++
    }
    END { print c+0 }
    ' "$SI_JSON")
    CMT_CNT=$(awk '/^[ \t]*##/ {c++} END {print c+0}' "$SI_JSON")
    echo "  SI JSON: ignoredDeviceList ICCOA rules=$SI_CNT/15, ##_comments=$CMT_CNT"
fi

echo ""
echo "--- 4. Persistence & Disk Space ---"
ls -la "$PERSIST_DIR" 2>/dev/null || echo "  $PERSIST_DIR missing"
df -k /mnt/persist_new /mnt/ota /mnt/app 2>/dev/null

echo ""
echo "--- 5. Runtime Flags (/tmp/iccoa_*) ---"
ls -la /tmp/iccoa_* 2>/dev/null || echo "  (none)"

echo ""
echo "--- 5b. Display 4 Cluster Map Bypass (/tmp/cluster_source.state & /tmp/cl_status) ---"
if [ -f /tmp/cluster_source.state ]; then
    cat /tmp/cluster_source.state
else
    echo "  /tmp/cluster_source.state: (not yet written)"
fi
if [ -f /tmp/cl_status ]; then
    echo "  /tmp/cl_status: $(cat /tmp/cl_status)"
fi
[ -f /tmp/iccoa_no_cluster ] && echo "  [SWITCH] /tmp/iccoa_no_cluster PRESENT (cluster map disabled)"
[ -f /tmp/iccoa_no_ann_heal ] && echo "  [SWITCH] /tmp/iccoa_no_ann_heal PRESENT (auto conn=112 self-heal disabled)"
[ -f /tmp/iccoa_no_hfp_yield ] && echo "  [SWITCH] /tmp/iccoa_no_hfp_yield PRESENT (all auto BT HFP yield disabled)"
[ -f /tmp/iccoa_no_session_hfp_yield ] && echo "  [SWITCH] /tmp/iccoa_no_session_hfp_yield PRESENT (session-level HFP yield disabled)"
[ -f /tmp/iccoa_use_tel6 ] && echo "  [SWITCH] /tmp/iccoa_use_tel6 PRESENT (experimental Mode C TEL6/168 routing enabled)"
[ -f /mnt/app/eso/bin/apps/touareg_iccoa/disable_cluster_map ] && echo "  [SWITCH] disable_cluster_map PRESENT"

echo ""
echo "--- 6. VWICCOABridge State (/tmp/iccoa_touch_probe.state & :6035) ---"
if [ -f /tmp/iccoa_touch_probe.state ]; then
    cat /tmp/iccoa_touch_probe.state
else
    echo "  (not yet written)"
fi
if [ -f /tmp/iccoa_touch_probe.log ]; then
    echo "  Recent [AF6035] events (last 10 lines):"
    awk '/\[AF6035\]/ { buf[n++ % 10] = $0 } END { s = (n > 10) ? n - 10 : 0; for (i = s; i < n; i++) print "    " buf[i % 10] }' /tmp/iccoa_touch_probe.log 2>/dev/null
fi

echo ""
echo "--- 7. Recent Daemon Log (/tmp/iccoa_debug.log, last 35 lines) ---"
if [ -f /tmp/iccoa_debug.log ]; then
    tail -n 35 /tmp/iccoa_debug.log
else
    echo "  (no /tmp/iccoa_debug.log)"
fi
