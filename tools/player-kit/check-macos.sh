#!/bin/sh
# Checks the macOS download as a player's Mac would see it (CI's smoke test,
# on Apple silicon and on Intel), as Toy Commander's:
#   tools/player-kit/check-macos.sh <download.dmg> [<download-universal.zip>]
# Mounts the disk image; checks the app's layout (the iOS kit's too), that its
# programs and libraries are universal, its signature and files.txt (which
# lists the iOS kit's files too); and builds a program
# as the launcher builds the game, with the kit's build-flags.txt and Apple's
# /usr/bin/clang++ (link_check.cpp and dsp_no_ucode.cpp, the lifted code's
# stand-ins, linked with the kit's library), then runs it.
set -eu
unset CDPATH  # (set, a relative cd prints where it went: $(cd ... && pwd) would hold two lines)
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ] || [ -z "$1" ]; then
    echo "usage: check-macos.sh <download.dmg> [<download-universal.zip>]" >&2
    exit 2
fi
dmg=$1
zip=${2:-}
here=$(cd "$(dirname "$0")" && pwd)
. "$here/smoke-flags.sh"
root=$(cd "$here/../.." && pwd)
. "$here/game.sh"
EXE=${EXE%.exe}
fail() { echo "check-macos: $*" >&2; exit 1; }
[ -f "$dmg" ] || fail "no disk image $dmg"
# A ZIP named but not there was a check skipped in silence by ditto's error.
[ -z "$zip" ] || [ -f "$zip" ] || fail "no portable ZIP $zip"

# Whether version $1 is newer than $2 (dotted numbers, 14.5 < 14.10 < 15).
version_newer() {
    LC_ALL=C awk -v a="$1" -v b="$2" 'BEGIN {
        split(a, x, "."); split(b, y, ".")
        for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) exit !(x[i] + 0 > y[i] + 0)
        exit 1
    }'
}
# The newest minimum OS any part of a Mach-O program, library or archive is built for: every
# processor's slice and every object in an archive (LC_BUILD_VERSION's minos, or an older
# file's LC_VERSION_MIN_*). Fails if none says.
newest_minimum() {
    slices=$(lipo -archs "$1") || return 1
    : > "$scratch/load-commands.txt"
    for slice in $slices; do otool -arch "$slice" -l "$1" >> "$scratch/load-commands.txt" || return 1; done
    LC_ALL=C awk '
        function newer(a, b,   x, y, i) {
            split(a, x, "."); split(b, y, ".")
            for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) return (x[i] + 0 > y[i] + 0)
            return 0
        }
        $1 == "cmd" { cmd = $2 }
        (cmd == "LC_BUILD_VERSION" && $1 == "minos") || (cmd ~ /^LC_VERSION_MIN_/ && $1 == "version") {
            seen = 1
            if (best == "" || newer($2, best)) best = $2
        }
        END { if (!seen) exit 1; print best }' < "$scratch/load-commands.txt"
}

mnt=$(mktemp -d)
scratch=
attached=false
cleanup() {
    if $attached; then hdiutil detach "$mnt" -force >/dev/null 2>&1 || true; fi
    rmdir "$mnt" 2>/dev/null || true
    if [ -n "$scratch" ]; then rm -rf "$scratch"; fi
}
trap cleanup EXIT
scratch=$(mktemp -d)
hdiutil attach -nobrowse -readonly -noautoopen -mountpoint "$mnt" "$dmg" >/dev/null
attached=true
app="$mnt/$TITLE.app"
contents="$app/Contents"
kit="$contents/Resources/kit"
ios_kit="$contents/Resources/ios-kit"

# The layout.
for f in "$mnt/README.txt" "$mnt/recomplauncher.json" "$contents/Info.plist" "$contents/MacOS/Play $TITLE" "$contents/Frameworks/libMoltenVK.dylib" \
         "$contents/Resources/AppIcon.icns" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp" "$kit/lib/libbilly_kit.a" \
         "$kit/include/qilin/rt/system.hpp" "$kit/include/dsp_core.hpp" "$kit/plan.tsv" "$kit/plans/GEZE8P/plan.tsv" \
         "$kit/build-flags.txt" "$kit/game.txt" "$kit/files.txt" "$kit/VERSION" \
         "$contents/Resources/LICENSES/$PACKAGE/LICENSE.txt" "$contents/Resources/LICENSES/SDL3/LICENSE.txt" \
         "$contents/Resources/LICENSES/Western font/font-licenses.txt" \
         "$contents/Resources/LICENSES/MoltenVK/LICENSE.txt" "$contents/Resources/LICENSES/MoltenVK/SPIRV-Cross-LICENSE.txt" \
         "$contents/Resources/LICENSES/MoltenVK/cereal-LICENSE.txt" "$contents/Resources/LICENSES/libchdr/LICENSE.txt" \
         "$contents/Resources/LICENSES/libchdr/zstd-LICENSE.txt" "$contents/Resources/LICENSES/bzip2/LICENSE.txt" \
         "$ios_kit/lib/libbilly_ios_kit.a" "$ios_kit/include/qilin/rt/system.hpp" "$ios_kit/include/dsp_core.hpp" \
         "$ios_kit/build-flags.txt" "$ios_kit/README-ios.txt" "$ios_kit/VERSION" \
         "$ios_kit/xcode/QilinGame.xcodeproj/project.pbxproj" "$ios_kit/xcode/Info.plist" "$ios_kit/xcode/Game.xcconfig" \
         "$ios_kit/xcode/Assets.xcassets/AppIcon.appiconset/AppIcon.png"; do
    [ -s "$f" ] || fail "missing or empty: ${f#"$mnt/"}"
