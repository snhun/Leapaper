cmake_minimum_required(VERSION 3.24)

set(LEAPAPER_VERSION "0.0.0" CACHE STRING "Version passed from workflow (-DLEAPAPER_VERSION=x.y.z)")
string(REGEX REPLACE "^[vV]" "" _lp_ver_clean "${LEAPAPER_VERSION}")
string(REGEX MATCHALL "[0-9]+" _lp_ver_parts "${_lp_ver_clean}")
list(LENGTH _lp_ver_parts _lp_ver_len)

if (_lp_ver_len GREATER 0)
    list(GET _lp_ver_parts 0 LEAPAPER_VER_MAJOR)
else()
    set(LEAPAPER_VER_MAJOR 0)
endif()
if (_lp_ver_len GREATER 1)
    list(GET _lp_ver_parts 1 LEAPAPER_VER_MINOR)
else()
    set(LEAPAPER_VER_MINOR 0)
endif()
if (_lp_ver_len GREATER 2)
    list(GET _lp_ver_parts 2 LEAPAPER_VER_PATCH)
else()
    set(LEAPAPER_VER_PATCH 0)
endif()
if (_lp_ver_len GREATER 3)
    list(GET _lp_ver_parts 3 LEAPAPER_VER_TWEAK)
else()
    set(LEAPAPER_VER_TWEAK 0)
endif()

set(LEAPAPER_VER_4 "${LEAPAPER_VER_MAJOR}.${LEAPAPER_VER_MINOR}.${LEAPAPER_VER_PATCH}.${LEAPAPER_VER_TWEAK}")
set(LEAPAPER_VER_COMMA "${LEAPAPER_VER_MAJOR},${LEAPAPER_VER_MINOR},${LEAPAPER_VER_PATCH},${LEAPAPER_VER_TWEAK}")

project(Leapaper VERSION ${LEAPAPER_VER_MAJOR}.${LEAPAPER_VER_MINOR}.${LEAPAPER_VER_PATCH} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if (MSVC)
    # Strip CMake's default /GR and Release /O2 so /GR- and /O1 apply cleanly without D9025 warnings.
    string(REGEX REPLACE "(^| )/GR( |$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "(^| )/O2( |$)" " " CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
endif()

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

add_executable(Leapaper WIN32
    src/main.cpp
    src/desktop_host.cpp
    src/mf_player.cpp
    src/codec_checker.cpp
    src/settings_store.cpp
    src/localization.cpp
    src/settings_window.cpp
    src/taskbar_manager.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.rc"
    "${CMAKE_CURRENT_BINARY_DIR}/leapaper.manifest"
)

target_include_directories(Leapaper PRIVATE src resources)

target_compile_definitions(Leapaper PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if (MSVC)
    target_compile_options(Leapaper PRIVATE /utf-8 /W3 /permissive- /GR- /Zc:inline $<$<CONFIG:Release>:/O1 /GL /Gy /Gw>)
    target_link_options(Leapaper PRIVATE
        /DELAYLOAD:comdlg32.dll
        /DELAYLOAD:comctl32.dll
        /DELAYLOAD:mfplat.dll
        /DELAYLOAD:mfreadwrite.dll
        /DELAYLOAD:d3d11.dll
        /DELAYLOAD:dxgi.dll
        /DELAYLOAD:dcomp.dll
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
    target_link_libraries(Leapaper PRIVATE delayimp)
endif()

target_link_libraries(Leapaper PRIVATE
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
)

target_include_directories(LeapaperTaskbarTAP PRIVATE src)

target_compile_definitions(LeapaperTaskbarTAP PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if (MSVC)
    target_compile_options(LeapaperTaskbarTAP PRIVATE /utf-8 /W3 /permissive- /GR- /Zc:inline $<$<CONFIG:Release>:/O1 /GL /Gy /Gw>)
    target_link_options(LeapaperTaskbarTAP PRIVATE $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
endif()

target_link_libraries(LeapaperTaskbarTAP PRIVATE
    user32
    ole32
    runtimeobject
    uuid
    dxguid
)
