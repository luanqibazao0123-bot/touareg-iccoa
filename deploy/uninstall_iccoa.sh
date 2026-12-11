#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink One-Click Safe Uninstaller v1.9.2
# Cleanly stops ModKit root supervisor & touareg_iccoacd, removes ModKit Persist hook,
# restores smartphone_integrator.json & bundles.properties, and removes VWICCOABridge.jar & binary.
# Options:
#   --purge-keys            Also delete pairing keys in /mnt/persist_new/vw_iccoa (kept by default)
#   --restore-orig-bundles  Restore full bundles.properties.orig instead of surgical slot removal
#   --no-reboot             Skip automatic gem-reset reboot

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

SI_JSON="/mnt/system/etc/eso/production/smartphone_integrator.json"
BP_FILE="/mnt/app/eso/hmi/lsd/config/bundles.properties"
JARS_DIR="/mnt/app/eso/hmi/lsd/jars"
APP_DIR="/mnt/app/eso/bin/apps/touareg_iccoa"
PERSIST_DIR="/mnt/persist_new/vw_iccoa"
BACKUP_DIR="/mnt/persist_new/backup"
MODKIT_APP_DIR="/mnt/ota/modkit/Mods/VW_ICCOA_CarLink"

SI_ORIG="$BACKUP_DIR/smartphone_integrator.json.orig"
BP_ORIG="$BACKUP_DIR/bundles.properties.orig"
BNAME="VWICCOABridge"

TMP_SI_UN="/tmp/iccoa_si_un_new"
TMP_BP_UN="/tmp/iccoa_bp_un_new"

PURGE_KEYS=0
RESTORE_ORIG_BP=0
NO_REBOOT=0

for arg in "$@"; do
    case "$arg" in
        --purge-keys)           PURGE_KEYS=1 ;;
        --restore-orig-bundles) RESTORE_ORIG_BP=1 ;;
        --no-reboot)            NO_REBOOT=1 ;;
    esac
done

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

echo "================================================================"
echo " Touareg CR7 (P2878) ICCOA CarLink Uninstaller v1.9.2"
echo "================================================================"

# ----------------------------------------------------------------
# Step 1: Gracefully stop root supervisor FIRST, then touareg_iccoacd
# ----------------------------------------------------------------
touch /tmp/iccoa_stop /tmp/iccoa_touch_off /tmp/iccoa_native59_disable 2>/dev/null

if [ -f /tmp/iccoa_root_sup.pid ]; then
    SPID=$(read_pid_file /tmp/iccoa_root_sup.pid)
    if [ -n "$SPID" ] && [ "$SPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$SPID" ]; then
        echo "[STOP] Sending SIGTERM to iccoa_root_sup (pid=$SPID)"
        kill -TERM "$SPID" 2>/dev/null
    fi
fi

if [ -f /tmp/iccoa_daemon.pid ]; then
    DPID=$(read_pid_file /tmp/iccoa_daemon.pid)
    if [ -n "$DPID" ] && [ "$DPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$DPID" ]; then
        echo "[STOP] Sending SIGTERM to touareg_iccoacd (pid=$DPID)"
        kill -TERM "$DPID" 2>/dev/null
    fi
fi
if command -v slay >/dev/null 2>&1; then
    slay -s TERM touareg_iccoacd 2>/dev/null
fi

sleep 2

if [ -f /tmp/iccoa_root_sup.pid ]; then
    SPID=$(read_pid_file /tmp/iccoa_root_sup.pid)
    if [ -n "$SPID" ] && [ "$SPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$SPID" ]; then
        echo "[STOP] Force killing remaining iccoa_root_sup (pid=$SPID)"
        kill -KILL "$SPID" 2>/dev/null
    fi
fi

if [ -f /tmp/iccoa_daemon.pid ]; then
    DPID=$(read_pid_file /tmp/iccoa_daemon.pid)
    if [ -n "$DPID" ] && [ "$DPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$DPID" ]; then
        echo "[STOP] Force killing remaining touareg_iccoacd (pid=$DPID)"
        kill -KILL "$DPID" 2>/dev/null
    fi
fi
if command -v slay >/dev/null 2>&1; then
    slay -f touareg_iccoacd 2>/dev/null
fi

# ----------------------------------------------------------------
# Step 2: Remove ModKit Root Persist autostart hook (/mnt/ota/modkit/Mods/VW_ICCOA_CarLink)
# ----------------------------------------------------------------
if [ -d "$MODKIT_APP_DIR" ]; then
    rm -rf "$MODKIT_APP_DIR"
    sync
    echo "[REMOVED] $MODKIT_APP_DIR (ModKit root Persist hook cleanly removed)"
else
    echo "[INFO] $MODKIT_APP_DIR not present"
fi

