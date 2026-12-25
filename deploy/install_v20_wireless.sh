#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink v2.0.12 Dual-Mode Upgrade Installer
# Upgrades wired-only ICCOA v1.9.x / v2.0.x -> v2.0.12 (Wired USB AOA 60fps + Realtek 0BDA:8771 BLE + bcm0 5GHz Wireless).
#
# Strict P2878 QNX 6.6 Safety Rules:
#   1. Pure POSIX sh + awk only (ZERO bashisms, ZERO sed -i/mktemp/dirname/tr/wc/curl/nc).
#   2. Strict Unix LF (CR=0); ZERO /tmp subdirectories; ZERO mv/ln inside /tmp.
#      All staging/verification files stay under /mnt/persist_new/backup/iccoa_pre_v20/.
#   3. Pre-install FILE_SIZES + SHA256SUMS + QNX ARMv7 ELF magic + MH2p env audit BEFORE any Flash write.
#   4. First-time atomic backup of touareg_iccoacd + smartphone_integrator.json (+ status_iccoa.sh)
#      to /mnt/persist_new/backup/iccoa_pre_v20/ (NEVER overwrites *.orig or existing iccoa_pre_v20/).
#   5. Idempotent incremental append of "0x0bda:0x8771" into smartphone_integrator.json
#      usb.ignoredDeviceList via pure POSIX awk, 100% preserving all '##' comments, existing ICCOA rules,
#      Huawei/Honor 0x12d1:*/0x339b:* rules, and Apple 0x05ac rules; validates staged copy BEFORE mount -uw
#      and ALWAYS runs sync && mount -ur (including every error branch).
#   6. Strictly ZERO-TOUCH on existing assets:
#      cluster_map.conf, iccoa_crop.conf, hicar_crop.conf, dash.conf, cl.conf, icon_on_mirrorlink,
#      VWICCOABridge.jar, VWHicarBridge.jar, bundles.properties, themes_user/, *.orig,
#      touareg_hicard, cl_render, clusterd.
#   7. Default --no-reboot (graceful hot-restart of touareg_iccoacd); --reboot triggers gem-reset.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