done
# The iOS kit: arm64 devices (tools/player-kit/check-ios-kit.sh builds an app from it in CI).
[ "$(lipo -archs "$ios_kit/lib/libbilly_ios_kit.a")" = arm64 ] || fail "the iOS kit's archive isn't arm64 only"
grep -qx 'sdk = iphoneos' "$ios_kit/build-flags.txt" || fail "the iOS kit isn't the device's"
cmp -s "$ios_kit/VERSION" "$kit/VERSION" || fail "the iOS kit is from another version"
[ -L "$mnt/Applications" ] && [ "$(readlink "$mnt/Applications")" = /Applications ] || fail "no link to /Applications"
for f in "$contents/MacOS/Play $TITLE" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp"; do [ -x "$f" ] || fail "$f isn't executable"; done
plutil -lint "$contents/Info.plist" >/dev/null
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$contents/Info.plist")" = "Play $TITLE" ] || fail "CFBundleExecutable"
grep -qx "game=$game" "$kit/game.txt" || fail "game.txt: game"
grep -qx "exe=$EXE" "$kit/game.txt" || fail "game.txt: exe"
grep -qx "compiler=/usr/bin/clang++" "$kit/game.txt" || fail "game.txt: compiler"
if grep -q '^compiler_args' "$kit/game.txt"; then fail "game.txt has compiler_args"; fi

# Universal: Apple silicon and Intel.
for f in "$contents/MacOS/Play $TITLE" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp" "$kit/lib/libbilly_kit.a" \
         "$contents/Frameworks/libMoltenVK.dylib"; do
    archs=$(lipo -archs "$f")
    echo "$(basename "$f"): $archs"
    case " $archs " in *" arm64 "*) ;; *) fail "$f has no arm64";; esac
    case " $archs " in *" x86_64 "*) ;; *) fail "$f has no x86_64";; esac
done

# Built for the oldest macOS the download is for (game.sh's MACOS_MINIMUM, which the README
# names): a part built for the packaging Mac's own, newer macOS (no deployment target) starts
# there and nowhere older. The app says the same minimum to Finder.
[ "$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$contents/Info.plist")" = "$MACOS_MINIMUM" ] ||
    fail "Info.plist's LSMinimumSystemVersion isn't $MACOS_MINIMUM"
for f in "$contents/MacOS/Play $TITLE" "$kit/qilin" "$kit/qilin-disc" "$kit/qilin-dsp" "$kit/lib/libbilly_kit.a" \
         "$contents/Frameworks/libMoltenVK.dylib"; do
    minimum=$(newest_minimum "$f") || fail "can't tell which macOS $(basename "$f") is built for"
    echo "$(basename "$f"): macOS $minimum or newer"
    if version_newer "$minimum" "$MACOS_MINIMUM"; then fail "$(basename "$f") needs macOS $minimum, newer than $MACOS_MINIMUM"; fi
done
minimum=$(newest_minimum "$ios_kit/lib/libbilly_ios_kit.a") || fail "can't tell which iOS the iOS kit is built for"
echo "libbilly_ios_kit.a: iOS $minimum or newer"
if version_newer "$minimum" "$IOS_MINIMUM"; then fail "the iOS kit needs iOS $minimum, newer than $IOS_MINIMUM"; fi

# Signed (ad hoc), every file sealed as it was packaged.
codesign --verify --deep --strict --verbose=2 "$app"
# (codesign's own failure said apart from an unsigned app.)
signature=$(codesign -dv "$app" 2>&1) || { printf '%s\n' "$signature" >&2; fail "can't read the app's signature"; }
printf '%s\n' "$signature" | grep -q 'Signature=adhoc' || fail "the app isn't signed ad hoc"

# files.txt names every file the release holds, and nothing else, in the whole app (the
# packager lists it before codesign writes the seal, CodeResources): checked before only
# under Resources, so a stray or missing file beside the launcher or MoltenVK went unseen.
(cd "$app" && while IFS= read -r f; do [ -f "$f" ] || fail "files.txt names $f, which isn't there"; done < "$kit/files.txt")
(cd "$app" && find . -type f ! -path ./Contents/_CodeSignature/CodeResources) > "$scratch/found.raw" || fail "can't list the app's files"
sed 's|^\./||' "$scratch/found.raw" | LC_ALL=C sort > "$scratch/found.txt"
LC_ALL=C sort "$kit/files.txt" > "$scratch/listed.txt"
diff "$scratch/listed.txt" "$scratch/found.txt" || fail "files.txt and the app disagree"

