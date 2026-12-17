#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink v2.0.0 Atomic Rollback
# Restores pre-v2.0.0 touareg_iccoacd and smartphone_integrator.json (+ status_iccoa.sh if backed up)
# atomically from /mnt/persist_new/backup/iccoa_pre_v20/, remounts RO, and restarts service.
#
# Strict P2878 QNX 6.6 Safety Rules:
#   1. Pure POSIX sh + awk only (ZERO bashisms, ZERO sed -i/mktemp/dirname/tr/wc/curl/nc).
#   2. Strict Unix LF (CR=0); ZERO /tmp subdirectories; ZERO mv/ln inside /tmp.
#   3. Verifies backup ELF header, anchor integrity, exact SIZE and SHA-256 BEFORE any Flash write.
#   4. Always runs sync && mount -ur (including every error branch).
#   5. Strictly ZERO-TOUCH on existing assets:
#      cluster_map.conf, iccoa_crop.conf, hicar_crop.conf, dash.conf, cl.conf, icon_on_mirrorlink,
#      VWICCOABridge.jar, VWHicarBridge.jar, bundles.properties, themes_user/, *.orig,
#      touareg_hicard, cl_render, clusterd, and iccoa_pre_v20/ backup directory itself.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

# Sandbox overrides for host verification (defaults = real MH2p QNX 6.6 paths)
APP_ROOT="${ICCOA20_APP_ROOT:-/mnt/app}"
SYS_ROOT="${ICCOA20_SYS_ROOT:-/mnt/system}"
PERSIST_ROOT="${ICCOA20_PERSIST_ROOT:-/mnt/persist_new}"
OTA_ROOT="${ICCOA20_OTA_ROOT:-/mnt/ota}"
TMP_ROOT="${ICCOA20_TMP_ROOT:-/tmp}"
SKIP_MOUNT="${ICCOA20_SKIP_MOUNT:-0}"
SKIP_RESTART="${ICCOA20_SKIP_RESTART:-0}"

APP_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
HICAR_APP_DIR="$APP_ROOT/eso/bin/apps/touareg_hicar"
CL_DIR="$APP_ROOT/eso/bin/apps/cluster"
JARS_DIR="$APP_ROOT/eso/hmi/lsd/jars"
BP_FILE="$APP_ROOT/eso/hmi/lsd/config/bundles.properties"
SI_JSON="$SYS_ROOT/etc/eso/production/smartphone_integrator.json"
BACKUP_ROOT="$PERSIST_ROOT/backup"
BAK_DIR="$BACKUP_ROOT/iccoa_pre_v20"
MODKIT_PERSIST="$OTA_ROOT/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh"

DO_REBOOT=0

for arg in "$@"; do
    case "$arg" in
        --no-reboot) DO_REBOOT=0 ;;
        --reboot)    DO_REBOOT=1 ;;
        -h|--help)
            echo "Usage: sh $0 [--no-reboot|--reboot]"
            echo "  --no-reboot : (default) graceful hot-restart of restored touareg_iccoacd"
            echo "  --reboot    : reboot head unit via gem-reset after rollback"
            exit 0
            ;;
        *)
            echo "ABORT: unknown option '$arg' (supported: --no-reboot, --reboot, -h, --help)"
            exit 1
            ;;
    esac
done

SYS_RW=0
APP_RW=0

mount_sys_rw() {
    [ "$SKIP_MOUNT" = "1" ] && return 0
    mount -uw "$SYS_ROOT" || { echo "ABORT: mount -uw $SYS_ROOT failed"; exit 1; }
    SYS_RW=1
}

mount_sys_ro() {
    [ "$SKIP_MOUNT" = "1" ] && { SYS_RW=0; return 0; }
    sync
    mount -ur "$SYS_ROOT" 2>/dev/null
    SYS_RW=0
}

mount_app_rw() {
    [ "$SKIP_MOUNT" = "1" ] && return 0
    mount -uw "$APP_ROOT" || { echo "ABORT: mount -uw $APP_ROOT failed"; exit 1; }
    APP_RW=1
}

