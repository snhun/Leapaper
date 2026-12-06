cmake_minimum_required(VERSION 3.24)

set(LEAPAPER_VERSION "0.0.0" CACHE STRING "Version (x.y.z or x.y.z.w, optional v prefix)")
if (NOT LEAPAPER_VERSION MATCHES "^[vV]?([0-9]+)\\.([0-9]+)\\.([0-9]+)(\\.([0-9]+))?$")
    message(FATAL_ERROR "LEAPAPER_VERSION must be x.y.z or x.y.z.w (optionally prefixed by v).")
endif()
set(LEAPAPER_VER_MAJOR "${CMAKE_MATCH_1}")
set(LEAPAPER_VER_MINOR "${CMAKE_MATCH_2}")
set(LEAPAPER_VER_PATCH "${CMAKE_MATCH_3}")
set(LEAPAPER_VER_TWEAK "${CMAKE_MATCH_5}")
if (LEAPAPER_VER_TWEAK STREQUAL "")
    set(LEAPAPER_VER_TWEAK 0)
endif()
foreach (part MAJOR MINOR PATCH TWEAK)
    # FILEVERSION stores each component in a 16-bit word; strip existing leading zeros.
    string(REGEX REPLACE "^0+([0-9])" "\\1" LEAPAPER_VER_${part} "${LEAPAPER_VER_${part}}")
    string(LENGTH "${LEAPAPER_VER_${part}}" part_length)
    if (part_length GREATER 5 OR LEAPAPER_VER_${part} GREATER 65535)
        message(FATAL_ERROR "LEAPAPER_VERSION components must be between 0 and 65535.")
    endif()
endforeach()
set(LEAPAPER_VER_4 "${LEAPAPER_VER_MAJOR}.${LEAPAPER_VER_MINOR}.${LEAPAPER_VER_PATCH}.${LEAPAPER_VER_TWEAK}")
set(LEAPAPER_VER_COMMA "${LEAPAPER_VER_MAJOR},${LEAPAPER_VER_MINOR},${LEAPAPER_VER_PATCH},${LEAPAPER_VER_TWEAK}")

project(Leapaper VERSION ${LEAPAPER_VER_4} LANGUAGES CXX)
if (NOT WIN32 OR NOT MSVC OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "^[xX]64$")
    message(FATAL_ERROR "Leapaper requires the Windows MSVC x64 toolchain and Windows SDK.")
endif()
enable_language(RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Strip CMake's default /GR and Release /O2 so /GR- and /O1 apply without override warnings.
string(REGEX REPLACE "(^| )/GR( |$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
string(REGEX REPLACE "(^| )/O2( |$)" " " CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")

function(leapaper_target_defaults target)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    # The same targets also compile .rc files, which must not receive cl.exe options.
    target_compile_options(${target} PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W3;/permissive-;/GR-;/Zc:inline>"
        "$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O1;/GL;/Gy;/Gw>"
    )
    target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:/LTCG;/OPT:REF;/OPT:ICF>")
endfunction()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/leapaper.manifest.in"
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.manifest"
    @ONLY
)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/leapaper.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.rc"
    @ONLY
)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/taskbar_tap.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/taskbar_tap.rc"
    @ONLY
)

add_executable(Leapaper WIN32
    src/main.cpp
    src/desktop_host.cpp
    src/mf_player.cpp
    src/seamless_loop_source.cpp
    src/codec_checker.cpp
    src/settings_store.cpp
    src/localization.cpp
    src/settings_window.cpp
    src/taskbar_manager.cpp
    src/video_optimizer.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.rc"
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.manifest"
)

target_include_directories(Leapaper PRIVATE src resources)

leapaper_target_defaults(Leapaper)
target_link_options(Leapaper PRIVATE
    /DELAYLOAD:comdlg32.dll
    /DELAYLOAD:comctl32.dll
    /DELAYLOAD:mfplat.dll
    /DELAYLOAD:mfreadwrite.dll
    /DELAYLOAD:d3d11.dll
    /DELAYLOAD:dxgi.dll
    /DELAYLOAD:dcomp.dll
)