# ----------------------------------------------------------------
# Step 3: Restore /mnt/system/etc/eso/production/smartphone_integrator.json
# ----------------------------------------------------------------
if [ -f "$SI_ORIG" ] && [ -s "$SI_ORIG" ]; then
    echo "[RESTORE] Restoring $SI_JSON from $SI_ORIG"
    mount -uw /mnt/system || { echo "ABORT: mount -uw /mnt/system failed"; exit 1; }
    cp "$SI_ORIG" "$SI_JSON.new" && chmod 644 "$SI_JSON.new" && mv -f "$SI_JSON.new" "$SI_JSON"
    sync
    mount -ur /mnt/system 2>/dev/null
    echo "[RESTORED] $SI_JSON (/mnt/system remounted RO)"
elif [ -f "$SI_JSON" ]; then
    echo "[WARN] $SI_ORIG not found; stripping ICCOA entries from $SI_JSON via POSIX awk"
    rm -f "$TMP_SI_UN"
    awk '
    BEGIN { in_ign = 0; buf_n = 0 }
    /"ignoredDeviceList"[ \t]*:[ \t]*\[/ {
        line = $0; sub(/\r$/, "", line)
        print line
        in_ign = 1; buf_n = 0
        next
    }
    in_ign == 1 {
        line = $0; sub(/\r$/, "", line)
        if (line ~ /^[ \t]*\][ \t]*,?[ \t]*$/) {
            # Remove trailing comma on new last item
            last_idx = 0
            for (i = 1; i <= buf_n; i++) {
                if (buf[i] ~ /"[^"]+"/) last_idx = i
            }
            if (last_idx > 0) sub(/,[ \t]*$/, "", buf[last_idx])
            for (i = 1; i <= buf_n; i++) print buf[i]
            print line
            in_ign = 0
            next
        }
        low = tolower(line)
        if (index(low, "\"0x04e8:*\"") > 0 || index(low, "\"0x18d1:0x2d00\"") > 0 ||
            index(low, "\"0x18d1:0x2d01\"") > 0 || index(low, "\"0x18d1:0x2d04\"") > 0 ||
            index(low, "\"0x18d1:0x2d05\"") > 0 || index(low, "\"0x22d9:*\"") > 0 ||
            index(low, "\"0x2a70:*\"") > 0 || index(low, "\"0x2ae5:*\"") > 0 ||
            index(low, "\"0x2717:*\"") > 0 || index(low, "\"0x2d95:*\"") > 0 ||
            index(low, "\"0x2a45:*\"") > 0 || index(low, "\"0x29a9:*\"") > 0 ||
            index(low, "\"0x351d:*\"") > 0 || index(low, "\"0x19d2:*\"") > 0 ||
            index(low, "\"0x17ef:*\"") > 0) {
            next
        }
        buf[++buf_n] = line
        next
    }
    { line = $0; sub(/\r$/, "", line); print line }
    ' "$SI_JSON" > "$TMP_SI_UN"
    if [ -s "$TMP_SI_UN" ]; then
        mount -uw /mnt/system || { rm -f "$TMP_SI_UN"; echo "ABORT: mount -uw /mnt/system failed"; exit 1; }
        cp "$TMP_SI_UN" "$SI_JSON.new" && chmod 644 "$SI_JSON.new" && mv -f "$SI_JSON.new" "$SI_JSON"
        sync
        mount -ur /mnt/system 2>/dev/null
        echo "[CLEANED] Removed ICCOA rules from $SI_JSON (/mnt/system remounted RO)"
    fi
    rm -f "$TMP_SI_UN"
fi

# ----------------------------------------------------------------
# Step 4: Remove VWICCOABridge from bundles.properties & /mnt/app
# ----------------------------------------------------------------
mount -uw /mnt/app || { echo "ABORT: mount -uw /mnt/app failed"; exit 1; }

if [ "$RESTORE_ORIG_BP" = "1" ] && [ -f "$BP_ORIG" ] && [ -s "$BP_ORIG" ]; then
    echo "[RESTORE] Restoring full $BP_FILE from $BP_ORIG"
    cp "$BP_ORIG" "$BP_FILE.new" && chmod 644 "$BP_FILE.new" && mv -f "$BP_FILE.new" "$BP_FILE"