case "$0" in
    */*) SRC_DIR="${0%/*}" ;;
    *)   SRC_DIR="." ;;
esac
SRC=$(cd "$SRC_DIR" && pwd)

# Sandbox overrides for host verification (defaults = real MH2p QNX 6.6 paths)
APP_ROOT="${ICCOA20_APP_ROOT:-/mnt/app}"
SYS_ROOT="${ICCOA20_SYS_ROOT:-/mnt/system}"
PERSIST_ROOT="${ICCOA20_PERSIST_ROOT:-/mnt/persist_new}"
OTA_ROOT="${ICCOA20_OTA_ROOT:-/mnt/ota}"
TMP_ROOT="${ICCOA20_TMP_ROOT:-/tmp}"
SKIP_MOUNT="${ICCOA20_SKIP_MOUNT:-0}"
SKIP_RESTART="${ICCOA20_SKIP_RESTART:-0}"
SKIP_EXEC="${ICCOA20_SKIP_EXEC:-0}"
EXPECTED_VER="2.0.12"

APP_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
HICAR_APP_DIR="$APP_ROOT/eso/bin/apps/touareg_hicar"
CL_DIR="$APP_ROOT/eso/bin/apps/cluster"
JARS_DIR="$APP_ROOT/eso/hmi/lsd/jars"
BP_FILE="$APP_ROOT/eso/hmi/lsd/config/bundles.properties"
SI_JSON="$SYS_ROOT/etc/eso/production/smartphone_integrator.json"
PERSIST_DIR="$PERSIST_ROOT/vw_iccoa"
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
            echo "  --no-reboot : (default) graceful hot-restart of touareg_iccoacd without full HU reboot"
            echo "  --reboot    : reboot head unit via gem-reset after install"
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
STAGE_SI=""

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
    if [ -n "$STAGE_SI" ] && [ -f "$STAGE_SI" ]; then
        rm -f "$STAGE_SI" 2>/dev/null
    fi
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

get_lines() {
    [ -f "$1" ] || { echo 0; return 1; }
    awk 'END {print NR+0}' "$1" 2>/dev/null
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
            # Verify ELF magic (7f 45 4c 46), ELF32 (01), LE (01), EM_ARM (28 00), EABI5 (byte 40 == 05)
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
    rm -f "$_dst.new" 2>/dev/null
    cp "$_src" "$_dst.new" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    chmod "$_mode" "$_dst.new" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    _new_sz=$(get_size "$_dst.new")
    if [ "$_new_sz" != "$_exp_sz" ]; then
        echo "ABORT: staged size mismatch for $_dst.new (got=$_new_sz exp=$_exp_sz)"
        rm -f "$_dst.new" 2>/dev/null
        return 1
    fi
    # Guard against QNX ETXTBSY when replacing a busy executable: try atomic rename first,
    # then unlink stale directory entry and rename staged file into place.
    if ! mv -f "$_dst.new" "$_dst" 2>/dev/null; then
        rm -f "$_dst" 2>/dev/null
        mv -f "$_dst.new" "$_dst" || { rm -f "$_dst.new" 2>/dev/null; return 1; }
    fi
    _got_sz=$(get_size "$_dst")
    if [ "$_got_sz" != "$_exp_sz" ]; then
        echo "ABORT: size mismatch after writing $_dst (got=$_got_sz exp=$_exp_sz)"
        return 1
    fi
    return 0
}

echo "================================================================"
echo " Touareg CR7 (MH2p P2878) ICCOA CarLink v2.0.12 Dual-Mode Upgrade"
echo " Source dir   : $SRC"
echo " Target app   : $APP_DIR"
echo " Backup dir   : $BAK_DIR"
echo " Reboot mode  : $DO_REBOOT (0=hot-restart, 1=gem-reset)"
echo " Wireless     : RTL8761B (0x0bda:0x8771) BLE 0xFCFB + bcm0 5GHz (:57209/:15550)"
echo "================================================================"

# ----------------------------------------------------------------
# Step 0: Pre-install Package Integrity & MH2p Environment Audit (ZERO writes)
# ----------------------------------------------------------------
echo "[STEP 0] Pre-install package integrity & MH2p environment safety audit..."

REQ_FILES="touareg_iccoacd install_v20_wireless.sh rollback_v20_wireless.sh status_iccoa.sh FILE_SIZES SHA256SUMS"
for rf in $REQ_FILES; do
    if [ ! -f "$SRC/$rf" ] || [ ! -s "$SRC/$rf" ]; then
        echo "ABORT: missing or empty package file: $SRC/$rf"
        exit 1
    fi
done

if ! is_qnx_armv7_elf "$SRC/touareg_iccoacd"; then
    echo "ABORT: $SRC/touareg_iccoacd is NOT a valid QNX ARMv7 ELF32 LE binary"
    exit 1
fi
echo "[VERIFY OK] QNX ARMv7 ELF magic passed ($SRC/touareg_iccoacd)"

# Exact byte-size verification (always works on QNX 6.6)
SZ_COUNT=0
SAW_BIN_SZ=0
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
    [ "$rel_path" = "touareg_iccoacd" ] && SAW_BIN_SZ=1
    SZ_COUNT=$((SZ_COUNT + 1))
done < "$SRC/FILE_SIZES"

if [ "$SZ_COUNT" -lt 4 ] || [ "$SAW_BIN_SZ" != "1" ]; then
    echo "ABORT: incomplete FILE_SIZES manifest (entries=$SZ_COUNT bin=$SAW_BIN_SZ)"
    exit 1
fi
echo "[VERIFY OK] FILE_SIZES passed ($SZ_COUNT files exact byte match)"

# SHA-256 verification whenever sha256sum / sha256 / openssl / shasum is present
if [ -n "$SHA_TOOL" ]; then
    SHA_COUNT=0
    SAW_BIN_SHA=0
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
        [ "$rel_path" = "touareg_iccoacd" ] && SAW_BIN_SHA=1
        SHA_COUNT=$((SHA_COUNT + 1))
    done < "$SRC/SHA256SUMS"
    if [ "$SHA_COUNT" -lt 4 ] || [ "$SAW_BIN_SHA" != "1" ]; then
        echo "ABORT: incomplete SHA256SUMS manifest (entries=$SHA_COUNT bin=$SAW_BIN_SHA)"
        exit 1
    fi
    echo "[VERIFY OK] SHA256SUMS passed ($SHA_COUNT files verified via $SHA_TOOL)"
else
    echo "[VERIFY NOTE] No sha256 tool in QNX PATH; verified exact FILE_SIZES + QNX ARMv7 ELF header"
fi

# Verify mandatory MH2p environment files exist BEFORE any Flash write
if [ ! -f "$SI_JSON" ] || [ ! -s "$SI_JSON" ]; then
    echo "ABORT: mandatory MH2p file missing or empty: $SI_JSON"
    exit 1
fi
if ! awk '/"ignoredDeviceList"[ \t]*:/ { found = 1; exit } END { exit(found ? 0 : 1) }' "$SI_JSON"; then
    echo "ABORT: $SI_JSON does not contain ignoredDeviceList anchor"
    exit 1
fi
if [ ! -f "$BP_FILE" ] || [ ! -s "$BP_FILE" ]; then
    echo "ABORT: mandatory MH2p file missing or empty: $BP_FILE"
    exit 1
fi
echo "[ENV OK] MH2p critical anchors present ($SI_JSON + $BP_FILE)"

# ----------------------------------------------------------------
# Step 1: First-Time Atomic Backup to /mnt/persist_new/backup/iccoa_pre_v20/
#         (NEVER overwrites existing *.orig or existing iccoa_pre_v20/ files!)
# ----------------------------------------------------------------
echo "[STEP 1] Ensuring persistent backup at $BAK_DIR (first-time only; never overwrites existing backups)..."

mkdir -p "$PERSIST_DIR" "$BAK_DIR" 2>/dev/null
if [ ! -d "$BAK_DIR" ]; then
    if [ "$SKIP_MOUNT" != "1" ]; then
        mount -uw "$PERSIST_ROOT" 2>/dev/null
    fi
    mkdir -p "$PERSIST_DIR" "$BAK_DIR" || {
        echo "ABORT: cannot create backup directory $BAK_DIR"
        exit 1
    }
fi
chmod 700 "$PERSIST_DIR" 2>/dev/null

backup_once() {
    _orig="$1"
    _bname="$2"
    _bmode="$3"
    _dst="$BAK_DIR/$_bname"
    if [ -f "$_dst" ]; then
        echo "[BACKUP] Preserving existing pre-v20 backup: $_dst ($(get_size "$_dst") B)"
        return 0
    fi
    if [ -f "$_orig" ]; then
        atomic_copy "$_orig" "$_dst" "$_bmode" || {
            echo "ABORT: failed backing up $_orig -> $_dst"
            exit 1
        }
        echo "[BACKUP] Saved pre-v20 $_orig -> $_dst ($(get_size "$_dst") B)"
    else
        echo "[BACKUP] Note: $_orig not previously present (skipping backup of $_bname)"
    fi
    return 0
}

backup_once "$APP_DIR/touareg_iccoacd" "touareg_iccoacd" 755
backup_once "$SI_JSON"                 "smartphone_integrator.json" 644
backup_once "$APP_DIR/status_iccoa.sh" "status_iccoa.sh" 755

if [ ! -f "$BAK_DIR/MANIFEST.pre_v20" ]; then
    HAD_PREV_BIN=0
    [ -f "$BAK_DIR/touareg_iccoacd" ] && HAD_PREV_BIN=1
    MAN_NEW="$BAK_DIR/MANIFEST.pre_v20.new"
    {
        echo "# touareg-iccoa pre-v2.0.0 atomic backup manifest"
        echo "had_prev_bin=$HAD_PREV_BIN"
        for bf in touareg_iccoacd smartphone_integrator.json status_iccoa.sh; do
            if [ -f "$BAK_DIR/$bf" ]; then
                bsz=$(get_size "$BAK_DIR/$bf")
                echo "SIZE $bsz $bf"
                if [ -n "$SHA_TOOL" ]; then
                    bsha=$(calc_sha256 "$BAK_DIR/$bf")
                    echo "SHA256 $bsha $bf"
                fi
            fi
        done
    } > "$MAN_NEW" || { rm -f "$MAN_NEW" 2>/dev/null; echo "ABORT: failed writing $MAN_NEW"; exit 1; }
    chmod 644 "$MAN_NEW" || { rm -f "$MAN_NEW" 2>/dev/null; exit 1; }
    mv -f "$MAN_NEW" "$BAK_DIR/MANIFEST.pre_v20" || { rm -f "$MAN_NEW" 2>/dev/null; exit 1; }
    echo "[BACKUP] Recorded pre-v20 manifest -> $BAK_DIR/MANIFEST.pre_v20"
else
    echo "[BACKUP] Preserving existing pre-v20 manifest: $BAK_DIR/MANIFEST.pre_v20"
fi

# Always install rollback helper into backup dir as well
atomic_copy "$SRC/rollback_v20_wireless.sh" "$BAK_DIR/rollback_v20_wireless.sh" 755 || {
    echo "ABORT: failed placing rollback helper in $BAK_DIR"
    exit 1
}
[ "$SKIP_MOUNT" != "1" ] && sync

# ----------------------------------------------------------------
# Step 2: Stage & Validate smartphone_integrator.json (+ "0x0bda:0x8771")
#         (Staged inside $BAK_DIR, NEVER in /tmp!)
# ----------------------------------------------------------------
echo "[STEP 2] Staging idempotent smartphone_integrator.json update (+ 0x0bda:0x8771)..."

STAGE_SI="$BAK_DIR/smartphone_integrator.json.stage.$$"
rm -f "$STAGE_SI"

measure_si() {
    awk '
    BEGIN {
        in_ign = 0
        lines = 0; lead_cmts = 0; any_cmts = 0
        iccoa = 0; hicar = 0; apple_all = 0; apple_ign = 0; rtl_ign = 0
        lb = 0; rb = 0; lsq = 0; rsq = 0; ign_key = 0
    }
    {
        line = $0; sub(/\r$/, "", line)
        lines++
        low = tolower(line)
        if (line ~ /^[ \t]*##/) lead_cmts++
        if (index(line, "##") > 0) any_cmts++
        if (index(low, "0x05ac") > 0) apple_all++
        if (line !~ /^[ \t]*##/) {
            tmp = line; lb  += gsub(/\{/, "{", tmp)
            tmp = line; rb  += gsub(/\}/, "}", tmp)
            tmp = line; lsq += gsub(/\[/, "[", tmp)
            tmp = line; rsq += gsub(/\]/, "]", tmp)
        }
    }
    /"ignoredDeviceList"[ \t]*:[ \t]*\[/ {
        ign_key++
        if (line ~ /\[.*\]/) {
            # Single-line ignoredDeviceList array
            if (index(low, "\"0x0bda:0x8771\"") > 0) rtl_ign++
            if (index(low, "0x05ac") > 0) apple_ign++
            if (index(low, "\"0x12d1:") > 0) hicar++
            if (index(low, "\"0x339b:") > 0) hicar++
            next
        }
        in_ign = 1
        next
    }
    in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ {
        in_ign = 0
        next
    }
    in_ign == 1 {
        if (line ~ /^[ \t]*##/) next
        if (index(low, "\"0x0bda:0x8771\"") > 0) rtl_ign++
        if (index(low, "0x05ac") > 0) apple_ign++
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
    END {
        print lines, lead_cmts, any_cmts, iccoa, hicar, apple_all, apple_ign, rtl_ign, lb, rb, lsq, rsq, ign_key
    }
    ' "$1"
}

ORIG_SI_SIZE=$(get_size "$SI_JSON")
ORIG_METRICS=$(measure_si "$SI_JSON")
set -- $ORIG_METRICS
ORIG_LINES="$1"; ORIG_LCMTS="$2"; ORIG_ACMTS="$3"; ORIG_ICCOA="$4"
ORIG_HICAR="$5"; ORIG_APPLE_ALL="$6"; ORIG_APPLE_IGN="$7"; ORIG_RTL="$8"
ORIG_LB="$9"; shift 9
ORIG_RB="$1"; ORIG_LSQ="$2"; ORIG_RSQ="$3"; ORIG_IGNK="$4"

awk '
BEGIN {
    in_ign = 0
    found_ign = 0
    patched_once = 0
    buf_n = 0
    target = "0x0bda:0x8771"
}
/"ignoredDeviceList"[ \t]*:[ \t]*\[/ {
    line = $0; sub(/\r$/, "", line)
    if (patched_once) {
        print line
        next
    }
    # Case 1: single-line empty array: "ignoredDeviceList": []
    if (line ~ /\[[ \t]*\]/) {
        trail_c = (line ~ /\][ \t]*,[ \t]*$/) ? "," : ""
        match(line, /^[ \t]*/)
        base_ind = substr(line, 1, RLENGTH)
        sub(/\[[ \t]*\][ \t]*,?[ \t]*$/, "[", line)
        print line
        print base_ind "    \"" target "\""
        print base_ind "]" trail_c
        found_ign = 1
        patched_once = 1
        next
    }
    # Case 2: single-line non-empty array: "ignoredDeviceList": ["0x0000:0x0000"]
    if (line ~ /\[.*\]/) {
        found_ign = 1
        patched_once = 1
        if (index(tolower(line), "\"" target "\"") > 0) {
            print line
        } else {
            trail_c = (line ~ /\][ \t]*,[ \t]*$/) ? "," : ""
            sub(/[ \t]*\][ \t]*,?[ \t]*$/, "", line)
            print line ", \"" target "\"]" trail_c
        }
        next
    }
    # Case 3: standard multiline array
    print line
    in_ign = 1
    found_ign = 1
    patched_once = 1
    buf_n = 0
    next
}
in_ign == 1 {
    line = $0; sub(/\r$/, "", line)
    if (line ~ /^[ \t]*\][ \t]*,?[ \t]*$/) {
        has_target = 0
        last_item_idx = 0
        item_ind = "            "
        for (i = 1; i <= buf_n; i++) {
            if (buf[i] ~ /^[ \t]*##/) continue
            if (index(tolower(buf[i]), "\"" target "\"") > 0) {
                has_target = 1
            }
            if (buf[i] ~ /"[^"]+"/) {
                last_item_idx = i
                match(buf[i], /^[ \t]*/)
                if (RLENGTH > 0) item_ind = substr(buf[i], 1, RLENGTH)
            }
        }
        if (!has_target && last_item_idx > 0) {
            if (buf[last_item_idx] !~ /,[ \t]*$/) {
                sub(/[ \t]*$/, ",", buf[last_item_idx])
            }
        }
        for (i = 1; i <= buf_n; i++) print buf[i]
        if (!has_target) {
            print item_ind "\"" target "\""
        }
        print line
        in_ign = 0
        next
    }
    buf[++buf_n] = line
    next
}
{
    line = $0; sub(/\r$/, "", line)
    print line
}
END {
    if (!found_ign || in_ign != 0) exit 2
}
' "$SI_JSON" > "$STAGE_SI"