target_link_libraries(Leapaper PRIVATE
    delayimp
    user32
    gdi32
    shell32
    comdlg32
    comctl32
    ole32
    oleaut32
    uuid
    advapi32
    dwmapi
    wtsapi32
    mfplat
    mfreadwrite
    mfuuid
    d3d11
    dxgi
    dcomp
)

# Windows 11 22H2+ XAML Taskbar Transparency TAP DLL (pure Windows SDK, zero third-party deps)
add_library(LeapaperTaskbarTAP SHARED
    src/taskbar_tap.cpp
    src/taskbar_tap.def
    "${CMAKE_CURRENT_BINARY_DIR}/taskbar_tap.rc"
)

target_include_directories(LeapaperTaskbarTAP PRIVATE src)

leapaper_target_defaults(LeapaperTaskbarTAP)

target_link_libraries(LeapaperTaskbarTAP PRIVATE
    user32
    ole32
    runtimeobject
    uuid
    dxguid
)

include(CTest)
if (BUILD_TESTING)
    # Helper checks never start the tray UI or touch Explorer on the CI runner. Each one asserts the
    # exact exit code, so a crash or a hang cannot masquerade as "rejected the arguments".
    set(LEAPAPER_ASSERT_EXIT_CODE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/AssertExitCode.cmake")

    add_test(NAME crop_missing_argument COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=2 -DARG1=--probe-crop
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME crop_missing_video COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--probe-crop
        "-DARG2=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-video.mp4"
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME picker_missing_arguments COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--pick-video
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME picker_signed_owner COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--pick-video -DARG2=-1 -DARG3=en-US
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME picker_owner_overflow COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--pick-video -DARG2=10000000000000000 -DARG3=en-US
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME picker_missing_owner COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--pick-video -DARG2=0 -DARG3=en-US
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME optimize_missing_arguments COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=2 -DARG1=--optimize-video
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME optimize_bad_dimensions COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=2 -DARG1=--optimize-video
        "-DARG2=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-video.mp4"
        "-DARG3=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-out.tmp"
        -DARG4=0 -DARG5=1080 -DARG6=30
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME optimize_bad_fps COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=2 -DARG1=--optimize-video
        "-DARG2=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-video.mp4"
        "-DARG3=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-out.tmp"
        -DARG4=1920 -DARG5=1080 -DARG6=0
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")
    add_test(NAME optimize_missing_video COMMAND ${CMAKE_COMMAND}
        "-DEXE=$<TARGET_FILE:Leapaper>" -DEXPECT_RC=1 -DARG1=--optimize-video
        "-DARG2=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-video.mp4"
        "-DARG3=${CMAKE_CURRENT_BINARY_DIR}/nonexistent-out.tmp"
        -DARG4=1920 -DARG5=1080 -DARG6=30
        -P "${LEAPAPER_ASSERT_EXIT_CODE}")

    # Compile the actual settings-store translation unit into a console test; the portable EXE
    # is not shipped with test code and the test never opens the user's data directory.
    add_executable(LeapaperSettingsTest src/settings_store.cpp)
    leapaper_target_defaults(LeapaperSettingsTest)
    target_compile_definitions(LeapaperSettingsTest PRIVATE LEAPAPER_SETTINGS_SELFTEST)
    target_link_libraries(LeapaperSettingsTest PRIVATE advapi32)
    add_test(NAME settings_store_selftest COMMAND LeapaperSettingsTest)

    set_tests_properties(crop_missing_argument crop_missing_video picker_missing_arguments
        picker_signed_owner picker_owner_overflow picker_missing_owner
        optimize_missing_arguments optimize_bad_dimensions optimize_bad_fps optimize_missing_video
        settings_store_selftest
        PROPERTIES TIMEOUT 30)
endif()