elif [ -f "$BP_FILE" ]; then
    BID=$(awk -v bname="$BNAME" '
    /^Bundle\.Name\.[0-9]+[ \t]*=/ {
        line = $0; sub(/\r$/, "", line)
        p = index(line, "=")
        key = substr(line, 1, p - 1); gsub(/[ \t]+/, "", key)
        val = substr(line, p + 1); gsub(/^[ \t]+|[ \t]+$/, "", val)
        if (val == bname) {
            sub(/^Bundle\.Name\./, "", key)
            print key; exit
        }
    }
    ' "$BP_FILE")
    if [ -n "$BID" ]; then
        echo "[REMOVE] Removing $BNAME from bundles.properties slot $BID (preserving all other bundles)"
        rm -f "$TMP_BP_UN"
        awk -v bid="$BID" -v bname="$BNAME" '
        BEGIN { blanks = 0; skipped = 0 }
        /^Bundle\.Startup\.Lateload[ \t]*=/ {
            for (k = 0; k < blanks; k++) print ""
            blanks = 0; skipped = 0
            line = $0; sub(/\r$/, "", line)
            p = index(line, "="); lhs = substr(line, 1, p); rhs = substr(line, p + 1)
            gsub(/[ \t]+/, "", rhs); n = split(rhs, a, ","); out = ""
            for (i = 1; i <= n; i++) {
                if (a[i] != "" && a[i] != bid) out = (out == "" ? a[i] : out "," a[i])
            }
            print lhs " " out; next
        }
        {
            line = $0; sub(/\r$/, "", line)
            if (index(line, "# " bname) == 1 || line ~ ("^Bundle\\.(Name|Activator)\\." bid "[ \t]*=")) {
                if (skipped == 0 && blanks > 0) blanks--
                skipped = 1
                next
            }
            if (line ~ /^[ \t]*$/) {
                blanks++
                next
            }
            for (k = 0; k < blanks; k++) print ""
            blanks = 0; skipped = 0
            print line
        }
        END {
            if (skipped == 0) {
                for (k = 0; k < blanks; k++) print ""
            }
        }
        ' "$BP_FILE" > "$TMP_BP_UN"
        LATE_PRESENT=$(awk '/^Bundle\.Startup\.Lateload[ \t]*=/ {c++} END {print c+0}' "$TMP_BP_UN")
        if [ "$LATE_PRESENT" = "1" ] && [ -s "$TMP_BP_UN" ]; then
            cp "$TMP_BP_UN" "$BP_FILE.new" && chmod 644 "$BP_FILE.new" && mv -f "$BP_FILE.new" "$BP_FILE"
        fi
        rm -f "$TMP_BP_UN"
    else
        echo "[INFO] $BNAME not found in $BP_FILE"
    fi
fi

rm -f "$JARS_DIR/VWICCOABridge.jar"
rm -rf "$APP_DIR"
sync
mount -ur /mnt/app 2>/dev/null
echo "[REMOVED] $JARS_DIR/VWICCOABridge.jar & $APP_DIR (/mnt/app remounted RO)"

# ----------------------------------------------------------------
# Step 5: Clean all /tmp/iccoa_* flags, PIDs, logs & optionally purge keys
# ----------------------------------------------------------------
rm -f /tmp/iccoa_native59_enable /tmp/iccoa_native59_disable /tmp/iccoa_probe_intercept \
      /tmp/iccoa_probe_raw2 /tmp/iccoa_touch_off /tmp/iccoa_probe_rect \
      /tmp/iccoa_dock_autohide /tmp/iccoa_probe_quiet /tmp/iccoa_require_hb \
      /tmp/iccoa_video_active /tmp/iccoa_udp_port /tmp/iccoa_bigtile_interactive \
      /tmp/iccoa_poweroff_on_clamp15 /tmp/iccoa_stop /tmp/iccoa_daemon.pid \
      /tmp/iccoa_root_sup.pid /tmp/iccoa_root_sup.log /tmp/iccoa_persist_launch.log \
      /tmp/iccoa_touch_probe.log /tmp/iccoa_touch_probe.log.1 /tmp/iccoa_touch_probe.state \
      /tmp/iccoa_sup_launch.log /tmp/iccoa_debug.log \
      /tmp/iccoa_force_audio_dev /tmp/iccoa_no_audio_watchdog /tmp/iccoa_no_ann_heal \
      /tmp/iccoa_no_hfp_yield /tmp/iccoa_no_session_hfp_yield /tmp/iccoa_use_tel6 \
      /tmp/iccoa_no_cluster /tmp/iccoa_idr_req /tmp/cluster_source.state /tmp/cluster_map.conf

if [ "$PURGE_KEYS" = "1" ]; then
    rm -rf "$PERSIST_DIR"
    echo "[PURGED] Removed pairing keys directory $PERSIST_DIR"
else
    echo "[KEPT] Pairing keys preserved in $PERSIST_DIR (pass --purge-keys to remove)"
fi

echo "================================================================"
echo " UNINSTALL_OK: Touareg ICCOA CarLink v1.9.2 cleanly removed!"
echo "================================================================"

if [ "$NO_REBOOT" = "0" ]; then
    echo "Rebooting head unit in 3 seconds (pass --no-reboot to skip)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
else
    echo "NOTE: --no-reboot specified. Reboot head unit to finish unloading OSGi bundle."
fi