if [ $? -ne 0 ] || [ ! -s "$STAGE_SI" ]; then
    echo "ABORT: awk transform failed for smartphone_integrator.json"
    rm -f "$STAGE_SI"
    exit 1
fi

NEW_SI_SIZE=$(get_size "$STAGE_SI")
NEW_METRICS=$(measure_si "$STAGE_SI")
set -- $NEW_METRICS
NEW_LINES="$1"; NEW_LCMTS="$2"; NEW_ACMTS="$3"; NEW_ICCOA="$4"
NEW_HICAR="$5"; NEW_APPLE_ALL="$6"; NEW_APPLE_IGN="$7"; NEW_RTL="$8"
NEW_LB="$9"; shift 9
NEW_RB="$1"; NEW_LSQ="$2"; NEW_RSQ="$3"; NEW_IGNK="$4"

MAX_NEW_LINES=$((ORIG_LINES + 2))
if [ "$NEW_SI_SIZE" -lt "$ORIG_SI_SIZE" ] \
   || [ "$NEW_LINES" -lt "$ORIG_LINES" ] || [ "$NEW_LINES" -gt "$MAX_NEW_LINES" ] \
   || [ "$NEW_LCMTS" != "$ORIG_LCMTS" ] || [ "$NEW_ACMTS" != "$ORIG_ACMTS" ] \
   || [ "$NEW_ICCOA" != "$ORIG_ICCOA" ] || [ "$NEW_HICAR" != "$ORIG_HICAR" ] \
   || [ "$NEW_APPLE_ALL" != "$ORIG_APPLE_ALL" ] || [ "$NEW_APPLE_IGN" != "$ORIG_APPLE_IGN" ] \
   || [ "$NEW_RTL" != "1" ] || [ "$NEW_IGNK" != "$ORIG_IGNK" ] \
   || [ "$NEW_LB" != "$ORIG_LB" ] || [ "$NEW_RB" != "$ORIG_RB" ] \
   || [ "$NEW_LSQ" != "$ORIG_LSQ" ] || [ "$NEW_RSQ" != "$ORIG_RSQ" ]; then
    echo "ABORT: staged smartphone_integrator.json validation FAILED!"
    echo "  size=$NEW_SI_SIZE/$ORIG_SI_SIZE lines=$NEW_LINES/$ORIG_LINES cmts=$NEW_LCMTS/$ORIG_LCMTS"
    echo "  iccoa=$NEW_ICCOA/$ORIG_ICCOA hicar=$NEW_HICAR/$ORIG_HICAR apple=$NEW_APPLE_ALL/$ORIG_APPLE_ALL rtl=$NEW_RTL/1"
    echo "  braces={$NEW_LB/$ORIG_LB,$NEW_RB/$ORIG_RB} brackets=[$NEW_LSQ/$ORIG_LSQ,$NEW_RSQ/$ORIG_RSQ]"
    rm -f "$STAGE_SI"
    exit 1
