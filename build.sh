#!/usr/bin/env bash
# Build sdr_analog_live for the DJI Goggles V2 (ARMv7, Cortex-A7, NEON, API 21).
# No make, no CMake: one script, works from git-bash on Windows, Linux or macOS.
#
#   ./build.sh            release build (-O3), then verify the ELF
#   ./build.sh --debug    -O1 -g, keeps symbols (bigger, slower)
#   ./build.sh --clean    remove the output
#
# Override the NDK with ANDROID_NDK_HOME=/path/to/android-ndk-r27c
set -eu

cd "$(dirname "$0")"
OUT=sdr_analog_live
API=${API:-21}

pick_ndk() {
    if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -d "$ANDROID_NDK_HOME" ]; then echo "$ANDROID_NDK_HOME"; return; fi
    if [ -n "${ANDROID_NDK_ROOT:-}" ] && [ -d "$ANDROID_NDK_ROOT" ]; then echo "$ANDROID_NDK_ROOT"; return; fi
    for base in "${TOOLCHAIN:-}" /f/toolchains "$HOME/toolchains" "$HOME/Android/Sdk/ndk" \
                "$LOCALAPPDATA/Android/Sdk/ndk" /opt/android-ndk /usr/lib/android-ndk; do
        [ -n "$base" ] || continue
        for d in "$base"/android-ndk-* "$base"/*; do
            [ -d "$d/toolchains/llvm/prebuilt" ] && { echo "$d"; return; }
        done
    done
    return 1
}

NDK=$(pick_ndk) || {
    echo "build: no Android NDK found." >&2
    echo "  Set ANDROID_NDK_HOME, or put it in \$TOOLCHAIN/android-ndk-*, or install it:" >&2
    echo "  curl -O https://dl.google.com/android/repository/android-ndk-r27c-windows.zip" >&2
    exit 1
}

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) HOST_TAG=windows-x86_64; EXT=.cmd; XT=.exe ;;
    Darwin)               HOST_TAG=darwin-x86_64;  EXT=;     XT= ;;
    *)                    HOST_TAG=linux-x86_64;   EXT=;     XT= ;;
esac

BIN="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin"
CC="$BIN/armv7a-linux-androideabi${API}-clang$EXT"

if [ "${1:-}" = "--clean" ]; then
    rm -f "$OUT"
    echo "cleaned"
    exit 0
fi

CFLAGS="-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fPIE -pie -Wall -Wextra"
if [ "${1:-}" = "--debug" ]; then
    CFLAGS="-O1 -g -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fPIE -pie -Wall -Wextra"
fi

echo "ndk:  $NDK"
echo "cc:   $CC"
echo "flags: $CFLAGS"

"$CC" $CFLAGS sdr_analog_live.c -lm -ldl -o "$OUT"

# ---- verify the artefact before it ever reaches the goggles -----------------
READELF="$BIN/llvm-readelf$XT"
fail=0
check() {  # check <label> <needle> <haystack>
    if printf '%s' "$3" | grep -q -- "$2"; then
        printf '  ok   %s\n' "$1"
    else
        printf '  FAIL %s\n' "$1" >&2
        fail=1
    fi
}

H=$("$READELF" -h "$OUT")
D=$("$READELF" -d "$OUT")
echo "verify:"
check "ELF32"                          "ELF32"                     "$H"
check "ARM machine"                    "Machine: .*ARM"            "$H"
check "little endian"                  "2's complement, little"    "$H"
check "EABI5 (hard-float NEON)"        "0x5000200"                 "$H"
check "position independent (PIE)"     "PIE"                       "$D"
check "dynamic, exec via ld-linux"     "DYN"                       "$H"
check "links libm"                     "libm.so"                   "$D"
check "links libc"                     "libc.so"                   "$D"

if [ "$fail" -ne 0 ]; then
    echo "build: verification failed" >&2
    exit 1
fi

SIZE=$(wc -c < "$OUT" | tr -d ' ')
SHA=$(sha256sum "$OUT" | cut -c1-16)
echo
echo "built: $OUT  $SIZE bytes  sha256:${SHA}..."
echo "next:  ./deploy.sh          (push, run, and restore on exit)"
echo "       ./deploy.sh --bench  (screen-write benchmark, no radio)"
