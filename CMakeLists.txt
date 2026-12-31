cmake_minimum_required(VERSION 3.25)
# iPadOS and iOS (-DCMAKE_SYSTEM_NAME=iOS, tools/player-kit/ios.cmake): iOS 16,
# the oldest the iOS kit is built for (tools/player-kit/ios/README-ios.txt.in).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0 CACHE STRING "oldest iOS the runtime runs on")
endif()
# macOS: macOS 14.5, the oldest the download is for (README.md; Xcode 16's command line
# tools, which compile the game on the player's Mac, need it too). Without it, everything was
# built for the build machine's own macOS: a release made on a newer Mac held a launcher,
# tools and kit library that a Mac on 14.5 refused or linked with warnings
# (tools/player-kit/check-macos.sh checks each binary's minimum). Set before project(),
# which reads it, for a build on a Mac for the Mac itself.
if(CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin") AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 14.5 CACHE STRING "oldest macOS the runtime runs on")
endif()
project(BillyHatcherQilinRecomp VERSION 0.7.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++ modules anywhere: without this, Ninja builds scan every C++ source for them with
# clang-scan-deps (a second pass over each lifted file), which zig's Clang doesn't have.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
# The oldest compilers with the C++23 language and library features used (std::expected,
# std::print, std::format): GCC 14, Clang 19, Xcode 16 (AppleClang 16), Visual Studio 2022 17.10.
# Said here rather than by an error deep in a standard header.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old: C++23 <print> needs GCC 14 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Clang 19 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Xcode 16 or newer")
elseif(MSVC AND MSVC_VERSION LESS 1940)
    message(FATAL_ERROR "MSVC ${MSVC_VERSION} is too old: needs Visual Studio 2022 17.10 or newer")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "QilinRecomp requires a 64-bit host")
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(QILIN_VULKAN "Build the Vulkan 1.3 host" ON)
option(QILIN_NATIVE "Optimize for the local CPU with GCC/Clang" OFF)
option(QILIN_WERROR "Treat warnings in this project's own code as errors (CI)" OFF)
# Symbols for BILLY_PROFILE's report on Windows (tools/analysis/profile_report.py): with MSVC,
# everything is compiled with /Zi and linked with /DEBUG, beside the executable's PDB. /OPT:REF
# and /OPT:ICF, which /DEBUG would turn off, are kept, so the code is the release build's. Off:
# the builds that are shipped have none.
option(QILIN_PROFILE_SYMBOLS "MSVC: a PDB for the profiler's report (/Zi, /DEBUG; the same code)" OFF)
if(MSVC AND QILIN_PROFILE_SYMBOLS)
    add_compile_options(/Zi)
    add_link_options(/DEBUG /OPT:REF /OPT:ICF)
endif()
# Sanitizers (GCC and Clang): -DQILIN_SANITIZE=address,undefined builds everything with them, and
# the first report stops the program. The code lifted from the game is left out unless
# QILIN_SANITIZE_LIFTED is on (32 large files: several times the build time); the lifter's output
# is covered either way by the differential tests, whose lifted code always gets them. (As Mario
# Kart: Double Dash!! QilinRecomp's; CI's sanitize and tsan jobs use it.)
set(QILIN_SANITIZE "" CACHE STRING "Sanitizers to build with, e.g. address,undefined (GCC, Clang)")
option(QILIN_SANITIZE_LIFTED "With QILIN_SANITIZE: the game's lifted code too" OFF)
if(QILIN_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "QILIN_SANITIZE is for GCC and Clang")
    endif()
    add_compile_options(-fsanitize=${QILIN_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${QILIN_SANITIZE})
endif()
# iPadOS and iOS: the game's runtime only (the iOS kit, for the Mac download's
# "Play on iPad"), for a device or the Simulator. QILIN_IOS is defined for every
# compile: the host layer's iOS side (host/src/ios.cpp), the disc from the app's
# Documents (billyhatcher/src/main.cpp). Other systems are unchanged.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(QILIN_IOS ON)
    add_compile_definitions(QILIN_IOS=1)
else()
    set(QILIN_IOS OFF)
endif()
# Android (the NDK's toolchain): the experimental Android kit only, arm64-v8a
# (tools/player-kit/android.cmake), or x86_64 for the on-device builder's
# self-test APK, which CI runs in an x86_64 emulator (build-android-apk.sh). QILIN_ANDROID is defined for every compile: the
# host layer's Android side (the app's files folder, the whole screen), the game's
# own thread and touch controller (billyhatcher/src/main.cpp, android_touch.cpp).
if(ANDROID)
    if(NOT CMAKE_ANDROID_ARCH_ABI MATCHES "^(arm64-v8a|x86_64)$")
        message(FATAL_ERROR "the experimental Android kit supports arm64-v8a (and x86_64, for CI's self-test) only")
    endif()
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    add_compile_definitions(QILIN_ANDROID=1)
endif()
include(CTest)
find_package(Threads REQUIRED)

# The guest has explicit fused instructions. Preserve the rounding of ordinary
# multiplies and adds even in an optimized host build.
add_library(qilin_warnings INTERFACE)
if(MSVC)
    target_compile_options(qilin_warnings INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /fp:precise)
    target_compile_definitions(qilin_warnings INTERFACE _CRT_SECURE_NO_WARNINGS)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -ffp-contract=off)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE -Werror)
    endif()
    if(QILIN_NATIVE)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            target_compile_options(qilin_warnings INTERFACE -mcpu=native)
        else()
            target_compile_options(qilin_warnings INTERFACE -march=native)
        endif()
    endif()
