cmake_minimum_required(VERSION 3.25)
project(BillyHatcherQilinRecomp VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "QilinRecomp requires a 64-bit host")
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(QILIN_VULKAN "Build the Vulkan 1.3 host" ON)
option(QILIN_NATIVE "Optimize for the local CPU with GCC/Clang" OFF)
option(QILIN_WERROR "Treat warnings in this project's own code as errors (CI)" OFF)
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

add_library(qilin_dol STATIC recomp/src/dol.cpp recomp/src/sha256.cpp)
target_include_directories(qilin_dol PUBLIC recomp/src)
target_link_libraries(qilin_dol PRIVATE qilin_warnings)

add_library(qilin_disc STATIC disc/src/disc.cpp disc/src/file.cpp disc/src/tools.cpp)
target_include_directories(qilin_disc PUBLIC disc/include)
target_link_libraries(qilin_disc PRIVATE qilin_warnings)

add_library(qilin_identify STATIC recomp/src/identify.cpp)
target_include_directories(qilin_identify PUBLIC recomp/src)
target_link_libraries(qilin_identify PUBLIC qilin_dol qilin_disc PRIVATE qilin_warnings)

add_library(qilin_core STATIC recomp/src/dol_json.cpp recomp/src/decoder.cpp
    recomp/src/cfg.cpp recomp/src/lift.cpp recomp/src/idle.cpp recomp/src/rel.cpp)
target_link_libraries(qilin_core PUBLIC qilin_dol PRIVATE qilin_warnings)

add_library(qilin_rt STATIC runtime/src/memory.cpp runtime/src/system.cpp runtime/src/report.cpp)
target_include_directories(qilin_rt PUBLIC runtime/include)
target_link_libraries(qilin_rt PRIVATE qilin_warnings)

add_executable(qilin recomp/src/main.cpp)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
target_link_libraries(qilin PRIVATE qilin_core qilin_identify qilin_warnings)

add_executable(qilin-dsp recomp/src/dsp/dsplift.cpp)
target_link_libraries(qilin-dsp PRIVATE qilin_dol qilin_warnings)

add_library(qilin_dsp_core STATIC host/src/dsp_core.cpp)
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
    set(lifted_dir "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher/lifted")
    add_custom_command(OUTPUT "${disc_dol}"
        COMMAND qilin identify "${QILIN_DISC_IMAGE}" --json
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/billyhatcher"
        COMMAND qilin_disc_tool dol "${QILIN_DISC_IMAGE}" "${disc_dol}"
        DEPENDS qilin qilin_disc_tool "${QILIN_DISC_IMAGE}" VERBATIM)
    set(lifted_sources "${lifted_dir}/table.cpp" "${lifted_dir}/replaced.cpp")
    foreach(index RANGE 0 31)
        if(index LESS 10)
            list(APPEND lifted_sources "${lifted_dir}/lifted_00${index}.cpp")
        else()
            list(APPEND lifted_sources "${lifted_dir}/lifted_0${index}.cpp")
        endif()
    endforeach()
    set(lift_stamp "${lifted_dir}/complete.stamp")
    set(lift_plan "${CMAKE_CURRENT_SOURCE_DIR}/host/billyhatcher-usa-boot.plan.tsv")
    add_custom_command(OUTPUT "${lift_stamp}"
        BYPRODUCTS "${lifted_dir}/functions.hpp" "${lifted_dir}/movie_rel.hpp" "${lifted_dir}/unlifted.txt" ${lifted_sources}
        COMMAND qilin lift "${disc_dol}" -o "${lifted_dir}" --files 32 --plan "${lift_plan}" --movie-disc "${QILIN_DISC_IMAGE}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${lift_stamp}"
        DEPENDS qilin "${disc_dol}" "${lift_plan}" "${QILIN_DISC_IMAGE}" VERBATIM)
    add_custom_target(billyhatcher_lift DEPENDS "${lift_stamp}")
    set(dsp_source "${lifted_dir}/dsp_ucode.cpp")
    add_custom_command(OUTPUT "${dsp_source}"
        COMMAND qilin-dsp lift "${disc_dol}" -o "${dsp_source}"
        DEPENDS qilin-dsp "${disc_dol}" VERBATIM)
    add_executable(billyhatcher_boot_probe EXCLUDE_FROM_ALL host/src/boot_probe.cpp ${lifted_sources} "${dsp_source}")
    add_dependencies(billyhatcher_boot_probe billyhatcher_lift)
    target_include_directories(billyhatcher_boot_probe PRIVATE "${lifted_dir}")
    target_link_libraries(billyhatcher_boot_probe PRIVATE qilin_disc qilin_dol qilin_rt qilin_dsp_core Threads::Threads)
    if(MSVC)
        target_compile_options(billyhatcher_boot_probe PRIVATE /bigobj /fp:precise /utf-8)
        target_link_options(billyhatcher_boot_probe PRIVATE /STACK:8388608)
    else()
        target_compile_options(billyhatcher_boot_probe PRIVATE -ffp-contract=off)
    endif()
    if(WIN32)
        target_link_libraries(billyhatcher_boot_probe PRIVATE shell32 user32 winmm xinput9_1_0)
    endif()
    if(BUILD_TESTING)
        add_test(NAME billyhatcher_identify_usa COMMAND qilin identify "${QILIN_DISC_IMAGE}"
            --json --build "Billy Hatcher and the Giant Egg (USA)")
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
    add_library(qilin_boot_vulkan STATIC host/src/boot_vulkan.cpp host/src/boot_quad.cpp)
    target_link_libraries(qilin_boot_vulkan PUBLIC qilin_volk PRIVATE qilin_warnings)
    add_executable(qilin-vulkan host/src/vulkan_probe.cpp)
    target_link_libraries(qilin-vulkan PRIVATE qilin_boot_vulkan qilin_warnings)
    if(TARGET billyhatcher_boot_probe)
        target_link_libraries(billyhatcher_boot_probe PRIVATE qilin_boot_vulkan)
        target_compile_definitions(billyhatcher_boot_probe PRIVATE QILIN_BOOT_VULKAN)
    endif()