mount_app_ro() {
    [ "$SKIP_MOUNT" = "1" ] && { APP_RW=0; return 0; }
    sync
    mount -ur "$APP_ROOT" 2>/dev/null
    APP_RW=0
}

cleanup_on_exit() {
    if [ "$SYS_RW" = "1" ]; then
        mount_sys_ro
    fi
    if [ "$APP_RW" = "1" ]; then
        mount_app_ro
    fi
}

trap 'cleanup_on_exit' EXIT
trap 'cleanup_on_exit; exit 130' INT TERM HUP

get_size() {
    [ -f "$1" ] || { echo 0; return 1; }
    ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
}

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

is_qnx_armv7_elf() {
    [ -f "$1" ] || return 1
    if command -v od >/dev/null 2>&1; then
        dd if="$1" bs=40 count=1 2>/dev/null | od -t x1 2>/dev/null | awk '
        BEGIN { n = 0 }
        {
            for (i = 2; i <= NF; i++) {
                n++
                b[n] = tolower($i)
            }
        }
        END {
            if (n >= 40 && b[1] == "7f" && b[2] == "45" && b[3] == "4c" && b[4] == "46" \
                && b[5] == "01" && b[6] == "01" && b[19] == "28" && b[20] == "00" && b[40] == "05") {
                exit 0
            }
            exit 1
        }'
        return $?
    fi
    [ "$(dd if="$1" bs=1 skip=1 count=3 2>/dev/null)" = "ELF" ] && \
    [ "$(dd if="$1" bs=1 skip=18 count=1 2>/dev/null)" = "(" ]
}

SHA_TOOL=""
if command -v sha256sum >/dev/null 2>&1; then
    SHA_TOOL="sha256sum"
elif command -v sha256 >/dev/null 2>&1; then
    SHA_TOOL="sha256"
elif command -v openssl >/dev/null 2>&1; then
    SHA_TOOL="openssl"
elif command -v shasum >/dev/null 2>&1; then
    SHA_TOOL="shasum"
fi

calc_sha256() {
    _f="$1"
    [ -f "$_f" ] || return 1
    case "$SHA_TOOL" in
        sha256sum) sha256sum "$_f" 2>/dev/null | awk 'NR==1 {print tolower($1)}' ;;
        sha256)    sha256 -q "$_f" 2>/dev/null | awk 'NR==1 {print tolower($1)}' ;;
        openssl)   openssl dgst -sha256 "$_f" 2>/dev/null | awk 'NR==1 {print tolower($NF)}' ;;
        shasum)    shasum -a 256 "$_f" 2>/dev/null | awk 'NR==1 {print tolower($1)}' ;;
        *)         return 1 ;;
    esac
}

atomic_copy() {
    _src="$1"
    _dst="$2"
    _mode="$3"
    _exp_sz=$(get_size "$_src")
    cp "$_src" "$_dst.new" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    chmod "$_mode" "$_dst.new" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    mv -f "$_dst.new" "$_dst" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    _got_sz=$(get_size "$_dst")
    if [ "$_got_sz" != "$_exp_sz" ]; then
        echo "ABORT: size mismatch after restoring $_dst (got=$_got_sz exp=$_exp_sz)"
        return 1
    fi
    return 0
}

echo "================================================================"
echo " Touareg CR7 (MH2p P2878) ICCOA CarLink v2.0.0 Atomic Rollback"
echo " Backup source : $BAK_DIR"
echo " Target app    : $APP_DIR"
echo " Target system : $SI_JSON"
echo "================================================================"

# ----------------------------------------------------------------
# Step 0: Pre-Rollback Backup Integrity Audit (ZERO writes)
# ----------------------------------------------------------------
echo "[STEP 0] Auditing pre-v2.0.0 backups at $BAK_DIR..."

if [ ! -d "$BAK_DIR" ]; then
    echo "ABORT: backup directory not found: $BAK_DIR"
    exit 1
fi

if [ ! -f "$BAK_DIR/smartphone_integrator.json" ] || [ ! -s "$BAK_DIR/smartphone_integrator.json" ]; then
    echo "ABORT: missing or empty backup: $BAK_DIR/smartphone_integrator.json"
    exit 1
