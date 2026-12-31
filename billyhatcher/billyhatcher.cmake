# The game: Mario Kart QilinRecomp's host (native OS, threads, devices, GX renderer),
# seeded into this project on 2026-12-01 and adapted to Billy Hatcher's SDK.
# Included from the top-level CMakeLists.txt after the Vulkan block (qilin_volk).

include(FetchContent)
set(FETCHCONTENT_QUIET ON)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
if(QILIN_IOS)
    # Not used on iPadOS: OpenGL ES (the renderer is Vulkan's, through MoltenVK),
    # the camera, and HIDAPI, whose Bluetooth controllers would need a Bluetooth
    # permission; controllers come through Apple's GameController framework.
    set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
    set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
elseif(ANDROID)
    # The game draws with Vulkan. SDL's OpenGL ES renderer would need
    # libGLESv2 and libEGL in the link the phone makes of the game
    # (DeviceBuild.java), which the APK's kit doesn't carry.
    set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL GIT_TAG release-3.4.20 GIT_SHALLOW ON)
# Dear ImGui (MIT) for the settings menu, pinned as in the other Qilin recomps.
qilin_declare_archive(imgui https://github.com/ocornut/imgui/archive/c1aaac65e896a45f81f47a4d68f9959e0f86c859.tar.gz
    b3d8f99838bb3ff05e14185562345f85e00c032da4d8fc277608d7898d847114)
FetchContent_MakeAvailable(SDL3 imgui)
# SDL's Wayland protocol headers, made from its own XML, before the system's: SDL adds
# them as a system folder, and zig's compiler (the Linux download's) searches the system's
# /usr/include first, whose older wayland-client-protocol.h lacks what SDL uses
# (WL_KEYBOARD_KEY_STATE_REPEATED). SDL includes them in quotes, and -iquote folders come
# before every -I and -isystem one (as Toy Commander QilinRecomp does).
if(TARGET SDL3-static AND EXISTS "${sdl3_BINARY_DIR}/wayland-generated-protocols" AND NOT MSVC)
    target_compile_options(SDL3-static BEFORE PRIVATE "-iquote${sdl3_BINARY_DIR}/wayland-generated-protocols")