endif()

if(QILIN_VULKAN)
    include(billyhatcher/billyhatcher.cmake)
endif()

if(BUILD_TESTING)
    set(dsp_synth "${CMAKE_CURRENT_BINARY_DIR}/dsp_test/dsp_synth.cpp")
    set(dsp_fixture "${CMAKE_CURRENT_SOURCE_DIR}/host/tests/dsp_synth.txt")
    add_custom_command(OUTPUT "${dsp_synth}"
        COMMAND qilin-dsp lift --words "${dsp_fixture}" --roots 00e8,00ea,011b,012d -o "${dsp_synth}"
        DEPENDS qilin-dsp "${dsp_fixture}" VERBATIM)
    add_executable(qilin_dsp_test host/tests/dsp_test.cpp "${dsp_synth}")
    target_link_libraries(qilin_dsp_test PRIVATE qilin_dsp_core qilin_warnings)
    set_source_files_properties("${dsp_synth}" PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>")
    add_test(NAME qilin_dsp_test COMMAND qilin_dsp_test)

    add_executable(qilin_boot_gx_test host/tests/boot_gx_test.cpp)
    target_include_directories(qilin_boot_gx_test PRIVATE host/src)
    target_link_libraries(qilin_boot_gx_test PRIVATE qilin_warnings)
    add_test(NAME qilin_boot_gx_test COMMAND qilin_boot_gx_test)

    add_executable(qilin_boot_handoff_test host/tests/boot_handoff_test.cpp)
    target_include_directories(qilin_boot_handoff_test PRIVATE host/src)
    target_link_libraries(qilin_boot_handoff_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME qilin_boot_handoff_test COMMAND qilin_boot_handoff_test)
    set_tests_properties(qilin_boot_handoff_test PROPERTIES TIMEOUT 10)

    add_executable(qilin_boot_mmio_test host/tests/boot_mmio_test.cpp)
    target_include_directories(qilin_boot_mmio_test PRIVATE host/src)
    target_link_libraries(qilin_boot_mmio_test PRIVATE qilin_dsp_core qilin_warnings)
    add_test(NAME qilin_boot_mmio_test COMMAND qilin_boot_mmio_test)

    add_executable(qilin_guest_clock_test runtime/tests/guest_clock_test.cpp)
    target_include_directories(qilin_guest_clock_test PRIVATE runtime/src)
    target_link_libraries(qilin_guest_clock_test PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME qilin_guest_clock_test COMMAND qilin_guest_clock_test)
    set_tests_properties(qilin_guest_clock_test PROPERTIES TIMEOUT 30)

    add_executable(qilin_disc_tests disc/tests/tests.cpp)
    target_link_libraries(qilin_disc_tests PRIVATE qilin_disc qilin_warnings Threads::Threads)
    add_test(NAME qilin_disc_tests COMMAND qilin_disc_tests)

    add_executable(qilin_identify_test recomp/tests/identify_test.cpp)
    target_link_libraries(qilin_identify_test PRIVATE qilin_identify qilin_warnings)
    add_test(NAME qilin_identify_test COMMAND qilin_identify_test)

    add_executable(qilin_tests recomp/tests/tests.cpp)
    target_link_libraries(qilin_tests PRIVATE qilin_core qilin_rt qilin_warnings)
    add_test(NAME qilin_tests COMMAND qilin_tests)
    add_executable(qilin_rel_test recomp/tests/rel_test.cpp)  # the movie module lifted at one placement, run at another
    target_link_libraries(qilin_rel_test PRIVATE qilin_core qilin_rt qilin_warnings)
    add_test(NAME qilin_rel_test COMMAND qilin_rel_test)

    add_executable(qilin_difftest_gen recomp/tests/difftest/gen.cpp)
    target_link_libraries(qilin_difftest_gen PRIVATE qilin_core qilin_warnings)
    set(test_cases "${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp")
    add_custom_command(OUTPUT "${test_cases}"
        COMMAND qilin_difftest_gen "${test_cases}"
        DEPENDS qilin_difftest_gen VERBATIM)
    add_executable(qilin_difftest recomp/tests/difftest/run.cpp recomp/tests/difftest/ref.cpp "${test_cases}")
    target_include_directories(qilin_difftest PRIVATE recomp/tests/difftest)
    target_link_libraries(qilin_difftest PRIVATE qilin_core qilin_rt qilin_warnings)
    if(MSVC)
        set_source_files_properties("${test_cases}" PROPERTIES COMPILE_OPTIONS "/w")
    else()
        set_source_files_properties("${test_cases}" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    add_test(NAME qilin_difftest COMMAND qilin_difftest)

    include(tools/player-kit/launcher/launcher.cmake)
    target_link_libraries(qilin_launcher_core PRIVATE Threads::Threads)
    if(TARGET qilin_launcher_build_test)
        add_dependencies(qilin_launcher_build_test qilin qilin_launcher_stub)
    endif()
endif()
