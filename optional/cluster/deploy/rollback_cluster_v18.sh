#!/bin/sh
# Touareg CR7 (MH2p QNX 6.6)
# One-Click Atomic Rollback for Optional Display 4 Cluster Render Engine v1.8
#
# Restores pre-v18 cl_render, clusterd, and cluster_map.conf (if backed up) from
# /mnt/persist_new/backup/cluster_pre_v18/.
# Pure POSIX sh + awk only, pure Unix LF, atomic cp -> chmod -> mv -f, RO remount.
# NEVER touches dash.conf, cl.conf, iccoa_crop.conf, v23 skins, *.orig,
# bundles.properties, smartphone_integrator.json, or icon_on_mirrorlink.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

APP_ROOT="${CL18_APP_ROOT:-/mnt/app}"
PERSIST_ROOT="${CL18_PERSIST_ROOT:-/mnt/persist_new}"
TMP_ROOT="${CL18_TMP_ROOT:-/tmp}"
SKIP_MOUNT="${CL18_SKIP_MOUNT:-0}"
SKIP_RESTART="${CL18_SKIP_RESTART:-0}"

CL_DIR="$APP_ROOT/eso/bin/apps/cluster"
ICCOA_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
BAK_DIR="$PERSIST_ROOT/backup/cluster_pre_v18"

DO_REBOOT=0
for arg in "$@"; do
    case "$arg" in
        --no-reboot) DO_REBOOT=0 ;;
        --reboot)    DO_REBOOT=1 ;;
        -h|--help)
            echo "Usage: sh $0 [--no-reboot] [--reboot]"
            exit 0
            ;;
        *)
            echo "ABORT: unknown option '$arg' (supported: --no-reboot, --reboot)"
            exit 1
            ;;
    esac
done

echo "================================================================"
echo " Touareg CR7 (MH2p) Cluster Engine v1.8 One-Click Rollback"
echo " Backup source : $BAK_DIR"
echo " Target cluster: $CL_DIR"
echo "================================================================"

get_size() {
    [ -f "$1" ] || { echo 0; return 1; }
    ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
}

is_elf() {
    [ -f "$1" ] || return 1
    [ "$(dd if="$1" bs=1 skip=1 count=3 2>/dev/null)" = "ELF" ]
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

mount_app_rw() {
    [ "$SKIP_MOUNT" = "1" ] && return 0
    mount -uw "$APP_ROOT" || { echo "ABORT: mount -uw $APP_ROOT failed"; exit 1; }
}

mount_app_ro() {
    [ "$SKIP_MOUNT" = "1" ] && return 0
    sync
    mount -ur "$APP_ROOT" 2>/dev/null
}

atomic_restore() {
    _src="$1"
    _dst="$2"
    _mode="$3"
    _exp_sz=$(get_size "$_src")
    cp "$_src" "$_dst.new" || return 1
    chmod "$_mode" "$_dst.new" || { rm -f "$_dst.new"; return 1; }
    mv -f "$_dst.new" "$_dst" || { rm -f "$_dst.new"; return 1; }
    _got_sz=$(get_size "$_dst")
    if [ "$_got_sz" != "$_exp_sz" ]; then
        echo "ABORT: size mismatch after restoring $_dst (got=$_got_sz exp=$_exp_sz)"
        return 1
    fi
    return 0
}

# ----------------------------------------------------------------
# Step 0: Verify pre-v18 backups exist and pass integrity checks
# ----------------------------------------------------------------
if [ ! -d "$BAK_DIR" ]; then
    echo "ABORT: backup directory not found: $BAK_DIR"
    exit 1
fi

FOUND_ANY=0
for bf in cl_render clusterd; do
    if [ -f "$BAK_DIR/$bf" ]; then
        if [ ! -s "$BAK_DIR/$bf" ] || ! is_elf "$BAK_DIR/$bf"; then
            echo "ABORT: missing or corrupt ELF backup: $BAK_DIR/$bf"
            exit 1
        fi
        FOUND_ANY=$((FOUND_ANY + 1))
    fi
done

if [ "$FOUND_ANY" -eq 0 ]; then
    echo "ABORT: no restorable backup files found in $BAK_DIR"
    exit 1
fi

if [ -f "$BAK_DIR/SHA256SUMS.pre_v18" ] && [ -n "$SHA_TOOL" ]; then
    while read -r tok bfile; do
        [ -z "$tok" ] && continue
        case "$tok" in
            \#*|SIZE:*) continue ;;
        esac
        [ -f "$BAK_DIR/$bfile" ] || continue
        exp_low=$(echo "$tok" | awk '{print tolower($1)}')
        got_low=$(calc_sha256 "$BAK_DIR/$bfile")
        if [ -z "$got_low" ] || [ "$got_low" != "$exp_low" ]; then
            echo "ABORT: backup SHA-256 mismatch for $bfile (got=${got_low:-empty} exp=$exp_low)"
            exit 1
        fi
    done < "$BAK_DIR/SHA256SUMS.pre_v18"
    echo "[VERIFY OK] Pre-v18 backups verified via $SHA_TOOL ($FOUND_ANY files)"
else
    echo "[VERIFY OK] Pre-v18 backups ELF header-checked ($FOUND_ANY files)"
fi

# ----------------------------------------------------------------
# Step 1: Gracefully stop clusterd & cl_render
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 1] Stopping running v1.8 clusterd/cl_render..."
    if command -v slay >/dev/null 2>&1; then
        slay -s TERM clusterd cl_render 2>/dev/null
        sleep 1
        slay -f clusterd cl_render 2>/dev/null
    fi
    if [ -f "$TMP_ROOT/vwcn_rebind" ]; then
        echo "unhold;33;vis1;rate10;st;#cl18-rb-$$" > "$TMP_ROOT/vwcn_rebind"
        chmod 666 "$TMP_ROOT/vwcn_rebind" 2>/dev/null
    fi
