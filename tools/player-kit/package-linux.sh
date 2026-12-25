#!/bin/sh
# Builds the Linux download, for the processor it runs on (x86-64, or ARM64:
# the Raspberry Pi's), as Toy Commander's:
#   tools/player-kit/package-linux.sh <version> <out.tar.gz>
#
# Built with the zig it bundles (zig cc and zig c++ as CMake's compilers), so
# the kit's library has the libc++ the player's compiles link with, for the
# native glibc target: zig links against the glibc it finds here, which sets
# the oldest glibc the download runs on (CI builds on Ubuntu 22.04: glibc
# 2.35), and finds the system's X11, Wayland and sound headers for SDL3.
# Everything is compiled for the processor family's baseline
# (-mcpu=baseline), not this computer's. Then lays out:
#   BillyHatcher--QilinRecomp/Play Billy Hatcher, README.txt, LICENSES/
#   BillyHatcher--QilinRecomp/kit/  qilin, qilin-disc, qilin-dsp,
#                   lib/libbilly_kit.a, include/, plan.tsv, plans/GEZE8P/plan.tsv, build-flags.txt,
#                   game.txt, files.txt, VERSION, icon.png,
#                   toolchain/zig/ (the zig release, less other systems' C libraries)
# Nothing in it is made from the game: the player's computer lifts the code
# from their own disc and compiles it with the bundled zig (Play Billy
# Hatcher, the launcher, tools/player-kit/launcher).
#
# Environment:
#   ZIG_DIR        the unpacked zig release for this processor (pinned by the workflow)
#   BUILD_DIR      where to build (default build-player-kit-linux)
#   CMAKE_EXTRA    more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd prints where it went: $(cd ... && pwd) would hold two lines)
if [ "$#" -ne 2 ] || [ -z "$1" ] || [ -z "$2" ]; then
    echo "usage: package-linux.sh <version> <out>" >&2
    exit 2