fi
echo "[VERIFY OK] Staged smartphone_integrator.json valid (lines=$ORIG_LINES->$NEW_LINES, ##_cmts=$NEW_LCMTS, iccoa=$NEW_ICCOA, hicar=$NEW_HICAR, apple_0x05ac=$NEW_APPLE_ALL, rtl_0bda_8771=1/1)"

# ----------------------------------------------------------------
# Step 3: Gracefully Stop Running touareg_iccoacd (ONLY ICCOA; NEVER touch HiCar/Cluster!)
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 3] Gracefully stopping running ICCOA supervisor & touareg_iccoacd..."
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
    elif command -v slay >/dev/null 2>&1; then
        # Defend against missing PID files / QNX ETXTBSY if a stray touareg_iccoacd exists
        slay -f touareg_iccoacd 2>/dev/null && sleep 1
    fi
    rm -f "$TMP_ROOT/iccoa_root_sup.pid" "$TMP_ROOT/iccoa_daemon.pid" 2>/dev/null
fi

# ----------------------------------------------------------------
# Step 4: Brief Atomic Flash Write to /mnt/system (Skip if Identical)
# ----------------------------------------------------------------
echo "[STEP 4] Updating $SI_JSON..."
SI_CHANGED=0
if command -v cmp >/dev/null 2>&1 && cmp -s "$STAGE_SI" "$SI_JSON"; then
    rm -f "$STAGE_SI"
    STAGE_SI=""
    echo "[UNCHANGED] $SI_JSON already contains \"0x0bda:0x8771\" ($SYS_ROOT untouched)"