fi

rm -f "$TMP_ROOT/cl_render_fused" "$TMP_ROOT/v23_fallback_v22" \
      "$TMP_ROOT/hicar_idr_req" "$TMP_ROOT/iccoa_idr_req" 2>/dev/null

# ----------------------------------------------------------------
# Step 2: Atomically restore pre-v18 binaries & remount RO
# ----------------------------------------------------------------
echo "[STEP 2] Restoring pre-v18 binaries atomically..."
mount_app_rw

RESTORED=0
if [ -f "$BAK_DIR/cl_render" ]; then
    atomic_restore "$BAK_DIR/cl_render" "$CL_DIR/cl_render" 755 || { mount_app_ro; exit 1; }
    echo "[RESTORED] $CL_DIR/cl_render ($(get_size "$CL_DIR/cl_render") B)"
    RESTORED=$((RESTORED + 1))
fi

if [ -f "$BAK_DIR/clusterd" ]; then
    atomic_restore "$BAK_DIR/clusterd" "$CL_DIR/clusterd" 755 || { mount_app_ro; exit 1; }
    echo "[RESTORED] $CL_DIR/clusterd ($(get_size "$CL_DIR/clusterd") B)"
    RESTORED=$((RESTORED + 1))
fi

if [ -f "$BAK_DIR/cluster_map.conf.pre_v18" ] && [ -d "$ICCOA_DIR" ]; then
    atomic_restore "$BAK_DIR/cluster_map.conf.pre_v18" "$ICCOA_DIR/cluster_map.conf" 644 || { mount_app_ro; exit 1; }
    echo "[RESTORED] $ICCOA_DIR/cluster_map.conf ($(get_size "$ICCOA_DIR/cluster_map.conf") B)"
    RESTORED=$((RESTORED + 1))
fi

mount_app_ro
echo "[MOUNT OK] sync completed and $APP_ROOT remounted read-only ($RESTORED files restored)"

# ----------------------------------------------------------------
# Step 3: Smoothly restart restored clusterd
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 3] Restarting restored clusterd..."
    if [ ! -e "$CL_DIR/disable" ] && [ ! -e "$CL_DIR/safe_mode" ] && [ -x "$CL_DIR/clusterd" ] && [ -x "$CL_DIR/cl_render" ]; then
        (
            export LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/graphics:/eso/lib:/lib:/usr/lib"
            export CL_ZOOM=0
            trap "" HUP
            exec "$CL_DIR/clusterd" "$CL_DIR/cl_render" capture=h264 xres=1920 yres=639 mode=stretch
        ) </dev/null >/dev/null 2>&1 &
        echo "[STARTED] Restored clusterd launched"
        sleep 1
    fi
fi

echo "================================================================"
echo " ROLLBACK_CLUSTER_V18_OK: Restored $RESTORED pre-v18 files from $BAK_DIR"
echo " - Pre-v18 backup preserved intact at $BAK_DIR"
echo " - Untouched: dash.conf, cl.conf, iccoa_crop.conf, v23 skins, *.orig"
echo "================================================================"

if [ "$DO_REBOOT" = "1" ] && [ "$SKIP_RESTART" != "1" ]; then
    echo "Rebooting head unit in 3 seconds (--reboot specified)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
fi
exit 0
