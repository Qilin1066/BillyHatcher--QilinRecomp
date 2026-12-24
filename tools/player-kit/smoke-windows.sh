#!/bin/bash
# Checks a built Windows download on Windows, as smoke-linux.sh and
# check-macos.sh check theirs, without a disc and without starting the
# launcher's window or the game (Git's bash, as GitHub's runners have it; from
# The Simpsons: Road Rage QilinRecomp's):
#   tools/player-kit/smoke-windows.sh <download.zip>
#
# Unpacks it into a folder with a space and an accented letter in its name,
# then: the recompiler starts and keeps the launcher's identify contract, and
# the disc and DSP tools start; the bundled compiler, with build-flags.txt as
# the launcher reads it, compiles the stand-in for the lifted code
# (link_check.cpp, dsp_no_ucode.cpp) and links it with the kit's library; and
# the program that makes starts, loading every library it links, and stops at
# once with its usage.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <download.zip>" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
. "$here/smoke-flags.sh"
fail() { echo "smoke test: $*" >&2; exit 1; }
zip=$(cygpath -m "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")")
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
top="$scratch/a player's fold$(printf '\303\251')r"
mkdir "$top"
# Windows' own tar reads a zip (the runners' Git bash has no unzip), from inside
# the folder: its name needn't pass through a program's arguments.
(cd "$top" && "$(cygpath -u "$SYSTEMROOT")/System32/tar.exe" -xf "$zip")
set -- "$top"/*
[ $# -eq 1 ] && [ -d "$1" ] || fail "the download should hold one folder"
# Windows' own form of the path: the compiler isn't an MSYS program.
kit=$(cygpath -m "$1/kit")

"$kit/qilin.exe" --version
cd "$scratch"
for tool in qilin-disc qilin-dsp; do
    code=0
    "$kit/$tool.exe" > tool.txt 2>&1 || code=$?
    [ "$code" -eq 1 ] || [ "$code" -eq 2 ] || { cat tool.txt; fail "$tool without arguments ended with $code"; }
done
printf '\011\000' > standin.iso
code=0
"$kit/qilin.exe" identify standin.iso --json --build "$(smoke_flag_value build "$kit/game.txt")" > identify.json 2> identify.log || code=$?
{ [ "$code" -eq 2 ] || [ "$code" -eq 3 ]; } && grep -q '"ok": false' identify.json || { cat identify.json identify.log; fail "qilin identify did not report an unreadable disc"; }
echo "recompiler: ok"

flag() { smoke_flag_value "$1" "$kit/build-flags.txt" || true; }
cxxflags=$(flag cxxflags) ldflags=$(flag ldflags) libs=$(flag libs) native=$(flag native)
[ -n "$cxxflags" ] && [ -n "$libs" ] || fail "build-flags.txt has no cxxflags or libs"
game=$(smoke_flag_value game "$kit/game.txt" || true)
exe=$(smoke_flag_value exe "$kit/game.txt")
compiler="$kit/$(smoke_flag_value compiler "$kit/game.txt")"
cp "$here/link_check.cpp" "$here/../../billyhatcher/src/dsp_no_ucode.cpp" "$scratch/"
for source in link_check dsp_no_ucode; do
    smoke_build "$kit" "$game" "$cxxflags ${native:--march=native}" '' "$compiler" '' -c $source.cpp -o $source.o
done
smoke_build "$kit" "$game" "$ldflags" "$libs" "$compiler" '' -o "$exe" link_check.o dsp_no_ucode.o
code=0
"./$exe" > run.txt 2>&1 || code=$?
[ "$code" -eq 2 ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "the stand-in game ended with $code, not its usage"; }
echo "kit link: ok"
echo "smoke test: passed"
