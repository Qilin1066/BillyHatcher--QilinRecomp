# The experimental Android kit's CMake side (as Mario Kart: Double Dash!!
# QilinRecomp's): included from kit.cmake when building with the Android NDK's
# toolchain (arm64-v8a), which then stops there. The Android download
# (package-android.py) holds no lifted game code: the player's PC lifts it from
# their own disc and links it with this runtime into a personal APK
# (android/build-apk.py, android/app/src/main/cpp/CMakeLists.txt).
#
# One archive, libbilly_android_kit.a: the game's runtime (billy_kit_main, as
# kit.cmake compiles it, android_touch.cpp included) and every library it links
# (the host layer, SDL3 with its Java side's native methods, Dear ImGui, volk).
function(qilin_player_kit_android)
    set(archive "${CMAKE_BINARY_DIR}/android-kit/lib/libbilly_android_kit.a")
    # llvm-ar reads MRI scripts: the libraries and the runtime's objects in one archive.
    set(mri "CREATE ${archive}\n")
    foreach(library IN LISTS kit_libraries)
        string(APPEND mri "ADDLIB $<TARGET_FILE:${library}>\n")
    endforeach()
    string(APPEND mri "ADDMOD $<JOIN:$<TARGET_OBJECTS:billy_kit_main>,\nADDMOD >\nSAVE\nEND\n")
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/android-kit/merge.mri" CONTENT "${mri}")
    add_custom_command(OUTPUT "${archive}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/android-kit/lib"
        COMMAND "${CMAKE_COMMAND}" "-DAR=${CMAKE_AR}" "-DMRI=${CMAKE_BINARY_DIR}/android-kit/merge.mri" "-DOUT=${archive}"
                -P "${CMAKE_SOURCE_DIR}/tools/player-kit/merge.cmake"
        DEPENDS billy_kit_main ${kit_libraries} "$<TARGET_OBJECTS:billy_kit_main>" "${CMAKE_BINARY_DIR}/android-kit/merge.mri"
        COMMENT "Merging the Android kit's libraries" VERBATIM)
    add_custom_target(billy_android_kit DEPENDS "${archive}")
    # The archive linked as the APK links it, with stand-ins for the lifted code (the game's
    # empty tables, the DSP's empty microcode table): it's complete. Whole-archive keeps SDL's
    # JNI entry points as well as SDL_main: the Java activity loads this single library, not a
    # separate SDL one. 16 KB pages, as Android 15's devices may have.
    add_library(billy_android_link_check SHARED ${CMAKE_SOURCE_DIR}/tools/player-kit/link_check.cpp ${billy_src}/dsp_no_ucode.cpp)
    target_include_directories(billy_android_link_check PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include ${CMAKE_SOURCE_DIR}/host/src)
    target_link_libraries(billy_android_link_check PRIVATE "-Wl,--whole-archive" "${archive}" "-Wl,--no-whole-archive"
                          SDL3::SDL3-static)
    target_link_options(billy_android_link_check PRIVATE -Wl,--no-undefined -Wl,-z,max-page-size=16384)
    add_dependencies(billy_android_link_check billy_android_kit)
endfunction()
