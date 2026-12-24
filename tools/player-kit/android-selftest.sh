#!/bin/bash
# Runs the APK's on-device toolchain check (DeviceBuild.selfTest) on the
# connected device or emulator and fails unless it passes; on a failure, shows
# what the system logged and how the bundled compiler runs by hand.
#   android-selftest.sh <the -android-selftest.apk>
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <the -android-selftest.apk>" >&2; exit 2; }
adb install -r "$1"
# (grep finding nothing would end the script here without a word: said instead)
pkg=$(adb shell pm list packages | tr -d '\r' | sed -n 's/^package://p' | { grep '\.device$' || true; } | head -1)
[ -n "$pkg" ] || { echo "no package ending in .device is installed after installing $1" >&2; exit 1; }
activity=$(adb shell cmd package resolve-activity --brief -c android.intent.category.LAUNCHER "$pkg" | tr -d '\r' | tail -1)
echo "Self-test of $pkg ($activity)"
adb logcat -c || true
adb shell am start -n "$activity" --ez qilin.selftest true
log=
gone=0
for _ in $(seq 1 360); do
    sleep 10
    log=$(adb shell run-as "$pkg" cat files/device-build.log 2>/dev/null | tr -d '\r' || true)
    grep -q 'SELFTEST ' <<< "$log" && break
    # The app gone for half a minute without a verdict (it crashed, or the system stopped it):
    # no verdict is coming, so the diagnostics now rather than after the hour's wait.
    if [ -z "$(adb shell pidof "$pkg" 2>/dev/null | tr -d '\r')" ]; then
        gone=$((gone + 1))
        if [ "$gone" -ge 3 ]; then echo "The app stopped without finishing the self-test."; break; fi
    else
        gone=0
    fi
done
echo "$log"
grep -q 'SELFTEST OK' <<< "$log" && exit 0

echo "::group::Diagnostics"
apk_dir=$(dirname "$(adb shell pm path "$pkg" | tr -d '\r' | sed -n 's/^package://p' | head -1)")
lib=$(adb shell ls -d "$apk_dir"/lib/* | tr -d '\r' | head -1)
adb shell getprop ro.product.cpu.abilist
adb shell getprop ro.dalvik.vm.native.bridge
adb shell run-as "$pkg" ls -l "$lib" || true
for args in "version" "clang --version" "clang -### -c -x c++ /dev/null -o /dev/null"; do
    echo "--- zig $args"
    adb shell run-as "$pkg" sh -c "'cd files && HOME=\$PWD ZIG_GLOBAL_CACHE_DIR=\$PWD/zig-cache $lib/libqilin_clang.so $args; echo exit \$?'" 2>&1 | tail -25 || true
done
echo "--- kernel: seccomp (the system call Android's app filter refused)"
adb root > /dev/null 2>&1 && sleep 5 && adb wait-for-device && adb shell dmesg | grep -aiE "type=1326|seccomp|audit.*syscall" | tail -20 || echo "(no root)"
echo "--- logcat"
adb logcat -d | grep -aiE "seccomp|SIGSYS|disallowed|syscall|F DEBUG|F libc|type=1326" | tail -60 || true
echo "::endgroup::"
exit 1