endif()

add_library(qilin_dol STATIC recomp/src/dol.cpp recomp/src/sha256.cpp recomp/src/builds.cpp recomp/src/sdk_match.cpp)
target_include_directories(qilin_dol PUBLIC recomp/src)
target_link_libraries(qilin_dol PRIVATE qilin_warnings)

# ---- Compressed disc images (compressed_disc.hpp): GCZ, WIA and RVZ, read in place ----
# The decompressors come from libchdr (BSD-3-Clause) v0.3.0, fetched and
# pinned as in Toy Commander, of which only the libraries it bundles are built:
# the LZMA SDK's decoder (public domain; LZMA, and LZMA2's chunks on top of
# it), miniz (Unlicense; zlib, for GCZ) and zstd's decompressor (taken under
# its BSD licence; RVZ). Its own CMake project is added by hand (SOURCE_SUBDIR
# points nowhere) so its test programs stay out of the build; its CHD library
# is never built (nothing links it). Runtime code: no std::format.
include(FetchContent)
include(cmake/fetch_file.cmake)
qilin_declare_archive(libchdr https://github.com/rtissera/libchdr/archive/93d8c239ff0d4e8d7722985992649fce12d2463b.tar.gz
    f38fb1b3e907c8927271a57ad6e3c02347eaa2d5803f910880b4b3c3021b3657
    SOURCE_SUBDIR no-cmake)
