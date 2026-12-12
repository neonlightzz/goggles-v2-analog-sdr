#!/system/bin/sh
# Safe launcher for sdr_analog_live. RAM only, always restores.
#
#   /tmp/run_analog.sh              fast mode, passive watch mode (-F -W)
#   /tmp/run_analog.sh -c 3 -t 120  your own flags
#   /tmp/run_analog.sh -F -shadow -yuv -nosync -ntsc -c 8
#                                   DMA-shadow ring: ~57us/line less copy (10 MHz scan)
#
# Guarantees, in this order:
#   1. preflight: nothing is paused unless every prerequisite is present;
#   2. single instance: a stale or live lock is detected before touching the radio;
#   3. watchdog: if the app dies, hangs, or the shell is killed, the radio leaves
#      watch mode and dji.glasses_wm150_service goes back to 1;
#   4. cleanup is idempotent and verified with getprop, and deletes its own files.
#
# Env: LOG KEEP=1 (keep log+script) MAXSEC=<s> (hard runtime cap) STALL=<s> (hang
#      timeout, 0 disables) BIN=path
BIN=${BIN:-/tmp/sdr_analog_live}
LOG=${LOG:-/tmp/sdr_analog.log}
HB=${HB:-/tmp/sdr_analog.hb}
LOCK=${LOCK:-/tmp/sdr_analog.lock}
KEEP=${KEEP:-0}
MAXSEC=${MAXSEC:-0}
STALL=${STALL:-20}
WATCH=0
RESTORED=0

say() { echo "run_analog: $*" >&2; }

for a in "$@"; do [ "$a" = "-W" ] && WATCH=1; done
[ $# -eq 0 ] && { set -- -F -W; WATCH=1; }

# ---- restore: radio out of watch mode, DJI interface back -------------------
restore_dji() {
    [ "$RESTORED" = 1 ] && return 0
    RESTORED=1
    if [ "$WATCH" = 1 ]; then
        /system/bin/dji_mb_ctrl -S test -R diag -g 14 -t 0 -s 9 -c 0x41 -a 0 0a0000 >/dev/null 2>&1
    fi
    n=0
    while [ $n -lt 3 ]; do
        setprop dji.glasses_wm150_service 1
        [ "$(getprop dji.glasses_wm150_service)" = "1" ] && break
        n=$((n + 1))
        sleep 1
    done
    say "restored: dji.glasses_wm150_service=$(getprop dji.glasses_wm150_service)"
}

cleanup() {
    trap - EXIT INT TERM HUP
    restore_dji
    if [ "$KEEP" = 1 ]; then
        say "kept log at $LOG"
    else
        rm -f "$BIN" "$LOG" "$HB" /tmp/run_analog.sh
    fi
    rm -f "$LOCK"
}

# ---- preflight: fail closed, before the DJI UI is paused --------------------
[ -x "$BIN" ] || { say "$BIN not executable"; exit 1; }
[ -x /system/bin/dji_mb_ctrl ] || { say "dji_mb_ctrl missing"; exit 1; }
[ -r /dev/mem ] || { say "/dev/mem not readable (need root)"; exit 1; }
command -v setprop >/dev/null 2>&1 || { say "setprop missing"; exit 1; }

if [ -f "$LOCK" ]; then
    old=$(cat "$LOCK" 2>/dev/null)
    case "$old" in '' | *[!0-9]*) old=0 ;; esac
    if [ "$old" -gt 0 ] && kill -0 "$old" 2>/dev/null; then
        say "already running (pid $old); run restore.sh first"
        exit 1
    fi
    rm -f "$LOCK"
fi

echo $$ >"$LOCK"
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

# ---- start the app, then a watchdog that outlives this shell ----------------
[ -f "$LOG" ] && : >"$LOG"
setprop dji.glasses_wm150_service 0
sleep 2

"$BIN" "$@" >>"$LOG" 2>&1 &
APP=$!
echo "$APP" >"$LOCK"

(
    trap '' HUP INT TERM
    n=0
    while kill -0 "$APP" 2>/dev/null; do
        sleep 1
        n=$((n + 1))
        if [ "$STALL" -gt 0 ] && [ -f "$HB" ]; then
            t=$(cat "$HB" 2>/dev/null)
            now=$(date +%s)
            case "$t" in '' | *[!0-9]*) t=$now ;; esac
            if [ $((now - t)) -gt "$STALL" ]; then
                say "watchdog: no heartbeat for $((now - t))s, killing $APP"
                kill -9 "$APP" 2>/dev/null
                break
            fi
        fi
        if [ "$MAXSEC" -gt 0 ] && [ "$n" -ge "$MAXSEC" ]; then
            say "watchdog: $MAXSEC s limit reached, stopping $APP"
            kill -TERM "$APP" 2>/dev/null
            sleep 3
            kill -9 "$APP" 2>/dev/null
            break
        fi
    done
    # The app is gone. Restore even if this shell was killed and never runs its trap.
    restore_dji
) &

wait "$APP"
RC=$?
say "app exited with rc=$RC"
if [ "$RC" -ne 0 ] && [ "$RC" -ne 143 ] && [ "$RC" -ne 130 ]; then
    tail -n 8 "$LOG" 2>/dev/null | sed 's/^/  | /'
fi
exit "$RC"
