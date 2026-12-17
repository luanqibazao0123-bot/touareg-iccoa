#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink Read-Only Diagnostics v2.0.8
# 100% backward compatible with v1.9.x status output + v2.0 dual-mode (0BDA:8771 / bcm0 / 57209) checks.
# Pure POSIX sh + awk only (ZERO bashisms, ZERO sed -i/mktemp/dirname/tr/wc/curl/nc).

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

APP_ROOT="${ICCOA20_APP_ROOT:-/mnt/app}"
SYS_ROOT="${ICCOA20_SYS_ROOT:-/mnt/system}"
PERSIST_ROOT="${ICCOA20_PERSIST_ROOT:-/mnt/persist_new}"
OTA_ROOT="${ICCOA20_OTA_ROOT:-/mnt/ota}"
TMP_ROOT="${ICCOA20_TMP_ROOT:-/tmp}"
SKIP_EXEC="${ICCOA20_SKIP_EXEC:-0}"

SI_JSON="$SYS_ROOT/etc/eso/production/smartphone_integrator.json"
BP_FILE="$APP_ROOT/eso/hmi/lsd/config/bundles.properties"
JAR_PATH="$APP_ROOT/eso/hmi/lsd/jars/VWICCOABridge.jar"
APP_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
HICAR_APP_DIR="$APP_ROOT/eso/bin/apps/touareg_hicar"
BIN_PATH="$APP_DIR/touareg_iccoacd"
RTL_FW_OVERRIDE="$APP_DIR/rtl8761b_fw.bin"
PERSIST_DIR="$PERSIST_ROOT/vw_iccoa"
BACKUP_DIR="$PERSIST_ROOT/backup"
V20_BAK_DIR="$BACKUP_DIR/iccoa_pre_v20"
MODKIT_ENTRY="$OTA_ROOT/modkit/modkit_persist.sh"
MODKIT_PERSIST="$OTA_ROOT/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh"
USB_DEV="/dev/io-usb/io-usb"

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

get_size() {
    [ -f "$1" ] || { echo 0; return 1; }
    ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
}

echo "================================================================"
echo " Touareg CR7 ICCOA CarLink v2.0.8 Dual-Mode Health & Status"
echo "================================================================"

echo "--- 0. ModKit Root Persist Autostart ---"
[ -f "$MODKIT_ENTRY" ] && echo "  ModKit Entry   : PRESENT ($MODKIT_ENTRY)" || echo "  ModKit Entry   : NOT FOUND ($MODKIT_ENTRY)"
if [ -f "$MODKIT_PERSIST" ]; then
    MP_INFO=$(ls -l "$MODKIT_PERSIST" 2>/dev/null | awk 'NR==1 {print $1 " " $3 ":" $4 " " $5 "B"}')
    echo "  Persist Script : PRESENT ($MODKIT_PERSIST | $MP_INFO)"
else
    echo "  Persist Script : MISSING ($MODKIT_PERSIST)"
fi

if [ -f "$TMP_ROOT/iccoa_root_sup.pid" ]; then
    SPID=$(read_pid_file "$TMP_ROOT/iccoa_root_sup.pid")
    if [ -n "$SPID" ] && [ -d "/proc/$SPID" ]; then
        SUP_OWNER=$(ls -ld "/proc/$SPID" 2>/dev/null | awk 'NR==1 {print $3 ":" $4}')
        echo "  Root Supervisor: RUNNING (pid=$SPID owner=${SUP_OWNER:-unknown})"
    else
        echo "  Root Supervisor: DEAD (stale pid=${SPID:-empty})"
    fi
else
    echo "  Root Supervisor: NOT RUNNING (no $TMP_ROOT/iccoa_root_sup.pid)"
fi
if [ -f "$TMP_ROOT/iccoa_persist_launch.log" ]; then
    echo "  Recent persist launch log ($TMP_ROOT/iccoa_persist_launch.log, last 5 lines):"
    tail -n 5 "$TMP_ROOT/iccoa_persist_launch.log" | awk '{print "    " $0}'
