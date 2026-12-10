#!/system/bin/sh
# No arguments: fast mode in passive Watch Mode (-F -W).
[ $# -eq 0 ] && set -- -F -W
WATCH=0
for a in "$@"; do [ "$a" = "-W" ] && WATCH=1; done
cleanup() {
    if [ "$WATCH" = "1" ]; then
        /system/bin/dji_mb_ctrl -S test -R diag -g 14 -t 0 -s 9 -c 0x41 -a 0 0a0000 >/dev/null 2>&1
    fi
    setprop dji.glasses_wm150_service 1
    rm -f /tmp/sdr_analog_live /tmp/run_analog.sh /tmp/sdr_analog.log
}
trap cleanup EXIT INT TERM
setprop dji.glasses_wm150_service 0
sleep 2
/tmp/sdr_analog_live "$@"
