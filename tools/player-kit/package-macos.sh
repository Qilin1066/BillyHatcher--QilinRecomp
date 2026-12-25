#!/bin/sh
# Builds the macOS download (what package.sh is for Windows), as Toy Commander's:
#   tools/player-kit/package-macos.sh <version> <out.dmg>
#
# On a Mac with Xcode 16 or newer, universal (arm64 and x86_64), into a disk
# image holding the app, a link to /Applications and README.txt:
#   Billy Hatcher.app/Contents/Info.plist
#                       MacOS/Play Billy Hatcher      the launcher
#                       Frameworks/libMoltenVK.dylib  Vulkan over Metal
#                       Resources/AppIcon.icns, LICENSES/
#                       Resources/kit/  qilin, qilin-disc, qilin-dsp,
#                                       lib/libbilly_kit.a, include/, plan.tsv, plans/GEZE8P/plan.tsv,
#                                       build-flags.txt, game.txt, files.txt, VERSION
#                       Resources/ios-kit/  the iOS kit, for the launcher's "Play on
#                                       iPad" (package-ios-kit.sh, README-ios.txt)
# No compiler is bundled: Apple's SDK may not be redistributed, so the launcher
# uses Apple's clang from the Command Line Tools (/usr/bin/clang++) and offers
# Apple's installer where it's missing. Nothing in it is made from the game.
# The app is signed ad hoc only (Apple silicon runs nothing unsigned): the
# player allows it once in System Settings, Privacy & Security.
#
# Environment:
#   MOLTENVK          MoltenVK's macOS release (MoltenVK-macos.tar), unpacked
#   MOLTENVK_VERSION  its version (v1.4.2), and MOLTENVK_SHA256 the tar's
#   MOLTENVK_NOTICES  the licences of what MoltenVK's library contains, as
#                     fetched by .github/workflows/player-kit.yml:
#                     SPIRV-Cross-LICENSE, SPIRV-Tools-LICENSE,
#                     SPIRV-Headers-LICENSE, cereal-LICENSE
#   IOS_KIT           the iOS kit, built already (package-ios-kit.sh ... device);
#                     if unset, it's built here, with MOLTENVK_IOS_LIB
#   MOLTENVK_IOS_SHA256  MoltenVK-ios.tar's SHA-256 (the iOS kit's MoltenVK)
#   BUILD_DIR         where to build (default build-player-kit-macos)
#   CMAKE_EXTRA       more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
# (Set in the caller's shell, CDPATH sends a relative cd elsewhere and makes it print the
# folder: every $(cd ... && pwd) below would hold two lines.)
unset CDPATH
if [ "$#" -ne 2 ] || [ -z "$1" ] || [ -z "$2" ]; then
    echo "usage: package-macos.sh <version> <out.dmg>" >&2
    exit 2
fi
fail() { echo "package-macos.sh: $*" >&2; exit 1; }
version=$1
# In two steps: in one, set -e sees only basename's status, and a missing output folder
# made the output /<name>, found only after the hour-long build.
out_dir=$(cd "$(dirname "$2")" && pwd -P) || fail "no folder $(dirname "$2") for $2"
out=$out_dir/$(basename "$2")
zip_out="${out%.dmg}-universal.zip"
for archive in "$out" "$zip_out"; do
    [ ! -d "$archive" ] || fail "the output must be a file, not a folder: $archive"
done
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
. "$here/game.sh"
EXE=${EXE%.exe}  # no .exe on macOS
build=${BUILD_DIR:-$root/build-player-kit-macos}
moltenvk="${MOLTENVK:?set MOLTENVK to the unpacked MoltenVK-macos.tar}/MoltenVK"
notices=${MOLTENVK_NOTICES:?set MOLTENVK_NOTICES to the folder of MoltenVK contents licences}
: "${MOLTENVK_VERSION:?set MOLTENVK_VERSION}" "${MOLTENVK_SHA256:?set MOLTENVK_SHA256}" "${MOLTENVK_IOS_SHA256:?set MOLTENVK_IOS_SHA256}"
# Everything taken from outside, checked before the build rather than after it: a MoltenVK
# release unpacked without a part, or the wrong one (one processor only), failed or
# shipped only at the end.
moltenvk_library="$moltenvk/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib"
for f in "$moltenvk_library" "$moltenvk/LICENSE" "$notices/SPIRV-Cross-LICENSE" "$notices/SPIRV-Tools-LICENSE" \
         "$notices/SPIRV-Headers-LICENSE" "$notices/cereal-LICENSE"; do
    [ -s "$f" ] || fail "missing or empty: $f"