endif()
add_library(qilin_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(qilin_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(qilin_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES VK_NO_PROTOTYPES IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(qilin_imgui PUBLIC SDL3::SDL3-static Vulkan::Headers)
target_compile_options(qilin_imgui PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>)
# The downloads' launcher, `Play Billy Hatcher` (tools/player-kit/launcher/launcher.cmake).
# (Not on Android: the app's own LauncherActivity, tools/player-kit/android.)
if(NOT ANDROID)
    qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR} LIBRARIES qilin_imgui qilin_volk SDL3::SDL3-static Threads::Threads)
endif()
# The same launcher over this checkout, for "Play Billy Hatcher.bat" (Windows, from the
# source): it builds with tools/build-billy.ps1 and updates with Git
# (tools/player-kit/source-launcher.cpp). launcher/Play Billy Hatcher.exe in the build
# folder, with the kit/game.txt it reads beside it.
if(WIN32 AND NOT QILIN_PLAYER_KIT AND NOT CMAKE_CROSSCOMPILING)
    add_executable(billyhatcher_launcher WIN32 ${QILIN_LAUNCHER_DIR}/main.cpp ${QILIN_LAUNCHER_DIR}/vulkan_check.cpp
                   tools/player-kit/source-launcher.cpp)
    target_link_libraries(billyhatcher_launcher PRIVATE qilin_launcher_core qilin_imgui_sdlrenderer qilin_imgui qilin_volk
                          SDL3::SDL3-static Threads::Threads)
    qilin_launcher_target(billyhatcher_launcher)
    target_compile_definitions(billyhatcher_launcher PRIVATE BILLY_LAUNCHER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    if(QILIN_WINDOWS_RESOURCES)
        target_sources(billyhatcher_launcher PRIVATE ${QILIN_LAUNCHER_DIR}/launcher.rc)
        if(MSVC)
            target_link_options(billyhatcher_launcher PRIVATE /MANIFEST:NO)  # (launcher.rc's)
        endif()
    endif()
    add_dependencies(billyhatcher_launcher qilin)
    set_target_properties(billyhatcher_launcher PROPERTIES OUTPUT_NAME "Play Billy Hatcher"
                          RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/launcher>")
    # The disc check is the launcher's own (input.cpp): game.txt's identify runs kit/qilin,
    # this build's, copied there after each build as a download has it.
    add_custom_command(TARGET billyhatcher_launcher POST_BUILD
                       COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:qilin>" "${CMAKE_BINARY_DIR}/launcher/kit/"
                       VERBATIM)
    file(WRITE "${CMAKE_BINARY_DIR}/launcher/kit/game.txt"
         "# Written by CMake for the source launcher (billyhatcher.cmake): tools/player-kit/launcher/ADOPTING.md.\n"
         "game=billy\ntitle=Billy Hatcher\nexe=billyhatcher.exe\nbuild=Billy Hatcher and the Giant Egg (USA)\n"
         "product=disc GEZE8P revision 0\ninput=file\ninput_extensions=iso;gcm;ciso;gcz;rvz;wia;zip;7z;tgc;gz;xz;zst;bz2;001;part1;z01\ninput_noun=disc\n"
         "input_hint=Choose your disc image.\n"
         "identify={qilin} identify {input} --json --build {game:build}\n")
    file(WRITE "${CMAKE_BINARY_DIR}/launcher/kit/VERSION" "${PROJECT_VERSION}\n")
endif()

# SMAA's tables and AMD FSR 1's constants (both MIT), pinned in host/shaders/post/third_party.txt.
set(QILIN_POST_SOURCES ${CMAKE_BINARY_DIR}/_deps/qilin_post)
include(cmake/pinned_sources.cmake)
qilin_fetch_pinned_sources("${CMAKE_CURRENT_SOURCE_DIR}/host/shaders/post/third_party.txt" "${QILIN_POST_SOURCES}")

add_library(qilin_host STATIC host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/fsr_constants.cpp
            host/src/capture.cpp host/src/audio.cpp host/src/thread_priority_desktop.cpp host/src/wasapi.cpp host/src/paths.cpp host/src/image.cpp host/src/png_read.cpp host/src/png_write.cpp
            host/src/computer.cpp host/src/quit_request.cpp host/src/start_mark.cpp)
target_include_directories(qilin_host PUBLIC host/include PRIVATE ${QILIN_POST_SOURCES} runtime/include)  # (qilin/path.hpp)
target_link_libraries(qilin_host PUBLIC qilin_volk qilin_rt PRIVATE SDL3::SDL3-static qilin_warnings)
if(WIN32)  # (WASAPI's exclusive mode: COM, wasapi.cpp)
    target_link_libraries(qilin_host PRIVATE ole32)
endif()
if(QILIN_IOS)  # iPadOS and iOS: the app's side (host/include/qilin/host/ios.hpp), MoltenVK linked in
    target_sources(qilin_host PRIVATE host/src/ios.cpp host/src/moltenvk.cpp)
endif()
if(NOT MSVC)
    set_source_files_properties(host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/audio.cpp host/src/paths.cpp
                                host/src/ios.cpp host/tests/vktest.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
set_source_files_properties(host/src/fsr_constants.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")

set(billy_src ${CMAKE_CURRENT_SOURCE_DIR}/billyhatcher/src)

# The console's ROM font, which the game draws its memory card messages with (OSFont is lifted):
# Dolphin's replacement Western and Japanese fonts, made from Droid Sans (Apache-2.0),
# fetched pinned and built into the game as bytes (os.cpp's __OSReadROM serves them).
set(ipl_font_commit 0f1ce0e1f42ae6f149405778457116abba87af72)
set(ipl_font_dir ${CMAKE_BINARY_DIR}/_deps/ipl_font)
qilin_fetch_file(https://raw.githubusercontent.com/dolphin-emu/dolphin/${ipl_font_commit}/Data/Sys/GC/font_western.bin
               ${ipl_font_dir}/font_western.bin 4ad991be2b0aa305f09b90a79fc50f57833b30b008890b5ef1336cc3d9d0bae0)
qilin_fetch_file(https://raw.githubusercontent.com/dolphin-emu/dolphin/${ipl_font_commit}/Data/Sys/GC/font-licenses.txt
               ${ipl_font_dir}/font-licenses.txt 5cf813ce581cbd1e8dc7d024f7190754842900d66300488bca6f1531fc1be86e)
qilin_fetch_file(https://raw.githubusercontent.com/dolphin-emu/dolphin/${ipl_font_commit}/Data/Sys/GC/font_japanese.bin
               ${ipl_font_dir}/font_japanese.bin 38f9f59d505bc4e2d86b0196706195f33ad72b7fe9d029cf263072cde19d044f)
file(READ ${ipl_font_dir}/font_japanese.bin ipl_japanese_hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1,\n" ipl_japanese_bytes "${ipl_japanese_hex}")
file(READ ${ipl_font_dir}/font_western.bin ipl_font_hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," ipl_font_bytes "${ipl_font_hex}")
file(WRITE ${ipl_font_dir}/ipl_font.cpp.in
     "// Generated by billyhatcher.cmake from Dolphin's Western and Japanese fonts (Apache-2.0: font-licenses.txt beside it).\n"
     "#include <cstddef>\n#include <cstdint>\nnamespace billy {\n"
     "extern const uint8_t kWesternFont[] = {${ipl_font_bytes}};\n"
     "extern const size_t kWesternFontSize = sizeof(kWesternFont);\n"
     "extern const uint8_t kJapaneseFont[] = {\n${ipl_japanese_bytes}};\n"
     "extern const size_t kJapaneseFontSize = sizeof(kJapaneseFont);\n}\n")
configure_file(${ipl_font_dir}/ipl_font.cpp.in ${ipl_font_dir}/ipl_font.cpp COPYONLY)
set(billy_runtime_sources
    save_history.cpp latency.cpp main.cpp boot.cpp os.cpp dvd.cpp vi.cpp threads.cpp gpu.cpp video.cpp pad.cpp
    card.cpp exi.cpp ar.cpp later.cpp hw.cpp dsp.cpp recorder.cpp texture.cpp pack_names.cpp renderer.cpp
    interp.cpp mtxtag.cpp settings.cpp restart.cpp profile.cpp menu.cpp priority.cpp dsp_trace.cpp input.cpp
    enhance.cpp hud.cpp rel_module.cpp)
# AMD FSR 3 (FidelityFX SDK v2.4.0, MIT; third_party/fsr3): the renderer's upscaler, frame generation and motion vectors.
set(billy_fsr3_sources fsr3/fsr3_upscale.cpp fsr3/fsr3_fg.cpp fsr3/fsr3_inputs.cpp)
list(TRANSFORM billy_fsr3_sources PREPEND ${billy_src}/)
list(TRANSFORM billy_runtime_sources PREPEND ${billy_src}/)
list(APPEND billy_runtime_sources ${CMAKE_CURRENT_SOURCE_DIR}/host/src/thread_priority.cpp)
list(APPEND billy_runtime_sources ${billy_fsr3_sources})
list(APPEND billy_runtime_sources ${CMAKE_CURRENT_SOURCE_DIR}/host/src/dsp_core.cpp ${CMAKE_CURRENT_SOURCE_DIR}/host/src/dsp_ax.cpp ${ipl_font_dir}/ipl_font.cpp)
list(APPEND billy_runtime_sources ${CMAKE_CURRENT_SOURCE_DIR}/recomp/src/rel.cpp)  # (linking the movie module again: rel_module.cpp)
if(ANDROID)  # the touch controller (android_touch.hpp)
    list(APPEND billy_runtime_sources ${billy_src}/android_touch.cpp)
endif()

function(billy_manifest target)
    if(MSVC)
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/billyhatcher/res/billyhatcher.manifest)
    elseif(WIN32)
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/billyhatcher/res/billyhatcher.rc)
    endif()
endfunction()

function(billy_game_target target)
    billy_manifest(${target})
    target_include_directories(${target} PRIVATE ${billy_src} ${CMAKE_CURRENT_SOURCE_DIR}/host/src ${CMAKE_CURRENT_SOURCE_DIR}/recomp/src)
    target_link_libraries(${target} PRIVATE qilin_rt qilin_dol qilin_disc qilin_host qilin_imgui SDL3::SDL3-static)
    target_compile_definitions(${target} PRIVATE BILLY_VERSION="${PROJECT_VERSION}")
    # The lifted code's floating point is the guest's, operation by operation: never fused
    # (GCC and Clang contract a*b+c into an FMA by default; MSVC's /fp:precise doesn't).
    if(NOT MSVC)
        target_compile_options(${target} PRIVATE -ffp-contract=off)
    endif()
    if(WIN32)
        target_link_libraries(${target} PRIVATE winmm)
    endif()
    if(MSVC)
        target_link_options(${target} PRIVATE /STACK:16777216)
        # Bounded: a lifted file's compiler takes up to about 1 GB.
        target_compile_options(${target} PRIVATE /MP6 /utf-8)
    elseif(WIN32)
        target_link_options(${target} PRIVATE -Wl,--stack,16777216)  # (MinGW: the same 16 MB main stack)
    endif()
endfunction()

if(QILIN_PLAYER_KIT)
    include(tools/player-kit/kit.cmake)  # the downloads' prebuilt runtime (billy_kit)
endif()
if(QILIN_DISC_IMAGE AND QILIN_IOS)
    message(FATAL_ERROR "iOS builds make the iOS kit only (QILIN_PLAYER_KIT=ON): the game is linked by its Xcode project (tools/player-kit/ios)")
elseif(QILIN_DISC_IMAGE)
    # A plan of its own (data/GEZE8P/plan.tsv): the OS, DVD, VI, PAD, CARD, SI and EXI
    # libraries are replaced by the native code in billyhatcher/src. --plans takes the disc's
    # own release's (data/<disc ID>/plan.tsv), or moves GEZE8P's to another release by shape.
    set(game_dir "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher/game")
    set(game_plan "${CMAKE_CURRENT_SOURCE_DIR}/data/GEZE8P/plan.tsv")
    set(game_sources "${game_dir}/table.cpp" "${game_dir}/replaced.cpp")
    foreach(index RANGE 0 31)
        if(index LESS 10)
            list(APPEND game_sources "${game_dir}/lifted_00${index}.cpp")
        else()
            list(APPEND game_sources "${game_dir}/lifted_0${index}.cpp")
        endif()
    endforeach()
    add_custom_command(OUTPUT "${game_dir}/complete.stamp"
        BYPRODUCTS "${game_dir}/functions.hpp" "${game_dir}/movie_rel.hpp" ${game_sources}
        COMMAND qilin lift "${disc_dol}" -o "${game_dir}" --files 32 --plans "${CMAKE_CURRENT_SOURCE_DIR}/data" --movie-disc "${QILIN_DISC_IMAGE}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${game_dir}/complete.stamp"
        DEPENDS qilin "${disc_dol}" "${game_plan}" "${QILIN_DISC_IMAGE}" VERBATIM)
    add_custom_target(billyhatcher_game_lift DEPENDS "${game_dir}/complete.stamp")
    add_executable(billyhatcher ${billy_runtime_sources} ${game_sources} "${dsp_source}")
    add_dependencies(billyhatcher billyhatcher_game_lift)
    billy_game_target(billyhatcher)
    target_include_directories(billyhatcher PRIVATE "${game_dir}")
    if(QILIN_SANITIZE AND NOT QILIN_SANITIZE_LIFTED)  # (CMakeLists.txt: the lifted code without them)
        set_source_files_properties(${game_sources} "${dsp_source}" PROPERTIES COMPILE_OPTIONS "-w;-fno-sanitize=all;-g0")
    else()
        set_source_files_properties(${game_sources} "${dsp_source}" PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w;/bigobj,-w>")
    endif()
    # One captured AX frame mixed again without the game: the DSP's host time and output (tests/dsp_bench.cpp).
    add_executable(billyhatcher_dsp_bench EXCLUDE_FROM_ALL billyhatcher/tests/dsp_bench.cpp host/src/dsp_core.cpp host/src/dsp_ax.cpp "${dsp_source}")
    target_include_directories(billyhatcher_dsp_bench PRIVATE ${billy_src} host/src)
    target_link_libraries(billyhatcher_dsp_bench PRIVATE qilin_warnings)
    if(MSVC)  # (symbols for its --profile)
        target_compile_options(billyhatcher_dsp_bench PRIVATE /Zi)
        target_link_options(billyhatcher_dsp_bench PRIVATE /DEBUG /OPT:REF /OPT:ICF)
        target_link_libraries(billyhatcher_dsp_bench PRIVATE dbghelp)
    endif()
elseif(NOT QILIN_IOS AND NOT ANDROID)  # (iOS: an app, linked by the iOS kit's Xcode project, tools/player-kit/check-ios-kit.sh; Android: android.cmake's library)
    # Compile and link the complete runtime without game data.
    add_executable(billyhatcher_runtime_check ${billy_runtime_sources} tools/player-kit/link_check.cpp
                   ${billy_src}/dsp_no_ucode.cpp)
    billy_game_target(billyhatcher_runtime_check)
    target_link_libraries(billyhatcher_runtime_check PRIVATE qilin_warnings)  # (the game's own sources, without lifted code)
endif()
if(NOT MSVC)
    set_source_files_properties(${billy_src}/renderer.cpp ${billy_src}/menu.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()

if(BUILD_TESTING)
    # The sound output on SDL's dummy driver (never heard): its queue, the latency setting, running dry.
    add_executable(qilin_audio_test host/tests/audio_callback_test.cpp)
    add_executable(qilin_audio_recovery_test host/tests/audio_recovery_test.cpp)
    target_link_libraries(qilin_audio_recovery_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_audio_recovery_test COMMAND qilin_audio_recovery_test)
    set_tests_properties(qilin_audio_recovery_test PROPERTIES TIMEOUT 60)
    target_link_libraries(qilin_audio_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_audio_test COMMAND qilin_audio_test)
    set_tests_properties(qilin_audio_test PROPERTIES TIMEOUT 120 ENVIRONMENT SDL_AUDIO_DRIVER=dummy)
    # The sound on a device of 16 kHz: audio.cpp built once more, told so by the test (never heard).
    add_executable(qilin_low_rate_device_test host/tests/low_rate_device_test.cpp host/src/audio.cpp)
    target_compile_definitions(qilin_low_rate_device_test PRIVATE SDL_GetAudioDeviceFormat=low_rate_device_format)
    target_link_libraries(qilin_low_rate_device_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_low_rate_device_test COMMAND qilin_low_rate_device_test)
    set_tests_properties(qilin_low_rate_device_test PROPERTIES TIMEOUT 60)
    # The bridge over a gap's edges and the silence fed through one (audio.hpp's AudioTransitions); no device.
    add_executable(qilin_audio_transition_test host/tests/audio_transition_test.cpp)
    target_include_directories(qilin_audio_transition_test PRIVATE host/include)
    target_link_libraries(qilin_audio_transition_test PRIVATE qilin_warnings)
    add_test(NAME qilin_audio_transition_test COMMAND qilin_audio_transition_test)
    add_executable(qilin_audio_band_limit_test host/tests/audio_band_limit_test.cpp)
    target_include_directories(qilin_audio_band_limit_test PRIVATE host/include)
    target_link_libraries(qilin_audio_band_limit_test PRIVATE qilin_warnings)
    add_test(NAME qilin_audio_band_limit_test COMMAND qilin_audio_band_limit_test)
    # Back and Start together open the menu; and the pads in Linux's own list of input devices.
    add_executable(qilin_menu_shortcut_test host/tests/menu_shortcut_test.cpp)
    target_include_directories(qilin_menu_shortcut_test PRIVATE host/include)
    target_link_libraries(qilin_menu_shortcut_test PRIVATE qilin_warnings)
    add_test(NAME qilin_menu_shortcut_test COMMAND qilin_menu_shortcut_test)
    # The data folder from BILLY_SAVE_DIR named in Japanese and with accents, with no UTF-8
    # manifest: created where it says, a file written and read back there.
    add_executable(qilin_paths_test host/tests/paths_test.cpp)
    target_link_libraries(qilin_paths_test PRIVATE qilin_host qilin_rt qilin_warnings)
    add_test(NAME qilin_paths_test COMMAND qilin_paths_test)
    if(WIN32)
        add_test(NAME qilin_paths_profile_test COMMAND qilin_paths_test --profile)
    endif()
    add_executable(billyhatcher_render_test billyhatcher/tests/render_test.cpp ${billy_src}/recorder.cpp ${billy_src}/latency.cpp
                   ${billy_src}/texture.cpp ${billy_src}/pack_names.cpp ${billy_src}/renderer.cpp ${billy_src}/priority.cpp host/src/thread_priority.cpp ${billy_src}/gpu.cpp
                   ${billy_src}/interp.cpp ${billy_src}/mtxtag.cpp ${billy_src}/hud.cpp ${billy_src}/profile.cpp ${billy_fsr3_sources})
    target_include_directories(billyhatcher_render_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_render_test PRIVATE qilin_dol qilin_host qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_render_test COMMAND billyhatcher_render_test)
    set_tests_properties(billyhatcher_render_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1500)
    # A benchmark's count of 0 (or "-1", or a word) is refused by name before anything is read (it was an
    # empty set of times: a median of nothing, a division by zero). Skipped, as the rest, without Vulkan 1.3.
    add_test(NAME billyhatcher_render_test_counts COMMAND billyhatcher_render_test --bench-pipe no-such-capture.dff 0)
    set_tests_properties(billyhatcher_render_test_counts PROPERTIES TIMEOUT 60
        PASS_REGULAR_EXPRESSION "--bench-pipe: \"0\" isn't a count" SKIP_REGULAR_EXPRESSION "skipped")
    set(billy_drawing_tests qilin_vktest qilin_padtest billyhatcher_render_test billyhatcher_scaled_copy_test)
    # The same with every renderer multisampled 4x (the menu's setting), as players may have it. Not
    # under the sanitizers: with ASan's leak check, lavapipe compiling every pipeline again took it
    # past 25 minutes in CI's job, and the render test's own multisampling checks run there still.
    if(NOT QILIN_SANITIZE)
        add_test(NAME billyhatcher_render_test_msaa COMMAND billyhatcher_render_test)
        set_tests_properties(billyhatcher_render_test_msaa PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1500 ENVIRONMENT "BILLY_MSAA=4")
        list(APPEND billy_drawing_tests billyhatcher_render_test_msaa)
        # What reads the depth and the constant alpha, as on a GPU without dual-source blending (many
        # phones): the depth has a stencil beside it there.
        add_test(NAME billyhatcher_no_dual_source_test COMMAND billyhatcher_render_test --no-dual-source-test)
        set_tests_properties(billyhatcher_no_dual_source_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 ENVIRONMENT "BILLY_MSAA=4")
        # And where the depth can't be resolved without the stencil.
        add_test(NAME billyhatcher_stencil_resolve_test COMMAND billyhatcher_render_test --no-dual-source-test)
        set_tests_properties(billyhatcher_stencil_resolve_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 ENVIRONMENT "BILLY_MSAA=4;BILLY_STENCIL_RESOLVE=1")
        list(APPEND billy_drawing_tests billyhatcher_no_dual_source_test billyhatcher_stencil_resolve_test)
    endif()
    add_test(NAME billyhatcher_scaled_copy_test COMMAND billyhatcher_render_test --scaled-copy-test)  # (the deflicker filter at 2x)
    set_tests_properties(billyhatcher_scaled_copy_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1500)
    add_test(NAME billyhatcher_mtxtag_test COMMAND billyhatcher_render_test --mtxtag-check)  # (the tagging loader writes the original's bytes)
    add_test(NAME billyhatcher_watch_test COMMAND billyhatcher_render_test --watch-test)  # (the texture cache's page watch; no GPU)
    add_test(NAME billyhatcher_pack_test COMMAND billyhatcher_render_test --pack-test)  # (texture packs: names, PNG files, dumps, replacements; no GPU)
    set_tests_properties(billyhatcher_pack_test PROPERTIES TIMEOUT 60)
    set_tests_properties(billyhatcher_watch_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    set_tests_properties(billyhatcher_mtxtag_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    # The command decoder and the vertex decoders, each layout checked (no GPU); then the compiled
    # decoders against the per-vertex one, and everything in the full layout.
    add_test(NAME billyhatcher_decode_test COMMAND billyhatcher_render_test --decode-test)
    add_test(NAME billyhatcher_decode_check_test COMMAND billyhatcher_render_test --decode-test)
    add_test(NAME billyhatcher_decode_full_test COMMAND billyhatcher_render_test --decode-test)
    set_tests_properties(billyhatcher_decode_test billyhatcher_decode_check_test billyhatcher_decode_full_test PROPERTIES TIMEOUT 60)
    set_tests_properties(billyhatcher_decode_check_test PROPERTIES ENVIRONMENT BILLY_CHECK_DECODE=1)
    set_tests_properties(billyhatcher_decode_full_test PROPERTIES ENVIRONMENT BILLY_FULL_VERTICES=1)
    # The pixel engine's token and draw-done interrupts, one per acknowledgement (no GPU needed).
    add_test(NAME billyhatcher_pe_test COMMAND billyhatcher_render_test --pe)
    set_tests_properties(billyhatcher_pe_test PROPERTIES TIMEOUT 60)
    add_test(NAME billyhatcher_list_copy_test COMMAND billyhatcher_render_test --list-copy)
    set_tests_properties(billyhatcher_list_copy_test PROPERTIES TIMEOUT 60)
    if(NOT MSVC)  # (Vulkan structures written {sType}, the rest zeroed, as the renderer's)
        set_source_files_properties(billyhatcher/tests/render_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    # The display's own test: a device, an offscreen picture (letterboxed, whole multiples, the CRT,
    # SMAA, FSR, a capture), read back. Skips (exit 77) where there's no Vulkan 1.3 device.
    add_executable(qilin_vktest host/tests/vktest.cpp)
    target_link_libraries(qilin_vktest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_vktest COMMAND qilin_vktest)
    set_tests_properties(qilin_vktest PROPERTIES SKIP_RETURN_CODE 77)
    # A controller reaches the game (SDL's virtual gamepad), at its player's place, quick taps too.
    # Headless (SDL's offscreen driver) unless QILIN_WINDOW_TESTS or QILIN_REQUIRE_GRAPHICS asks for a window.
    add_executable(qilin_padtest host/tests/padtest.cpp)
    target_link_libraries(qilin_padtest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_padtest COMMAND qilin_padtest)
    set_tests_properties(qilin_padtest PROPERTIES SKIP_RETURN_CODE 77)
    # The PNG reader and writer (image.hpp) against SDL's, with whole and damaged files.
    add_executable(qilin_image_test host/tests/image_test.cpp)
    target_link_libraries(qilin_image_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_image_test COMMAND qilin_image_test)
    set_tests_properties(qilin_image_test PROPERTIES TIMEOUT 60)
    # Frame times, the retrace rate a display is followed at, the next vblank, the surround decoder;
    # and a stick's dead zone and the press thresholds (no window, no GPU).
    add_executable(qilin_frame_times_test host/tests/frame_times_test.cpp)
    target_include_directories(qilin_frame_times_test PRIVATE host/include)
    target_link_libraries(qilin_frame_times_test PRIVATE qilin_warnings)
    add_test(NAME qilin_frame_times_test COMMAND qilin_frame_times_test)
    add_executable(qilin_analog_test host/tests/analog_test.cpp)
    target_include_directories(qilin_analog_test PRIVATE host/include)
    target_link_libraries(qilin_analog_test PRIVATE qilin_warnings)
    add_test(NAME qilin_analog_test COMMAND qilin_analog_test)
    # More environment for the tests that open a Vulkan device (VAR=value;...): CI's LeakSanitizer
    # run preloads the driver, so the loader's dlclose at vkDestroyInstance doesn't unmap it before
    # the leak check, which then can't name (or suppress) what the driver keeps.
    set(QILIN_GRAPHICS_TEST_ENV "" CACHE STRING "Extra environment for the tests that draw (VAR=value;...)")
    if(QILIN_GRAPHICS_TEST_ENV)
        set_property(TEST ${billy_drawing_tests} APPEND PROPERTY ENVIRONMENT ${QILIN_GRAPHICS_TEST_ENV})
    endif()

    add_executable(billyhatcher_threads_test billyhatcher/tests/threads_test.cpp ${billy_src}/threads.cpp ${billy_src}/os.cpp
                   ${billy_src}/restart.cpp ${billy_src}/priority.cpp host/src/thread_priority.cpp ${ipl_font_dir}/ipl_font.cpp)  # (os.cpp's __OSReadROM)
    target_include_directories(billyhatcher_threads_test PRIVATE ${billy_src} host/include)  # (priority.cpp: phone_cores.hpp)
    target_link_libraries(billyhatcher_threads_test PRIVATE qilin_dol qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_threads_test COMMAND billyhatcher_threads_test)
    foreach(language 0 1 4 5)  # the European console's SRAM: English, German, Italian, and one the disc hasn't
        add_test(NAME billyhatcher_pal_sram_test_${language} COMMAND billyhatcher_threads_test --pal-sram ${language})
        set_tests_properties(billyhatcher_pal_sram_test_${language} PROPERTIES TIMEOUT 60)
    endforeach()
    # The thread model's tests: 0.3 s on an idle computer, 107 s measured (2026-12-17, Wii Sports) while a
    # parallel build (-j 32 on 16 cores) loaded every core: each guest thread switch waits for a host thread
    # to be woken. 300 s leaves room for a slower runner.
    set_tests_properties(billyhatcher_threads_test PROPERTIES TIMEOUT 300)

    # The app in the background (background.hpp): the game's save finished first, then parked.
    add_executable(billyhatcher_background_test billyhatcher/tests/background_test.cpp)
    target_include_directories(billyhatcher_background_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_background_test PRIVATE qilin_warnings)
    add_test(NAME billyhatcher_background_test COMMAND billyhatcher_background_test)

    foreach(test settings input)
        add_executable(billyhatcher_${test}_test billyhatcher/tests/${test}_test.cpp ${billy_src}/${test}.cpp ${billy_src}/settings.cpp
                       host/src/cache_file.cpp)
        target_include_directories(billyhatcher_${test}_test PRIVATE ${billy_src} host/include)
        target_link_libraries(billyhatcher_${test}_test PRIVATE qilin_rt qilin_warnings)
        add_test(NAME billyhatcher_${test}_test COMMAND billyhatcher_${test}_test)
    endforeach()
    add_test(NAME billyhatcher_settings_folder_test COMMAND billyhatcher_settings_test --billy-ini-is-a-folder)
    set_tests_properties(billyhatcher_settings_folder_test PROPERTIES PASS_REGULAR_EXPRESSION "billy.ini is a folder, not the settings file"
                         FAIL_REGULAR_EXPRESSION "FAIL")

    # The settings menu in its languages: every text has its phrase (menu_text.hpp), and every page fits a
    # computer's window and, drawn as a phone or tablet has it, theirs. No window and no graphics card.
    if(NOT QILIN_IOS AND NOT ANDROID)
        add_executable(billyhatcher_menu_text_test billyhatcher/tests/menu_text_test.cpp)
        target_include_directories(billyhatcher_menu_text_test PRIVATE ${billy_src})
        target_link_libraries(billyhatcher_menu_text_test PRIVATE qilin_imgui qilin_warnings)
        add_test(NAME billyhatcher_menu_text_test COMMAND billyhatcher_menu_text_test ${CMAKE_SOURCE_DIR}/billyhatcher/src ${CMAKE_SOURCE_DIR}/host ${CMAKE_SOURCE_DIR}/runtime)
        foreach(test billyhatcher_menu_layout_test billyhatcher_menu_layout_phone_test)
            add_executable(${test} billyhatcher/tests/menu_layout_test.cpp ${billy_src}/settings.cpp ${billy_src}/save_history.cpp)
            target_include_directories(${test} PRIVATE ${billy_src})
            target_link_libraries(${test} PRIVATE qilin_host qilin_imgui qilin_dol qilin_rt SDL3::SDL3-static qilin_warnings)
            add_test(NAME ${test} COMMAND ${test})
        endforeach()
        target_compile_definitions(billyhatcher_menu_layout_phone_test PRIVATE QILIN_MENU_HANDHELD=1)
        if(NOT MSVC)  # menu.cpp's Vulkan structures, {sType} with the rest zeroed
            set_source_files_properties(billyhatcher/tests/menu_layout_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
        endif()
    endif()

    add_executable(billyhatcher_card_test billyhatcher/tests/card_test.cpp ${billy_src}/card.cpp ${billy_src}/later.cpp
                   ${billy_src}/save_history.cpp)
    target_include_directories(billyhatcher_card_test PRIVATE ${billy_src} host/include)
    target_link_libraries(billyhatcher_card_test PRIVATE qilin_dol qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_card_test COMMAND billyhatcher_card_test)
    add_test(NAME billyhatcher_card_off_thread_test COMMAND billyhatcher_card_test --off-thread)  # its files on a thread of their own, as in play
    set_tests_properties(billyhatcher_card_off_thread_test PROPERTIES TIMEOUT 120)
    if(WIN32)
        add_test(NAME billyhatcher_card_deep_test COMMAND billyhatcher_card_test --deep)  # a data folder past Windows' usual length limit
    endif()

    add_test(NAME billyhatcher_threads_test_shutdown COMMAND billyhatcher_threads_test)
    set_tests_properties(billyhatcher_threads_test_shutdown PROPERTIES TIMEOUT 300 ENVIRONMENT THREADS_TEST_LEAVE=shutdown
                         PASS_REGULAR_EXPRESSION "the game chose the console's menu: closing" FAIL_REGULAR_EXPRESSION "FAIL")
    add_test(NAME billyhatcher_threads_test_restart COMMAND billyhatcher_threads_test)
    set_tests_properties(billyhatcher_threads_test_restart PROPERTIES TIMEOUT 300 ENVIRONMENT THREADS_TEST_LEAVE=restart
                         PASS_REGULAR_EXPRESSION "all passed after OSResetSystem started the program again" FAIL_REGULAR_EXPRESSION "FAIL")

    add_executable(billyhatcher_dsp_dma_test billyhatcher/tests/dsp_dma_test.cpp host/src/dsp_core.cpp)
    target_include_directories(billyhatcher_dsp_dma_test PRIVATE host/src)
    target_link_libraries(billyhatcher_dsp_dma_test PRIVATE qilin_warnings)
    add_test(NAME billyhatcher_dsp_dma_test COMMAND billyhatcher_dsp_dma_test)

    # The audio DMA's registers and clock and the AI's sample counter (dsp.cpp), without the game's
    # microcode or a host device.
    add_executable(billyhatcher_audio_dma_test billyhatcher/tests/audio_dma_test.cpp ${billy_src}/dsp.cpp ${billy_src}/dsp_trace.cpp
                   ${billy_src}/dsp_no_ucode.cpp host/src/dsp_core.cpp host/src/dsp_ax.cpp)
    target_include_directories(billyhatcher_audio_dma_test PRIVATE ${billy_src} host/src)
    target_link_libraries(billyhatcher_audio_dma_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_audio_dma_test COMMAND billyhatcher_audio_dma_test)

    # The DSP's boot and control (dsp.cpp) with two small microcodes of the test's own; and what must
    # stop with a message, each by the text it has to have.
    add_executable(billyhatcher_dsp_control_test billyhatcher/tests/dsp_control_test.cpp ${billy_src}/dsp.cpp ${billy_src}/dsp_trace.cpp
                   host/src/dsp_core.cpp host/src/dsp_ax.cpp)
    target_include_directories(billyhatcher_dsp_control_test PRIVATE ${billy_src} host/src)
    target_link_libraries(billyhatcher_dsp_control_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_dsp_control_test COMMAND billyhatcher_dsp_control_test)
    foreach(stop name:12345678 parameter:80F3D002 place:00000123 data:00000456 "program:62 bytes at 00100000" rom:8123)
        string(REPLACE ":" ";" stop "${stop}")
        list(GET stop 0 what)
        list(GET stop 1 text)
        add_test(NAME billyhatcher_dsp_control_test_${what} COMMAND billyhatcher_dsp_control_test ${what})
        set_tests_properties(billyhatcher_dsp_control_test_${what} PROPERTIES PASS_REGULAR_EXPRESSION "${text}")
    endforeach()

    # The DVD replacements over a small synthetic disc image (later.cpp: DVDCancelAsync's callback).
    add_executable(billyhatcher_dvd_test billyhatcher/tests/dvd_test.cpp ${billy_src}/dvd.cpp ${billy_src}/later.cpp ${billy_src}/priority.cpp host/src/thread_priority.cpp)
    target_include_directories(billyhatcher_dvd_test PRIVATE ${billy_src} host/include)  # (priority.cpp: phone_cores.hpp)
    target_link_libraries(billyhatcher_dvd_test PRIVATE qilin_dol qilin_rt qilin_disc qilin_warnings Threads::Threads)  # (dvd.cpp's reader thread)
    add_test(NAME billyhatcher_dvd_test COMMAND billyhatcher_dvd_test)

    # The other devices over synthetic guest memory (tests/device_harness.hpp stands in for the OS).
    add_executable(billyhatcher_pad_test billyhatcher/tests/pad_test.cpp ${billy_src}/pad.cpp ${billy_src}/later.cpp
                   ${billy_src}/latency.cpp)
    target_include_directories(billyhatcher_pad_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_pad_test PRIVATE qilin_dol qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_pad_test COMMAND billyhatcher_pad_test)
    # The Android touch controller's bridge (android_touch.cpp) without Android: what PADRead gets.
    add_executable(billyhatcher_touch_test billyhatcher/tests/touch_test.cpp ${billy_src}/android_touch.cpp)
    target_include_directories(billyhatcher_touch_test PRIVATE ${billy_src} host/include)
    target_link_libraries(billyhatcher_touch_test PRIVATE qilin_warnings)
    add_test(NAME billyhatcher_touch_test COMMAND billyhatcher_touch_test)
    # (With an ARAM block of its own: the real one is the audio layer's.)
    add_executable(billyhatcher_ar_test billyhatcher/tests/ar_test.cpp ${billy_src}/ar.cpp ${billy_src}/exi.cpp ${billy_src}/later.cpp)
    target_include_directories(billyhatcher_ar_test PRIVATE ${billy_src})
    target_compile_definitions(billyhatcher_ar_test PRIVATE BILLY_DEVICES_STANDALONE)
    target_link_libraries(billyhatcher_ar_test PRIVATE qilin_dol qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_ar_test COMMAND billyhatcher_ar_test)
    add_test(NAME billyhatcher_ar_free_test COMMAND billyhatcher_ar_test --free-too-many)
    set_tests_properties(billyhatcher_ar_free_test PROPERTIES PASS_REGULAR_EXPRESSION "ARFree with no block allocated" FAIL_REGULAR_EXPRESSION "FAIL")
    add_test(NAME billyhatcher_exi_unwired_test COMMAND billyhatcher_ar_test --unwired)
    set_tests_properties(billyhatcher_exi_unwired_test PROPERTIES PASS_REGULAR_EXPRESSION "EXIGetID\\(1, 1\\): there is no such port" FAIL_REGULAR_EXPRESSION "FAIL")

    add_executable(billyhatcher_save_history_test billyhatcher/tests/save_history_test.cpp ${billy_src}/save_history.cpp)
    target_include_directories(billyhatcher_save_history_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_save_history_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_save_history_test COMMAND billyhatcher_save_history_test)

    # The GPU command stream's scan (the display lists copied as called): in pieces as a byte at a time.
    add_executable(billyhatcher_command_scan_test billyhatcher/tests/command_scan_test.cpp)
    target_include_directories(billyhatcher_command_scan_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_command_scan_test PRIVATE qilin_warnings)
    add_test(NAME billyhatcher_command_scan_test COMMAND billyhatcher_command_scan_test)
    set_tests_properties(billyhatcher_command_scan_test PROPERTIES TIMEOUT 60)

    add_executable(billyhatcher_guest_clock_test billyhatcher/tests/guest_clock_test.cpp)
    target_include_directories(billyhatcher_guest_clock_test PRIVATE ${billy_src})
    target_link_libraries(billyhatcher_guest_clock_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME billyhatcher_guest_clock_test COMMAND billyhatcher_guest_clock_test)
    set_tests_properties(billyhatcher_guest_clock_test PROPERTIES TIMEOUT 60)

    # One copy of the game to a data folder (paths.hpp's lock).
    add_executable(billyhatcher_folder_lock_test billyhatcher/tests/folder_lock_test.cpp)
    target_link_libraries(billyhatcher_folder_lock_test PRIVATE qilin_host qilin_warnings)
    add_test(NAME billyhatcher_folder_lock_test COMMAND billyhatcher_folder_lock_test)

    if(WIN32)  # the manifest at work: paths in any script through the narrow APIs
        add_executable(billyhatcher_utf8_paths_test billyhatcher/tests/utf8_paths_test.cpp)
        target_link_libraries(billyhatcher_utf8_paths_test PRIVATE qilin_warnings)
        billy_manifest(billyhatcher_utf8_paths_test)
        add_test(NAME billyhatcher_utf8_paths_test COMMAND billyhatcher_utf8_paths_test)
    endif()
    # The widened picture without the game: the setter's wrapper, which frames are wide, the HUD's placing.
    add_executable(billyhatcher_enhance_test billyhatcher/tests/enhance_test.cpp ${billy_src}/enhance.cpp ${billy_src}/hud.cpp
                   ${billy_src}/recorder.cpp ${billy_src}/latency.cpp ${billy_src}/texture.cpp ${billy_src}/pack_names.cpp ${billy_src}/priority.cpp host/src/thread_priority.cpp)
    target_include_directories(billyhatcher_enhance_test PRIVATE ${billy_src} host/include)
    target_link_libraries(billyhatcher_enhance_test PRIVATE qilin_dol qilin_rt qilin_host qilin_warnings)  # (texture.cpp's packs: PNG files)
    add_test(NAME billyhatcher_enhance_test COMMAND billyhatcher_enhance_test)

    # Texture packs with the names packs made for Dolphin have.
    add_executable(billyhatcher_pack_names_test billyhatcher/tests/pack_names_test.cpp ${billy_src}/pack_names.cpp)
    target_include_directories(billyhatcher_pack_names_test PRIVATE ${billy_src} host/include)
    target_link_libraries(billyhatcher_pack_names_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_pack_names_test COMMAND billyhatcher_pack_names_test)

    # Pictures between frames: which older state a state's texture matrices blend from (frames made by hand; no GPU).
    add_executable(billyhatcher_interp_test billyhatcher/tests/interp_test.cpp ${billy_src}/interp.cpp)
    target_include_directories(billyhatcher_interp_test PRIVATE ${billy_src} host/include)
    target_link_libraries(billyhatcher_interp_test PRIVATE qilin_dol qilin_rt qilin_warnings)
    add_test(NAME billyhatcher_interp_test COMMAND billyhatcher_interp_test)
endif()

# The threads a picture waits for, ahead of the rest (thread_priority.hpp).
add_executable(qilin_thread_priority_test host/tests/thread_priority_test.cpp host/src/thread_priority.cpp)
target_include_directories(qilin_thread_priority_test PRIVATE host/include)
target_link_libraries(qilin_thread_priority_test PRIVATE qilin_warnings Threads::Threads ${CMAKE_DL_LIBS})
add_test(NAME qilin_thread_priority_test COMMAND qilin_thread_priority_test)
add_test(NAME qilin_thread_priority_off_test COMMAND qilin_thread_priority_test off)
set_tests_properties(qilin_thread_priority_off_test PROPERTIES ENVIRONMENT "QILIN_PRIORITY=normal")