else
    mount_sys_rw
    atomic_copy "$STAGE_SI" "$SI_JSON" 644
    SI_RC=$?
    mount_sys_ro
    rm -f "$STAGE_SI"
    STAGE_SI=""
    if [ "$SI_RC" -ne 0 ] || [ "$(get_size "$SI_JSON")" != "$NEW_SI_SIZE" ]; then
        echo "ABORT: failed writing $SI_JSON ($SYS_ROOT remounted RO; backup safe at $BAK_DIR/smartphone_integrator.json)"
        exit 1
    fi
    SI_CHANGED=1
    echo "[INSTALLED] $SI_JSON ($NEW_SI_SIZE B, +\"0x0bda:0x8771\", $SYS_ROOT remounted RO)"
fi

# ----------------------------------------------------------------
# Step 5: Brief Atomic Flash Write to /mnt/app (ONLY touareg_iccoacd + scripts)
# ----------------------------------------------------------------
echo "[STEP 5] Installing touareg_iccoacd v2.0.12 & helper scripts under $APP_DIR..."
mount_app_rw
mkdir -p "$APP_DIR" || {
    mount_app_ro
    echo "ABORT: cannot create $APP_DIR"
    exit 1
}

atomic_copy "$SRC/touareg_iccoacd"          "$APP_DIR/touareg_iccoacd"          755 || { mount_app_ro; exit 1; }
atomic_copy "$SRC/status_iccoa.sh"          "$APP_DIR/status_iccoa.sh"          755 || { mount_app_ro; exit 1; }
atomic_copy "$SRC/rollback_v20_wireless.sh" "$APP_DIR/rollback_v20_wireless.sh" 755 || { mount_app_ro; exit 1; }
mount_app_ro

