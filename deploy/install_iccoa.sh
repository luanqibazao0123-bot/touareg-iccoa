#!/bin/sh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ICCOA CarLink Safe Installer v2.0.10 (Single-Pass Dual-Mode)
# Supports BOTH fresh stock-car install and seamless idempotent in-place upgrade -> v2.0.10 (Wired + Wireless).
# Strict QNX 6.6 / P2878 safety rules:
#   1. Pure POSIX sh + awk only (zero curl/nc/tr/dirname/sed -i/mktemp/json rewriters).
#   2. Preserves VW '##' comments in /mnt/system/etc/eso/production/smartphone_integrator.json.
#   3. First-time backup only (NEVER overwrites .orig pristine OEM backups).
#   4. Validates generated temp copies BEFORE mounting NOR Flash /mnt/system or /mnt/app rw;
#      always remounts read-only immediately after sync.
#   5. QNX /tmp RAMFS safe: zero /tmp subdirectories, zero mv/ln inside /tmp.
#   6. Independent bundles.properties slot (>=111, reuses existing VWICCOABridge slot on upgrade,
#      never touches 97/98/99/100/101/110).
#   7. Installs ModKit root Persist hook to /mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh
#      so touareg_iccoacd boots as root with /dev/io-usb/io-usb access and 700 persist dir security.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

