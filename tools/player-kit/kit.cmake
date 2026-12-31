# The player kit (-DQILIN_PLAYER_KIT=ON): everything the game needs but the code
# lifted from the player's own disc, for the downloads (tools/player-kit, as Mario
# Kart QilinRecomp's and Toy Commander's). Included from billyhatcher.cmake, which
# defines billy_runtime_sources.
#
# One archive, libbilly_kit.a: the game's runtime (billyhatcher/src, the DSP core,
# the REL linker, the console's replacement font compiled in as bytes) and every
# library it links (the host layer, SDL3, Dear ImGui, volk). With it: the headers
# the lifted code includes, qilin, qilin-disc and qilin-dsp, the library plan, and
# build-flags.txt, which the launcher (tools/player-kit/launcher/build.cpp) compiles
# and links the lifted code with. The player's computer reads main.dol and the
# movie module from their disc, lifts them and the DSP microcode (game.sh's steps)
# and compiles only that code, with the bundled compiler, against the kit.
#
# Windows: cross-compiled on Linux with llvm-mingw (package.sh). Linux: built with
# the zig the download bundles (package-linux.sh). macOS: universal, merged with
# Apple's libtool (package-macos.sh). iPadOS and iOS (CMAKE_SYSTEM_NAME=iOS): the
# iOS kit the Mac download carries, libbilly_ios_kit.a (ios.cmake,
# package-ios-kit.sh). Android (the NDK's toolchain, arm64-v8a): the experimental
# Android kit, libbilly_android_kit.a (android.cmake, package-android.py).
if(QILIN_DISC_IMAGE)
    message(FATAL_ERROR "the player kit holds no game code: configure it without QILIN_DISC_IMAGE")
endif()
if(MSVC)
    message(FATAL_ERROR "the player kit is built with Clang (llvm-mingw, zig or Apple's): see tools/player-kit/package*.sh")
endif()
if(CMAKE_CONFIGURATION_TYPES)
    message(FATAL_ERROR "the player kit needs a single-configuration generator (Ninja, or Unix Makefiles on macOS)")
endif()
if(NOT TARGET SDL3-static)
    message(FATAL_ERROR "the player kit needs SDL3 built statically")
endif()
if(WIN32 AND NOT QILIN_WINDOWS_RESOURCES)
    message(FATAL_ERROR "the player kit needs QILIN_WINDOWS_RESOURCES=ON (the game's manifest and icon)")
endif()

# The runtime's objects, as the game's own build compiles them.
add_library(billy_kit_main OBJECT ${billy_runtime_sources})
target_include_directories(billy_kit_main PRIVATE ${billy_src} ${CMAKE_SOURCE_DIR}/host/src ${CMAKE_SOURCE_DIR}/recomp/src)
target_link_libraries(billy_kit_main PRIVATE qilin_rt qilin_dol qilin_disc qilin_host qilin_imgui SDL3::SDL3-static qilin_warnings)
target_compile_definitions(billy_kit_main PRIVATE BILLY_VERSION="${PROJECT_VERSION}")
set(kit_libraries qilin_rt qilin_dol qilin_disc ${QILIN_DISC_LIBRARIES} qilin_host qilin_imgui qilin_volk SDL3-static)
set(kit_dir "${CMAKE_BINARY_DIR}/kit")
set(kit_archive "${kit_dir}/libbilly_kit.a")
# How the lifted code is compiled: the guest's fused multiply-adds are explicit,
# so ordinary multiplies and adds are never fused (as qilin_warnings).
set(kit_cxxflags "-O2 -DNDEBUG -std=c++23 -w -ffp-contract=off -I$kit/include")
if(QILIN_IOS)
    include(${CMAKE_SOURCE_DIR}/tools/player-kit/ios.cmake)  # billy_ios_kit; the rest is the desktops'
    return()
endif()
if(ANDROID)
    include(${CMAKE_SOURCE_DIR}/tools/player-kit/android.cmake)
    qilin_player_kit_android()  # billy_android_kit and billy_android_link_check; the rest is the desktops'
    return()
endif()

