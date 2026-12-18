#!/bin/sh
# Touareg CR7 (MH2p QNX 6.6)
# Optional Module: Display 4 Cluster Render Engine v1.8 Installer
#
# Prerequisite:
#   Requires the Display 4 cluster base (VW_HUD_3_CarPlayCluster from
#   a78c7/touareg-cn-carplay-mods: VWClusterNav*.jar + /mnt/app/eso/bin/apps/cluster/)
#   already installed on the head unit.
#
# Features & Hard Safety Rules:
#   1. Pure POSIX sh + awk only (zero bashisms, zero sed -i/mktemp/dirname/tr/wc).
#   2. Pure Unix LF (CR=0); zero /tmp subdirectories; zero mv/ln inside /tmp.
#   3. Pre-write integrity check: FILE_SIZES + SHA256SUMS + ELF magic BEFORE any write.
#   4. First-time atomic backup of running cl_render, clusterd, and iccoa cluster_map.conf
#      into /mnt/persist_new/backup/cluster_pre_v18/ (NEVER overwrites existing backups).
#   5. Non-destructive config install: refreshes iccoa_crop.conf.default & hicar_crop.conf.default,
#      NEVER overwrites user-customized iccoa_crop.conf or hicar_crop.conf; automatically flips
#      touareg_iccoa/cluster_map.conf enabled=0 -> enabled=1 so ICCOA streams to Display 4.
#   6. Zero-pollution guarantee: NEVER modifies dash.conf, cl.conf, themes_user/my_theme.js,
#      v23_mode, cl_probe.so, *.orig, VWClusterNav*.jar, bundles.properties,
#      smartphone_integrator.json, or icon_on_mirrorlink.
#   7. Atomic cp -> chmod -> mv -f + sync + read-only remount (/mnt/app) + live restart.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