case "$0" in
    */*) SRC_DIR="${0%/*}" ;;
    *)   SRC_DIR="." ;;
esac
SRC=$(cd "$SRC_DIR" && pwd)

APP_ROOT="${ICCOA_APP_ROOT:-/mnt/app}"
SYS_ROOT="${ICCOA_SYS_ROOT:-/mnt/system}"
PERSIST_ROOT="${ICCOA_PERSIST_ROOT:-/mnt/persist_new}"
OTA_ROOT="${ICCOA_OTA_ROOT:-/mnt/ota}"
TMP_ROOT="${ICCOA_TMP_ROOT:-/tmp}"
SKIP_MOUNT="${ICCOA_SKIP_MOUNT:-0}"
SKIP_STOP="${ICCOA_SKIP_STOP:-0}"
SKIP_EXEC="${ICCOA_SKIP_EXEC:-0}"
EXPECTED_VER="${ICCOA_EXPECTED_VER:-2.0.10}"

SI_JSON="$SYS_ROOT/etc/eso/production/smartphone_integrator.json"
BP_FILE="$APP_ROOT/eso/hmi/lsd/config/bundles.properties"
JARS_DIR="$APP_ROOT/eso/hmi/lsd/jars"
APP_DIR="$APP_ROOT/eso/bin/apps/touareg_iccoa"
PERSIST_DIR="$PERSIST_ROOT/vw_iccoa"
BACKUP_DIR="$PERSIST_ROOT/backup"

MODKIT_MODS_DIR="$OTA_ROOT/modkit/Mods"
MODKIT_APP_DIR="$MODKIT_MODS_DIR/VW_ICCOA_CarLink"
MODKIT_PERSIST_DIR="$MODKIT_APP_DIR/Persist"
MODKIT_PERSIST_DST="$MODKIT_PERSIST_DIR/install.sh"

SI_ORIG="$BACKUP_DIR/smartphone_integrator.json.orig"
BP_ORIG="$BACKUP_DIR/bundles.properties.orig"

JAR_NAME="VWICCOABridge.jar"
BIN_NAME="touareg_iccoacd"
MODKIT_NAME="modkit_persist_install.sh"
BNAME="VWICCOABridge"
BACT="vwiccoa.Activator"
BCMT="# VWICCOABridge v1.9.3: Native ICCOA [16,59] + HiCar Coexist (0x12D1/0x339B Ignore + MirrorLink Flag) + Stuck-112 Self-Heal + Cluster Stretch-Fill"

TMP_SI="$TMP_ROOT/iccoa_si_json_new"
TMP_BP="$TMP_ROOT/iccoa_bp_new"

NO_REBOOT=0
for arg in "$@"; do
    case "$arg" in
        --no-reboot) NO_REBOOT=1 ;;
    esac
done

echo "================================================================"
echo " Touareg CR7 (P2878) ICCOA CarLink Safe Installer v2.0.10 (Dual-Mode)"
echo " Source dir : $SRC"
echo "================================================================"

get_size() {
    ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
}

get_lines() {
    awk 'END {print NR+0}' "$1" 2>/dev/null
}

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

# Locate VWICCOABridge.jar (same dir, ../java_bridge/dist, or ./dist)
JAR_SRC=""
for cand in "$SRC/$JAR_NAME" "$SRC/../java_bridge/dist/$JAR_NAME" "$SRC/dist/$JAR_NAME"; do
    if [ -f "$cand" ]; then
        JAR_SRC="$cand"
        break
    fi
done

# Locate touareg_iccoacd (same dir, ../build/qnx, ../dist, ../build, or ./bin)
BIN_SRC=""
for cand in "$SRC/$BIN_NAME" "$SRC/../build/qnx/$BIN_NAME" "$SRC/../dist/$BIN_NAME" "$SRC/../build/$BIN_NAME" "$SRC/bin/$BIN_NAME"; do
    if [ -f "$cand" ]; then
        BIN_SRC="$cand"
        break
    fi
done

# Locate modkit_persist_install.sh (same dir or ./deploy)
MODKIT_SRC=""
for cand in "$SRC/$MODKIT_NAME" "$SRC/deploy/$MODKIT_NAME"; do
    if [ -f "$cand" ]; then
        MODKIT_SRC="$cand"
        break
    fi
done

if [ -z "$JAR_SRC" ]; then
    echo "ABORT: missing $JAR_NAME (checked $SRC, ../java_bridge/dist, ./dist)"
    exit 1
fi
JAR_SIZE=$(get_size "$JAR_SRC")
if [ "$JAR_SIZE" -le 1024 ] 2>/dev/null; then
    echo "ABORT: invalid $JAR_NAME size ($JAR_SIZE B)"
    exit 1
fi
echo "[CHECK OK] $JAR_NAME -> $JAR_SRC ($JAR_SIZE B)"

if [ -n "$BIN_SRC" ]; then
    BIN_SIZE=$(get_size "$BIN_SRC")
    echo "[CHECK OK] $BIN_NAME -> $BIN_SRC ($BIN_SIZE B)"
else
    BIN_SIZE=0
    echo "[WARN] $BIN_NAME not found alongside installer; will install bridge & config only"
fi

if [ -n "$MODKIT_SRC" ]; then
    MODKIT_SIZE=$(get_size "$MODKIT_SRC")
    if [ "$MODKIT_SIZE" -le 64 ] 2>/dev/null; then
        echo "ABORT: invalid $MODKIT_NAME size ($MODKIT_SIZE B)"
        exit 1
    fi
    echo "[CHECK OK] $MODKIT_NAME -> $MODKIT_SRC ($MODKIT_SIZE B)"
else
    MODKIT_SIZE=0
    echo "[WARN] $MODKIT_NAME not found alongside installer; ModKit root Persist will be skipped"
fi

if [ ! -f "$SI_JSON" ]; then
    echo "ABORT: $SI_JSON not found"
    exit 1
fi
if [ ! -f "$BP_FILE" ]; then
    echo "ABORT: $BP_FILE not found"
    exit 1
fi

# ----------------------------------------------------------------
# Step 1: Ensure /mnt/persist_new/vw_iccoa and first-time backups
# ----------------------------------------------------------------
mkdir -p "$PERSIST_DIR" "$BACKUP_DIR" 2>/dev/null
if [ ! -d "$PERSIST_DIR" ] || [ ! -d "$BACKUP_DIR" ]; then
    [ "$SKIP_MOUNT" != "1" ] && mount -uw "$PERSIST_ROOT" 2>/dev/null
    mkdir -p "$PERSIST_DIR" "$BACKUP_DIR" || { echo "ABORT: cannot create $PERSIST_DIR or $BACKUP_DIR"; exit 1; }
fi
chmod 700 "$PERSIST_DIR" 2>/dev/null

if [ ! -f "$SI_ORIG" ]; then
    cp "$SI_JSON" "$SI_ORIG" || { echo "ABORT: failed to back up $SI_JSON"; exit 1; }
    echo "[BACKUP] Saved pristine $SI_JSON -> $SI_ORIG"
else
    echo "[BACKUP] Preserving existing pristine backup $SI_ORIG (idempotent upgrade)"
fi

if [ ! -f "$BP_ORIG" ]; then
    cp "$BP_FILE" "$BP_ORIG" || { echo "ABORT: failed to back up $BP_FILE"; exit 1; }
    echo "[BACKUP] Saved pristine $BP_FILE -> $BP_ORIG"
else
    echo "[BACKUP] Preserving existing pristine backup $BP_ORIG (idempotent upgrade)"
fi

# ----------------------------------------------------------------
# Step 2: Patch smartphone_integrator.json via pure POSIX awk
#         (STRICTLY preserves all VW '##' comments; zero JSON dump;
#          extends ignoredDeviceList to all domestic ICCOA brands while NEVER touching Apple 0x05ac;
#          idempotent on v1.0..v1.6 -> v1.7 upgrade with zero duplicates)
# ----------------------------------------------------------------
ORIG_SI_SIZE=$(get_size "$SI_JSON")
ORIG_SI_LINES=$(get_lines "$SI_JSON")
ORIG_SI_CMTS=$(awk '/^[ \t]*##/ {c++} END {print c+0}' "$SI_JSON")
ORIG_HICAR_RULES=$(awk '
BEGIN { in_ign = 0; c = 0 }
/"ignoredDeviceList"[ \t]*:[ \t]*\[/ { in_ign = 1; next }
in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ { in_ign = 0; next }
in_ign == 1 {
    low = tolower($0)
    if (index(low, "\"0x12d1:") > 0 || index(low, "\"0x339b:") > 0) c++
}
END { print c+0 }
' "$SI_JSON")

rm -f "$TMP_SI"
awk '
BEGIN {
    in_ign = 0
    found_ign = 0
    buf_n = 0
    want[1]  = "0x04e8:*"
    want[2]  = "0x18d1:0x2d00"
    want[3]  = "0x18d1:0x2d01"
    want[4]  = "0x18d1:0x2d04"
    want[5]  = "0x18d1:0x2d05"
    want[6]  = "0x22d9:*"
    want[7]  = "0x2a70:*"
    want[8]  = "0x2ae5:*"
    want[9]  = "0x2717:*"
    want[10] = "0x2d95:*"
    want[11] = "0x2a45:*"
    want[12] = "0x29a9:*"
    want[13] = "0x351d:*"
    want[14] = "0x19d2:*"
    want[15] = "0x17ef:*"
    want[16] = "0x0bda:0x8771"
    want_n = 16
}
/"ignoredDeviceList"[ \t]*:[ \t]*\[/ {
    line = $0; sub(/\r$/, "", line)
    # Handle single-line empty array edge case: "ignoredDeviceList":[] or [],
    if (line ~ /\[[ \t]*\]/) {
        trail_c = (line ~ /\][ \t]*,[ \t]*$/) ? "," : ""
        sub(/\[[ \t]*\][ \t]*,?[ \t]*$/, "[", line)
        print line
        for (w = 1; w <= want_n; w++) {
            comma = (w < want_n) ? "," : ""
            print "            \"" want[w] "\"" comma
        }
        print "        ]" trail_c
        found_ign = 1
        next
    }
    print line
    in_ign = 1
    found_ign = 1
    buf_n = 0
    next
}
in_ign == 1 {
    line = $0; sub(/\r$/, "", line)
    if (line ~ /^[ \t]*\][ \t]*,?[ \t]*$/) {
        # Determine which target entries are already present (case-insensitive)
        for (w = 1; w <= want_n; w++) has[w] = 0
        last_item_idx = 0
        for (i = 1; i <= buf_n; i++) {
            low = tolower(buf[i])
            for (w = 1; w <= want_n; w++) {
                if (index(low, "\"" want[w] "\"") > 0) has[w] = 1
            }
            if (buf[i] ~ /"[^"]+"/) last_item_idx = i
        }
        add_n = 0
        for (w = 1; w <= want_n; w++) {
            if (!has[w]) add[++add_n] = want[w]
        }
        # Ensure previous last item ends with a comma before appending
        if (add_n > 0 && last_item_idx > 0) {
            if (buf[last_item_idx] !~ /,[ \t]*$/) {
                sub(/[ \t]*$/, ",", buf[last_item_idx])
            }
        }
        for (i = 1; i <= buf_n; i++) print buf[i]
        for (k = 1; k <= add_n; k++) {
            comma = (k < add_n) ? "," : ""
            print "            \"" add[k] "\"" comma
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
' "$SI_JSON" > "$TMP_SI"

if [ $? -ne 0 ] || [ ! -s "$TMP_SI" ]; then
    echo "ABORT: awk transform failed for smartphone_integrator.json"
    rm -f "$TMP_SI"
    exit 1
fi

NEW_SI_SIZE=$(get_size "$TMP_SI")
NEW_SI_LINES=$(get_lines "$TMP_SI")
NEW_SI_CMTS=$(awk '/^[ \t]*##/ {c++} END {print c+0}' "$TMP_SI")
NEW_HICAR_RULES=$(awk '
BEGIN { in_ign = 0; c = 0 }
/"ignoredDeviceList"[ \t]*:[ \t]*\[/ { in_ign = 1; next }
in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ { in_ign = 0; next }
in_ign == 1 {
    low = tolower($0)
    if (index(low, "\"0x12d1:") > 0 || index(low, "\"0x339b:") > 0) c++
}
END { print c+0 }
' "$TMP_SI")
SI_HITS=$(awk '
BEGIN {
    in_ign = 0
    want[1]  = "0x04e8:*"
    want[2]  = "0x18d1:0x2d00"
    want[3]  = "0x18d1:0x2d01"
    want[4]  = "0x18d1:0x2d04"
    want[5]  = "0x18d1:0x2d05"
    want[6]  = "0x22d9:*"
    want[7]  = "0x2a70:*"
    want[8]  = "0x2ae5:*"
    want[9]  = "0x2717:*"
    want[10] = "0x2d95:*"
    want[11] = "0x2a45:*"
    want[12] = "0x29a9:*"
    want[13] = "0x351d:*"
    want[14] = "0x19d2:*"
    want[15] = "0x17ef:*"
    want[16] = "0x0bda:0x8771"
    want_n = 16
    apple_hit = 0
}
/"ignoredDeviceList"[ \t]*:[ \t]*\[/ { in_ign = 1; next }
in_ign == 1 && /^[ \t]*\][ \t]*,?[ \t]*$/ { in_ign = 0; next }
in_ign == 1 {
    low = tolower($0)
    if (index(low, "0x05ac") > 0) apple_hit++
    for (w = 1; w <= want_n; w++) {
        if (index(low, "\"" want[w] "\"") > 0) h[w]++
    }
}
END {
    if (apple_hit > 0) { print -1; exit }
    exact = 0
    for (w = 1; w <= want_n; w++) {
        if (h[w] == 1) exact++
    }
    print exact
}
' "$TMP_SI")
MAX_SI_LINES=$((ORIG_SI_LINES + 16))

if [ "$NEW_SI_SIZE" -lt "$ORIG_SI_SIZE" ] || [ "$NEW_SI_LINES" -lt "$ORIG_SI_LINES" ] \
   || [ "$NEW_SI_LINES" -gt "$MAX_SI_LINES" ] || [ "$NEW_SI_CMTS" != "$ORIG_SI_CMTS" ] \
   || [ "$NEW_HICAR_RULES" != "$ORIG_HICAR_RULES" ] \
   || [ "$SI_HITS" != "16" ]; then
    echo "ABORT: smartphone_integrator.json pre-write check FAILED (sz=$NEW_SI_SIZE/$ORIG_SI_SIZE lines=$NEW_SI_LINES/$ORIG_SI_LINES cmts=$NEW_SI_CMTS/$ORIG_SI_CMTS hicar=$NEW_HICAR_RULES/$ORIG_HICAR_RULES hits=$SI_HITS/16)"
    rm -f "$TMP_SI"
    exit 1
fi
echo "[VERIFY OK] smartphone_integrator.json validated (lines=$ORIG_SI_LINES->$NEW_SI_LINES, ##_comments=$NEW_SI_CMTS, rules=16/16 incl. RTL8761B, hicar_rules=$NEW_HICAR_RULES preserved, apple_0x05ac=untouched)"

# ----------------------------------------------------------------
# Step 3: Prepare independent non-conflicting bundles.properties slot
#         (reuses existing VWICCOABridge slot e.g. 111 on upgrade,
#          else max_id+1 >= 111; strictly avoids 97/98/99/100/101/110!)
# ----------------------------------------------------------------
LATELOAD_CNT=$(awk '/^Bundle\.Startup\.Lateload[ \t]*=/ {c++} END {print c+0}' "$BP_FILE")
if [ "$LATELOAD_CNT" != "1" ]; then
    echo "ABORT: expected 1 Bundle.Startup.Lateload line in $BP_FILE (got=$LATELOAD_CNT)"
    rm -f "$TMP_SI"
    exit 1
fi

BID=$(awk -v bname="$BNAME" '
BEGIN { max_id = 110; found = 0 }
/^Bundle\.Name\.[0-9]+[ \t]*=/ {
    line = $0; sub(/\r$/, "", line)
    p = index(line, "=")
    key = substr(line, 1, p - 1); gsub(/[ \t]+/, "", key)
    val = substr(line, p + 1); gsub(/^[ \t]+|[ \t]+$/, "", val)
    sub(/^Bundle\.Name\./, "", key)
    k = key + 0
    used[k] = 1
    if (k > max_id) max_id = k
    if (val == bname && k >= 111) found = k
}
/^Bundle\.Activator\.[0-9]+[ \t]*=/ {
    line = $0; sub(/\r$/, "", line)
    p = index(line, "=")
    key = substr(line, 1, p - 1); gsub(/[ \t]+/, "", key)
    sub(/^Bundle\.Activator\./, "", key)
    k = key + 0
    used[k] = 1
    if (k > max_id) max_id = k
}
/^Bundle\.Startup\.Lateload[ \t]*=/ {
    line = $0; sub(/\r$/, "", line)
    p = index(line, "=")
    rhs = substr(line, p + 1); gsub(/[ \t]+/, "", rhs)
    n = split(rhs, a, ",")
    for (i = 1; i <= n; i++) {
        if (a[i] ~ /^[0-9]+$/) {
            k = a[i] + 0
            used[k] = 1
            if (k > max_id) max_id = k
        }
    }
}
END {
    if (found >= 111) { print found; exit }
    cand = max_id + 1
    if (cand < 111) cand = 111
    while (used[cand] || cand == 97 || cand == 98 || cand == 99 || cand == 100 || cand == 101 || cand == 110) {
        cand++
    }
    print cand
}
' "$BP_FILE")

if [ -z "$BID" ] || [ "$BID" -lt 111 ] 2>/dev/null; then
    echo "ABORT: failed to select safe bundle slot (got=$BID)"
    rm -f "$TMP_SI"
    exit 1
fi
echo "[SLOT OK] Selected independent bundles.properties slot $BID for $BNAME (97/98/100/110 untouched)"

OTHER_BP_CNT=$(awk -v bid="$BID" '
/^Bundle\./ {
    if ($0 ~ ("^Bundle\\.(Name|Activator)\\." bid "[ \t]*=")) next
    c++
}
END { print c+0 }
' "$BP_FILE")

rm -f "$TMP_BP"
awk -v bid="$BID" -v bname="$BNAME" -v bact="$BACT" -v bcmt="$BCMT" '
BEGIN { blanks = 0; skipped = 0 }
/^Bundle\.Startup\.Lateload[ \t]*=/ {
    for (k = 0; k < blanks; k++) print ""
    blanks = 0; skipped = 0
    line = $0; sub(/\r$/, "", line)
    p = index(line, "=")
    lhs = substr(line, 1, p)
    rhs = substr(line, p + 1)
    gsub(/[ \t]+/, "", rhs)
    n = split(rhs, a, ",")
    out = ""
    for (i = 1; i <= n; i++) {
        if (a[i] != "" && a[i] != bid) {
            out = (out == "" ? a[i] : out "," a[i])
        }
    }
    out = (out == "" ? bid : out "," bid)
    print lhs " " out
    next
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
    print ""
    print bcmt
    print "Bundle.Name." bid " = " bname
    print "Bundle.Activator." bid " = " bact
}
' "$BP_FILE" > "$TMP_BP"

LATE_OK=$(awk -v bid="$BID" '
/^Bundle\.Startup\.Lateload[ \t]*=/ {
    lc++
    p = index($0, "=")
    rhs = substr($0, p + 1); gsub(/[ \t\r]+/, "", rhs)
    n = split(rhs, a, ",")
    hit = 0; total = 0
    for (i = 1; i <= n; i++) {
        if (a[i] != "") total++
        if (a[i] == bid) hit++
    }
    if (hit == 1 && total >= 2) ok = 1
}
END { print (lc == 1 && ok == 1) ? 1 : 0 }
' "$TMP_BP")
NAME_CNT=$(awk -v bid="$BID" -v bname="$BNAME" '$0 == ("Bundle.Name." bid " = " bname) {c++} END {print c+0}' "$TMP_BP")
ACT_CNT=$(awk -v bid="$BID" -v bact="$BACT" '$0 == ("Bundle.Activator." bid " = " bact) {c++} END {print c+0}' "$TMP_BP")
NEW_BP_CNT=$(awk '/^Bundle\./ {c++} END {print c+0}' "$TMP_BP")
WANT_BP_CNT=$((OTHER_BP_CNT + 2))

if [ "$LATE_OK" != "1" ] || [ "$NAME_CNT" != "1" ] || [ "$ACT_CNT" != "1" ] || [ "$NEW_BP_CNT" != "$WANT_BP_CNT" ]; then
    echo "ABORT: bundles.properties verification FAILED (late=$LATE_OK name=$NAME_CNT act=$ACT_CNT cnt=$NEW_BP_CNT/$WANT_BP_CNT)"
    rm -f "$TMP_SI" "$TMP_BP"
    exit 1
fi
echo "[VERIFY OK] bundles.properties slot $BID validated (total Bundle.* lines=$NEW_BP_CNT)"

# ----------------------------------------------------------------
# Step 4: Gracefully stop any running v1.0..v1.6 supervisor & daemon
#         (avoids ETXTBSY or stale watchdog race during upgrade)
# ----------------------------------------------------------------
STOPPED_ANY=0
if [ "$SKIP_STOP" != "1" ]; then
if [ -f "$TMP_ROOT/iccoa_root_sup.pid" ]; then
    SPID=$(read_pid_file "$TMP_ROOT/iccoa_root_sup.pid")
    if [ -n "$SPID" ] && [ "$SPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$SPID" ]; then
        echo "[STOP] Gracefully stopping existing root supervisor (pid=$SPID)"
        kill -TERM "$SPID" 2>/dev/null
        STOPPED_ANY=1
    fi
fi
if [ -f "$TMP_ROOT/iccoa_daemon.pid" ]; then
    DPID=$(read_pid_file "$TMP_ROOT/iccoa_daemon.pid")
    if [ -n "$DPID" ] && [ "$DPID" -gt 1 ] 2>/dev/null && [ -d "/proc/$DPID" ]; then
        echo "[STOP] Gracefully stopping existing touareg_iccoacd (pid=$DPID)"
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
rm -f "$TMP_ROOT/iccoa_root_sup.pid" "$TMP_ROOT/iccoa_daemon.pid"
fi

# ----------------------------------------------------------------
# Step 5: Brief NOR Flash write to /mnt/system (skip if already identical)
# ----------------------------------------------------------------
SI_UNCHANGED=0
if command -v cmp >/dev/null 2>&1 && cmp -s "$TMP_SI" "$SI_JSON"; then
    SI_UNCHANGED=1
fi

if [ "$SI_UNCHANGED" = "1" ]; then
    rm -f "$TMP_SI"
    echo "[UNCHANGED] $SI_JSON already contains all 16 ICCOA + RTL8761B rules ($SYS_ROOT untouched)"
else
    if [ "$SKIP_MOUNT" != "1" ]; then
        mount -uw "$SYS_ROOT" || {
            rm -f "$TMP_SI" "$TMP_BP"
            echo "ABORT: mount -uw $SYS_ROOT failed"
            exit 1
        }
    fi
    cp "$TMP_SI" "$SI_JSON.new" && chmod 644 "$SI_JSON.new" && mv -f "$SI_JSON.new" "$SI_JSON"
    SI_RC=$?
    if [ "$SKIP_MOUNT" != "1" ]; then
        sync
        mount -ur "$SYS_ROOT" 2>/dev/null
    fi
    rm -f "$TMP_SI"

    if [ "$SI_RC" -ne 0 ] || [ "$(get_size "$SI_JSON")" != "$NEW_SI_SIZE" ]; then
        echo "ABORT: failed writing $SI_JSON (original backup preserved at $SI_ORIG)"
        rm -f "$TMP_BP"
        exit 1
    fi
    echo "[INSTALLED] $SI_JSON ($NEW_SI_SIZE B, $SYS_ROOT remounted RO)"
fi

# ----------------------------------------------------------------
# Step 6: Write binary, JAR, helper scripts & bundles.properties to /mnt/app
# ----------------------------------------------------------------
if [ "$SKIP_MOUNT" != "1" ]; then
    mount -uw "$APP_ROOT" || {
        rm -f "$TMP_BP"
        echo "ABORT: mount -uw $APP_ROOT failed"
        exit 1
    }
fi
mkdir -p "$APP_DIR" "$JARS_DIR"

cp "$JAR_SRC" "$JARS_DIR/$JAR_NAME.new" && chmod 644 "$JARS_DIR/$JAR_NAME.new" && mv -f "$JARS_DIR/$JAR_NAME.new" "$JARS_DIR/$JAR_NAME"
if [ "$(get_size "$JARS_DIR/$JAR_NAME")" != "$JAR_SIZE" ]; then
    rm -f "$TMP_BP"
    if [ "$SKIP_MOUNT" != "1" ]; then
        sync
        mount -ur "$APP_ROOT" 2>/dev/null
    fi
    echo "ABORT: installed $JAR_NAME size mismatch"
    exit 1
fi
echo "[INSTALLED] $JARS_DIR/$JAR_NAME ($JAR_SIZE B)"

if [ -n "$BIN_SRC" ]; then
    rm -f "$APP_DIR/$BIN_NAME.new" 2>/dev/null
    cp "$BIN_SRC" "$APP_DIR/$BIN_NAME.new" && chmod 755 "$APP_DIR/$BIN_NAME.new"
    if [ $? -ne 0 ] || [ "$(get_size "$APP_DIR/$BIN_NAME.new")" != "$BIN_SIZE" ]; then
        rm -f "$APP_DIR/$BIN_NAME.new" "$TMP_BP"
        if [ "$SKIP_MOUNT" != "1" ]; then
            sync
            mount -ur "$APP_ROOT" 2>/dev/null
        fi
        echo "ABORT: staged $BIN_NAME copy/size mismatch"
        exit 1
    fi
    # Guard against QNX ETXTBSY: try atomic rename first, then unlink busy target and rename
    if ! mv -f "$APP_DIR/$BIN_NAME.new" "$APP_DIR/$BIN_NAME" 2>/dev/null; then
        rm -f "$APP_DIR/$BIN_NAME" 2>/dev/null
        mv -f "$APP_DIR/$BIN_NAME.new" "$APP_DIR/$BIN_NAME"
    fi
    if [ "$(get_size "$APP_DIR/$BIN_NAME")" != "$BIN_SIZE" ]; then
        rm -f "$APP_DIR/$BIN_NAME.new" "$TMP_BP"
        if [ "$SKIP_MOUNT" != "1" ]; then
            sync
            mount -ur "$APP_ROOT" 2>/dev/null
        fi
        echo "ABORT: installed $BIN_NAME size mismatch"
        exit 1
    fi
    echo "[INSTALLED] $APP_DIR/$BIN_NAME ($BIN_SIZE B)"
fi

for helper in uninstall_iccoa.sh status_iccoa.sh; do
    if [ -f "$SRC/$helper" ]; then
        cp "$SRC/$helper" "$APP_DIR/$helper.new" && chmod 755 "$APP_DIR/$helper.new" && mv -f "$APP_DIR/$helper.new" "$APP_DIR/$helper"
        echo "[INSTALLED] $APP_DIR/$helper"
    fi
done

if [ -f "$SRC/cluster_map.conf" ]; then
    if [ ! -f "$APP_DIR/cluster_map.conf" ]; then
        cp "$SRC/cluster_map.conf" "$APP_DIR/cluster_map.conf.new" && chmod 644 "$APP_DIR/cluster_map.conf.new" && mv -f "$APP_DIR/cluster_map.conf.new" "$APP_DIR/cluster_map.conf"
        echo "[INSTALLED] $APP_DIR/cluster_map.conf (default)"
    else
        echo "[PRESERVED] $APP_DIR/cluster_map.conf (existing user config kept)"
    fi
fi

cp "$TMP_BP" "$BP_FILE.new" && chmod 644 "$BP_FILE.new" && mv -f "$BP_FILE.new" "$BP_FILE"
BP_RC=$?
rm -f "$TMP_BP"
rm -f "$APP_DIR/disable" "$TMP_ROOT/iccoa_stop" "$TMP_ROOT/iccoa_touch_off"

if [ "$SKIP_MOUNT" != "1" ]; then
    sync
    mount -ur "$APP_ROOT" 2>/dev/null
fi

if [ "$BP_RC" -ne 0 ]; then
    echo "ABORT: failed writing $BP_FILE (original backup preserved at $BP_ORIG)"
    exit 1
fi

if [ -n "$BIN_SRC" ] && [ "$SKIP_EXEC" != "1" ] && [ "$SKIP_MOUNT" != "1" ]; then
    VER_OUT=$(LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/eso/lib:/lib:/usr/lib" "$APP_DIR/$BIN_NAME" --version 2>&1)
    VER_RC=$?
    case "$VER_OUT" in
        *"$EXPECTED_VER"*)
            VER_L1=$(echo "$VER_OUT" | awk 'NR==1 {print $0}')
            echo "[VERIFY OK] Installed $BIN_NAME --version matched $EXPECTED_VER ($VER_L1)"
            ;;
        *)
            echo "ABORT: installed $APP_DIR/$BIN_NAME --version check FAILED (rc=$VER_RC expected='*$EXPECTED_VER*' got='${VER_OUT:-empty}')"
            exit 1
            ;;
    esac
fi

# ----------------------------------------------------------------
# Step 7: Install ModKit Root Persist hook (/mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh)
# ----------------------------------------------------------------
MODKIT_STATUS="skipped"
if [ -n "$MODKIT_SRC" ]; then
    if [ -d "$MODKIT_MODS_DIR" ]; then
        mkdir -p "$MODKIT_PERSIST_DIR" 2>/dev/null
        if [ ! -d "$MODKIT_PERSIST_DIR" ] && [ "$SKIP_MOUNT" != "1" ]; then
            mount -uw "$OTA_ROOT" 2>/dev/null
            mkdir -p "$MODKIT_PERSIST_DIR"
        fi
        if [ ! -d "$MODKIT_PERSIST_DIR" ]; then
            echo "ABORT: cannot create ModKit Persist dir $MODKIT_PERSIST_DIR"
            exit 1
        fi
        cp "$MODKIT_SRC" "$MODKIT_PERSIST_DST.new" && chmod 755 "$MODKIT_PERSIST_DST.new" && mv -f "$MODKIT_PERSIST_DST.new" "$MODKIT_PERSIST_DST"
        if [ ! -s "$MODKIT_PERSIST_DST" ] || [ "$(get_size "$MODKIT_PERSIST_DST")" != "$MODKIT_SIZE" ]; then
            echo "ABORT: installed $MODKIT_PERSIST_DST size mismatch or empty"
            exit 1
        fi
        [ "$SKIP_MOUNT" != "1" ] && sync
        MODKIT_STATUS="installed ($MODKIT_PERSIST_DST, $MODKIT_SIZE B)"
        echo "[INSTALLED] $MODKIT_PERSIST_DST ($MODKIT_SIZE B, mode 755)"
    else
        MODKIT_STATUS="not_present ($MODKIT_MODS_DIR missing; Java fallback active)"
        echo "[WARN] $MODKIT_MODS_DIR not found; skipping ModKit root Persist install (Java fallback active)"
    fi
else
    MODKIT_STATUS="missing_src ($MODKIT_NAME not found alongside installer)"
    echo "[WARN] $MODKIT_NAME not found alongside installer; skipping ModKit root Persist install"
fi

echo "================================================================"
echo " INSTALL_OK: Touareg ICCOA CarLink v2.0.10 Dual-Mode READY (OSGi slot $BID)"
echo " - Root Auto  : $MODKIT_STATUS"
echo " - Dual Mode  : Wired USB AOA + Wireless RTL8761B (0x0bda:0x8771) BLE + bcm0 5GHz"
echo " - HiCar Coex : 0x12D1/0x339B strictly ignored (zero-intrusion) + icon_on_mirrorlink bypass + VWHicarBridge untouched"
echo " - Audio/Call : 4-bus parallel mix + stuck-112/ms_ent=0 self-heal + late-BT HFP guard + /audio/force_release"
echo " - Multi-Brand: Samsung/Xiaomi/OPPO/OnePlus/Realme/vivo/New-Honor/Meizu/ZTE/Lenovo + RTL8761B (16 rules)"
echo " - CarPlay    : 0x05AC untouched; wired+wireless (/tmp/cl_status + DSICarplay + ASL 30s retry) yield active"
echo " - Persist dir: $PERSIST_DIR (700 root:root)"
echo " - Backups    : $SI_ORIG & $BP_ORIG"
echo " - Status cmd : sh $APP_DIR/status_iccoa.sh"
echo " - Uninstall  : sh $APP_DIR/uninstall_iccoa.sh"
echo "================================================================"

if [ "$NO_REBOOT" = "0" ]; then
    echo "Rebooting head unit in 3 seconds (pass --no-reboot to skip)..."
    sleep 3
    echo gem-reset > /dev/ooc/system
else
    echo "NOTE: --no-reboot specified. Please reboot head unit (echo gem-reset > /dev/ooc/system)"
    echo "      to activate Touareg ICCOA CarLink v2.0.10 Dual-Mode and ModKit root Persist autostart."
fi
