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
set -eu
tarball=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
floor=${2:-2.35}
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
echo "kit link: ok ($(du -h "$exe" | cut -f1))"
set +e
"./$exe" > run.txt 2>&1
code=$?
set -e
[ "$code" = 2 ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "the stand-in game ended with $code, not its usage"; }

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

# Nothing newer than the oldest glibc, and only the system's own libraries.
for f in "$top/Play $title" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp" "$scratch/$exe"; do
    symbols=$(objdump -T "$f") || fail "can't read dynamic symbols from $f"
    newest=$(printf '%s\n' "$symbols" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)
    [ "$(printf '%s\n%s\n' "$newest" "$floor" | sort -V | tail -1)" = "$floor" ] || fail "$(basename "$f") needs glibc $newest (newer than $floor)"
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