done
moltenvk_archs=$(lipo -archs "$moltenvk_library") || fail "can't read $moltenvk_library's architectures"
case " $moltenvk_archs " in *" arm64 "*) ;; *) fail "MoltenVK has no arm64 ($moltenvk_archs)";; esac
case " $moltenvk_archs " in *" x86_64 "*) ;; *) fail "MoltenVK has no x86_64 ($moltenvk_archs)";; esac
# An iOS kit given ready-made: checked now too, not after the macOS build.
check_ios_kit() {
    [ -f "$1/lib/libbilly_ios_kit.a" ] || fail "no iOS kit in $1"
    [ -f "$1/VERSION" ] && [ "$(cat "$1/VERSION")" = "$version" ] || fail "the iOS kit in $1 isn't $version's"
}
ios_kit=${IOS_KIT:-}
if [ -n "$ios_kit" ]; then check_ios_kit "$ios_kit"; fi
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
image="$stage/image"
app="$image/$TITLE.app"
contents="$app/Contents"
kit="$contents/Resources/kit"
launcher="Play $TITLE"

# shellcheck disable=SC2086
# For the oldest macOS the download is for, whatever this Mac runs (CMakeLists.txt's default,
# given here too so an existing build folder configured before it gets it).
sh "$root/tools/check/retry.sh" cmake -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64" \
      "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOS_MINIMUM" \
      -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON -DBUILD_TESTING=OFF ${CMAKE_EXTRA:-}
# (A number for --parallel: without one, Unix Makefiles, CMake's own choice here, start every compiler at once.)
cmake --build "$build" --target qilin qilin_disc_tool qilin-dsp qilin_launcher billy_kit billy_kit_link_check --parallel "$(sysctl -n hw.ncpu)"
mkdir -p "$contents/MacOS" "$contents/Frameworks" "$contents/Resources"
cmake --install "$build" --component player --prefix "$contents/Resources"
for f in qilin qilin-disc qilin-dsp lib/libbilly_kit.a build-flags.txt plan.tsv plans/GEZE8P/plan.tsv include/dsp_core.hpp include/qilin/rt/system.hpp; do
    [ -f "$kit/$f" ] || { echo "package-macos.sh: kit/$f is missing" >&2; exit 1; }
done
python3 "$here/check-kit-includes.py" "$kit/include"
# The iOS kit: built for iPadOS and iOS (a CMake build of its own), as it is.
if [ -z "$ios_kit" ]; then
    ios_kit="$stage/ios-kit"
    "$here/package-ios-kit.sh" "$version" "$ios_kit" device
fi
check_ios_kit "$ios_kit"
cp -R "$ios_kit" "$contents/Resources/ios-kit"
cp "$build/qilin_launcher" "$contents/MacOS/$launcher"
cp "$moltenvk_library" "$contents/Frameworks/"
python3 "$here/launcher/make_icns.py" "$contents/Resources/AppIcon.icns"

