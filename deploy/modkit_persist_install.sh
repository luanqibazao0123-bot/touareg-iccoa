#!/bin/ksh
# Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) ModKit Root Persist Autostart & Watchdog v1.9.3
# Installed to: /mnt/ota/modkit/Mods/VW_ICCOA_CarLink/Persist/install.sh
# Executed at boot by /mnt/ota/modkit/modkit_persist.sh via: ksh "$dir/Persist/install.sh" (as root).
#
# Strict QNX 6.6 / P2878 safety rules:
#   1. Pure POSIX QNX ksh + awk only (zero curl/nc/tr/dirname/sed -i/mktemp/bashisms).
#   2. Pure Unix LF line endings; zero /tmp subdirectories; zero mv/ln inside /tmp.
#   3. Non-blocking handoff: spawns detached background subshell and returns 0 immediately
#      so VW_WiFi_Dev / VW_HUD_* / DiagWireless are NEVER blocked.
#   4. Runs touareg_iccoacd as root for /dev/io-usb/io-usb (660 root:usb) access,
#      keeps /mnt/persist_new/vw_iccoa at 700 root:root, and sets 644 on /tmp/iccoa_*.pid/log.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:$PATH

LAUNCH_LOG="/tmp/iccoa_persist_launch.log"
MAX_LOG_BYTES=65536

get_file_size() {
    [ -f "$1" ] || { echo 0; return; }
    SZ=$(wc -c < "$1" 2>/dev/null | awk 'NR==1 {print $1+0}')
    if [ -n "$SZ" ]; then
        echo "$SZ"
    else
        ls -l "$1" 2>/dev/null | awk 'NR==1 {print $5+0}'
    fi
}

truncate_log_if_large() {
    if [ -f "$1" ]; then
        CUR_SZ=$(get_file_size "$1")
        if [ -n "$CUR_SZ" ] && [ "$CUR_SZ" -ge "$MAX_LOG_BYTES" ] 2>/dev/null; then
            : > "$1" 2>/dev/null
            chmod 644 "$1" 2>/dev/null
        fi
    fi
}

log_launch() {
    truncate_log_if_large "$LAUNCH_LOG"
    NOW_STR=$(date "+%Y-%m-%d %H:%M:%S" 2>/dev/null || echo "boot")
    echo "[iccoa_persist v1.9.3 $NOW_STR pid=$$] $1" >> "$LAUNCH_LOG" 2>/dev/null
    chmod 644 "$LAUNCH_LOG" 2>/dev/null
}

if [ "$1" != "--daemon" ]; then
    case "$0" in
        /*)  SELF_PATH="$0" ;;
        */*) SELF_PATH="$(cd "${0%/*}" 2>/dev/null && pwd)/${0##*/}" ;;
        *)   SELF_PATH="$(pwd)/$0" ;;
    esac
    SH_BIN="/bin/ksh"
    [ -x "$SH_BIN" ] || SH_BIN="/bin/sh"
    log_launch "persist entry (uid=$(id -u 2>/dev/null || echo unknown) self=$SELF_PATH) -> spawning --daemon"
    (
        trap "" HUP
        exec "$SH_BIN" "$SELF_PATH" --daemon
    ) </dev/null >/dev/null 2>&1 &
    exit 0
fi

# ============================================================================
# Detached Root Supervisor Loop (--daemon)
# ============================================================================
trap "" HUP
umask 022

APP_DIR="/mnt/app/eso/bin/apps/touareg_iccoa"
DAEMON_BIN="$APP_DIR/touareg_iccoacd"
DISABLE_FILE="$APP_DIR/disable"
PERSIST_ROOT="/mnt/persist_new"
PERSIST_DIR="/mnt/persist_new/vw_iccoa"
USB_DEV="/dev/io-usb/io-usb"

SUP_PID_FILE="/tmp/iccoa_root_sup.pid"
DAEMON_PID_FILE="/tmp/iccoa_daemon.pid"
STOP_FLAG="/tmp/iccoa_stop"
DEBUG_LOG="/tmp/iccoa_debug.log"
SUP_LOG="/tmp/iccoa_root_sup.log"