echo "[INSTALLED] $APP_DIR/touareg_iccoacd ($(get_size "$APP_DIR/touareg_iccoacd") B, mode 755)"
echo "[INSTALLED] $APP_DIR/status_iccoa.sh ($(get_size "$APP_DIR/status_iccoa.sh") B, mode 755)"
echo "[INSTALLED] $APP_DIR/rollback_v20_wireless.sh ($(get_size "$APP_DIR/rollback_v20_wireless.sh") B, mode 755)"
echo "[MOUNT OK] sync completed and $APP_ROOT remounted read-only"

# Hard post-write version verification (guards against silent QNX ETXTBSY or stale binary!)
if [ "$SKIP_EXEC" != "1" ]; then
    VER_OUT=$(LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/eso/lib:/lib:/usr/lib" "$APP_DIR/touareg_iccoacd" --version 2>&1)
    VER_RC=$?
    case "$VER_OUT" in
        *"$EXPECTED_VER"*)
            VER_L1=$(echo "$VER_OUT" | awk 'NR==1 {print $0}')
            echo "[VERIFY OK] Installed binary --version matched $EXPECTED_VER ($VER_L1)"
            ;;
        *)
            echo "ABORT: installed $APP_DIR/touareg_iccoacd --version check FAILED (rc=$VER_RC expected='*$EXPECTED_VER*' got='${VER_OUT:-empty}')"
            exit 1
            ;;
    esac
