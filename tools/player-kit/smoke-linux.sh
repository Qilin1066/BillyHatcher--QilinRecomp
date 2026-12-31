#!/bin/sh
# Checks a built Linux download as a player would get it, without a disc and
# without starting the launcher's window or the game (as Toy Commander's):
#   tools/player-kit/smoke-linux.sh <download.tar.gz> [oldest glibc, default 2.35]
#
# Unpacks it into an empty folder, then: the layout and kit/files.txt (both
# ways); the bundled zig, with build-flags.txt as the launcher reads it ($kit,
# the native line), compiles and links the kit's library into a game program
# with stand-ins for the lifted code (link_check.cpp, dsp_no_ucode.cpp), which
# started without a disc stops with its usage; the tools start and qilin's
# identify answers the launcher's contract for a stand-in file; and the
# launcher, the tools and the game need nothing newer than the given glibc,
# and no C++ or SDL library from the system.
# QILIN_ARM64_BASELINE_TEST=1 also runs what was compiled under QEMU's Cortex-A53
# (without SVE/LSE), so an ARM build runner's extensions cannot hide a bad CPU
# target in the player's compile or link.
set -eu
unset CDPATH  # (set, a relative cd prints where it went: $(cd ... && pwd) would hold two lines)
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ] || [ -z "$1" ]; then
    echo "usage: smoke-linux.sh <download.tar.gz> [oldest glibc, default 2.35]" >&2
    exit 2
