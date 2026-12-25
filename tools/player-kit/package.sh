#!/bin/sh
# Builds the Windows download (as Toy Commander's and Mario Kart's):
#   tools/player-kit/package.sh <version> <out.zip>
#
# Cross-compiles on Linux with llvm-mingw, then lays out:
#   BillyHatcher--QilinRecomp/Play Billy Hatcher.exe, README.txt, LICENSES/
#   BillyHatcher--QilinRecomp/kit/  qilin.exe, qilin-disc.exe, qilin-dsp.exe,
#                   lib/libbilly_kit.a, lib/game.o, include/, plan.tsv, plans/GEZE8P/plan.tsv,
#                   build-flags.txt, game.txt, files.txt, VERSION,
#                   toolchain/ (llvm-mingw, trimmed)
# Nothing in it is made from the game: the player's PC reads main.dol and the
# movie module from their own disc, lifts them (and the DSP's microcode) and
# compiles that code with the bundled compiler (Play Billy Hatcher.exe, the
# launcher: tools/player-kit/launcher, which reads kit/game.txt).
#
# Environment:
#   LLVM_MINGW_CROSS    the Linux-hosted llvm-mingw release, unpacked
#   LLVM_MINGW_WINDOWS  the x86_64 Windows-hosted release of the same version, unpacked
#   BUILD_DIR           where to build (default build-player-kit)
#   CMAKE_EXTRA         more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd prints where it went: $(cd ... && pwd) would hold two lines)
if [ "$#" -ne 2 ] || [ -z "$1" ] || [ -z "$2" ]; then
    echo "usage: package.sh <version> <out>" >&2
    exit 2
fi
version=$1
# In two steps: in one, set -e sees only basename's status, and a missing output folder made
# the output /<name>, found only after the whole build.
out_dir=$(cd "$(dirname "$2")" && pwd -P) || { echo "package.sh: no folder $(dirname "$2") for $2" >&2; exit 2; }
out=$out_dir/$(basename "$2")
[ ! -d "$out" ] || { echo "package.sh: the output must be a file, not a folder: $out" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
. "$here/game.sh"
build=${BUILD_DIR:-$root/build-player-kit}
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
pkg="$stage/$PACKAGE"

# shellcheck disable=SC2086
sh "$root/tools/check/retry.sh" cmake -S "$root" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$here/mingw-cross.cmake" \
      -DCMAKE_BUILD_TYPE=Release -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON -DBUILD_TESTING=OFF ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_disc_tool qilin-dsp qilin_launcher billy_kit billy_kit_link_check --parallel
cmake --install "$build" --component player --prefix "$pkg"
# What the launcher will look for: fail here, not on a player's PC.
for f in kit/qilin.exe kit/qilin-disc.exe kit/qilin-dsp.exe kit/lib/libbilly_kit.a kit/lib/game.o kit/build-flags.txt \
         kit/plan.tsv kit/plans/GEZE8P/plan.tsv kit/include/dsp_core.hpp kit/include/qilin/rt/system.hpp; do
    [ -f "$pkg/$f" ] || { echo "package.sh: $f is missing from the kit" >&2; exit 1; }
done
python3 "$here/check-kit-includes.py" "$pkg/kit/include"

"$here/trim-toolchain.sh" "$LLVM_MINGW_WINDOWS" "$pkg/kit/toolchain"
cp "$build/qilin_launcher.exe" "$pkg/Play $TITLE.exe"
cp "$root/recomplauncher.json" "$pkg/recomplauncher.json"
# (Not Check controls and performance.bat or check-controls.ps1: the maintainer's
# hardware checklist, run from a download folder by hand, isn't the players'; as APB's.)
# What the launcher needs to know about the game (game.sh), and the compiler:
# the bundled llvm-mingw.
GAME_TXT_CRLF=1 write_game_txt "$pkg/kit/game.txt" "$EXE" "toolchain/bin/x86_64-w64-mingw32-clang++.exe"
fill "$here/README.txt.in" | sed 's/$/\r/' > "$pkg/README.txt"
printf '%s\n' "$version" > "$pkg/kit/VERSION"

# Every licence of what's included, by component.
"$here/licences.sh" "$root" "$build" "$pkg/LICENSES" crlf
mkdir -p "$pkg/LICENSES/llvm-mingw"
mv "$pkg/kit/toolchain/licenses/"* "$pkg/LICENSES/llvm-mingw/"
rmdir "$pkg/kit/toolchain/licenses"

# Every file the release holds (itself too): the launcher removes anything
# else from kit\ and LICENSES\, which an older version unpacked over this
# one left behind (tools/player-kit/launcher/tidy.hpp).
# Build the manifest only after a complete file scan.
(cd "$pkg" && find . -type f) > "$stage/files.raw"
printf '%s\n' './kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e 's|^\./||' -e 's/$/\r/' "$stage/files.sorted" > "$pkg/kit/files.txt"

# Create beside the destination so a failed pack leaves its previous archive intact.
archive_stage=$(mktemp -d "$out_dir/.qilin-package.XXXXXXXX")
(cd "$stage" && zip -q -r -9 "$archive_stage/package.zip" "$PACKAGE")
mv -fT "$archive_stage/package.zip" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