if(APPLE)
    if(NOT "arm64" IN_LIST CMAKE_OSX_ARCHITECTURES OR NOT "x86_64" IN_LIST CMAKE_OSX_ARCHITECTURES)
        message(FATAL_ERROR "the macOS player kit is universal: configure it with -DCMAKE_OSX_ARCHITECTURES=\"arm64;x86_64\"")
    endif()
    # Apple's libtool merges archives and objects, universal ones too (Apple's ar has no MRI scripts).
    find_program(QILIN_APPLE_LIBTOOL NAMES libtool PATHS /usr/bin NO_DEFAULT_PATH REQUIRED)
    set(inputs)
    foreach(library IN LISTS kit_libraries)
        list(APPEND inputs "$<TARGET_FILE:${library}>")
    endforeach()
    add_custom_command(OUTPUT "${kit_archive}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${kit_dir}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${kit_archive}"
        COMMAND "${QILIN_APPLE_LIBTOOL}" -static -no_warning_for_no_symbols -o "${kit_archive}" ${inputs} "$<TARGET_OBJECTS:billy_kit_main>"
        DEPENDS billy_kit_main ${kit_libraries} "$<TARGET_OBJECTS:billy_kit_main>"
        COMMENT "Merging the player kit's libraries" VERBATIM COMMAND_EXPAND_LISTS)
    # What SDL3 links on macOS (its CMakeLists.txt, sdl_link_dependency), and iconv
    # (SDL_iconv). The rest is the C++ library, which clang++ adds.
    set(kit_system_libraries
        -Wl,-framework,Cocoa -Wl,-framework,IOKit -Wl,-framework,ForceFeedback -Wl,-framework,Carbon
        -Wl,-framework,CoreAudio -Wl,-framework,AudioToolbox -Wl,-framework,AVFoundation -Wl,-framework,CoreMedia
        -Wl,-framework,CoreVideo -Wl,-framework,CoreBluetooth -Wl,-framework,CoreGraphics -Wl,-framework,Foundation
        -Wl,-framework,GameController -Wl,-framework,Metal -Wl,-framework,QuartzCore
        -Wl,-weak_framework,UniformTypeIdentifiers -Wl,-weak_framework,CoreHaptics -liconv)
    string(JOIN " " kit_system_text ${kit_system_libraries})
    # `<name>.<arch>` follows `<name>` for the Mac's own processor: the game is
    # compiled for the player's Mac only, its architecture and its CPU.
    set(kit_flags_text
        "cxxflags = ${kit_cxxflags}\n"
        "native.arm64 = -arch arm64 -mcpu=native\n"
        "native.x86_64 = -arch x86_64 -march=native\n"
        "ldflags = -O2\n"
        "ldflags.arm64 = -arch arm64\n"
        "ldflags.x86_64 = -arch x86_64\n"
        "libs = $kit/lib/libbilly_kit.a ${kit_system_text}\n")
else()
    # GNU ar and llvm-ar read MRI scripts: the libraries and the runtime's objects in one archive.
    set(mri "CREATE ${kit_archive}\n")
    foreach(library IN LISTS kit_libraries)
        string(APPEND mri "ADDLIB $<TARGET_FILE:${library}>\n")
    endforeach()
    string(APPEND mri "ADDMOD $<JOIN:$<TARGET_OBJECTS:billy_kit_main>,\nADDMOD >\nSAVE\nEND\n")
    file(GENERATE OUTPUT "${kit_dir}/billy_kit.mri" CONTENT "${mri}")
    add_custom_command(OUTPUT "${kit_archive}"
        COMMAND "${CMAKE_COMMAND}" "-DAR=${CMAKE_AR}" "-DMRI=${kit_dir}/billy_kit.mri" "-DOUT=${kit_archive}"
                -P "${CMAKE_SOURCE_DIR}/tools/player-kit/merge.cmake"
        DEPENDS billy_kit_main ${kit_libraries} "$<TARGET_OBJECTS:billy_kit_main>" "${kit_dir}/billy_kit.mri"
        COMMENT "Merging the player kit's libraries" VERBATIM)
    if(WIN32)
        # The system libraries SDL3 and the runtime need (MinGW names). Lifted calls
        # nest as deeply as the guest's: a 16 MB main stack, as MSVC's /STACK.
        set(kit_system_libraries -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid
            -ladvapi32 -lsetupapi -lshell32 -ldinput8 -lwinspool -lcomdlg32)
        set(kit_ldflags "-static -O2 -Wl,--stack,16777216")
        set(kit_extra " $kit/lib/game.o")  # the game's manifest and icon (game.rc)
        set(kit_native "")                  # the launcher's default, -march=native
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # SDL3 loads X11, Wayland, the sound servers and Vulkan at run time: the game
        # links only glibc's own libraries (and zig's libc++).
        set(kit_system_libraries -lm -ldl -lpthread -lrt)
        set(kit_ldflags "-O2")
        # -g0: zig c++ writes debug information of its own accord. It took 27 to 35 % of a compile's
        # time and made its object 7 to 14 times as large (measured on lifted code, zig 0.17.1).
        string(PREPEND kit_cxxflags "-g0 ")
        set(kit_extra "")
        # For the player's processor: x86-64's -march. ARM64 stays portable, as the packaged runtime is: a
        # processor can be known by a name whose instructions (SVE) its firmware or kernel doesn't offer, and
        # the game then ends with "illegal instruction". zig also builds C++ support libraries as it links, so
        # the link is told the same (MetropolisStreetRacer--QilinRecomp#4).
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            set(kit_native "native = -mcpu=generic\n")
            string(APPEND kit_ldflags " -mcpu=generic")
        else()
            set(kit_native "native = -march=native\n")
        endif()
        # The system the game is compiled for, named: the C library this kit was built on, not the player's. Left
        # out, zig looks at the player's system (/usr/bin/env, its libc, /usr/include) at each call, and the game
        # asks for that C library's newest parts: it then stops starting where another one is in place (a Flatpak's
        # or Steam's container, Bazzite and Silverblue gone back to an earlier image).
        if(CMAKE_CXX_COMPILER MATCHES "zig")
            execute_process(COMMAND getconf GNU_LIBC_VERSION OUTPUT_VARIABLE kit_glibc ERROR_QUIET)
            if(NOT kit_glibc MATCHES "^glibc ([0-9]+\\.[0-9]+)")
                message(FATAL_ERROR "getconf names no glibc version (${kit_glibc}): the player kit's compiler needs it")
            endif()
            string(REPLACE arm64 aarch64 kit_target "-target ${CMAKE_SYSTEM_PROCESSOR}-linux-gnu.${CMAKE_MATCH_1}")
            string(PREPEND kit_cxxflags "${kit_target} ")
            string(PREPEND kit_ldflags "${kit_target} ")
        endif()
    else()
        message(FATAL_ERROR "no player kit for ${CMAKE_SYSTEM_NAME} yet")
    endif()
    string(JOIN " " kit_system_text ${kit_system_libraries})
    set(kit_flags_text
        "cxxflags = ${kit_cxxflags}\n"
        "${kit_native}"
        "ldflags = ${kit_ldflags}\n"
        "libs = $kit/lib/libbilly_kit.a${kit_extra} ${kit_system_text}\n")