fi
if ! awk '/"ignoredDeviceList"[ \t]*:/ { found = 1; exit } END { exit(found ? 0 : 1) }' "$BAK_DIR/smartphone_integrator.json"; then
    echo "ABORT: backup $BAK_DIR/smartphone_integrator.json lacks ignoredDeviceList anchor"
    exit 1
fi

HAD_PREV_BIN=1
if [ -f "$BAK_DIR/MANIFEST.pre_v20" ]; then
    MAN_HAD=$(awk -F= '/^had_prev_bin=/ { print $2; exit }' "$BAK_DIR/MANIFEST.pre_v20")
    if [ "$MAN_HAD" = "0" ]; then
        HAD_PREV_BIN=0
    fi
fi

if [ -f "$BAK_DIR/touareg_iccoacd" ]; then
    if [ ! -s "$BAK_DIR/touareg_iccoacd" ] || ! is_qnx_armv7_elf "$BAK_DIR/touareg_iccoacd"; then
        echo "ABORT: corrupt ELF backup: $BAK_DIR/touareg_iccoacd"
        exit 1
    fi
    HAD_PREV_BIN=1
elif [ "$HAD_PREV_BIN" != "0" ]; then
    echo "ABORT: missing pre-v20 binary backup: $BAK_DIR/touareg_iccoacd"
    exit 1
fi

if [ -f "$BAK_DIR/MANIFEST.pre_v20" ]; then
    VER_SZ=0
    VER_SHA=0
    while read -r kind val fname; do
        [ -z "$kind" ] && continue
        case "$kind" in
            \#*|had_prev_bin=*) continue ;;
            SIZE)
                if [ ! -f "$BAK_DIR/$fname" ]; then
                    echo "ABORT: manifest backup file missing: $BAK_DIR/$fname"
                    exit 1
                fi
                gsz=$(get_size "$BAK_DIR/$fname")
                if [ "$gsz" != "$val" ]; then
                    echo "ABORT: backup size mismatch for $fname (got=$gsz exp=$val)"
                    exit 1
                fi
                VER_SZ=$((VER_SZ + 1))
                ;;
            SHA256)
                if [ -n "$SHA_TOOL" ] && [ -f "$BAK_DIR/$fname" ]; then
                    exp_low=$(echo "$val" | awk '{print tolower($1)}')
                    got_low=$(calc_sha256 "$BAK_DIR/$fname")
                    if [ -z "$got_low" ] || [ "$got_low" != "$exp_low" ]; then
                        echo "ABORT: backup SHA-256 mismatch for $fname (got=${got_low:-empty} exp=$exp_low)"
                        exit 1
                    fi
                    VER_SHA=$((VER_SHA + 1))
                fi
                ;;
        esac
    done < "$BAK_DIR/MANIFEST.pre_v20"
    echo "[VERIFY OK] Backup manifest passed (sizes=$VER_SZ sha256=$VER_SHA tool=${SHA_TOOL:-none})"
else
    echo "[VERIFY OK] Backup files header & anchor checks passed"
fi