"$kit/qilin" --version
# identify answers the launcher's contract (JSON on standard output, "ok": false with exit 2 or 3)
# for a file that isn't a disc, as the Linux download's check (smoke-linux.sh).
printf '\011\000' > "$scratch/standin.iso"
set +e
"$kit/qilin" identify "$scratch/standin.iso" --json --build "$(sed -n 's/^build=//p' "$kit/game.txt")" > "$scratch/identify.json" 2> "$scratch/identify.log"
code=$?
set -e
{ [ "$code" -eq 2 ] || [ "$code" -eq 3 ]; } && grep -q '"ok": false' "$scratch/identify.json" ||
    { cat "$scratch/identify.json" "$scratch/identify.log"; fail "qilin identify said $code"; }
# The launcher's first step on a stand-in disc: main.dol out of an image, byte for byte.
python3 "$here/make-test-disc.py" "$scratch/standin-disc.iso" "$scratch/expected.dol"
"$kit/qilin-disc" dol "$scratch/standin-disc.iso" "$scratch/main.dol" || fail "qilin-disc can't take main.dol out of a disc image"
cmp -s "$scratch/main.dol" "$scratch/expected.dol" || fail "qilin-disc's main.dol differs from the disc's"

# The game's build, as the launcher does it (build.cpp): from work/, the
# flags with $kit for the kit's folder, this Mac's own `<name>.<arch>`.
# The compiler follows this process architecture, including under Rosetta.
arch=$(uname -m)
case $arch in arm64|x86_64) ;; *) fail "unsupported macOS architecture: $arch" ;; esac
flags_file="$kit/build-flags.txt"
flags() {
    smoke_flag_value "$1" "$flags_file" || true
    smoke_flag_value "$1.$arch" "$flags_file" || true
}
native_flags=$(smoke_flag_value "native.$arch" "$flags_file") ||
    native_flags=$(smoke_flag_value native "$flags_file") ||
    native_flags=-march=native
compile_flags="$(flags cxxflags) $native_flags"
link_flags=$(flags ldflags)
link_libs=$(flags libs)
cp "$here/link_check.cpp" "$scratch/link_check.cpp"
cp "$root/billyhatcher/src/dsp_no_ucode.cpp" "$scratch/dsp_ucode.cpp"
for s in link_check dsp_ucode; do
    # Arguments one by one, $kit made the kit's path after splitting (paths have spaces).
    [ -n "$(flags cxxflags)" ] || fail "build-flags.txt has no cxxflags"
    echo "> /usr/bin/clang++ $compile_flags -c $s.cpp"
    (cd "$scratch" && smoke_build "$kit" "$game" "$compile_flags" '' /usr/bin/clang++ '' -c "$s.cpp" -o "$s.o")
done
(cd "$scratch" && smoke_build "$kit" "$game" "$link_flags" "$link_libs" /usr/bin/clang++ '' -o "$EXE" link_check.o dsp_ucode.o)
file "$scratch/$EXE"
lipo -archs "$scratch/$EXE" | grep -qx "$arch" || fail "the game isn't built for $arch only"
otool -L "$scratch/$EXE"
# Started with no disc it stops at once with its usage (exit 2,
# billyhatcher/src/main.cpp), having loaded every library it links.
set +e
(cd "$scratch" && "./$EXE") > "$scratch/run.txt" 2>&1
code=$?
set -e
cat "$scratch/run.txt"
[ "$code" = 2 ] && grep -q '^usage: ' "$scratch/run.txt" || fail "the stand-in game ended with $code, not its usage"

# The portable ZIP: the same app, sealed as in the disk image.
if [ -n "$zip" ]; then
    mkdir "$scratch/zip"
    ditto -x -k "$zip" "$scratch/zip"
    [ -d "$scratch/zip/$TITLE.app" ] || fail "the ZIP holds no $TITLE.app at its top"
    [ -f "$scratch/zip/README.txt" ] && [ -f "$scratch/zip/recomplauncher.json" ] || fail "the ZIP has no README.txt or recomplauncher.json"
    [ ! -e "$scratch/zip/Applications" ] || fail "the ZIP holds the disk image's Applications link"
    codesign --verify --deep --strict "$scratch/zip/$TITLE.app" || fail "the ZIP's app isn't sealed as packaged"
    cmp -s "$scratch/zip/$TITLE.app/Contents/Resources/kit/VERSION" "$kit/VERSION" || fail "the ZIP is another version"
    # The same app, file for file (a seal only says the ZIP's app is whole, not that it is the
    # disk image's), and the same readme and RecompLauncher manifest.
    diff -qr "$app" "$scratch/zip/$TITLE.app" || fail "the ZIP's app differs from the disk image's"
    for f in README.txt recomplauncher.json; do
        cmp -s "$mnt/$f" "$scratch/zip/$f" || fail "the ZIP's $f differs from the disk image's"
    done
fi
echo "check-macos: $dmg is good for $arch"