export LD_LIBRARY_PATH="/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/graphics:/mnt/app/armle/lib/dll:/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/root/lib-target:/lib:/usr/lib"

POLL_SEC=5
MAX_RESTARTS=5
WINDOW_SEC=300
STABLE_SEC=60

read_pid_file() {
    [ -f "$1" ] || return 1
    awk 'NR==1 {gsub(/[^0-9]/, "", $0); print $0}' "$1" 2>/dev/null
}

pid_alive() {
    [ -n "$1" ] || return 1
    case "$1" in
        *[!0-9]*) return 1 ;;
    esac
    [ "$1" -gt 1 ] 2>/dev/null || return 1
    [ -d "/proc/$1" ] && return 0
    kill -0 "$1" 2>/dev/null && return 0
    return 1
}

log_sup() {
    truncate_log_if_large "$SUP_LOG"
    echo "[iccoa_root_sup pid=$$ t=${ELAPSED_SEC:-0}s] $1" >> "$SUP_LOG" 2>/dev/null
    chmod 644 "$SUP_LOG" 2>/dev/null
}

compute_cooldown() {
    CC="$1"
    if [ "$CC" -le 1 ] 2>/dev/null; then
        echo 5
        return
    fi
    CD=5
    I=1
    while [ "$I" -lt "$CC" ] && [ "$CD" -lt 60 ]; do
        CD=$((CD * 2))
        I=$((I + 1))
    done
    [ "$CD" -gt 60 ] && CD=60
    echo "$CD"
}

# USB log export: an empty top-level "iccoa_logs" folder on a FAT32 stick is
# the trigger marker. On plug-in (and every 30s while present) copy the
# runtime logs into it so owners can self-export and attach them to an Issue.
# Never copies /mnt/persist_new (pairing keys / vehicle data).
LAST_USB_EXPORT_DIR=""
LAST_USB_EXPORT_AT=-999
export_usb_logs_if_requested() {
    FOUND_DIR=""
    FOUND_MNT=""
    for MNT in /fs/usb0_0 /fs/usb1_0 /fs/sda0 /fs/sdb0 /media/usb0 /media/usb1 /media/sd0 /media/sd1; do
        if [ -d "$MNT/iccoa_logs" ]; then
            FOUND_MNT="$MNT"
            FOUND_DIR="$MNT/iccoa_logs"
            break
        fi
    done

    if [ -z "$FOUND_DIR" ]; then
        LAST_USB_EXPORT_DIR=""
        return
    fi

    if [ "$FOUND_DIR" = "$LAST_USB_EXPORT_DIR" ] && [ $((ELAPSED_SEC - LAST_USB_EXPORT_AT)) -lt 30 ]; then
        return
    fi

    mount -uw "$FOUND_MNT" 2>/dev/null
    if ! ( : > "$FOUND_DIR/.iccoa_write_chk" ) 2>/dev/null; then
        log_sup "usb log export skipped: $FOUND_DIR not writable"
        LAST_USB_EXPORT_DIR="$FOUND_DIR"
        LAST_USB_EXPORT_AT="$ELAPSED_SEC"
        return
    fi
    rm -f "$FOUND_DIR/.iccoa_write_chk" 2>/dev/null

    for LF in \
        /tmp/iccoa_debug.log \
        /tmp/iccoa_root_sup.log \
        /tmp/iccoa_persist_launch.log \
        /tmp/iccoa_daemon.pid \
        /tmp/iccoa_root_sup.pid; do
        if [ -f "$LF" ]; then
            cp -f "$LF" "$FOUND_DIR/${LF##*/}" 2>/dev/null
        fi
    done

    [ -f /mnt/ota/modkit/Logs/_ModKit_Persist.log ] && cp -f /mnt/ota/modkit/Logs/_ModKit_Persist.log "$FOUND_DIR/modkit_persist.log" 2>/dev/null
    [ -f /mnt/ota/modkit/Logs/VW_ICCOA_CarLink.log ] && cp -f /mnt/ota/modkit/Logs/VW_ICCOA_CarLink.log "$FOUND_DIR/modkit_iccoa_persist.log" 2>/dev/null

    if [ -f "$APP_DIR/status_iccoa.sh" ]; then
        sh "$APP_DIR/status_iccoa.sh" > "$FOUND_DIR/status_iccoa.txt" 2>&1
    fi

    {
        echo "=== Touareg ICCOA Live USB Snapshot (t=${ELAPSED_SEC}s) ==="
        date 2>/dev/null || true
        echo "--- /tmp/iccoa_* ---"
        ls -la /tmp/iccoa_* 2>&1 || true
    } > "$FOUND_DIR/snapshot.txt" 2>/dev/null

    LAST_USB_EXPORT_DIR="$FOUND_DIR"
    LAST_USB_EXPORT_AT="$ELAPSED_SEC"
    log_sup "usb log export -> $FOUND_DIR"
}

