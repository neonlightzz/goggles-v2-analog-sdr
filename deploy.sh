#!/usr/bin/env bash
# Host-side workflow. Builds, pushes, runs, and always leaves the goggles restored.
#
#   ./deploy.sh                 build + push + run (-F -W, stops on Back)
#   ./deploy.sh -c 3 -t 60      same, with your own app flags
#   ./deploy.sh --bench         screen-write benchmark (no radio, safe)
#   ./deploy.sh --run -F -W     push an existing build and run it
#   ./deploy.sh --log           show the on-device log
#   ./deploy.sh --stop          SIGTERM the app: the launcher restores everything
#   ./deploy.sh --restore       panic restore (radio + DJI interface + cleanup)
#   ./deploy.sh --shell         adb shell
#
# Env: ADB=path/to/adb  KEEP=1 (keep log on device)  MAXSEC=<s>
set -u

cd "$(dirname "$0")"

find_adb() {
    for c in "${ADB:-}" "$(command -v adb 2>/dev/null || true)" \
             /f/toolchains/platform-tools/adb.exe "$HOME/toolchains/platform-tools/adb.exe" \
             "$LOCALAPPDATA/Android/Sdk/platform-tools/adb.exe" \
             "${ANDROID_SDK_ROOT:-}/platform-tools/adb.exe" "$HOME/Android/Sdk/platform-tools/adb"; do
        [ -n "$c" ] && [ -x "$c" ] && { echo "$c"; return 0; }
    done
    return 1
}
ADB=$(find_adb) || { echo "deploy: adb not found (set ADB= or install platform-tools)" >&2; exit 1; }

need_device() {
    if ! "$ADB" get-state 2>/dev/null | grep -q device; then
        echo "deploy: no device. Connect the goggles and authorize adb." >&2
        "$ADB" devices >&2
        exit 1
    fi
}

rec() { "$ADB" shell "$@" 2>&1 | tr -d '\r'; }

rstatus() {
    local v
    v=$(rec 'getprop dji.glasses_wm150_service')
    echo "dji.glasses_wm150_service=$v $([ "$v" = 1 ] && echo '(DJI interface up)' || echo '(WARNING: still paused)')"
}

push_all() {
    "$ADB" push -q sdr_analog_live /tmp/sdr_analog_live || return 1
    "$ADB" push -q run_analog.sh /tmp/run_analog.sh || return 1
    # adb push does not preserve the mode; without this the launcher refuses to start.
    "$ADB" shell "chmod 755 /tmp/sdr_analog_live /tmp/run_analog.sh" || return 1
    local h
    h=$(sha256sum sdr_analog_live | cut -c1-16)
    echo "pushed: $(rec 'wc -c </tmp/sdr_analog_live' | tr -d ' ') bytes, local sha256:${h}..."
}

need_device

case "${1:-}" in
    --bench)
        push_all || exit 1
        echo "running blitbench (display only)..."
        rec 'MAXSEC=180 KEEP=1 /tmp/run_analog.sh -blitbench'
        rec 'cat /tmp/sdr_analog.log'
        rstatus
        ;;
    --log)
        rec 'cat /tmp/sdr_analog.log'
        ;;
    --stop)
        rec 'pkill -TERM -f sdr_analog_live || killall sdr_analog_live'
        sleep 2
        rec 'sh -c "setprop dji.glasses_wm150_service 1"'
        rstatus
        ;;
    --restore)
        ./restore.sh
        ;;
    --shell)
        exec "$ADB" shell
        ;;
    --run)
        shift
        push_all || exit 1
        echo "starting: /tmp/run_analog.sh $*"
        rec "MAXSEC=${MAXSEC:-0} KEEP=${KEEP:-1} /tmp/run_analog.sh $*"
        echo "--- log ---"
        rec 'cat /tmp/sdr_analog.log' | tail -25
        rstatus
        ;;
    ""|-*)
        echo "building..."
        ./build.sh >/dev/null || { echo "deploy: build failed" >&2; exit 1; }
        push_all || exit 1
        echo "starting: /tmp/run_analog.sh ${*:--F -W}"
        echo "(Back on the goggles stops it and restores the DJI interface)"
        rec "MAXSEC=${MAXSEC:-0} KEEP=${KEEP:-1} /tmp/run_analog.sh ${*:--F -W}"
        echo "--- log ---"
        rec 'cat /tmp/sdr_analog.log' | tail -25
        rstatus
        ;;
esac
