# Billy Hatcher's details for the packaging scripts (sourced). Everything
# game-specific in a download comes from here: the README templates' @NAME@
# places (fill) and kit/game.txt (write_game_txt), which is all the launcher
# knows about the game (tools/player-kit/launcher/ADOPTING.md).
game=billy   # the per-user data folder, qilin/billy, which the game's own saves and settings share
REPO="Qilin1066/BillyHatcher--QilinRecomp"
TITLE="Billy Hatcher"
FULL_TITLE="Billy Hatcher and the Giant Egg"
PACKAGE="BillyHatcher--QilinRecomp"
EXE="BillyHatcher.exe"
# BUILD_TITLE and PRODUCT name the pinned build (recomp/src/dol.cpp's, which identify --build checks);
# identify also tries the other revisions of GEZE8P, GEZP8P and GEZJ8P by code shape.
# The lift uses a matching revision's plan where available or moves GEZE8P's plan by shape.
BUILD_TITLE="Billy Hatcher and the Giant Egg (USA)"
PRODUCT="disc GEZE8P revision 0"
RELEASE="the USA release, disc GEZE8P, revision 0 (other GEZE8P, GEZP8P and GEZJ8P releases are matched by code shape)"
STUDIO="Sonic Team / SEGA, GameCube, 2003"
# The oldest macOS the Mac download is for (README.md; Xcode 16's command line tools need it):
# package-macos.sh builds everything for it and writes it as the app's LSMinimumSystemVersion,
# check-macos.sh fails any binary in the app that needs a newer one. CMakeLists.txt's default.
MACOS_MINIMUM=14.5
# The iOS kit's (package-ios-kit.sh, ios/QilinGame.xcconfig).
IOS_MINIMUM=16.0
# Fills a template's @NAME@ places with the game's details.
fill() {
    sed -e "s|@GAME@|$game|g" -e "s|@TITLE@|$TITLE|g" -e "s|@FULL_TITLE@|$FULL_TITLE|g" -e "s|@PACKAGE@|$PACKAGE|g" \
        -e "s|@EXE@|$EXE|g" -e "s|@BUILD_TITLE@|$BUILD_TITLE|g" -e "s|@RELEASE@|$RELEASE|g" -e "s|@STUDIO@|$STUDIO|g" \
        -e "s|@REPO@|$REPO|g" "$1"
}
# Writes kit/game.txt, one name=value a line:
#   write_game_txt <file> <exe> <compiler> [<compiler_args>]
# with Windows line ends where GAME_TXT_CRLF=1. Every key is written, the
# launcher's defaults too, so the file says the whole story. The lift reads
# two files from the disc image or extracted folder: qilin-disc copies main.dol out
# into work/, qilin lift lifts it with its build's plan (--plans: kit/plans/<disc ID>/plan.tsv,
# or GEZE8P's moved by shape to another release, the release named by --movie-disc's disc) and links the movie module
# (movie_module.rel, which it reads from the disc: --movie-disc) at its
# lifted placement, and qilin-dsp lifts the DSP microcode in main.dol. The
# runtime reads the rest of the game from the same disc as it runs
# (run_args). Releases are tagged vX.Y.Z, as Mario Kart QilinRecomp's. The
# Mac app's "Play on iPad" (launcher/ios_install.cpp) needs no keys of its
# own: it takes game (the iOS kit's lib<game>_ios_kit.a, the bundle
# identifier), title, input and input_noun (the disc files are copied into
# the app's Documents, where billyhatcher/src/main.cpp finds it) and
# compile_memory_mb from here, and the rest from ios-kit/build-flags.txt.
write_game_txt() {
    {
        printf 'game=%s\ntitle=%s\nexe=%s\nboot=main.dol\n' "$game" "$TITLE" "$2"
        printf 'build=%s\nproduct=%s\ndisc_version=\nrelease=%s\n' "$BUILD_TITLE" "$PRODUCT" "$RELEASE"
        printf 'package=%s\nrepo=%s\nrelease_tag_prefix=v\nrelease_asset_prefix=%s-\n' "$PACKAGE" "$REPO" "$PACKAGE"
        printf 'input=either\ninput_extensions=iso;gcm;ciso;gcz;rvz;wia;zip;7z;tgc;gz;xz;zst;bz2;001;part1;z01\ninput_inside=sys/main.dol\ninput_noun=disc\n'
        printf 'input_hint=Choose your GameCube disc image, its extracted folder, or sys/main.dol inside that folder.\n'
        printf 'identify={qilin} identify {input} --json --build {game:build}\n'
        printf 'step.1={tool:qilin-disc} dol {input} main.dol\n'
        printf 'step.2={qilin} lift main.dol --out {gen} --plans {kit}/plans --files 32 --movie-disc {input}\n'
        printf 'step.3={tool:qilin-dsp} lift main.dol --out {gen}/dsp_ucode.cpp\n'
        printf 'compile_memory_mb=1500\nbuild_space_mb=2048\ncache_mb=2048\nrun_args={input}\n'
        # "Save crash report" once the game stopped with an error, with its newest F9 capture (its data folder's).
        printf 'crash_report=1\ncrash_captures=captures\n'
        printf 'compiler=%s\n' "$3"
        if [ -n "${4:-}" ]; then printf 'compiler_args=%s\n' "$4"; fi
    } | if [ "${GAME_TXT_CRLF:-0}" = 1 ]; then sed 's/$/\r/'; else cat; fi > "$1"
}