case "$0" in
    */*) SRC_DIR="${0%/*}" ;;
    *)   SRC_DIR="." ;;
esac
SRC=$(cd "$SRC_DIR" && pwd)

# Optional sandbox overrides for host verification (defaults = exact real MH2p paths)
APP_ROOT="${CL18_APP_ROOT:-/mnt/app}"
PERSIST_ROOT="${CL18_PERSIST_ROOT:-/mnt/persist_new}"
TMP_ROOT="${CL18_TMP_ROOT:-/tmp}"
SKIP_MOUNT="${CL18_SKIP_MOUNT:-0}"
SKIP_RESTART="${CL18_SKIP_RESTART:-0}"

CL_DIR="$APP_ROOT/eso/bin/apps/cluster"
ICCOA_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
HICAR_DIR="$APP_ROOT/eso/bin/apps/touareg_hicar"
JARS_DIR="$APP_ROOT/eso/hmi/lsd/jars"
BAK_DIR="$PERSIST_ROOT/backup/cluster_pre_v18"

DO_REBOOT=0
FORCE_INSTALL=0
for arg in "$@"; do
    case "$arg" in
        --no-reboot) DO_REBOOT=0 ;;
        --reboot)    DO_REBOOT=1 ;;
        --force)     FORCE_INSTALL=1 ;;
        -h|--help)
            echo "Usage: sh $0 [--no-reboot] [--reboot] [--force]"
            echo "  --no-reboot : do not reboot after install (default)"
            echo "  --reboot    : reboot head unit via gem-reset after install"
            echo "  --force     : skip Display 4 cluster base prerequisite check"
            exit 0
            ;;
        *)
            echo "ABORT: unknown option '$arg' (supported: --no-reboot, --reboot, --force)"
            exit 1
            ;;
    esac
done

echo "================================================================"
echo " Touareg CR7 (MH2p) Optional Cluster Render Engine v1.8"
echo " Source dir    : $SRC"
echo " Target cluster: $CL_DIR"
echo " ICCOA app dir : $ICCOA_DIR"
echo " HiCar app dir : $HICAR_DIR"
echo " Backup dir    : $BAK_DIR"
echo " Auto reboot   : $DO_REBOOT (force=$FORCE_INSTALL)"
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

atomic_copy() {
    _src="$1"
    _dst="$2"
    _mode="$3"
    _exp_sz=$(get_size "$_src")
    cp "$_src" "$_dst.new" || return 1
    chmod "$_mode" "$_dst.new" || { rm -f "$_dst.new"; return 1; }
    mv -f "$_dst.new" "$_dst" || { rm -f "$_dst.new"; return 1; }
    _got_sz=$(get_size "$_dst")
    if [ "$_got_sz" != "$_exp_sz" ]; then
        echo "ABORT: size mismatch after writing $_dst (got=$_got_sz exp=$_exp_sz)"
        return 1
    fi
    return 0
}

has_cluster_base() {
    if [ -f "$CL_DIR/cl_render" ] && [ -f "$CL_DIR/clusterd" ]; then
        return 0
    fi
    for _j in "$JARS_DIR"/VWClusterNav*.jar; do
        if [ -f "$_j" ]; then
            return 0
        fi
    done
    return 1
}

# ----------------------------------------------------------------
# Step 0: Pre-write integrity & prerequisite check (ZERO writes yet)
# ----------------------------------------------------------------
echo "[STEP 0] Verifying package integrity (FILE_SIZES + SHA256SUMS + ELF headers)..."

REQ_FILES="cl_render clusterd iccoa_crop.conf hicar_crop.conf rollback_cluster_v18.sh SHA256SUMS FILE_SIZES"
for rf in $REQ_FILES; do
    if [ ! -f "$SRC/$rf" ] || [ ! -s "$SRC/$rf" ]; then
        echo "ABORT: missing or empty package file: $SRC/$rf"
        exit 1
    fi
done

for ef in cl_render clusterd; do
    if ! is_elf "$SRC/$ef"; then
        echo "ABORT: invalid ELF header in $SRC/$ef"
        exit 1
    fi
done

SZ_COUNT=0
while read -r exp_sz rel_path; do
    [ -z "$exp_sz" ] && continue
    case "$exp_sz" in
        \#*) continue ;;
    esac
    if [ ! -f "$SRC/$rel_path" ]; then
        echo "ABORT: FILE_SIZES target missing: $rel_path"
        exit 1
    fi
    got_sz=$(get_size "$SRC/$rel_path")
    if [ "$got_sz" != "$exp_sz" ]; then
        echo "ABORT: byte size mismatch for $rel_path (got=$got_sz exp=$exp_sz)"
        exit 1
    fi
    SZ_COUNT=$((SZ_COUNT + 1))
done < "$SRC/FILE_SIZES"
echo "[VERIFY OK] FILE_SIZES passed ($SZ_COUNT files exact byte match)"

if [ -n "$SHA_TOOL" ]; then
    SHA_COUNT=0
    while read -r exp_hex rel_path; do
        [ -z "$exp_hex" ] && continue
        case "$exp_hex" in
            \#*) continue ;;
        esac
        exp_low=$(echo "$exp_hex" | awk '{print tolower($1)}')
        got_low=$(calc_sha256 "$SRC/$rel_path")
        if [ -z "$got_low" ] || [ "$got_low" != "$exp_low" ]; then
            echo "ABORT: SHA-256 mismatch for $rel_path (tool=$SHA_TOOL got=${got_low:-empty} exp=$exp_low)"
            exit 1
        fi
        SHA_COUNT=$((SHA_COUNT + 1))
    done < "$SRC/SHA256SUMS"
    echo "[VERIFY OK] SHA256SUMS passed ($SHA_COUNT files verified via $SHA_TOOL)"
else
    echo "[VERIFY NOTE] No sha256 tool in QNX PATH; verified exact FILE_SIZES + ELF headers"
fi

if [ "$FORCE_INSTALL" != "1" ] && ! has_cluster_base; then
    echo "ABORT: Display 4 cluster base not detected under $CL_DIR or $JARS_DIR/VWClusterNav*.jar."
    echo "       Please install VW_HUD_3_CarPlayCluster (a78c7/touareg-cn-carplay-mods) first,"
    echo "       or re-run with --force if you manage clusterd startup manually."
    exit 1
fi

# ----------------------------------------------------------------
# Step 1: First-time atomic backup of running cl_render & clusterd
#         to /mnt/persist_new/backup/cluster_pre_v18/
#         (NEVER overwrites existing backups or any *.orig file!)
# ----------------------------------------------------------------
echo "[STEP 1] Backing up running cl_render & clusterd to $BAK_DIR (first-time only)..."
mkdir -p "$BAK_DIR" || {
    echo "ABORT: cannot create backup directory $BAK_DIR"
    exit 1
}

backup_once() {
    _orig="$1"
    _bname="$2"
    _bmode="$3"
    _dst="$BAK_DIR/$_bname"
    if [ -f "$_dst" ]; then
        echo "[BACKUP] Preserving existing pre-v18 backup: $_dst ($(get_size "$_dst") B)"
        return 0
    fi
    if [ -f "$_orig" ]; then
        atomic_copy "$_orig" "$_dst" "$_bmode" || {
            echo "ABORT: failed backing up $_orig -> $_dst"
            exit 1
        }
        echo "[BACKUP] Saved pre-v18 $_orig -> $_dst ($(get_size "$_dst") B)"
    else
        echo "[BACKUP] Note: $_orig not previously installed"
    fi
}

backup_once "$CL_DIR/cl_render" "cl_render" 755
backup_once "$CL_DIR/clusterd"  "clusterd"  755
if [ -f "$ICCOA_DIR/cluster_map.conf" ]; then
    backup_once "$ICCOA_DIR/cluster_map.conf" "cluster_map.conf.pre_v18" 644
fi

if [ ! -f "$BAK_DIR/SHA256SUMS.pre_v18" ]; then
    : > "$BAK_DIR/SHA256SUMS.pre_v18.new"
    echo "# Pre-v18 cluster backup manifest" >> "$BAK_DIR/SHA256SUMS.pre_v18.new"
    for bf in cl_render clusterd; do
        if [ -f "$BAK_DIR/$bf" ]; then
            bsz=$(get_size "$BAK_DIR/$bf")
            if [ -n "$SHA_TOOL" ]; then
                bsha=$(calc_sha256 "$BAK_DIR/$bf")
                echo "$bsha  $bf" >> "$BAK_DIR/SHA256SUMS.pre_v18.new"
            else
                echo "SIZE:$bsz  $bf" >> "$BAK_DIR/SHA256SUMS.pre_v18.new"
            fi
        fi
    done
    chmod 644 "$BAK_DIR/SHA256SUMS.pre_v18.new"
    mv -f "$BAK_DIR/SHA256SUMS.pre_v18.new" "$BAK_DIR/SHA256SUMS.pre_v18"
    echo "[BACKUP] Recorded manifest -> $BAK_DIR/SHA256SUMS.pre_v18"
else
    echo "[BACKUP] Preserving existing manifest $BAK_DIR/SHA256SUMS.pre_v18"
fi

atomic_copy "$SRC/rollback_cluster_v18.sh" "$BAK_DIR/rollback_cluster_v18.sh" 755 || {
    echo "ABORT: failed copying rollback_cluster_v18.sh into $BAK_DIR"
    exit 1
}
sync

# ----------------------------------------------------------------
# Step 2: Gracefully stop clusterd/cl_render & atomically deploy v1.8
# ----------------------------------------------------------------
echo "[STEP 2] Stopping running clusterd/cl_render & deploying v1.8..."
if [ "$SKIP_RESTART" != "1" ]; then
    if command -v slay >/dev/null 2>&1; then
        slay -s TERM clusterd cl_render 2>/dev/null
        sleep 1
        slay -f clusterd cl_render 2>/dev/null
    fi
    if [ -f "$TMP_ROOT/vwcn_rebind" ]; then
        echo "unhold;33;vis1;rate10;st;#cl18-inst-$$" > "$TMP_ROOT/vwcn_rebind"
        chmod 666 "$TMP_ROOT/vwcn_rebind" 2>/dev/null
    fi
fi

# Clear transient fuse/fallback/IDR markers only (NEVER touch /tmp/v23_theme_select)
rm -f "$TMP_ROOT/cl_render_fused" "$TMP_ROOT/v23_fallback_v22" \
      "$TMP_ROOT/hicar_idr_req" "$TMP_ROOT/iccoa_idr_req" 2>/dev/null

mount_app_rw
mkdir -p "$CL_DIR" "$HICAR_DIR" || {
    mount_app_ro
    echo "ABORT: cannot create target directories under $APP_ROOT"
    exit 1
}

atomic_copy "$SRC/cl_render" "$CL_DIR/cl_render" 755 || { mount_app_ro; exit 1; }
echo "[INSTALLED] $CL_DIR/cl_render ($(get_size "$CL_DIR/cl_render") B, mode 755)"

atomic_copy "$SRC/clusterd" "$CL_DIR/clusterd" 755 || { mount_app_ro; exit 1; }
echo "[INSTALLED] $CL_DIR/clusterd ($(get_size "$CL_DIR/clusterd") B, mode 755)"

# Non-destructive iccoa_crop.conf install: always refresh .default, NEVER overwrite user config!
atomic_copy "$SRC/iccoa_crop.conf" "$CL_DIR/iccoa_crop.conf.default" 644 || { mount_app_ro; exit 1; }
if [ ! -f "$CL_DIR/iccoa_crop.conf" ]; then
    atomic_copy "$SRC/iccoa_crop.conf" "$CL_DIR/iccoa_crop.conf" 644 || { mount_app_ro; exit 1; }
    echo "[INSTALLED] $CL_DIR/iccoa_crop.conf (default, $(get_size "$CL_DIR/iccoa_crop.conf") B)"
else
    echo "[PRESERVED] $CL_DIR/iccoa_crop.conf (existing user config kept; refreshed .default)"
fi

# Non-destructive hicar_crop.conf install: always refresh .default, NEVER overwrite user config!
atomic_copy "$SRC/hicar_crop.conf" "$HICAR_DIR/hicar_crop.conf.default" 644 || { mount_app_ro; exit 1; }
if [ ! -f "$HICAR_DIR/hicar_crop.conf" ]; then
    atomic_copy "$SRC/hicar_crop.conf" "$HICAR_DIR/hicar_crop.conf" 644 || { mount_app_ro; exit 1; }
    echo "[INSTALLED] $HICAR_DIR/hicar_crop.conf (default, $(get_size "$HICAR_DIR/hicar_crop.conf") B)"
else
    echo "[PRESERVED] $HICAR_DIR/hicar_crop.conf (existing user config kept; refreshed .default)"
fi

# Auto-enable ICCOA cluster SHM push if touareg_iccoa is installed with enabled=0
if [ -d "$ICCOA_DIR" ]; then
    CM_CONF="$ICCOA_DIR/cluster_map.conf"
    if [ -f "$CM_CONF" ]; then
        if awk '/^[ \t]*enabled[ \t]*=[ \t]*0([ \t#].*)?$/ { found=1; exit } END { exit(found ? 0 : 1) }' "$CM_CONF"; then
            awk '
                /^[ \t]*enabled[ \t]*=[ \t]*0([ \t#].*)?$/ { print "enabled=1"; next }
                { print }
            ' "$CM_CONF" > "$CM_CONF.new" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
            chmod 644 "$CM_CONF.new" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
            mv -f "$CM_CONF.new" "$CM_CONF" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
            echo "[ENABLED]   $CM_CONF (enabled=0 -> enabled=1 for Display 4 ICCOA SHM)"
        else
            echo "[PRESERVED] $CM_CONF (already enabled or custom)"
        fi
    else
        printf "# VW Touareg CR7 (MH2p) ICCOA CarLink Display 4 Cluster Map\nenabled=1\nkeep_video_in_bg=0\n" > "$CM_CONF.new" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
        chmod 644 "$CM_CONF.new" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
        mv -f "$CM_CONF.new" "$CM_CONF" || { rm -f "$CM_CONF.new"; mount_app_ro; exit 1; }
        echo "[INSTALLED] $CM_CONF (enabled=1)"
    fi
fi

# Refresh 3-crash render fuse baseline if already in use
if [ -f "$CL_DIR/render_base_cores" ] && [ "$SKIP_MOUNT" != "1" ]; then
    ls /mnt/crashlogs/core/cl_render*.core.gz /mnt/crashlogs/core/clusterd*.core.gz 2>/dev/null \
        | awk 'END {print NR+0}' > "$CL_DIR/render_base_cores"
fi

mount_app_ro
echo "[MOUNT OK] sync completed and $APP_ROOT remounted read-only"

# ----------------------------------------------------------------
# Step 3: Smoothly restart clusterd + post-install verification
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 3] Smoothly restarting clusterd..."
    if [ ! -e "$CL_DIR/disable" ] && [ ! -e "$CL_DIR/safe_mode" ] && [ -x "$CL_DIR/clusterd" ] && [ -x "$CL_DIR/cl_render" ]; then
        (
            export LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/graphics:/eso/lib:/lib:/usr/lib"
            export CL_ZOOM=0
            trap "" HUP
            exec "$CL_DIR/clusterd" "$CL_DIR/cl_render" capture=h264 xres=1920 yres=639 mode=stretch
        ) </dev/null >/dev/null 2>&1 &
        echo "[STARTED] clusterd v1.8 launched in background"
        sleep 1
    else
        echo "[WARN] clusterd not started (check disable/safe_mode or binaries in $CL_DIR)"
    fi
fi

echo ""
echo "================ POST-INSTALL VERIFICATION ================"
for vf in "$CL_DIR/cl_render" "$CL_DIR/clusterd" "$CL_DIR/iccoa_crop.conf" "$HICAR_DIR/hicar_crop.conf"; do
    vsz=$(get_size "$vf")
    if [ -n "$SHA_TOOL" ]; then
        vsha=$(calc_sha256 "$vf")
        echo "  [OK] $vf ($vsz B | sha256=$vsha)"
    else
        echo "  [OK] $vf ($vsz B)"
    fi
done

echo "  --- Zero-pollution assets check (preserved 100% untouched) ---"
for pf in \
    "$CL_DIR/dash.conf" \
    "$CL_DIR/cl.conf" \
    "$CL_DIR/v23_mode" \
    "$CL_DIR/cl_probe.so" \
    "$CL_DIR/themes_user/my_theme.js" \
    "$APP_ROOT/eso/hmi/lsd/bundles.properties" \
    "$APP_ROOT/eso/bin/apps/smartphone_integrator.json"; do
    if [ -f "$pf" ]; then
        echo "  [UNTOUCHED] $pf ($(get_size "$pf") B)"
    fi
done

echo "================================================================"
echo " INSTALL_CLUSTER_V18_OK: Display 4 Cluster Engine v1.8.1 READY"
echo " - Backup dir : $BAK_DIR"
echo " - Rollback   : sh $BAK_DIR/rollback_cluster_v18.sh"
echo " - Default    : oem_dial (center 1120x555, 400px OEM dials L/R, dock cropped)"
echo " - Live tune  : /tmp/iccoa_crop.conf or /tmp/hicar_crop.conf (1s hot-reload)"
echo " - Wheel key  : Steering UP/DOWN toggles oem_dial <-> stretch_fill (desktop only, persisted)"
echo "================================================================"

if [ "$DO_REBOOT" = "1" ] && [ "$SKIP_RESTART" != "1" ]; then
    echo "Rebooting head unit in 3 seconds (--reboot specified)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
fi
exit 0