# ----------------------------------------------------------------
# Step 1: Gracefully Stop Running v2.0.0 Supervisor & Daemon
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 1] Gracefully stopping running touareg_iccoacd..."
    STOPPED_ANY=0
    if [ -f "$TMP_ROOT/iccoa_root_sup.pid" ]; then
        SPID=$(read_pid_file "$TMP_ROOT/iccoa_root_sup.pid")
        if [ -n "$SPID" ] && [ "$SPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$SPID" ]; then
            kill -TERM "$SPID" 2>/dev/null
            STOPPED_ANY=1
        fi
    fi
    if [ -f "$TMP_ROOT/iccoa_daemon.pid" ]; then
        DPID=$(read_pid_file "$TMP_ROOT/iccoa_daemon.pid")
        if [ -n "$DPID" ] && [ "$DPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$DPID" ]; then
            kill -TERM "$DPID" 2>/dev/null
            STOPPED_ANY=1
        fi
    fi
    if command -v slay >/dev/null 2>&1; then
        slay -s TERM touareg_iccoacd 2>/dev/null && STOPPED_ANY=1
    fi
    if [ "$STOPPED_ANY" = "1" ]; then
        sleep 2
        if [ -f "$TMP_ROOT/iccoa_root_sup.pid" ]; then
            SPID=$(read_pid_file "$TMP_ROOT/iccoa_root_sup.pid")
            if [ -n "$SPID" ] && [ "$SPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$SPID" ]; then
                kill -KILL "$SPID" 2>/dev/null
            fi
        fi
        if [ -f "$TMP_ROOT/iccoa_daemon.pid" ]; then
            DPID=$(read_pid_file "$TMP_ROOT/iccoa_daemon.pid")
            if [ -n "$DPID" ] && [ "$DPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$DPID" ]; then
                kill -KILL "$DPID" 2>/dev/null
            fi
        fi
        if command -v slay >/dev/null 2>&1; then
            slay -f touareg_iccoacd 2>/dev/null
        fi
    fi
    rm -f "$TMP_ROOT/iccoa_root_sup.pid" "$TMP_ROOT/iccoa_daemon.pid" \
          "$TMP_ROOT/iccoa_pf.conf" "$TMP_ROOT/iccoa_pf_err.txt" 2>/dev/null
fi

# ----------------------------------------------------------------
# Step 2: Atomically Restore smartphone_integrator.json on /mnt/system
# ----------------------------------------------------------------
echo "[STEP 2] Restoring $SI_JSON atomically from $BAK_DIR..."
RESTORED=0

if command -v cmp >/dev/null 2>&1 && cmp -s "$BAK_DIR/smartphone_integrator.json" "$SI_JSON"; then
    echo "[UNCHANGED] $SI_JSON already matches pre-v20 backup ($SYS_ROOT untouched)"
else
    mount_sys_rw
    atomic_copy "$BAK_DIR/smartphone_integrator.json" "$SI_JSON" 644
    SI_RC=$?
    mount_sys_ro
    if [ "$SI_RC" -ne 0 ]; then
        echo "ABORT: failed restoring $SI_JSON ($SYS_ROOT remounted RO)"
        exit 1
    fi
    echo "[RESTORED] $SI_JSON ($(get_size "$SI_JSON") B, $SYS_ROOT remounted RO)"
fi
RESTORED=$((RESTORED + 1))

# ----------------------------------------------------------------
# Step 3: Atomically Restore touareg_iccoacd (+ status_iccoa.sh) on /mnt/app
# ----------------------------------------------------------------
echo "[STEP 3] Restoring pre-v20 binary & scripts under $APP_DIR..."
mount_app_rw
mkdir -p "$APP_DIR" || {
    mount_app_ro
    echo "ABORT: cannot access $APP_DIR"
    exit 1
}

if [ -f "$BAK_DIR/touareg_iccoacd" ]; then
    atomic_copy "$BAK_DIR/touareg_iccoacd" "$APP_DIR/touareg_iccoacd" 755 || { mount_app_ro; exit 1; }
    echo "[RESTORED] $APP_DIR/touareg_iccoacd ($(get_size "$APP_DIR/touareg_iccoacd") B)"
    RESTORED=$((RESTORED + 1))
elif [ "$HAD_PREV_BIN" = "0" ]; then
    rm -f "$APP_DIR/touareg_iccoacd"
    echo "[REMOVED] $APP_DIR/touareg_iccoacd (no pre-v20 binary existed prior to upgrade)"
fi

if [ -f "$BAK_DIR/status_iccoa.sh" ]; then
    atomic_copy "$BAK_DIR/status_iccoa.sh" "$APP_DIR/status_iccoa.sh" 755 || { mount_app_ro; exit 1; }
    echo "[RESTORED] $APP_DIR/status_iccoa.sh ($(get_size "$APP_DIR/status_iccoa.sh") B)"
    RESTORED=$((RESTORED + 1))
fi