cleanup_sup() {
    CUR_SUP=$(read_pid_file "$SUP_PID_FILE")
    if [ "$CUR_SUP" = "$$" ]; then
        rm -f "$SUP_PID_FILE" 2>/dev/null
    fi
    log_sup "exiting on signal"
    exit 0
}

# Single-instance guard: exit quietly if another root supervisor is already alive
if [ -f "$SUP_PID_FILE" ]; then
    OLD_SUP=$(read_pid_file "$SUP_PID_FILE")
    if [ -n "$OLD_SUP" ] && [ "$OLD_SUP" != "$$" ] && pid_alive "$OLD_SUP"; then
        exit 0
    fi
fi

echo "$$" > "$SUP_PID_FILE"
chmod 644 "$SUP_PID_FILE" 2>/dev/null
trap 'cleanup_sup' TERM INT

truncate_log_if_large "$LAUNCH_LOG"
truncate_log_if_large "$SUP_LOG"

ELAPSED_SEC=0
log_launch "supervisor --daemon active (uid=$(id -u 2>/dev/null || echo unknown) sup_log=$SUP_LOG)"
log_sup "started v1.9.3 (uid=$(id -u 2>/dev/null || echo unknown) bin=$DAEMON_BIN)"

# Step 1: Wait up to 60s for /dev/io-usb/io-usb
W_USB=0
while [ "$W_USB" -lt 60 ]; do
    [ -e "$USB_DEV" ] && break
    [ -f "$DISABLE_FILE" ] && break
    [ -f "$STOP_FLAG" ] && break
    sleep 1
    W_USB=$((W_USB + 1))
    ELAPSED_SEC=$((ELAPSED_SEC + 1))
done
if [ -e "$USB_DEV" ]; then
    log_sup "USB ready: $USB_DEV (waited ${W_USB}s)"
else
    log_sup "WARN: $USB_DEV not ready after ${W_USB}s"
fi

# Step 2: Wait up to 60s for /mnt/persist_new writable and ensure vw_iccoa (700)
W_PER=0
PER_OK=0
while [ "$W_PER" -lt 60 ]; do
    [ -f "$DISABLE_FILE" ] && break
    [ -f "$STOP_FLAG" ] && break
    if [ -d "$PERSIST_ROOT" ]; then
        mkdir -p "$PERSIST_DIR" 2>/dev/null
        if [ -d "$PERSIST_DIR" ] && ( : > "$PERSIST_DIR/.iccoa_rw_chk" ) 2>/dev/null; then
            rm -f "$PERSIST_DIR/.iccoa_rw_chk" 2>/dev/null
            chmod 700 "$PERSIST_DIR" 2>/dev/null
            PER_OK=1
            break
        fi
    fi
    sleep 1
    W_PER=$((W_PER + 1))
    ELAPSED_SEC=$((ELAPSED_SEC + 1))
done
if [ "$PER_OK" = "1" ]; then
    log_sup "Persist ready: $PERSIST_DIR (700, waited ${W_PER}s)"
else
    log_sup "WARN: $PERSIST_DIR not writable after ${W_PER}s"