# The bundle's version: the release's X.Y.Z (an untagged build's describe text
# starts with the last tag's).
short=$(printf '%s\n' "$version" | sed -n 's/^v\{0,1\}\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')
[ -n "$short" ] || short=0.0.0
# The version as XML text: a describe text with & or < in it made the plist unreadable.
plist_version=$(printf '%s\n' "$version" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g')
cat > "$contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleDisplayName</key>
	<string>$TITLE</string>
	<key>CFBundleExecutable</key>
	<string>$launcher</string>
	<key>CFBundleIconFile</key>
	<string>AppIcon</string>
	<key>CFBundleIdentifier</key>
	<string>io.github.qilin1066.billyhatcher-qilinrecomp</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>$TITLE</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>$short</string>
	<key>CFBundleVersion</key>
	<string>$short</string>
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.games</string>
	<key>LSMinimumSystemVersion</key>
	<string>$MACOS_MINIMUM</string>
	<key>NSHighResolutionCapable</key>
	<true/>
	<key>NSHumanReadableCopyright</key>
	<string>$TITLE QilinRecomp $plist_version, All rights reserved. Built from your own disc; no game data included.</string>
</dict>
</plist>
EOF
plutil -lint "$contents/Info.plist"

# What the launcher needs to know about the game (game.sh), and the compiler:
# Apple's, from the Command Line Tools.
write_game_txt "$kit/game.txt" "$EXE" "/usr/bin/clang++"
fill "$here/README-macos.txt.in" > "$image/README.txt"
printf '%s\n' "$version" > "$kit/VERSION"

# Every licence of what's included, by component.
lic="$contents/Resources/LICENSES"
"$here/licences.sh" "$root" "$build" "$lic"
# MoltenVK (Apache-2.0) ships its own licence; its library also contains
# SPIRV-Cross and SPIRV-Tools (Apache-2.0), SPIRV-Headers' tables (MIT-style)
# and cereal (BSD-3-Clause), whose licences are taken at the revisions
# MoltenVK's release names (ExternalRevisions).
mkdir -p "$lic/MoltenVK"
cp "$moltenvk/LICENSE" "$lic/MoltenVK/LICENSE.txt"
for f in SPIRV-Cross SPIRV-Tools SPIRV-Headers cereal; do cp "$notices/$f-LICENSE" "$lic/MoltenVK/$f-LICENSE.txt"; done
cat > "$lic/MoltenVK/ABOUT.txt" <<EOF
Contents/Frameworks/libMoltenVK.dylib is MoltenVK ${MOLTENVK_VERSION}
(https://github.com/KhronosGroup/MoltenVK), Vulkan over Apple's Metal, from
its release's MoltenVK-macos.tar (SHA-256 ${MOLTENVK_SHA256}),
unchanged but for its code signature: it is signed again, ad hoc, with the
rest of the app. Its licence is LICENSE.txt (Apache-2.0). The library also
contains SPIRV-Cross and SPIRV-Tools (Apache-2.0), tables from SPIRV-Headers
and cereal (BSD-3-Clause), at the revisions MoltenVK names in its
ExternalRevisions folder: their licences are the other files here.

Contents/Resources/ios-kit/lib/libbilly_ios_kit.a (the iOS kit, for "Play on
iPad") contains MoltenVK ${MOLTENVK_VERSION} too, built for iPadOS and iOS:
the static library (MoltenVK.xcframework, ios-arm64) from its release's
MoltenVK-ios.tar (SHA-256 ${MOLTENVK_IOS_SHA256}),
unchanged, with the same contents and licences. The iOS kit's other parts
(SDL3, Dear ImGui, Vulkan-Headers, volk, the Western font) are the ones whose
licences are beside this folder.
EOF

# Every file the release holds (itself too), relative to the app: the launcher
# removes anything else from Resources/kit and Resources/LICENSES
# (tools/player-kit/launcher/tidy.hpp).
# Build the manifest only after a complete file scan.
(cd "$app" && find . -type f) > "$stage/files.raw"
printf '%s\n' './Contents/Resources/kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e 's|^\./||' "$stage/files.sorted" > "$app/Contents/Resources/kit/files.txt"

# Signed ad hoc, the parts inside first, then the whole app (which seals every
# file in it). Not notarised: that needs a paid Apple developer account.
codesign --force --sign - "$contents/Frameworks/libMoltenVK.dylib"
for t in qilin qilin-disc qilin-dsp; do codesign --force --sign - "$kit/$t"; done
codesign --force --sign - "$app"
codesign --verify --deep --strict --verbose=2 "$app"

# The disk image: the app, a link to /Applications to drag it onto, the readme.
cp "$root/recomplauncher.json" "$image/recomplauncher.json"
ln -s /Applications "$image/Applications"
# Create beside the destination so a failed build leaves its previous image intact.
archive_stage=$(mktemp -d "$out_dir/.qilin-package.XXXXXXXX")
made=no
for attempt in 1 2 3; do
    # hdiutil is known to fail now and then on a busy machine ("Resource busy").
    if hdiutil create -volname "$TITLE" -srcfolder "$image" -fs HFS+ -format UDZO -ov "$archive_stage/package.dmg"; then made=yes; break; fi
    echo "hdiutil create failed (attempt $attempt)" >&2
    sleep 5
done
[ "$made" = yes ] || { echo "can't make the disk image" >&2; exit 1; }
# Package both files before replacing either existing download.
rm "$image/Applications"
ditto -c -k "$image" "$archive_stage/package.zip"
mv -f "$archive_stage/package.zip" "$zip_out"
mv -f "$archive_stage/package.dmg" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