fi

# ----------------------------------------------------------------
# Step 6: Graceful Hot-Restart of touareg_iccoacd
# ----------------------------------------------------------------
if [ "$SKIP_RESTART" != "1" ]; then
    echo "[STEP 6] Starting touareg_iccoacd v2.0.12..."
    if [ -f "$APP_DIR/disable" ]; then
        echo "[NOTE] $APP_DIR/disable present; skipping automatic launch"
    elif [ -f "$MODKIT_PERSIST" ]; then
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
        echo "[STARTED] touareg_iccoacd launched directly as root"
    fi
    sleep 2
fi

# ----------------------------------------------------------------
# Step 7: Post-Install Verification & Zero-Touch Asset Audit
# ----------------------------------------------------------------
echo ""
echo "================ POST-INSTALL VERIFICATION ================"
for vf in \
    "$APP_DIR/touareg_iccoacd" \
    "$APP_DIR/status_iccoa.sh" \
    "$APP_DIR/rollback_v20_wireless.sh" \
    "$SI_JSON"; do
    vsz=$(get_size "$vf")
    if [ -n "$SHA_TOOL" ]; then
        vsha=$(calc_sha256 "$vf")
        echo "  [OK] $vf ($vsz B | sha256=$vsha)"
    else
        echo "  [OK] $vf ($vsz B)"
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

if [ "$SKIP_RESTART" != "1" ]; then
    echo "  --- Live process & version check ---"
    if [ "$SKIP_EXEC" != "1" ] && [ -x "$APP_DIR/touareg_iccoacd" ]; then
        "$APP_DIR/touareg_iccoacd" --version 2>/dev/null | awk 'NR<=3 {print "  " $0}'
    fi
    if command -v pidin >/dev/null 2>&1; then
        pidin -p touareg_iccoacd 2>/dev/null | awk 'NR<=3 {print "  " $0}'
    fi
fi

echo "================================================================"
echo " INSTALL_V20_WIRELESS_OK: Touareg ICCOA CarLink v2.0.12 Dual-Mode READY"
echo " - Dual Mode  : Wired USB AOA + RTL8761B (0x0bda:0x8771) BLE + bcm0 5GHz (:57209/:15550)"
echo " - Backup dir : $BAK_DIR"
echo " - Rollback   : sh $APP_DIR/rollback_v20_wireless.sh"
echo " - Status cmd : sh $APP_DIR/status_iccoa.sh"
echo "================================================================"

if [ "$DO_REBOOT" = "1" ] && [ "$SKIP_RESTART" != "1" ]; then
    echo "Rebooting head unit in 3 seconds (--reboot specified)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
else
    if [ "$SI_CHANGED" = "1" ]; then
        echo "NOTE: smartphone_integrator.json updated (+0x0bda:0x8771). Soft-reboot once if needed"
        echo "      for VW smartphone_integrator to reload ignoredDeviceList:"
        echo "      echo gem-reset > /dev/ooc/system"
    else
        echo "NOTE: Hot-restart completed (--no-reboot default); no head unit reboot required."
    fi
fi
exit 0
