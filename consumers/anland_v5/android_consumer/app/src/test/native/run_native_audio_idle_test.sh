#!/bin/sh
# Linux host test using the NDK declarations and a fake AAudio device.
set -eu
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH= cd -- "$script_dir/../../../../../../.." && pwd)
: "${CC:=clang}"
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
if [ -z "$ndk" ]; then
    sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}
    for dir in "$sdk"/ndk/*; do
        if [ -d "$dir" ]; then ndk=$dir; fi
    done
fi
headers="$ndk/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/aaudio"
if [ ! -f "$headers/AAudio.h" ]; then
    echo 'Set ANDROID_NDK_HOME to an installed Linux Android NDK.' >&2
    exit 1
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM
ln -s "$headers" "$work/aaudio"
mkdir -p "$work/android"
cat > "$work/android/log.h" <<'HEADER'
#define ANDROID_LOG_ERROR 6
#define ANDROID_LOG_INFO 4
static inline int __android_log_print(int priority, const char *tag, const char *format, ...) {
    (void)priority; (void)tag; (void)format;
    return 0;
}
HEADER
"$CC" -std=c11 -O1 -Wall -Wextra -Werror -pthread ${CFLAGS:-} \
    '-D__INTRODUCED_IN(level)=' -D_Nonnull= -D_Nullable= -D_Null_unspecified= \
    -I "$work" -I "$repo_dir/common" -I "$repo_dir/libdisplay_consumer" \
    "$script_dir/native_audio_idle_test.c" -o "$work/test_audio"
"$work/test_audio"