endif()
add_custom_target(billy_kit ALL DEPENDS "${kit_archive}")
# Read by the launcher (build.cpp): `name = value` lines, $kit the kit's folder.
file(WRITE "${kit_dir}/build-flags.txt" "# Written by CMake for the player kit (tools/player-kit/kit.cmake).\n" ${kit_flags_text})

# The kit's archive linked with stand-ins for the lifted code (the game's empty
# tables, the DSP's empty microcode table): it's complete.
add_executable(billy_kit_link_check ${CMAKE_SOURCE_DIR}/tools/player-kit/link_check.cpp ${billy_src}/dsp_no_ucode.cpp)
target_include_directories(billy_kit_link_check PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include ${CMAKE_SOURCE_DIR}/host/src)
target_link_libraries(billy_kit_link_check PRIVATE "${kit_archive}" ${kit_system_libraries})
add_dependencies(billy_kit_link_check billy_kit)
if(WIN32)
    # The game's manifest (long paths, UTF-8) and the launcher's icon, linked into
    # the game on the player's PC as an object of its own (from an archive,
    # nothing would pull a resource in).
    add_library(billy_kit_resources OBJECT ${CMAKE_SOURCE_DIR}/tools/player-kit/game.rc)
    add_dependencies(billy_kit billy_kit_resources)
    target_sources(billy_kit_link_check PRIVATE $<TARGET_OBJECTS:billy_kit_resources>)
    target_link_options(billy_kit_link_check PRIVATE -static -Wl,--stack,16777216)
    install(FILES $<TARGET_OBJECTS:billy_kit_resources> DESTINATION kit/lib RENAME game.o COMPONENT player)
endif()

install(TARGETS qilin qilin_disc_tool qilin-dsp RUNTIME DESTINATION kit COMPONENT player)
install(FILES "${kit_archive}" DESTINATION kit/lib COMPONENT player)
install(FILES "${kit_dir}/build-flags.txt" ${CMAKE_SOURCE_DIR}/data/GEZE8P/plan.tsv DESTINATION kit COMPONENT player)
# Every release's plan, as `qilin lift --plans {kit}/plans` takes it (game.sh's step.2):
# kit/plans/<disc ID>/plan.tsv. Only GEZE8P has one; the others' are moved from it by shape.
file(GLOB kit_plans RELATIVE ${CMAKE_SOURCE_DIR}/data ${CMAKE_SOURCE_DIR}/data/*/plan.tsv)
foreach(plan IN LISTS kit_plans)
    get_filename_component(plan_dir "${plan}" DIRECTORY)
    install(FILES ${CMAKE_SOURCE_DIR}/data/${plan} DESTINATION kit/plans/${plan_dir} COMPONENT player)
endforeach()
# What the lifted code includes: the runtime's headers (qilin lift's output) and
# the DSP core's (qilin-dsp's).
include(${CMAKE_SOURCE_DIR}/tools/player-kit/kit-headers.cmake)
qilin_install_kit_headers(player)