FetchContent_MakeAvailable(libchdr)
set(qilin_saved_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
set(WITH_SYSTEM_ZLIB OFF CACHE BOOL "" FORCE)
set(WITH_SYSTEM_ZSTD OFF CACHE BOOL "" FORCE)
set(WITH_LZMA_ASM OFF CACHE BOOL "" FORCE)  # plain C: no assembler needed on any target
add_subdirectory(${libchdr_SOURCE_DIR} ${libchdr_BINARY_DIR} EXCLUDE_FROM_ALL SYSTEM)
set(BUILD_SHARED_LIBS ${qilin_saved_shared})
# bzip2 is a separate dependency for WIA and RVZ. Build the library only.
qilin_declare_archive(bzip2 https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
    ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
    SOURCE_SUBDIR no-cmake)
FetchContent_MakeAvailable(bzip2)
add_library(qilin_bzip2 STATIC
    ${bzip2_SOURCE_DIR}/blocksort.c ${bzip2_SOURCE_DIR}/huffman.c
    ${bzip2_SOURCE_DIR}/crctable.c ${bzip2_SOURCE_DIR}/randtable.c
    ${bzip2_SOURCE_DIR}/compress.c ${bzip2_SOURCE_DIR}/decompress.c
    ${bzip2_SOURCE_DIR}/bzlib.c)
target_include_directories(qilin_bzip2 SYSTEM PUBLIC ${bzip2_SOURCE_DIR})
# bzlib.h uses DLL function pointers on Windows unless BZ_EXPORT is defined.
target_compile_definitions(qilin_bzip2 PUBLIC
    $<$<PLATFORM_ID:Windows>:BZ_EXPORT;NOMINMAX>)
configure_file("${bzip2_SOURCE_DIR}/LICENSE" "${CMAKE_BINARY_DIR}/_deps/bzip2-LICENSE.txt" COPYONLY)
set(QILIN_DECOMPRESSORS chdr-lzma miniz zstd qilin_bzip2)
foreach(library IN LISTS QILIN_DECOMPRESSORS)
    set_target_properties(${library} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(MSVC)
        target_compile_options(${library} PRIVATE /W0)  # third-party code: its warnings aren't ours
    else()
        target_compile_options(${library} PRIVATE -w)
    endif()
endforeach()
add_library(qilin_compressed STATIC disc/src/compressed_disc.cpp disc/src/unpack.cpp disc/src/zip_member.cpp)
target_include_directories(qilin_compressed PUBLIC disc/src)
target_include_directories(qilin_compressed SYSTEM PRIVATE ${libchdr_SOURCE_DIR}/deps/lzma-25.01/include
                           ${libchdr_SOURCE_DIR}/deps/miniz-3.1.1 ${libchdr_SOURCE_DIR}/deps/zstd-1.5.7)
target_link_libraries(qilin_compressed PRIVATE ${QILIN_DECOMPRESSORS} qilin_warnings)
set_target_properties(qilin_compressed PROPERTIES POSITION_INDEPENDENT_CODE ON)
# What the disc library adds to the player kit's archive (its kit_libraries).
set(QILIN_DISC_LIBRARIES qilin_compressed ${QILIN_DECOMPRESSORS})
# zstd's licence text, which libchdr's copy of its code doesn't carry: for the
# downloads' LICENSES folder (libchdr's LICENSE.txt, the LZMA SDK's LICENSE and
# miniz's notice at the top of miniz.c are in ${libchdr_SOURCE_DIR}).
set(QILIN_ZSTD_LICENSE "${CMAKE_BINARY_DIR}/_deps/zstd-LICENSE.txt")
include(cmake/pinned_sources.cmake)  # (qilin_fetch_file: tried again where a server refuses)
qilin_fetch_file(https://raw.githubusercontent.com/facebook/zstd/v1.5.7/LICENSE "${QILIN_ZSTD_LICENSE}"
               7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8)

add_library(qilin_disc STATIC disc/src/container.cpp disc/src/disc.cpp disc/src/file.cpp disc/src/image_check.cpp disc/src/tools.cpp)
target_include_directories(qilin_disc PUBLIC disc/include)
target_link_libraries(qilin_disc PRIVATE qilin_compressed qilin_warnings)

add_library(qilin_identify STATIC recomp/src/identify.cpp)
target_include_directories(qilin_identify PUBLIC recomp/src)
target_link_libraries(qilin_identify PUBLIC qilin_dol qilin_disc PRIVATE qilin_compressed qilin_warnings)

add_library(qilin_core STATIC recomp/src/dol_json.cpp recomp/src/decoder.cpp
    recomp/src/cfg.cpp recomp/src/lift.cpp recomp/src/idle.cpp recomp/src/rel.cpp)
target_link_libraries(qilin_core PUBLIC qilin_dol PRIVATE qilin_warnings)

add_library(qilin_rt STATIC runtime/src/memory.cpp runtime/src/system.cpp runtime/src/report.cpp runtime/src/file.cpp
            runtime/src/fine_condition.cpp
            runtime/src/writes_under_way.cpp)
target_include_directories(qilin_rt PUBLIC runtime/include)
target_link_libraries(qilin_rt PRIVATE qilin_warnings)
if(ANDROID)
    target_link_libraries(qilin_rt PUBLIC log)  # (system.cpp: the log's lines to logcat as well)
endif()

add_executable(qilin recomp/src/main.cpp)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
target_link_libraries(qilin PRIVATE qilin_core qilin_identify qilin_warnings)

add_executable(qilin-dsp recomp/src/dsp/dsplift.cpp)
target_link_libraries(qilin-dsp PRIVATE qilin_dol qilin_warnings)

add_library(qilin_dsp_core STATIC host/src/dsp_core.cpp host/src/dsp_ax.cpp)
target_include_directories(qilin_dsp_core PUBLIC host/src)
target_link_libraries(qilin_dsp_core PRIVATE qilin_warnings)

add_executable(qilin_disc_tool disc/src/main.cpp)
set_target_properties(qilin_disc_tool PROPERTIES OUTPUT_NAME qilin-disc)
target_link_libraries(qilin_disc_tool PRIVATE qilin_disc qilin_dol qilin_warnings)
if(WIN32)
    target_link_libraries(qilin PRIVATE shell32)
    target_link_libraries(qilin_disc_tool PRIVATE shell32)
endif()

set(QILIN_DISC_IMAGE "" CACHE FILEPATH "Local Billy Hatcher USA disc image")
if(QILIN_DISC_IMAGE)
    set(disc_dol "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher/main.dol")
    add_custom_command(OUTPUT "${disc_dol}"
        COMMAND qilin identify "${QILIN_DISC_IMAGE}" --json
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher"
        COMMAND qilin_disc_tool dol "${QILIN_DISC_IMAGE}" "${disc_dol}"
        DEPENDS qilin qilin_disc_tool "${QILIN_DISC_IMAGE}" VERBATIM)
    set(dsp_source "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher/dsp_ucode.cpp")
    add_custom_command(OUTPUT "${dsp_source}"
        COMMAND qilin-dsp lift "${disc_dol}" -o "${dsp_source}"
        DEPENDS qilin-dsp "${disc_dol}" VERBATIM)
    if(BUILD_TESTING)
        add_test(NAME billyhatcher_identify_usa COMMAND qilin identify "${QILIN_DISC_IMAGE}"
            --json --build "Billy Hatcher and the Giant Egg (USA)")
        # The shapes find every place of GEZE8P's table where it has it, also as another
        # release would be found (builds.hpp, sdk_match.hpp; docs/design.md "Builds and regions").
        add_test(NAME billyhatcher_sdk_usa COMMAND qilin sdk "${disc_dol}" -o "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher/sdk-places.txt")
        add_test(NAME qilin_build_test_usa COMMAND qilin_build_test "${disc_dol}")
    endif()
endif()

if(QILIN_VULKAN)
    include(FetchContent)
    FetchContent_Declare(VulkanHeaders
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON)
    FetchContent_Declare(volk
        GIT_REPOSITORY https://github.com/zeux/volk.git
        GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(VulkanHeaders volk)
    add_library(qilin_volk STATIC "${volk_SOURCE_DIR}/volk.c")
    target_include_directories(qilin_volk SYSTEM PUBLIC "${volk_SOURCE_DIR}")
    target_compile_definitions(qilin_volk PUBLIC VK_NO_PROTOTYPES)
    target_link_libraries(qilin_volk PUBLIC Vulkan::Headers ${CMAKE_DL_LIBS})
    if(QILIN_IOS)
        # MoltenVK is linked in statically (an iOS app can't load a library of
        # its own), and its library defines every Vulkan function under its own
        # name: volk's pointers of the same names go into namespace volk
        # (VOLK_NAMESPACE, which compiles volk.c as C++), and volk is given
        # MoltenVK's vkGetInstanceProcAddr (host/src/moltenvk.cpp). The window's
        # surface is a Metal layer's (VK_EXT_metal_surface).
        set_source_files_properties("${volk_SOURCE_DIR}/volk.c" PROPERTIES LANGUAGE CXX)
        target_compile_definitions(qilin_volk PUBLIC VOLK_NAMESPACE VK_USE_PLATFORM_METAL_EXT)
    endif()
    # A GLSL compiler for tools/build_shaders.py (the SPIR-V is committed: only
    # someone changing a shader needs one). Off by default; with it on, the
    # qilin_shader_compiler target builds Khronos's, pinned to the version that
    # compiled the committed SPIR-V, and the script finds it.
    option(QILIN_SHADER_COMPILER "Build glslang, to regenerate the committed SPIR-V" OFF)
    if(QILIN_SHADER_COMPILER)
        set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
        set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
        set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
        set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
        set(ENABLE_GLSLANG_BINARIES ON CACHE BOOL "" FORCE)
        set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(glslang GIT_REPOSITORY https://github.com/KhronosGroup/glslang GIT_TAG 15.1.0 GIT_SHALLOW ON
                             EXCLUDE_FROM_ALL)
        FetchContent_MakeAvailable(glslang)
        add_custom_target(qilin_shader_compiler DEPENDS glslang-standalone)
    endif()
endif()

# The downloads' launcher (tools/player-kit/launcher, the same files in every Qilin
# project: ADOPTING.md there): its core and tests here, its program in
# billyhatcher.cmake (qilin_launcher_program, where SDL3 and Dear ImGui are known).
# Before the game: it enables the resource compiler on Windows.
set(QILIN_LAUNCHER_QILIN qilin)
include(tools/player-kit/launcher/launcher.cmake)
target_link_libraries(qilin_launcher_core PRIVATE Threads::Threads)
if(TARGET qilin_launcher_build_test)
    add_dependencies(qilin_launcher_build_test qilin qilin_launcher_stub)
endif()

option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit/kit.cmake): the downloads' prebuilt runtime" OFF)
if(QILIN_VULKAN)
    include(billyhatcher/billyhatcher.cmake)
elseif(QILIN_PLAYER_KIT)
    message(FATAL_ERROR "the player kit needs the game's runtime: QILIN_VULKAN=ON")
endif()

if(BUILD_TESTING)
    # A download tried again, its SHA-256 checked, and a clear stop after the last try (local files only).
    add_executable(qilin_cache_file_test host/tests/cache_file_test.cpp host/src/cache_file.cpp)
    target_include_directories(qilin_cache_file_test PRIVATE host/include runtime/include)
    target_link_libraries(qilin_cache_file_test PRIVATE qilin_warnings)
    add_test(NAME qilin_cache_file_test COMMAND qilin_cache_file_test)
    # A lost window surface, pictures that don't reach the window, a remembered place (window_watch.hpp).
    add_executable(qilin_window_watch_test host/tests/window_watch_test.cpp)
    target_include_directories(qilin_window_watch_test PRIVATE host/include)
    target_link_libraries(qilin_window_watch_test PRIVATE qilin_warnings)
    add_test(NAME qilin_window_watch_test COMMAND qilin_window_watch_test)
    # The file thread the settings, F9 captures and F12 screenshots are written on in play (file_worker.hpp).
    find_package(Threads REQUIRED)
    add_executable(qilin_file_worker_test host/tests/file_worker_test.cpp)
    target_include_directories(qilin_file_worker_test PRIVATE host/include)
    target_link_libraries(qilin_file_worker_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
    add_test(NAME qilin_file_worker_test COMMAND qilin_file_worker_test)
    set_tests_properties(qilin_file_worker_test PROPERTIES TIMEOUT 60)
    # Signing out of Windows, as its messages tell the program's hidden window (quit_request.hpp).
    add_executable(qilin_quit_request_test host/tests/quit_request_test.cpp host/src/quit_request.cpp)
    target_include_directories(qilin_quit_request_test PRIVATE host/include)
    target_link_libraries(qilin_quit_request_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME qilin_quit_request_test COMMAND qilin_quit_request_test)
    set_tests_properties(qilin_quit_request_test PROPERTIES TIMEOUT 60)
    # The F9 archive and its PNGs (capture.hpp), made on the file thread as on the one that presents.
    add_executable(qilin_capture_test host/tests/capture_test.cpp host/src/capture.cpp host/src/png_write.cpp)
    target_include_directories(qilin_capture_test PRIVATE host/include)
    target_link_libraries(qilin_capture_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME qilin_capture_test COMMAND qilin_capture_test)
    set(dsp_synth "${CMAKE_CURRENT_BINARY_DIR}/dsp_test/dsp_synth.cpp")
    set(dsp_fixture "${CMAKE_CURRENT_SOURCE_DIR}/host/tests/dsp_synth.txt")
    add_custom_command(OUTPUT "${dsp_synth}"
        COMMAND qilin-dsp lift --words "${dsp_fixture}" --roots 00e8,00ea,011b,012d -o "${dsp_synth}"
        DEPENDS qilin-dsp "${dsp_fixture}" VERBATIM)
    add_executable(qilin_dsp_test host/tests/dsp_test.cpp "${dsp_synth}")
    target_link_libraries(qilin_dsp_test PRIVATE qilin_dsp_core qilin_warnings)
    set_source_files_properties("${dsp_synth}" PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>")
    add_test(NAME qilin_dsp_test COMMAND qilin_dsp_test)
    # The DSP lifter's flag liveness, on small programs of its own.
    add_test(NAME qilin_dsp_lift_test COMMAND qilin-dsp selftest)

    add_executable(qilin_guest_clock_test runtime/tests/guest_clock_test.cpp)
    target_include_directories(qilin_guest_clock_test PRIVATE runtime/src)
    target_link_libraries(qilin_guest_clock_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME qilin_guest_clock_test COMMAND qilin_guest_clock_test)
    set_tests_properties(qilin_guest_clock_test PROPERTIES TIMEOUT 60)

    # A condition variable whose timed waits sleep on Windows too (fine_condition.hpp).
    add_executable(qilin_fine_condition_test runtime/tests/fine_condition_test.cpp)
    target_link_libraries(qilin_fine_condition_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
    add_test(NAME qilin_fine_condition_test COMMAND qilin_fine_condition_test)
    set_tests_properties(qilin_fine_condition_test PROPERTIES TIMEOUT 60)

    # The runtime's file helpers and option parsing (saves, settings, frame dumps, BILLY_* values).
    add_executable(qilin_rt_file_test runtime/tests/file_options_test.cpp)
    target_link_libraries(qilin_rt_file_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME qilin_rt_file_test COMMAND qilin_rt_file_test)
    set_tests_properties(qilin_rt_file_test PROPERTIES TIMEOUT 60)
    # The same run, judged by what it says: an option's value that doesn't read is told, by name.
    add_test(NAME qilin_rt_option_messages_test COMMAND qilin_rt_file_test)
    set_tests_properties(qilin_rt_option_messages_test PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION
        "QILIN_TEST_COUNT: \"10s\" isn't a whole number from 0: left at its default.*QILIN_TEST_SPEED: \"fast\" isn't a number")

    # The crash handler's report, from a host thread that says what it is: a bad access, and a stack
    # overflow (which needs the handler's own stack). Judged by the report; not under the sanitizers,
    # which take these faults themselves.
    if(NOT QILIN_SANITIZE)
        add_executable(qilin_crash_report_test runtime/tests/crash_report_test.cpp)
        target_link_libraries(qilin_crash_report_test PRIVATE qilin_rt qilin_warnings)
        add_test(NAME qilin_crash_report_test_fault COMMAND qilin_crash_report_test fault)
        set_tests_properties(qilin_crash_report_test_fault PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: (an access violation|a segmentation fault|a bus error)[^\n]*\n  .not on a guest thread: on the test's thread[^\n]*\n  build: the test's build 1.2.3 \\((Windows|Linux|macOS) (x86-64|ARM64)\\)")
        # On Windows the report names the module the fault is in: the program, or a library of the system's.
        if(WIN32)
            add_test(NAME qilin_crash_report_test_module COMMAND qilin_crash_report_test fault)
            set_tests_properties(qilin_crash_report_test_module PROPERTIES TIMEOUT 60
                PASS_REGULAR_EXPRESSION "crashed: an access violation \\(writing address 0+\\) at [0-9A-Fa-fx]+ \\(qilin_crash_report_test.exe\\+0x[0-9A-F]+\\)")
            add_test(NAME qilin_crash_report_test_library COMMAND qilin_crash_report_test library)
            set_tests_properties(qilin_crash_report_test_library PROPERTIES TIMEOUT 60
                PASS_REGULAR_EXPRESSION "crashed: an access violation \\(reading address 0+\\) at [0-9A-Fa-fx]+ \\(ntdll.dll\\+0x[0-9A-F]+\\)")
        endif()
        add_test(NAME qilin_crash_report_test_overflow COMMAND qilin_crash_report_test overflow)
        set_tests_properties(qilin_crash_report_test_overflow PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: (a stack overflow|a segmentation fault|a bus error)[^\n]*\n  .not on a guest thread: on the test's thread")
        # abort() (a failed check, a pure virtual call): reported too, on Windows as well.
        add_test(NAME qilin_crash_report_test_abort COMMAND qilin_crash_report_test abort)
        set_tests_properties(qilin_crash_report_test_abort PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: an abort[^\n]*\n  .not on a guest thread: on the test's thread[^\n]*\n  build: the test's build 1.2.3")
        # A C++ exception nothing catches: with what it says, not a bare code.
        add_test(NAME qilin_crash_report_test_exception COMMAND qilin_crash_report_test exception)
        set_tests_properties(qilin_crash_report_test_exception PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: an exception nothing caught: what the test throws[^\n]*\n  .not on a guest thread: on the test's thread")
        # Memory refused for good: asked for again first, then said as what it is.
        add_test(NAME qilin_crash_report_test_memory COMMAND qilin_crash_report_test memory)
        set_tests_properties(qilin_crash_report_test_memory PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: an exception nothing caught: [^\n]*refused memory[^\n]*\n  .not on a guest thread: on the test's thread")
        # Two threads faulting at once: one report, whole, not two mixed or one cut short.
        add_test(NAME qilin_crash_report_test_together COMMAND qilin_crash_report_test together)
        set_tests_properties(qilin_crash_report_test_together PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: (an access violation|a segmentation fault|a bus error)[^\n]*\n  .not on a guest thread: on the test's thread[^\n]*\n  build: the test's build 1.2.3"
            FAIL_REGULAR_EXPRESSION "crashed: [^\n]*\n.*crashed: ")
        # A check compiled into the program or a library (a trap instruction).
        add_test(NAME qilin_crash_report_test_trap COMMAND qilin_crash_report_test trap)
        set_tests_properties(qilin_crash_report_test_trap PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: (an exception|an illegal instruction|a trap instruction)[^\n]*\n  .not on a guest thread: on the test's thread")
        # A crash waits for the save another thread is writing (writes_under_way.hpp).
        add_test(NAME qilin_crash_report_test_saving COMMAND qilin_crash_report_test saving)
        set_tests_properties(qilin_crash_report_test_saving PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "crashed: .*the save is written")
        add_test(NAME qilin_crash_report_test_writes COMMAND qilin_crash_report_test writes)
        set_tests_properties(qilin_crash_report_test_writes PROPERTIES TIMEOUT 60)
        # The log's threads: a console that takes nothing, one that has gone; and threads refused.
        foreach(kind held gone threads)
            add_test(NAME qilin_crash_report_test_${kind} COMMAND qilin_crash_report_test ${kind})
            set_tests_properties(qilin_crash_report_test_${kind} PROPERTIES TIMEOUT 60)
        endforeach()
        # The log file stops at 64 MiB, but for a crash report after it.
        add_test(NAME qilin_crash_report_test_log COMMAND qilin_crash_report_test log)
        set_tests_properties(qilin_crash_report_test_log PROPERTIES TIMEOUT 120)
    endif()

    add_executable(qilin_disc_tests disc/tests/tests.cpp)
    target_link_libraries(qilin_disc_tests PRIVATE qilin_disc qilin_compressed qilin_bzip2 qilin_warnings Threads::Threads)
    add_test(NAME qilin_disc_tests COMMAND qilin_disc_tests)
    # Damaged disc files of every kind the reader opens, a fixed set of them.
    add_executable(qilin_disc_fuzz_test disc/tests/fuzz_test.cpp)
    target_include_directories(qilin_disc_fuzz_test PRIVATE runtime/tests)
    target_link_libraries(qilin_disc_fuzz_test PRIVATE qilin_disc qilin_compressed qilin_bzip2 qilin_warnings Threads::Threads)
    add_test(NAME qilin_disc_fuzz_test COMMAND qilin_disc_fuzz_test)
    set_tests_properties(qilin_disc_fuzz_test PROPERTIES TIMEOUT 300)

    add_executable(qilin_identify_test recomp/tests/identify_test.cpp)
    target_link_libraries(qilin_identify_test PRIVATE qilin_identify qilin_compressed qilin_bzip2 qilin_warnings)
    target_include_directories(qilin_identify_test PRIVATE disc/tests)  # compressed_disc_test.hpp's image writers
    add_test(NAME qilin_identify_test COMMAND qilin_identify_test)

    # The builds' descriptions: the pinned table, the releases found by shape, shared card files.
    add_executable(qilin_build_test recomp/tests/build_test.cpp)
    target_link_libraries(qilin_build_test PRIVATE qilin_dol qilin_warnings)
    add_test(NAME qilin_build_test COMMAND qilin_build_test)

    add_executable(qilin_tests recomp/tests/tests.cpp)
    target_link_libraries(qilin_tests PRIVATE qilin_core qilin_rt qilin_warnings)
    add_test(NAME qilin_tests COMMAND qilin_tests)
    # Paired singles as vectors (cpu.hpp, ps::V) against the scalar single-mode helpers: the
    # implementation this build uses, the plain pairs every other host gets, and on x86 the NEON
    # one's logic over x86 stand-ins for its intrinsics.
    add_executable(qilin_ps_test recomp/tests/ps_test.cpp)
    target_link_libraries(qilin_ps_test PRIVATE qilin_rt qilin_warnings)
    add_test(NAME qilin_ps_test COMMAND qilin_ps_test)
    add_executable(qilin_ps_test_pairs recomp/tests/ps_test.cpp)
    target_compile_definitions(qilin_ps_test_pairs PRIVATE QILIN_PS_SCALAR)
    target_link_libraries(qilin_ps_test_pairs PRIVATE qilin_rt qilin_warnings)
    add_test(NAME qilin_ps_test_pairs COMMAND qilin_ps_test_pairs)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        add_executable(qilin_ps_test_neon_shim recomp/tests/ps_test.cpp)
        target_compile_definitions(qilin_ps_test_neon_shim PRIVATE QILIN_PS_NEON_SHIM)
        target_link_libraries(qilin_ps_test_neon_shim PRIVATE qilin_rt qilin_warnings)
        add_test(NAME qilin_ps_test_neon_shim COMMAND qilin_ps_test_neon_shim)
    endif()
    add_executable(qilin_rel_test recomp/tests/rel_test.cpp)  # the movie module lifted at one placement, run at another
    target_link_libraries(qilin_rel_test PRIVATE qilin_core qilin_rt qilin_warnings)
    add_test(NAME qilin_rel_test COMMAND qilin_rel_test)

    add_executable(qilin_difftest_gen recomp/tests/difftest/gen.cpp)
    target_link_libraries(qilin_difftest_gen PRIVATE qilin_core qilin_warnings)
    set(test_cases "${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp")
    add_custom_command(OUTPUT "${test_cases}"
        COMMAND qilin_difftest_gen "${test_cases}" 96
        DEPENDS qilin_difftest_gen VERBATIM)
    add_executable(qilin_difftest recomp/tests/difftest/run.cpp recomp/tests/difftest/ref.cpp "${test_cases}")
    target_include_directories(qilin_difftest PRIVATE recomp/tests/difftest)
    target_link_libraries(qilin_difftest PRIVATE qilin_core qilin_rt qilin_warnings)
    if(MSVC)
        set_source_files_properties("${test_cases}" PROPERTIES COMPILE_OPTIONS "/w;/bigobj")
    else()
        set_source_files_properties("${test_cases}" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    if(QILIN_SANITIZE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")  # (as the sequences' below)
        set_property(SOURCE "${test_cases}" APPEND PROPERTY COMPILE_OPTIONS -g1)
    endif()
    add_test(NAME qilin_difftest COMMAND qilin_difftest)
    # Small programs (calls, loops, branches, single mode across instructions) against the same reference.
    add_executable(qilin_seqtest_gen recomp/tests/difftest/seqgen.cpp)
    target_include_directories(qilin_seqtest_gen PRIVATE recomp/tests/difftest runtime/include)
    target_link_libraries(qilin_seqtest_gen PRIVATE qilin_core qilin_warnings)
    set(seq_cases "${CMAKE_CURRENT_BINARY_DIR}/seqtest_cases.cpp")
    add_custom_command(OUTPUT "${seq_cases}"
        COMMAND qilin_seqtest_gen "${seq_cases}"
        DEPENDS qilin_seqtest_gen VERBATIM)
    add_executable(qilin_seqtest recomp/tests/difftest/seqrun.cpp recomp/tests/difftest/ref.cpp "${seq_cases}")
    target_include_directories(qilin_seqtest PRIVATE recomp/tests/difftest)
    target_link_libraries(qilin_seqtest PRIVATE qilin_core qilin_rt qilin_warnings)
    # (The trials run in every rounding direction: MSVC's /fp:precise may fold arithmetic as if in
    # round to nearest, so the cases are compiled with the floating-point environment honoured.)
    set_source_files_properties("${seq_cases}" PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w;/bigobj;/fp:strict,-w>")
    # Keep line numbers for generated cases without full GCC sanitizer debug data.
    if(QILIN_SANITIZE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set_property(SOURCE "${seq_cases}" APPEND PROPERTY COMPILE_OPTIONS -g1)
    endif()
    add_test(NAME qilin_seqtest COMMAND qilin_seqtest)

    # The runtime's floating-point helpers against exact rational arithmetic
    # (recomp/tests/fp/fp_check.py): rounding, the NI flush, round25, the single multiply-add's one
    # rounding, conversions, quantisation, and fres/frsqrte (with exact results from Andrew Church's tests).
    # The differential tests' reference calls the same helpers as lifted code, so this is the check
    # of the arithmetic itself. Built with this compiler and run on this CPU, so each CI platform
    # checks its own FPU's part in the results. (From Punch-Out!! and Mario Kart: Double Dash!!
    # QilinRecomp.)
    add_executable(qilin_fp_eval recomp/tests/fp/fp_eval.cpp)
    target_link_libraries(qilin_fp_eval PRIVATE qilin_rt qilin_warnings)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        # The pinned files' downloads, against a server of the test's own: refused, wrong, gone.
        # The Android app's texts: every one has a phrase in each language (tools/player-kit/android, Say.java).
        add_test(NAME qilin_android_text_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_text_test.py)
        add_test(NAME qilin_fetch_file_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fetch_file_test.py --cmake ${CMAKE_COMMAND})
        set_tests_properties(qilin_fetch_file_test PROPERTIES TIMEOUT 300)
        # The headers a kit gives the player's compiler: every one the lifted code reads, and no other.
        add_test(NAME qilin_kit_headers_test COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/player-kit/check-kit-includes.py)
        add_test(NAME qilin_fp_check COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/recomp/tests/fp/fp_check.py
                 $<TARGET_FILE:qilin_fp_eval> --cases 40000)
        # BILLY_PROFILE's report naming lifted functions without a PDB (a synthetic image).
        add_test(NAME billyhatcher_profile_report_test COMMAND Python3::Interpreter
                 ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/profile_report_test.py)
        # The frame-dump harness itself, and (with a disc and references: QILIN_DISC_IMAGE or
        # BILLY_DISC, BILLY_DUMP_REFS) the game's pictures against them; skipped without.
        add_test(NAME billyhatcher_frame_dump_harness_test COMMAND Python3::Interpreter
                 ${CMAKE_CURRENT_SOURCE_DIR}/tools/frame_dump/frame_dump_test.py)
        if(TARGET billyhatcher)
            add_test(NAME billyhatcher_frame_dump COMMAND Python3::Interpreter
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/frame_dump/frame_dump.py --ctest --game $<TARGET_FILE:billyhatcher>)
            set_tests_properties(billyhatcher_frame_dump PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 3600)
        endif()
        # The Android kit's touch controller's layout and fingers (TouchLayout.java), on a desktop
        # JVM where there is a JDK. (Its PC setup's test, android_builder_test.py, is CI's own step.)
        # GitHub's runners put an older Java first and name a 17 in JAVA_HOME_17_X64 (or _ARM64): FindJava looks at JAVA_HOME first.
        foreach(home "$ENV{JAVA_HOME_17_X64}" "$ENV{JAVA_HOME_17_ARM64}")
            if(home AND NOT DEFINED Java_JAVAC_EXECUTABLE)
                set(ENV{JAVA_HOME} "${home}")
            endif()
        endforeach()
        find_package(Java QUIET COMPONENTS Runtime Development)
        if(Java_VERSION VERSION_LESS 11)  # (the app's Java, List.of for one)
            set(Java_FOUND FALSE)
        endif()
        if(Java_FOUND)
            add_test(NAME billyhatcher_android_touch_layout_test COMMAND Python3::Interpreter
                     ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_touch_test.py --java ${Java_JAVA_EXECUTABLE} --javac ${Java_JAVAC_EXECUTABLE})
        endif()
    endif()

    # The source tree's scripts (Play and Update Billy Hatcher.bat run build-billy.ps1;
    # billy.sh and the player kit's packaging scripts are POSIX sh): they parse.
    find_program(QILIN_POWERSHELL NAMES pwsh powershell)
    if(QILIN_POWERSHELL)
        add_test(NAME billyhatcher_powershell_syntax_test COMMAND ${QILIN_POWERSHELL} -NoProfile -ExecutionPolicy Bypass
                 -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/powershell_syntax_test.ps1)
    endif()
    find_program(QILIN_SH NAMES sh)
    if(QILIN_SH)
        foreach(script billy.sh tools/player-kit/package.sh tools/player-kit/package-linux.sh tools/player-kit/package-macos.sh
                       tools/player-kit/smoke-linux.sh tools/player-kit/check-macos.sh tools/player-kit/licences.sh
                       tools/player-kit/game.sh tools/player-kit/trim-toolchain.sh tools/player-kit/package-ios-kit.sh
                       tools/player-kit/check-ios-kit.sh)
            get_filename_component(name ${script} NAME_WE)
            add_test(NAME billyhatcher_sh_syntax_test_${name} COMMAND ${QILIN_SH} -n ${CMAKE_CURRENT_SOURCE_DIR}/${script})
        endforeach()
        # ./billy.sh --help prints its header comment, and only that (not the script's first line of code).
        add_test(NAME billyhatcher_sh_help_test COMMAND ${QILIN_SH} ${CMAKE_CURRENT_SOURCE_DIR}/billy.sh --help)
        set_tests_properties(billyhatcher_sh_help_test PROPERTIES PASS_REGULAR_EXPRESSION "hour on a Pi 4"
                             FAIL_REGULAR_EXPRESSION "set -eu")
    endif()
endif()

# Checked cache persistence is part of the host archive shipped in player kits.
if(TARGET qilin_host)
    target_sources(qilin_host PRIVATE host/src/cache_file.cpp)
endif()

# Bounded DOL loading, including an allocation-limited oversized-file regression.
# Not under the sanitizers: the test replaces the global operator new, which their runtimes
# define too (Clang's, linked whole, clash with it at the link).
if(NOT QILIN_SANITIZE)
    add_executable(qilin_dol_load_test recomp/tests/dol_load_test.cpp)
    target_link_libraries(qilin_dol_load_test PRIVATE qilin_dol qilin_warnings)
    if(COMMAND qilin_tool)
        qilin_tool(qilin_dol_load_test)
    endif()
    add_test(NAME qilin_dol_load_test COMMAND qilin_dol_load_test "${CMAKE_CURRENT_BINARY_DIR}/dol-load-check-$<CONFIG>")
endif()

# No test reads or writes the player's own data folder: each has one of its own. (The renderer's tests saved their
# pipelines over the player's.) The folders' own tests choose theirs.
get_property(qilin_all_tests DIRECTORY PROPERTY TESTS)
foreach(test IN LISTS qilin_all_tests)
    if(NOT test MATCHES "_paths_")
        set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT "BILLY_SAVE_DIR=${CMAKE_BINARY_DIR}/test-data/${test}")
    endif()
endforeach()