fi
if [ -f "$TMP_ROOT/iccoa_root_sup.log" ]; then
    echo "  Recent root_sup log ($TMP_ROOT/iccoa_root_sup.log, last 8 lines):"
    tail -n 8 "$TMP_ROOT/iccoa_root_sup.log" | awk '{print "    " $0}'
fi

echo ""
echo "--- 1. Daemon Process, UID & Device Permissions ---"
if [ "$SKIP_EXEC" != "1" ] && [ -x "$BIN_PATH" ]; then
    VER_STR=$("$BIN_PATH" --version 2>/dev/null | awk 'NR==1 {print $0}')
    [ -n "$VER_STR" ] && echo "  Binary Version  : $VER_STR"
fi
if [ -f "$TMP_ROOT/iccoa_daemon.pid" ]; then
    DPID=$(read_pid_file "$TMP_ROOT/iccoa_daemon.pid")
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
    echo "  touareg_iccoacd : NO PID FILE ($TMP_ROOT/iccoa_daemon.pid)"
fi
if command -v pidin >/dev/null 2>&1; then
    pidin -p touareg_iccoacd 2>/dev/null || pidin ar 2>/dev/null | awk '/iccoa/ && !/awk/'
fi

echo "  Permissions check:"
[ -e "$USB_DEV" ] && ls -l "$USB_DEV" 2>/dev/null | awk '{print "    USB dev : " $0}' || echo "    USB dev : MISSING ($USB_DEV)"
[ -d "$PERSIST_DIR" ] && ls -ld "$PERSIST_DIR" 2>/dev/null | awk '{print "    Persist : " $0}' || echo "    Persist : MISSING ($PERSIST_DIR)"
for f in "$TMP_ROOT/iccoa_root_sup.pid" "$TMP_ROOT/iccoa_daemon.pid" "$TMP_ROOT/iccoa_debug.log"; do
    if [ -f "$f" ]; then
        ls -l "$f" 2>/dev/null | awk '{print "    Runtime : " $0}'
    fi
done

