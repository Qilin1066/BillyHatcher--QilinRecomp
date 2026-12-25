#!/bin/sh
# Copies the licences of everything the downloads' kit contains, by component:
#   tools/player-kit/licences.sh <source root> <kit build folder> <LICENSES folder> [crlf]
# (crlf: the project's own licence with Windows line ends.) The packaging
# scripts add their compiler's and anything else of their own.
set -eu
root=$1
build=$2
lic=$3
. "$(cd "$(dirname "$0")" && pwd)/game.sh"
mkdir -p "$lic/$PACKAGE" "$lic/SDL3" "$lic/Dear ImGui" "$lic/Vulkan-Headers" "$lic/volk" "$lic/SMAA" "$lic/FidelityFX-FSR" \
         "$lic/FidelityFX-SDK" "$lic/Western font" "$lic/libchdr"
if [ "${4:-}" = crlf ]; then sed 's/$/\r/' "$root/LICENSE" > "$lic/$PACKAGE/LICENSE.txt"; else cp "$root/LICENSE" "$lic/$PACKAGE/LICENSE.txt"; fi  # all rights reserved
cp "$build/_deps/sdl3-src/LICENSE.txt" "$lic/SDL3/"
imgui=$(sed -n 's/^FETCHCONTENT_SOURCE_DIR_IMGUI:PATH=//p' "$build/CMakeCache.txt")
[ -n "$imgui" ] || imgui="$build/_deps/imgui-src"
cp "$imgui/LICENSE.txt" "$lic/Dear ImGui/"
cp "$build/_deps/vulkanheaders-src/LICENSE.md" "$lic/Vulkan-Headers/" 2>/dev/null || cp "$build/_deps/vulkanheaders-src/LICENSE"* "$lic/Vulkan-Headers/"
cp -R "$build/_deps/vulkanheaders-src/LICENSES" "$lic/Vulkan-Headers/"  # (the texts: LICENSE.md only names them)
cp "$build/_deps/volk-src/LICENSE.md" "$lic/volk/"
# Compiled in: SMAA's tables and shaders, FSR 1's shaders and constants.
cp "$build/_deps/qilin_post/smaa/LICENSE.txt" "$lic/SMAA/"
cp "$build/_deps/qilin_post/fsr1/license.txt" "$lic/FidelityFX-FSR/"
# Compiled in: FSR 3's shaders (AMD FidelityFX SDK v2.4.0, MIT).
cp "$root/third_party/fsr3/LICENSE.txt" "$lic/FidelityFX-SDK/"
# libchdr's bundled decompressors (GCZ, WIA, RVZ images: disc/src/compressed_disc.cpp): libchdr's
# licence, the LZMA SDK's, miniz's (from miniz.c) and zstd's (downloaded by CMake: libchdr lacks it).
chdr=$(sed -n 's/^FETCHCONTENT_SOURCE_DIR_LIBCHDR:PATH=//p' "$build/CMakeCache.txt")
[ -n "$chdr" ] || chdr="$build/_deps/libchdr-src"
cp "$chdr/LICENSE.txt" "$lic/libchdr/LICENSE.txt"
cp "$chdr"/deps/lzma-*/LICENSE "$lic/libchdr/LZMA-LICENSE.txt"
sed -n '/This is free and unencumbered/,/unlicense.org/p' "$chdr"/deps/miniz-*/miniz.c > "$lic/libchdr/miniz-LICENSE.txt"
cp "$build/_deps/zstd-LICENSE.txt" "$lic/libchdr/zstd-LICENSE.txt"
mkdir -p "$lic/bzip2"
cp "$build/_deps/bzip2-LICENSE.txt" "$lic/bzip2/LICENSE.txt"
# Compiled in as bytes: Dolphin's replacements for the console's ROM fonts,
# which the game draws its memory card messages with (billyhatcher.cmake).
cp "$build/_deps/ipl_font/font-licenses.txt" "$lic/Western font/"
cat > "$lic/Western font/ABOUT.txt" <<'EOF'
The game draws its memory card messages with the console's ROM font. In place of
Nintendo's, this download carries Dolphin's replacement Western and Japanese fonts
(Data/Sys/GC/font_western.bin and Data/Sys/GC/font_japanese.bin, Dolphin commit 0f1ce0e1f42ae6f149405778457116abba87af72),
made from Droid Sans and under the Apache License 2.0, compiled into the kit's
library unchanged: font-licenses.txt is Dolphin's notice for both fonts, with the
licence's text.
EOF
for f in "$lic"/*/*; do [ -s "$f" ] || { echo "licences.sh: $f is empty" >&2; exit 1; }; done