fi
# In two steps: in one, set -e sees only basename's status, and a missing folder made the
# path /<name>, reported as tar's own error.
tarball_dir=$(cd "$(dirname "$1")" && pwd -P) || { echo "smoke test: no folder $(dirname "$1")" >&2; exit 2; }
tarball=$tarball_dir/$(basename "$1")
floor=${2:-2.35}
# A floor such as "2.35x" or "" compared as text let anything through.
printf '%s\n' "$floor" | LC_ALL=C grep -Eqx '[0-9]+(\.[0-9]+)+' || { echo "smoke test: not a glibc version: $floor" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
. "$here/smoke-flags.sh"
root=$(cd "$here/../.." && pwd)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
fail() { echo "smoke test: $*" >&2; exit 1; }

mkdir "$scratch/unpacked"
tar -xzf "$tarball" -C "$scratch/unpacked"
set -- "$scratch"/unpacked/*
[ $# -eq 1 ] && [ -d "$1" ] || fail "the download should hold one folder"
top=$1
kit="$top/kit"
title=$(smoke_flag_value title "$kit/game.txt" || true)
exe=$(smoke_flag_value exe "$kit/game.txt" || true)
[ -n "$title" ] && [ -n "$exe" ] || fail "kit/game.txt has no title or exe"
case $exe in *.exe) fail "game.txt's exe is $exe: no .exe on Linux" ;; esac
grep -qx 'compiler=toolchain/zig/zig' "$kit/game.txt" && grep -qx 'compiler_args=c++' "$kit/game.txt" || fail "game.txt doesn't name zig as the compiler"
for f in "Play $title" README.txt kit/qilin kit/qilin-disc kit/qilin-dsp kit/lib/libbilly_kit.a kit/plan.tsv kit/plans/GEZE8P/plan.tsv kit/build-flags.txt \
         kit/files.txt kit/VERSION kit/icon.png kit/include/dsp_core.hpp kit/include/qilin/rt/system.hpp kit/toolchain/zig/zig; do
    [ -f "$top/$f" ] || fail "no $f"
done
for f in "Play $title" kit/qilin kit/qilin-disc kit/qilin-dsp kit/toolchain/zig/zig; do [ -x "$top/$f" ] || fail "$f isn't executable"; done
for f in zig/LICENSE zig/lib/libcxx/LICENSE.TXT SDL3/LICENSE.txt "Dear ImGui/LICENSE.txt" volk/LICENSE.md SMAA/LICENSE.txt \
         FidelityFX-FSR/license.txt FidelityFX-SDK/LICENSE.txt "Western font/font-licenses.txt" BillyHatcher--QilinRecomp/LICENSE.txt \
         libchdr/LICENSE.txt libchdr/LZMA-LICENSE.txt libchdr/miniz-LICENSE.txt libchdr/zstd-LICENSE.txt bzip2/LICENSE.txt; do
    [ -s "$top/LICENSES/$f" ] || fail "no LICENSES/$f"
done
[ -s "$top/recomplauncher.json" ] || fail "no recomplauncher.json"
# The kit's VERSION is the download's: the launcher's update check compares the two.
case $(basename "$tarball") in
*-linux-*.tar.gz)
    named=$(basename "$tarball" .tar.gz)
    named=${named%-linux-*}
    package=$(smoke_flag_value package "$kit/game.txt" || true)
    named=${named#"$package"-}
    [ "$(cat "$kit/VERSION")" = "$named" ] || fail "kit/VERSION is $(cat "$kit/VERSION"), the download's name says $named"
    ;;
esac
head -c 8 "$kit/icon.png" | od -An -tx1 | tr -d ' \n' | grep -q '^89504e470d0a1a0a$' || fail "kit/icon.png isn't a PNG"
# files.txt names every file, and only those.
(cd "$top" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) > "$scratch/present.txt"
LC_ALL=C sort "$kit/files.txt" > "$scratch/listed.txt"
cmp -s "$scratch/present.txt" "$scratch/listed.txt" || { diff "$scratch/listed.txt" "$scratch/present.txt" | head -20; fail "kit/files.txt doesn't match the files"; }
echo "layout: ok ($(wc -l < "$kit/files.txt") files)"

# zig, with a cache of its own, as on a player's computer the first time.
export ZIG_GLOBAL_CACHE_DIR="$scratch/zig-cache" ZIG_LOCAL_CACHE_DIR="$scratch/zig-cache"
zig="$kit/toolchain/zig/zig"
"$zig" c++ --version | head -1

# build-flags.txt as the launcher reads it (build.cpp): `name = value`, $kit the kit.
flags_file="$kit/build-flags.txt"
flag() { smoke_flag_value "$1" "$flags_file" || true; }
default_game=$(smoke_flag_value game "$kit/game.txt" || true)
compile_cc() (
    compile_flags=$1
    shift
    smoke_build "$kit" "$default_game" "$compile_flags" '' "$zig" c++ "$@"
)
link_cc() (
    link_game=$1
    shift
    smoke_build "$kit" "${link_game:-$default_game}" "$ldflags" "$libs" "$zig" c++ "$@"
)

cxxflags=$(flag cxxflags)
native=$(flag native)
ldflags=$(flag ldflags)
libs=$(flag libs)
[ -n "$cxxflags" ] && [ -n "$libs" ] || fail "build-flags.txt has no cxxflags or libs"
[ -n "$native" ] || fail "build-flags.txt has no native line"
# The target named, for compiling and linking: not this system's own, whatever it is (kit.cmake).
for f in "$cxxflags" "$ldflags"; do
    case $f in *"-target $(uname -m)-linux-gnu.$floor "*) ;; *) fail "build-flags.txt doesn't name the target (glibc $floor): $f" ;; esac
done
echo "native: $native"

# The kit's library with the lifted code's stand-ins: the launcher's link. The
# game started without a disc stops at once with its usage (exit 2), having
# loaded every library it links.
cd "$scratch"
cp "$here/link_check.cpp" link_check.cpp
cp "$root/billyhatcher/src/dsp_no_ucode.cpp" dsp_ucode.cpp
for s in link_check dsp_ucode; do
    # shellcheck disable=SC2086
    compile_cc "$cxxflags $native" -c $s.cpp -o $s.o
done
# shellcheck disable=SC2086
link_cc '' -o "$exe" link_check.o dsp_ucode.o
# SDL3 is built without a word when libusb's headers aren't there, and then reads no Switch 2 controller.
grep -aq 'libusb-1\.0\.so' "$exe" || fail "SDL3 in $exe was built without libusb (Switch 2 controllers)"
echo "kit link: ok ($(du -h "$exe" | cut -f1))"
set +e
"./$exe" > run.txt 2>&1
code=$?
set -e
[ "$code" = 2 ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "the stand-in game ended with $code, not its usage"; }

if [ "${QILIN_ARM64_BASELINE_TEST:-0}" = 1 ]; then
    command -v qemu-aarch64 >/dev/null || fail "ARM64 baseline check needs qemu-aarch64"
    # A negative control proves that the emulator really rejects the extension
    # implicated in MetropolisStreetRacer--QilinRecomp#4; merely running on a
    # modern ARM build runner cannot.
    cat > sve-control.cpp <<'EOF'
int main() { asm volatile("cntb x9" ::: "x9"); return 0; }
EOF
    # shellcheck disable=SC2086
    compile_cc "$cxxflags" -mcpu=cortex_x3 -c sve-control.cpp -o sve-control.o
    # shellcheck disable=SC2086
    compile_cc "$ldflags" -o sve-control sve-control.o
    set +e
    (ulimit -c 0; qemu-aarch64 -cpu cortex-a53 ./sve-control) > sve-control.txt 2>&1
    code=$?
    set -e
    [ "$code" -eq 132 ] || { cat sve-control.txt; fail "SVE negative control ended with $code instead of SIGILL (132)"; }
    echo "baseline ARM64 negative control: unsupported SVE is rejected"
    for program in "$exe"; do
        set +e
        qemu-aarch64 -cpu cortex-a53 "./$program" > baseline-run.txt 2>&1
        code=$?
        set -e
        [ "$code" -eq 2 ] && grep -q '^usage: ' baseline-run.txt || { cat baseline-run.txt; fail "baseline ARM64: the stand-in $program ended with $code, not its usage"; }
    done
    echo "baseline ARM64: what was compiled and linked runs without SVE/LSE"
fi

# The launcher starts, inside a frontend's AppImage too, and says what it can do (no window).
"$top/Play $title" --help | grep -q -e '--setup' || fail "the launcher doesn't start"
APPDIR=/tmp/.mount_smoke LD_LIBRARY_PATH=/tmp/.mount_smoke/usr/lib "$top/Play $title" --help | grep -q -e '--setup' ||
    fail "the launcher doesn't start from an AppImage"
echo "launcher: starts"

# The tools start; identify answers the launcher's contract (JSON on standard
# output, "ok": false with exit 2 or 3) for a file that isn't a disc.
"$kit/qilin" --version
printf '\011\000' > standin.iso
set +e
"$kit/qilin" identify standin.iso --json --build "$(sed -n 's/^build=//p' "$kit/game.txt")" > identify.json 2> identify.log
code=$?
set -e
{ [ "$code" -eq 2 ] || [ "$code" -eq 3 ]; } && grep -q '"ok": false' identify.json || { cat identify.json identify.log; fail "qilin identify said $code"; }
set +e
"$kit/qilin-disc" > /dev/null 2>&1; disc_code=$?
"$kit/qilin-dsp" > /dev/null 2>&1; dsp_code=$?
set -e
[ "$disc_code" = 2 ] || [ "$disc_code" = 1 ] || fail "qilin-disc without arguments said $disc_code"
# The launcher's first step on a stand-in disc: main.dol out of an image, byte for byte.
python3 "$here/make-test-disc.py" standin-disc.iso expected.dol
"$kit/qilin-disc" dol standin-disc.iso main.dol || fail "qilin-disc can't take main.dol out of a disc image"
cmp -s main.dol expected.dol || fail "qilin-disc's main.dol differs from the disc's"
"$kit/qilin-disc" info standin-disc.iso --json | grep -q '"id": "GQLE01"' || fail "qilin-disc info doesn't name the disc"
[ "$dsp_code" = 2 ] || [ "$dsp_code" = 1 ] || fail "qilin-dsp without arguments said $dsp_code"
echo "tools: ok"

# For this computer's processor, nothing newer than the oldest glibc, and only the system's
# own libraries.
case $(uname -m) in
    x86_64) machine='Advanced Micro Devices X86-64' ;;
    aarch64|arm64) machine=AArch64 ;;
    *) fail "no Linux download for $(uname -m)" ;;
esac
for f in "$top/Play $title" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp" "$scratch/$exe"; do
    # (A program for the other processor still ran here where binfmt and qemu are set up.)
    header=$(LC_ALL=C readelf -hW "$f") || fail "can't read the ELF header of $f"
    found=$(printf '%s\n' "$header" | sed -n 's/^[[:space:]]*Machine:[[:space:]]*//p')
    [ "$found" = "$machine" ] || fail "$(basename "$f") is for ${found:-an unknown processor}, not $machine"
    # From the version needs, not the dynamic symbols: a need with no symbol of its own was
    # missed, GLIBC_ABI_DT_RELR above all (packed relocations, glibc 2.36 and newer), with
    # which a program passed the 2.35 floor and then didn't start on Ubuntu 22.04.
    versions=$(LC_ALL=C readelf -VW "$f") || fail "can't read the version needs of $f"
    minimums=$(printf '%s\n' "$versions" | LC_ALL=C awk '
        /^Version .*section/ { needs = /^Version needs section/ }
        needs && $2 == "Name:" && $3 ~ /^GLIBC_/ {
            if ($3 == "GLIBC_ABI_DT_RELR") print "2.36"
            else if ($3 ~ /^GLIBC_[0-9]+(\.[0-9]+)+$/) print substr($3, 7)
            else { print "an unknown glibc need " $3 > "/dev/stderr"; unknown = 1 }
        }
        END { exit unknown }') || fail "can't tell which glibc $(basename "$f") needs"
    newest=$(printf '%s\n' "$minimums" | LC_ALL=C sort -uV | tail -1)
    [ "$(printf '%s\n%s\n' "$newest" "$floor" | LC_ALL=C sort -V | tail -1)" = "$floor" ] || fail "$(basename "$f") needs glibc $newest (newer than $floor)"
    dynamic=$(readelf -d "$f") || fail "can't read dynamic section from $f"
    needed=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')
    for n in $needed; do
        case $n in
        libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*.so.*) ;;
        *) fail "$(basename "$f") needs $n from the system" ;;
        esac
    done
    echo "$(basename "$f"): glibc $newest at most; needs $needed"
done
echo "smoke test: passed"