fi

# Step 3: 5s watchdog loop with crash backoff (5s->60s) & rate limit (5 / 300s)
LAUNCH_TS=""
TOTAL_LAUNCHES=0
CONSEC_CRASHES=0
LAST_LAUNCH_AT=-1
NEXT_LAUNCH_AT=0
SEEN_UP_AT=-1
STOP_SENT=0
DIS_LOGGED=0
MISS_LOGGED=0
RATE_LOGGED=0

while true; do
    # Verify we are still the active single-instance supervisor
    CUR_SUP=$(read_pid_file "$SUP_PID_FILE")
    if [ -n "$CUR_SUP" ] && [ "$CUR_SUP" != "$$" ] && pid_alive "$CUR_SUP"; then
        log_sup "superseded by newer supervisor pid=$CUR_SUP -> exiting"
        exit 0
    fi
    if [ "$CUR_SUP" != "$$" ]; then
        echo "$$" > "$SUP_PID_FILE"
        chmod 644 "$SUP_PID_FILE" 2>/dev/null
    fi

    # Keep RAMFS logs bounded (<=64KB) & world-readable for non-root Java bridge & diagnostics
    truncate_log_if_large "$LAUNCH_LOG"
    truncate_log_if_large "$SUP_LOG"
    [ -f "$DAEMON_PID_FILE" ] && chmod 644 "$DAEMON_PID_FILE" 2>/dev/null
    [ -f "$DEBUG_LOG" ] && chmod 644 "$DEBUG_LOG" 2>/dev/null
    [ -f /tmp/cluster_source.state ] && chmod 666 /tmp/cluster_source.state 2>/dev/null

    # USB log export (works in standby too; reproduce first, then insert stick)
    export_usb_logs_if_requested

    # 3a. Permanent disable kill-switch
    if [ -f "$DISABLE_FILE" ]; then
        if [ "$DIS_LOGGED" = "0" ]; then
            DIS_LOGGED=1
            log_sup "disabled via $DISABLE_FILE"
        fi
        SEEN_UP_AT=-1
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi
    DIS_LOGGED=0

    DPID=$(read_pid_file "$DAEMON_PID_FILE")
    ALIVE=0
    if [ -n "$DPID" ] && pid_alive "$DPID"; then
        ALIVE=1
    fi

    # 3b. Graceful stop via /tmp/iccoa_stop
    if [ -f "$STOP_FLAG" ]; then
        SEEN_UP_AT=-1
        CONSEC_CRASHES=0
        NEXT_LAUNCH_AT=0
        LAST_LAUNCH_AT=-1
        if [ "$ALIVE" = "1" ] && [ "$STOP_SENT" = "0" ]; then
            STOP_SENT=1
            kill -TERM "$DPID" 2>/dev/null
            log_sup "$STOP_FLAG present -> sent SIGTERM to touareg_iccoacd (pid=$DPID)"
        elif [ "$STOP_SENT" = "0" ]; then
            STOP_SENT=1
            log_sup "$STOP_FLAG present -> paused"
        fi
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi
    STOP_SENT=0

    # 3c. Daemon already alive: monitor stability and reset backoff after 60s
    if [ "$ALIVE" = "1" ]; then
        if [ "$SEEN_UP_AT" -lt 0 ]; then
            SEEN_UP_AT="$ELAPSED_SEC"
        elif [ $((ELAPSED_SEC - SEEN_UP_AT)) -ge "$STABLE_SEC" ] && [ "$CONSEC_CRASHES" -gt 0 ]; then
            CONSEC_CRASHES=0
            RATE_LOGGED=0
            log_sup "daemon stable >=${STABLE_SEC}s (pid=$DPID) -> crash backoff reset"
        fi
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi

    # 3d. Daemon not running: compute crash backoff if previously running or launched
    if [ "$SEEN_UP_AT" -ge 0 ]; then
        LIVED=$((ELAPSED_SEC - SEEN_UP_AT))
        SEEN_UP_AT=-1
        if [ "$LIVED" -lt "$STABLE_SEC" ]; then
            CONSEC_CRASHES=$((CONSEC_CRASHES + 1))
            CD=$(compute_cooldown "$CONSEC_CRASHES")
            NEXT_LAUNCH_AT=$((ELAPSED_SEC + CD))
            log_sup "daemon exited after ${LIVED}s (crash#$CONSEC_CRASHES) -> cooldown ${CD}s"
        else
            CONSEC_CRASHES=0
            NEXT_LAUNCH_AT=$((ELAPSED_SEC + 5))
        fi
    elif [ "$LAST_LAUNCH_AT" -ge 0 ] && [ "$NEXT_LAUNCH_AT" -le "$LAST_LAUNCH_AT" ]; then
        CONSEC_CRASHES=$((CONSEC_CRASHES + 1))
        CD=$(compute_cooldown "$CONSEC_CRASHES")
        NEXT_LAUNCH_AT=$((ELAPSED_SEC + CD))
        log_sup "daemon failed to stay up (crash#$CONSEC_CRASHES) -> cooldown ${CD}s"
    fi

    # 3e. Verify daemon binary exists
    if [ ! -f "$DAEMON_BIN" ]; then
        if [ "$MISS_LOGGED" = "0" ]; then
            MISS_LOGGED=1
            log_sup "binary missing: $DAEMON_BIN"
        fi
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi
    MISS_LOGGED=0

    # 3f. Enforce cooldown backoff
    if [ "$ELAPSED_SEC" -lt "$NEXT_LAUNCH_AT" ]; then
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi

    # 3g. Enforce sliding-window rate limit (max 5 launches per 300s)
    NEW_TS=""
    WIN_CNT=0
    for TS in $LAUNCH_TS; do
        if [ $((ELAPSED_SEC - TS)) -lt "$WINDOW_SEC" ]; then
            NEW_TS="$NEW_TS $TS"
            WIN_CNT=$((WIN_CNT + 1))
        fi
    done
    LAUNCH_TS="$NEW_TS"

    if [ "$WIN_CNT" -ge "$MAX_RESTARTS" ]; then
        if [ "$RATE_LOGGED" = "0" ]; then
            RATE_LOGGED=1
            log_sup "crash rate limit reached (${MAX_RESTARTS}/${WINDOW_SEC}s) -> pausing restart"
        fi
        sleep "$POLL_SEC"
        ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
        continue
    fi
    RATE_LOGGED=0

    # 3h. Ensure persist dir & readable debug log, then double-fork launch (zero zombies)
    if [ -d "$PERSIST_ROOT" ] && [ ! -d "$PERSIST_DIR" ]; then
        mkdir -p "$PERSIST_DIR" 2>/dev/null
        chmod 700 "$PERSIST_DIR" 2>/dev/null
    fi
    truncate_log_if_large "$LAUNCH_LOG"
    truncate_log_if_large "$SUP_LOG"
    [ -f "$DEBUG_LOG" ] || : > "$DEBUG_LOG" 2>/dev/null
    chmod 644 "$DEBUG_LOG" 2>/dev/null

    LAUNCH_TS="$LAUNCH_TS $ELAPSED_SEC"
    LAST_LAUNCH_AT="$ELAPSED_SEC"
    TOTAL_LAUNCHES=$((TOTAL_LAUNCHES + 1))

    (
        "$DAEMON_BIN" </dev/null >/dev/null 2>&1 &
        echo "$!" > "$DAEMON_PID_FILE"
        chmod 644 "$DAEMON_PID_FILE" 2>/dev/null
    )
    NEW_PID=$(read_pid_file "$DAEMON_PID_FILE")
    log_launch "launched #$TOTAL_LAUNCHES $DAEMON_BIN (pid=${NEW_PID:-unknown})"
    log_sup "launched #$TOTAL_LAUNCHES $DAEMON_BIN as root (pid=${NEW_PID:-unknown})"

    sleep "$POLL_SEC"
    ELAPSED_SEC=$((ELAPSED_SEC + POLL_SEC))
done
