#!/bin/sh
# trim-toolchain.sh <llvm-mingw for Windows, unpacked> <destination>
# Copies what compiling and linking x86_64 Windows programs needs from an
# llvm-mingw release (about 700 MB) to <destination> (about 300 MB): the
# clang driver and its libraries, lld, the C/C++ headers, the x86_64 runtime
# libraries, and the licences. Other targets, debuggers, tools and docs stay out.
set -eu
src=$1
dst=$2
mkdir -p "$dst/bin" "$dst/lib" "$dst/licenses"
for f in clang.exe clang++.exe x86_64-w64-mingw32-clang.exe x86_64-w64-mingw32-clang++.exe ld.lld.exe \
         libLLVM-*.dll libclang-cpp.dll libc++.dll libunwind.dll; do
    cp -p "$src"/bin/$f "$dst/bin/"
done
cp -p "$src"/bin/clang-[0-9]*.exe "$dst/bin/"
cp -p "$src"/bin/mingw32-common.cfg "$src"/bin/x86_64-*.cfg "$dst/bin/"   # the driver's defaults: libc++, compiler-rt, lld
cp -rp "$src/include" "$dst/"
find "$dst/include" -name '*.idl' -delete      # interface sources: headers made from them are kept
mkdir -p "$dst/x86_64-w64-mingw32"
cp -rp "$src/x86_64-w64-mingw32/lib" "$dst/x86_64-w64-mingw32/"
# The one Clang resource folder (lib/clang/<version>) with x86_64's headers and builtins: `ls`
# gave every entry there, and with two (a release carrying an older one, a stray file) the
# paths below were made of both names and the copy failed or took the wrong one.
version=
for dir in "$src"/lib/clang/*; do
    [ -d "$dir/include" ] && [ -s "$dir/lib/windows/libclang_rt.builtins-x86_64.a" ] || continue
    [ -z "$version" ] || { echo "trim-toolchain.sh: more than one x86_64 Clang resource folder in $src/lib/clang" >&2; exit 1; }
    version=${dir##*/}
done
[ -n "$version" ] || { echo "trim-toolchain.sh: no x86_64 Clang resource folder in $src/lib/clang" >&2; exit 1; }
mkdir -p "$dst/lib/clang/$version/lib/windows"
cp -rp "$src/lib/clang/$version/include" "$dst/lib/clang/$version/"
cp -p "$src/lib/clang/$version/lib/windows/libclang_rt.builtins-x86_64.a" "$dst/lib/clang/$version/lib/windows/"
cp -p "$src/LICENSE.TXT" "$dst/licenses/LLVM-LICENSE.TXT"
cp -p "$src"/x86_64-w64-mingw32/share/mingw32/COPYING* "$dst/licenses/"