fi
version=$1
# In two steps: in one, set -e sees only basename's status, and a missing output folder made
# the output /<name>, found only after the whole build.
out_dir=$(cd "$(dirname "$2")" && pwd -P) || { echo "package-linux.sh: no folder $(dirname "$2") for $2" >&2; exit 2; }
out=$out_dir/$(basename "$2")
[ ! -d "$out" ] || { echo "package-linux.sh: the output must be a file, not a folder: $out" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
. "$here/game.sh"
zig_dir=$(cd "${ZIG_DIR:?set ZIG_DIR to the unpacked zig release}" && pwd -P)
[ -x "$zig_dir/zig" ] && [ -d "$zig_dir/lib" ] && [ -s "$zig_dir/LICENSE" ] ||
    { echo "package-linux.sh: ZIG_DIR ($zig_dir) isn't an unpacked zig release (zig, lib/, LICENSE)" >&2; exit 2; }
build=${BUILD_DIR:-$root/build-player-kit-linux}
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
pkg="$stage/$PACKAGE"
exe=${EXE%.exe}   # no .exe on Linux

# zig as CMake's compilers and archiver, through wrappers (CMake wants one
# program per tool). In a folder named after the zig they run: under one name for every zig,
# a build folder made with another zig (a new release pinned) kept its objects and CMake's
# idea of the compiler, as nothing CMake looks at had changed.
mkdir -p "$build"
build=$(cd "$build" && pwd -P)
zig_identity=$(printf '%s\n%s\n' "$zig_dir" "$(sha256sum < "$zig_dir/zig")" | sha256sum | cut -d' ' -f1)
tools="$build/zig-tools/$zig_identity"
fresh=
if [ -f "$build/CMakeCache.txt" ] && [ "$(sed -n 's/^CMAKE_C_COMPILER:[^=]*=//p' "$build/CMakeCache.txt")" != "$tools/zig-cc" ]; then
    fresh=--fresh  # (CMake's own reconfigure on a compiler change drops the -D options given)
fi
mkdir -p "$tools"
zig_program=$(printf '%s' "$zig_dir/zig" | sed "s/'/'\\\\''/g")
wrap() {
    printf '#!/bin/sh\nexec %s %s "$@"\n' "'$zig_program'" "$2" > "$tools/$1"
    chmod 755 "$tools/$1"
}
wrap zig-cc "cc -mcpu=baseline -g0"      # (-g0: zig writes debug information by default)
wrap zig-c++ "c++ -mcpu=baseline -g0"
wrap zig-ar ar
wrap zig-ranlib ranlib

# shellcheck disable=SC2086
sh "$root/tools/check/retry.sh" cmake $fresh -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER="$tools/zig-cc" -DCMAKE_CXX_COMPILER="$tools/zig-c++" \
      -DCMAKE_AR="$tools/zig-ar" -DCMAKE_RANLIB="$tools/zig-ranlib" \
      -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_disc_tool qilin-dsp qilin_launcher billy_kit billy_kit_link_check --parallel
cmake --install "$build" --component player --prefix "$pkg"
for f in kit/qilin kit/qilin-disc kit/qilin-dsp kit/lib/libbilly_kit.a kit/build-flags.txt kit/plan.tsv kit/plans/GEZE8P/plan.tsv \
         kit/include/dsp_core.hpp kit/include/qilin/rt/system.hpp; do
    [ -f "$pkg/$f" ] || { echo "package-linux.sh: $f is missing from the kit" >&2; exit 1; }
done
python3 "$here/check-kit-includes.py" "$pkg/kit/include"

cp "$build/qilin_launcher" "$pkg/Play $TITLE"
cp "$root/recomplauncher.json" "$pkg/recomplauncher.json"
chmod 755 "$pkg/Play $TITLE" "$pkg/kit/qilin" "$pkg/kit/qilin-disc" "$pkg/kit/qilin-dsp"

# zig, without the C libraries and headers of systems it won't compile for
# here (Windows, macOS, the BSDs, WebAssembly): about 130 MB of 300.
mkdir -p "$pkg/kit/toolchain"
# Links resolved (-L): a zig installed through links (a package manager's, a shared lib
# folder) was copied as links, so the pruning below deleted the installation's own files, and
# the download held links to this machine's folders.
cp -RLp "$zig_dir" "$pkg/kit/toolchain/zig"
z="$pkg/kit/toolchain/zig"
rm -rf "$z/doc" "$z/lib/libc/mingw" "$z/lib/libc/darwin" "$z/lib/libc/wasi" \
       "$z/lib/libc/freebsd" "$z/lib/libc/netbsd" "$z/lib/libc/openbsd"
for d in "$z"/lib/libc/include/*; do
    case $(basename "$d") in
    *-windows-*|*-darwin-*|*-freebsd*|*-netbsd*|*-openbsd*|generic-freebsd|generic-netbsd|generic-openbsd|wasm*) rm -rf "$d" ;;
    esac
done

# What the launcher needs to know about the game (game.sh), and the compiler:
# the bundled zig, run as `zig c++`.
write_game_txt "$pkg/kit/game.txt" "$exe" "toolchain/zig/zig" "c++"
fill "$here/README-linux.txt.in" | sed "s|@EXE_LINUX@|$exe|g" > "$pkg/README.txt"
printf '%s\n' "$version" > "$pkg/kit/VERSION"
python3 "$here/launcher/make_icon.py" --png "$pkg/kit/icon.png"   # the menu entry's

# Every licence of what's included, by component.
lic="$pkg/LICENSES"
"$here/licences.sh" "$root" "$build" "$lic"
# zig's (MIT) and those of what it bundles, as zig ships them, at their
# places in its folder: libc++, libc++abi and libunwind (the LLVM licence),
# glibc's and musl's notices for their headers and stubs.
mkdir -p "$lic/zig"
(cd "$z" && find . -type f \( -iname 'LICENSE*' -o -iname 'COPYING*' -o -iname 'COPYRIGHT*' -o -iname 'NOTICE*' \)) > "$stage/zig-licenses.raw"
LC_ALL=C sort "$stage/zig-licenses.raw" > "$stage/zig-licenses.txt"
while IFS= read -r f; do
    mkdir -p "$lic/zig/$(dirname "$f")"
    cp "$z/$f" "$lic/zig/$f"
done < "$stage/zig-licenses.txt"
[ -s "$lic/zig/LICENSE" ] && [ -s "$lic/zig/lib/libcxx/LICENSE.TXT" ] || { echo "zig's licences weren't found" >&2; exit 1; }
cat > "$lic/zig/README.txt" <<'EOF'
zig (kit/toolchain/zig) is under the MIT licence: LICENSE.
The zig program contains LLVM, Clang and LLD, under the Apache License 2.0
with LLVM Exceptions: the same text as lib/libcxx/LICENSE.TXT, which also
covers libc++, libc++abi (lib/libcxxabi) and libunwind (lib/libunwind).
lib/libc/glibc/LICENSES and lib/libc/musl/COPYRIGHT cover the C library
headers and sources zig bundles (the game links with this system's glibc).
The other files keep their places in zig's folder.
EOF

# Every file the release holds (itself too): the launcher removes anything
# else from kit/ and LICENSES/, which an older version unpacked over this one
# left behind (tools/player-kit/launcher/tidy.hpp).
# Build the manifest only after a complete file scan.
(cd "$pkg" && find . -type f) > "$stage/files.raw"
printf '%s\n' './kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e 's|^\./||' "$stage/files.sorted" > "$pkg/kit/files.txt"

# Readable by everyone, writable by the owner; programs stay runnable.
chmod -R u+rwX,go+rX,go-w "$pkg"
# Let tar check creation and compressor status before replacing the previous archive.
archive_stage=$(mktemp -d "$out_dir/.qilin-package.XXXXXXXX")
(cd "$stage" && tar --owner=0 --group=0 --numeric-owner -I 'gzip -9' -cf "$archive_stage/package.tar.gz" "$PACKAGE")
mv -fT "$archive_stage/package.tar.gz" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
