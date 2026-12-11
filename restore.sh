#!/bin/sh
# Panic button: put the goggles back to stock, whatever state they are in.
# Safe to run at any time, any number of times. Needs no files on the device.
#
#   on the goggles:  sh /tmp/restore.sh
#   from the PC:     ./restore.sh          (via adb)
#
# Shebang is /bin/sh, not /system/bin/sh, so the same file runs on the host and on
# Android (/bin/sh is a symlink there). A device-only shebang makes the PC copy
# fail with "bad interpreter" and the restore silently never happens.
#
# Does: stop the app, leave watch mode, dji.glasses_wm150_service=1, delete /tmp files.
say() { echo "restore: $*"; }

# ---- on the goggles --------------------------------------------------------
if [ -x /system/bin/dji_mb_ctrl ] || [ -f /system/build.prop ]; then
    pkill -x -TERM sdr_analog_live 2>/dev/null || killall sdr_analog_live 2>/dev/null
    sleep 1
    pkill -x -9 sdr_analog_live 2>/dev/null
    /system/bin/dji_mb_ctrl -S test -R diag -g 14 -t 0 -s 9 -c 0x41 -a 0 0a0000 >/dev/null 2>&1
    n=0
    while [ $n -lt 3 ]; do
        setprop dji.glasses_wm150_service 1
        [ "$(getprop dji.glasses_wm150_service)" = "1" ] && break
        n=$((n + 1))
        sleep 1
    done
    rm -f /tmp/sdr_analog_live /tmp/run_analog.sh /tmp/sdr_analog.log \
          /tmp/sdr_analog.hb /tmp/sdr_analog.lock
    say "dji.glasses_wm150_service=$(getprop dji.glasses_wm150_service) (1 = DJI interface restored)"
    say "device files removed"
    exit 0
fi

# ---- from the PC -----------------------------------------------------------
ADB=${ADB:-}
if [ -z "$ADB" ]; then
    for c in "$(command -v adb 2>/dev/null)" ./platform-tools/adb \
             /f/toolchains/platform-tools/adb.exe "$HOME/toolchains/platform-tools/adb.exe"; do
        [ -n "$c" ] && [ -x "$c" ] && { ADB=$c; break; }
    done
fi
[ -n "$ADB" ] || { say "adb not found (set ADB=)"; exit 1; }
"$ADB" get-state 2>/dev/null | grep -q device || { say "no device attached"; exit 1; }

# One line, semicolon-separated: a multi-line `adb shell "..."` argument does not survive
# quoting, and `adb shell sh -` waits forever on Windows because stdin stays open.
# `pkill -f` must NOT be used here: the pattern matches the adb shell that is running this
# very command, so the restore would kill itself before restoring anything. -x matches the
# process name only.
CMD='pkill -x -TERM sdr_analog_live 2>/dev/null || killall sdr_analog_live 2>/dev/null; sleep 1; '
CMD="$CMD"'pkill -x -9 sdr_analog_live 2>/dev/null; '
CMD="$CMD"'/system/bin/dji_mb_ctrl -S test -R diag -g 14 -t 0 -s 9 -c 0x41 -a 0 0a0000 >/dev/null 2>&1; '
CMD="$CMD"'n=0; while [ $n -lt 3 ]; do setprop dji.glasses_wm150_service 1; '
CMD="$CMD"'[ "$(getprop dji.glasses_wm150_service)" = "1" ] && break; n=$((n+1)); sleep 1; done; '
CMD="$CMD"'rm -f /tmp/sdr_analog_live /tmp/run_analog.sh /tmp/sdr_analog.log /tmp/sdr_analog.hb /tmp/sdr_analog.lock; '
CMD="$CMD"'echo "restore: dji.glasses_wm150_service=$(getprop dji.glasses_wm150_service) (1 = DJI interface restored)"; '
CMD="$CMD"'ls /tmp/sdr_analog* 2>/dev/null || echo "restore: device files removed"'
"$ADB" shell "$CMD" < /dev/null 2>&1 | tr -d '\r'