echo ""
echo "--- 2. USB Devices (Phones + Wireless BT Dongle 0BDA:8771) ---"
if command -v usb >/dev/null 2>&1; then
    RTL_USB=$(usb -v 2>/dev/null | awk '
    BEGIN { in_rtl = 0; hit = ""; dev = ""; prod = "" }
    /Device Address/ { in_rtl = 0; dev = $0; prod = "" }
    /Vendor/ {
        low = tolower($0)
        if (index(low, "0x0bda") > 0 || index(low, "0bda") > 0) in_rtl = 1
    }
    /Product/ {
        if (in_rtl) {
            low = tolower($0)
            if (index(low, "8771") > 0 || index(low, "a725") > 0 || index(low, "877b") > 0 || index(low, "b85b") > 0) {
                prod = $0
                hit = dev " | " prod
            }
        }
    }
    END { print hit }
    ')
    if [ -n "$RTL_USB" ]; then
        echo "  BT Dongle (0BDA:8771): DETECTED ($RTL_USB)"
    else
        echo "  BT Dongle (0BDA:8771): NOT DETECTED (wired-only standby)"
    fi
    usb -v 2>/dev/null | awk '
    /Device Address|Vendor|Product|Class/ { print "  " $0 }
    ' | head -n 40
else
    echo "  'usb' utility not in PATH"
fi

echo ""
echo "--- 3. Installation & Config Health ---"
[ -f "$BIN_PATH" ] && echo "  Binary : PRESENT ($BIN_PATH | $(get_size "$BIN_PATH") B)" || echo "  Binary : MISSING ($BIN_PATH)"
[ -f "$JAR_PATH" ] && echo "  Bridge : PRESENT ($JAR_PATH | $(get_size "$JAR_PATH") B)" || echo "  Bridge : MISSING ($JAR_PATH)"
[ -f "$BACKUP_DIR/smartphone_integrator.json.orig" ] && echo "  SI Bak : OK" || echo "  SI Bak : MISSING"
[ -f "$BACKUP_DIR/bundles.properties.orig" ] && echo "  BP Bak : OK" || echo "  BP Bak : MISSING"
if [ -d "$V20_BAK_DIR" ] && [ -f "$V20_BAK_DIR/smartphone_integrator.json" ]; then
    echo "  v2.0Bk : OK ($V20_BAK_DIR)"
else
    echo "  v2.0Bk : NOT PRESENT ($V20_BAK_DIR)"
fi
if [ -f "$RTL_FW_OVERRIDE" ]; then
    echo "  RTL FW : EXTERNAL OVERRIDE ($RTL_FW_OVERRIDE | $(get_size "$RTL_FW_OVERRIDE") B)"
else
    echo "  RTL FW : EMBEDDED DEFAULT (34,428 B EPATCH in touareg_iccoacd)"
fi

if [ -f "$BP_FILE" ]; then
    SLOT=$(awk '/^Bundle\.Name\.[0-9]+[ \t]*=[ \t]*VWICCOABridge/ {print $0}' "$BP_FILE")
    echo "  OSGi   : ${SLOT:-NOT REGISTERED}"
    HSLOT=$(awk '/^Bundle\.Name\.[0-9]+[ \t]*=[ \t]*VWHicarBridge/ {print $0}' "$BP_FILE")
    [ -n "$HSLOT" ] && echo "  HiCar  : $HSLOT (coexist)"
fi
[ -f "$HICAR_APP_DIR/icon_on_mirrorlink" ] && echo "  ML Flag: $HICAR_APP_DIR/icon_on_mirrorlink PRESENT (MirrorLinkHider bypassed)"
[ -f "$TMP_ROOT/iccoa_show_mirrorlink" ] && echo "  ML Flag: $TMP_ROOT/iccoa_show_mirrorlink PRESENT"
[ -f "$TMP_ROOT/hicar_show_mirrorlink" ] && echo "  ML Flag: $TMP_ROOT/hicar_show_mirrorlink PRESENT"

if [ -f "$SI_JSON" ]; then
    SI_STATS=$(awk '
    BEGIN { in_ign = 0; iccoa = 0; rtl = 0; hicar = 0; cmts = 0 }
    /^[ \t]*##/ { cmts++ }
    /"ignoredDeviceList"[ \t]*:[ \t]*\[/ {
        low = tolower($0)
        if ($0 ~ /\[.*\]/) {
            if (index(low, "\"0x0bda:0x8771\"") > 0) rtl++
            if (index(low, "\"0x12d1:") > 0) hicar++
            if (index(low, "\"0x339b:") > 0) hicar++
            next
        }
        in_ign = 1
        next
    }
    in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ { in_ign = 0; next }
    in_ign == 1 {
        if ($0 ~ /^[ \t]*##/) next
        low = tolower($0)
        if (index(low, "\"0x0bda:0x8771\"") > 0) rtl++
        if (index(low, "\"0x12d1:") > 0 || index(low, "\"0x339b:") > 0) hicar++
        if (index(low, "\"0x04e8:*\"") > 0 || index(low, "\"0x18d1:0x2d00\"") > 0 ||
            index(low, "\"0x18d1:0x2d01\"") > 0 || index(low, "\"0x18d1:0x2d04\"") > 0 ||
            index(low, "\"0x18d1:0x2d05\"") > 0 || index(low, "\"0x22d9:*\"") > 0 ||
            index(low, "\"0x2a70:*\"") > 0 || index(low, "\"0x2ae5:*\"") > 0 ||
            index(low, "\"0x2717:*\"") > 0 || index(low, "\"0x2d95:*\"") > 0 ||
            index(low, "\"0x2a45:*\"") > 0 || index(low, "\"0x29a9:*\"") > 0 ||
            index(low, "\"0x351d:*\"") > 0 || index(low, "\"0x19d2:*\"") > 0 ||
            index(low, "\"0x17ef:*\"") > 0) iccoa++
    }
    END { print iccoa+0, cmts+0, rtl+0, hicar+0 }
    ' "$SI_JSON")
    set -- $SI_STATS
    SI_CNT="$1"; CMT_CNT="$2"; RTL_CNT="$3"; HICAR_CNT="$4"
    echo "  SI JSON: ignoredDeviceList ICCOA rules=$SI_CNT/15, ##_comments=$CMT_CNT, 0x0bda:0x8771=$RTL_CNT/1, hicar_rules=$HICAR_CNT"
fi

echo ""
echo "--- 4. Persistence & Disk Space ---"
ls -la "$PERSIST_DIR" 2>/dev/null || echo "  $PERSIST_DIR missing"
df -k "$PERSIST_ROOT" "$OTA_ROOT" "$APP_ROOT" 2>/dev/null

echo ""
echo "--- 5. Runtime Flags ($TMP_ROOT/iccoa_*) ---"
ls -la "$TMP_ROOT"/iccoa_* 2>/dev/null || echo "  (none)"

echo ""
echo "--- 5b. Display 4 Cluster Map Bypass ($TMP_ROOT/cluster_source.state & $TMP_ROOT/cl_status) ---"
if [ -f "$TMP_ROOT/cluster_source.state" ]; then
    cat "$TMP_ROOT/cluster_source.state"
else
    echo "  $TMP_ROOT/cluster_source.state: (not yet written)"
fi
if [ -f "$TMP_ROOT/cl_status" ]; then
    echo "  $TMP_ROOT/cl_status: $(cat "$TMP_ROOT/cl_status")"
fi
[ -f "$TMP_ROOT/iccoa_no_cluster" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_no_cluster PRESENT (cluster map disabled)"
[ -f "$TMP_ROOT/iccoa_no_hfp_yield" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_no_hfp_yield PRESENT (all auto BT HFP yield disabled)"
[ -f "$TMP_ROOT/iccoa_no_session_hfp_yield" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_no_session_hfp_yield PRESENT (session-level HFP yield disabled)"
[ -f "$TMP_ROOT/iccoa_use_tel6" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_use_tel6 PRESENT (experimental Mode C TEL6/168 routing enabled)"
[ -f "$APP_DIR/disable_cluster_map" ] && echo "  [SWITCH] disable_cluster_map PRESENT"

echo ""
echo "--- 5c. v2.0 Wireless Dual-Mode Status (0BDA:8771 / bcm0 / 57209 & 15550) ---"
if [ -f "$TMP_ROOT/proj_owner.state" ]; then
    echo "  Proj Owner     : $(awk 'NR==1 {print $0}' "$TMP_ROOT/proj_owner.state")"
else
    echo "  Proj Owner     : (idle / no $TMP_ROOT/proj_owner.state)"
fi
[ -f "$TMP_ROOT/hicar_video_active" ] && echo "  HiCar Interlock: ACTIVE ($TMP_ROOT/hicar_video_active -> ICCOA wireless yields)" || echo "  HiCar Interlock: inactive"
[ -f "$TMP_ROOT/carplay_active" ] && echo "  CarPlay Flag   : ACTIVE ($TMP_ROOT/carplay_active -> ICCOA wireless yields)" || echo "  CarPlay Flag   : inactive"
[ -f "$TMP_ROOT/iccoa_no_wireless" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_no_wireless PRESENT (wireless mode disabled)"
[ -f "$TMP_ROOT/iccoa_no_ble" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_no_ble PRESENT (BLE HCI engine disabled)"
[ -f "$TMP_ROOT/iccoa_wireless_only" ] && echo "  [SWITCH] $TMP_ROOT/iccoa_wireless_only PRESENT (wired AOA disabled)"

WIFI_PIN_FILE="$PERSIST_DIR/wifi_pin.txt"
if [ -f "$WIFI_PIN_FILE" ]; then
    WIFI_PIN_SRC=$(awk '
    BEGIN { val = ""; got = 0 }
    {
        if (!got) {
            s = $0
            gsub(/^[ \t\r\n]+|[ \t\r\n]+$/, "", s)
            if (length(s) > 0) { val = s; got = 1 }
        }
    }
    END {
        if (val ~ /^[0-9][0-9][0-9][0-9][0-9][0-9]$/) print "wifi_pin.txt (6-digit custom)"
        else print "default(123456) [WARN: invalid wifi_pin.txt]"
    }
    ' "$WIFI_PIN_FILE" 2>/dev/null)
    echo "  Wireless PIN   : ${WIFI_PIN_SRC:-default(123456)} ($WIFI_PIN_FILE)"
else
    echo "  Wireless PIN   : default(123456) (custom override: $WIFI_PIN_FILE)"
fi

if [ -f "$TMP_ROOT/touareg_bt_hub.port" ]; then
    HUB_SUM=$(awk -F= '
    {
        k = $1; gsub(/^[ \t]+|[ \t\r]+$/, "", k)
        v = substr($0, index($0, "=") + 1); gsub(/\r$/, "", v)
        if (k == "port") p = v
        else if (k == "pid") pid = v
        else if (k == "ts") ts = v
        else if (k == "bt_mac") mac = v
    }
    END { print "port=" (p != "" ? p : "?") " pid=" (pid != "" ? pid : "?") " ts=" (ts != "" ? ts : "?") " bt_mac=" (mac != "" ? mac : "?") }
    ' "$TMP_ROOT/touareg_bt_hub.port")
    echo "  Shared BT Hub  : PRESENT ($HUB_SUM)"
else
    echo "  Shared BT Hub  : absent (standalone 0BDA:8771 direct USB mode)"
fi

AP_CONF_FILE=""
for cand in "$TMP_ROOT/ap.config.bcm0" "$TMP_ROOT/ap.config.bcm1"; do
    if [ -f "$cand" ]; then
        if awk -F= '$1 ~ /^[ \t]*interface[ \t]*$/ { v=$2; gsub(/^[ \t]+|[ \t\r]+$/, "", v); if (v == "bcm0") found=1 } END { exit(found ? 0 : 1) }' "$cand" 2>/dev/null; then
            AP_CONF_FILE="$cand"
            break
        fi
        [ -z "$AP_CONF_FILE" ] && AP_CONF_FILE="$cand"
    fi
done

if [ -n "$AP_CONF_FILE" ]; then
    AP_SUMMARY=$(awk -F= -v fname="$AP_CONF_FILE" '
    BEGIN { iface = "bcm0"; ssid = "?"; ch = "?"; hid = "0"; psk = "MISSING" }
    {
        k = $1; gsub(/^[ \t]+|[ \t\r]+$/, "", k)
        v = substr($0, index($0, "=") + 1); gsub(/\r$/, "", v)
        if (k == "interface" && length(v) > 0) iface = v
        else if (k == "ssid") ssid = v
        else if (k == "channel") ch = v
        else if (k == "ignore_broadcast_ssid") hid = v
        else if (k == "wpa_passphrase" && length(v) > 0) psk = "SET(" length(v) "ch)"
    }
    END {
        freq = ""
        if (ch ~ /^[0-9]+$/) {
            c = ch + 0
            if (c >= 32) freq = " (" (5000 + c * 5) "MHz/5GHz)"
            else if (c >= 1 && c <= 13) freq = " (" (2407 + c * 5) "MHz/2.4GHz)"
            else if (c == 14) freq = " (2484MHz/2.4GHz)"
        }
        warn = (hid == "1") ? " [WARN:HIDDEN_SSID]" : ""
        print "file=" fname " iface=" iface " ssid=\"" ssid "\" ch=" ch freq " psk=" psk " hidden=" hid warn
    }
    ' "$AP_CONF_FILE")
    echo "  bcm0 AP Config : PRESENT ($AP_SUMMARY)"
else
    echo "  bcm0 AP Config : NOT FOUND ($TMP_ROOT/ap.config.bcm0 or $TMP_ROOT/ap.config.bcm1)"
fi

if command -v ifconfig >/dev/null 2>&1; then
    BCM0_INFO=$(ifconfig bcm0 2>/dev/null | awk '
    BEGIN { flags = ""; ip = ""; addr = ""; st = "" }
    NR == 1 { flags = $0 }
    /inet / { for (i = 1; i <= NF; i++) if ($i == "inet") { ip = $(i + 1); break } }
    /address:/ { addr = $2 }
    /status:/ { st = $2 }
    END {
        if (flags == "") print "NOT_FOUND"
        else print "ip=" (ip != "" ? ip : "none") " status=" (st != "" ? st : "unknown") " mac=" (addr != "" ? addr : "n/a")
    }
    ')
    echo "  bcm0 Interface : $BCM0_INFO"
else
    echo "  bcm0 Interface : 'ifconfig' not in PATH"
fi

if command -v pfctl >/dev/null 2>&1; then
    PF_RES=$(pfctl -sr 2>/dev/null | awk '
    BEGIN { p57209 = 0; p15550 = 0; oem = 0 }
    /bcm0/ && /57209/ { p57209++ }
    /bcm0/ && /15550/ { p15550++ }
    /bcm2|50421|ncm0/ { oem++ }
    END { print "bcm0:57209=" (p57209 > 0 ? "PASS" : "MISSING") " bcm0:15550=" (p15550 > 0 ? "PASS" : "MISSING") " oem_rules=" oem }
    ')
    echo "  PF Firewall    : $PF_RES"
else
    echo "  PF Firewall    : 'pfctl' not in PATH"
fi
if [ -f "$TMP_ROOT/iccoa_pf.conf" ]; then
    echo "  PF Stage File  : PRESENT ($TMP_ROOT/iccoa_pf.conf | $(get_size "$TMP_ROOT/iccoa_pf.conf") B)"
fi
if [ -f "$TMP_ROOT/iccoa_pf_err.txt" ] && [ -s "$TMP_ROOT/iccoa_pf_err.txt" ]; then
    echo "  [WARN] PF Error ($TMP_ROOT/iccoa_pf_err.txt):"
    tail -n 5 "$TMP_ROOT/iccoa_pf_err.txt" | awk '{print "    " $0}'
fi

if command -v netstat >/dev/null 2>&1; then
    PORTS_OUT=$(netstat -an 2>/dev/null | awk '
    /([.:]57209|[.:]15550|[.:]6035)([ \t]|$)/ {
        print "    " $0
        c++
        if (c >= 12) exit
    }
    ')
    if [ -n "$PORTS_OUT" ]; then
        echo "  Sockets (57209/15550/6035):"
        echo "$PORTS_OUT"
    else
        echo "  Sockets (57209/15550/6035): none listening"
    fi
else
    echo "  Sockets (57209/15550/6035): 'netstat' not in PATH"
fi

if [ -f "$TMP_ROOT/iccoa_debug.log" ]; then
    WL_EVENTS=$(awk '
    /BLE|HCI|0BDA|0bda|8771|bcm0|57209|15550|WIFI|WIRELESS|UnionShare|PF/ {
        buf[n++ % 10] = $0
    }
    END {
        s = (n > 10) ? n - 10 : 0
        for (i = s; i < n; i++) print "    " buf[i % 10]
    }
    ' "$TMP_ROOT/iccoa_debug.log" 2>/dev/null)
    if [ -n "$WL_EVENTS" ]; then
        echo "  Recent v2.0 Wireless/BLE events (last 10 lines):"
        echo "$WL_EVENTS"
    fi
fi

echo ""
echo "--- 6. VWICCOABridge State ($TMP_ROOT/iccoa_touch_probe.state & :6035) ---"
if [ -f "$TMP_ROOT/iccoa_touch_probe.state" ]; then
    cat "$TMP_ROOT/iccoa_touch_probe.state"
else
    echo "  (not yet written)"
fi
if [ -f "$TMP_ROOT/iccoa_touch_probe.log" ]; then
    echo "  Recent [AF6035] events (last 10 lines):"
    awk '/\[AF6035\]/ { buf[n++ % 10] = $0 } END { s = (n > 10) ? n - 10 : 0; for (i = s; i < n; i++) print "    " buf[i % 10] }' "$TMP_ROOT/iccoa_touch_probe.log" 2>/dev/null
fi

echo ""
echo "--- 7. Recent Daemon Log ($TMP_ROOT/iccoa_debug.log, last 35 lines) ---"
if [ -f "$TMP_ROOT/iccoa_debug.log" ]; then
    tail -n 35 "$TMP_ROOT/iccoa_debug.log"
else
    echo "  (no $TMP_ROOT/iccoa_debug.log)"
fi