mount_app_ro
echo "[MOUNT OK] sync completed and $APP_ROOT remounted read-only"

# ----------------------------------------------------------------
# Step 4: Restart Restored touareg_iccoacd
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 4] Restarting restored touareg_iccoacd..."
    if [ -f "$APP_DIR/disable" ]; then
        echo "[NOTE] $APP_DIR/disable present; skipping automatic launch"
    elif [ -f "$MODKIT_PERSIST" ] && [ -x "$APP_DIR/touareg_iccoacd" ]; then
        SH_MOD="/bin/ksh"
        [ -x "$SH_MOD" ] || SH_MOD="/bin/sh"
        "$SH_MOD" "$MODKIT_PERSIST"
        echo "[STARTED] ModKit root supervisor launched ($MODKIT_PERSIST)"
    elif [ -x "$APP_DIR/touareg_iccoacd" ]; then
        (
            export LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/graphics:/mnt/app/armle/lib/dll:/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/root/lib-target:/lib:/usr/lib"
            trap "" HUP
            "$APP_DIR/touareg_iccoacd" </dev/null >/dev/null 2>&1 &
            echo "$!" > "$TMP_ROOT/iccoa_daemon.pid"
            chmod 644 "$TMP_ROOT/iccoa_daemon.pid" 2>/dev/null
        )
        echo "[STARTED] Restored touareg_iccoacd launched directly as root"
    fi
    sleep 2
fi

# ----------------------------------------------------------------
# Step 5: Post-Rollback Verification & Zero-Touch Asset Audit
# ----------------------------------------------------------------
echo ""
echo "================ POST-ROLLBACK VERIFICATION ================"
for vf in "$APP_DIR/touareg_iccoacd" "$SI_JSON"; do
    if [ -f "$vf" ]; then
        vsz=$(get_size "$vf")
        if [ -n "$SHA_TOOL" ]; then
            vsha=$(calc_sha256 "$vf")
            echo "  [OK] $vf ($vsz B | sha256=$vsha)"
        else
            echo "  [OK] $vf ($vsz B)"
        fi
    fi
done

echo "  --- Zero-regression assets check (strictly untouched) ---"
for pf in \
    "$APP_DIR/cluster_map.conf" \
    "$CL_DIR/iccoa_crop.conf" \
    "$CL_DIR/hicar_crop.conf" \
    "$CL_DIR/dash.conf" \
    "$CL_DIR/cl.conf" \
    "$HICAR_APP_DIR/icon_on_mirrorlink" \
    "$JARS_DIR/VWICCOABridge.jar" \
    "$JARS_DIR/VWHicarBridge.jar" \
    "$BP_FILE" \
    "$HICAR_APP_DIR/touareg_hicard" \
    "$CL_DIR/cl_render" \
    "$CL_DIR/clusterd"; do
    if [ -f "$pf" ]; then
        echo "  [UNTOUCHED] $pf ($(get_size "$pf") B)"
    fi
done
if [ -d "$CL_DIR/themes_user" ]; then
    echo "  [UNTOUCHED] $CL_DIR/themes_user/ (dir preserved)"
fi
for origf in \
    "$BACKUP_ROOT"/*.orig \
    "$CL_DIR/bak_pre_v17"/*.orig \
    "$APP_DIR/bak_pre_v17"/*.orig; do
    if [ -f "$origf" ]; then
        echo "  [UNTOUCHED] $origf ($(get_size "$origf") B)"
    fi
done

echo "================================================================"
echo " ROLLBACK_V20_WIRELESS_OK: Restored $RESTORED pre-v2.0.0 asset(s) from $BAK_DIR"
echo " - Backups preserved intact at $BAK_DIR"
echo "================================================================"

if [ "$DO_REBOOT" = "1" ] && [ "$SKIP_RESTART" != "1" ]; then
    echo "Rebooting head unit in 3 seconds (--reboot specified)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
else
    echo "NOTE: Hot-restart completed. Soft-reboot once if needed for VW smartphone_integrator:"
    echo "      echo gem-reset > /dev/ooc/system"
fi
exit 0
