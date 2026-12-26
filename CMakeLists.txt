cmake_minimum_required(VERSION 3.21)
project(VJVision VERSION 3.0.1 LANGUAGES C CXX)

# VJVision 2.0 — C++ rewrite (v1 was Python/dejavu).
# Version single source of truth: project(VERSION ...) on line 2.
# VJVISION_VERSION is force-derived from it and injected into the binary
# as VJVISION_VERSION_STR (util/version.h) so every build is stamped.
set(VJVISION_VERSION "${PROJECT_VERSION}" CACHE STRING "VJVision version string" FORCE)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Prevent MSBuild/CMake from auto-re-running configure during build
# (sandbox file restrictions block the regenerate step).
set(CMAKE_SUPPRESS_REGENERATION TRUE)

# --- Vendored third-party (M0 spike: pffft + sqlite3 amalgamation) ---
# pffft is replaced by our own radix-2 FFT in third_party/pffft/pffft.c
add_library(pffft STATIC third_party/pffft/pffft.cpp)
target_include_directories(pffft PUBLIC third_party/pffft)

# SQLite3 amalgamation
add_library(sqlite3 STATIC third_party/sqlite3_extract/sqlite-amalgamation-3490100/sqlite3.c)
target_include_directories(sqlite3 PUBLIC third_party/sqlite3_extract/sqlite-amalgamation-3490100)
if(MSVC)
    target_compile_definitions(sqlite3 PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION)
endif()

option(VJVC_WITH_QT "Build the Qt GUI/WebView2 console (M3+)" ON)

# Match engine: the "Music Battery" ChargeBarEngine
# (src/engine/charge_engine.cpp) is the one and only decision engine and is
# open source under MIT with required source attribution (see file header).

add_executable(VJVision WIN32
    src/main.cpp
    src/fp/stft.cpp
    src/fp/peaks.cpp
    src/fp/hashing.cpp
    src/fp/fp_db.cpp
    src/fp/align.cpp
    src/audio/wasapi_capture.cpp
    src/audio/spectrum.cpp
    src/audio/beat_tracker.cpp
    src/engine/indexer.cpp
    src/engine/charge_engine.cpp
    src/util/tags.cpp
    src/util/audio_file.cpp
    src/viz/ipc_pipe.cpp
    src/VJVision.rc
)
if(VJVC_WITH_QT)
    target_sources(VJVision PRIVATE
        src/viz/web_viz.cpp
        src/viz/viz_controller.cpp
        src/ui/prefs.cpp
        src/ui/console_bridge.cpp
        src/ui/webview_host.cpp
        src/link/prodjlink_service.cpp
        src/update/updater.cpp
        src/ui/web/web.qrc
        # The prebuilt beatlink.lib predates the dbserver port-refresh fix.
        # Compile the patched ConnectionManager into the executable as well;
        # an object passed to the linker takes precedence over a member of a
        # static library, so the fixed implementation replaces the old one.
        third_party/beatlink/src/dbserver/ConnectionManager.cpp
        # Same override for the metadata cache deadlock fix (two decks sharing
        # one track threw "resource deadlock would occur" and stopped updating).
        third_party/beatlink/src/data/MetadataFinder.cpp
        # The BeatGridFinder mirrors the same cached-track scan; TimeFinder
        # starts it once metadata is fetched, so it needs the same lock fix.
        third_party/beatlink/src/data/BeatGridFinder.cpp
    )
    set_target_properties(VJVision PROPERTIES AUTOMOC ON AUTORCC ON)
endif()

target_include_directories(VJVision PRIVATE src)

# Stamp every build with the CMake project version (see util/version.h).
target_compile_definitions(VJVision PRIVATE VJVISION_VERSION_STR="${VJVISION_VERSION}")

# ole32: CoCreateInstance / COM (WASAPI device enumerator, native dialogs)
# shell32: CommandLineToArgvW (wide argv → UTF-8) and ShellExecuteW
target_link_libraries(VJVision PRIVATE pffft sqlite3 ole32 shell32 oleaut32 uuid version shlwapi user32 gdi32 advapi32)

if(VJVC_WITH_QT)
    find_package(Qt6 REQUIRED COMPONENTS Gui Network)
    target_link_libraries(VJVision PRIVATE Qt6::Gui Qt6::Network)
    # WebView2 SDK is vendored from NuGet Microsoft.Web.WebView2 1.0.4370.26.
    # Static loader => no WebView2Loader.dll to deploy; the Evergreen Runtime is required.
    target_include_directories(VJVision PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/include")
    target_link_libraries(VJVision PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/x64/WebView2LoaderStatic.lib")
    # beat-link-cpp (EPL-2.0) is vendored under third_party/beatlink together with
    # its MSVC x64 prebuilt libraries and dependency headers (see its README).
    set(BEATLINK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/beatlink")
    set(BEATLINK_DEPS "${BEATLINK_ROOT}/deps")
    target_include_directories(VJVision PRIVATE
        "${BEATLINK_ROOT}/include"
        "${BEATLINK_DEPS}/asio/include"
        "${BEATLINK_DEPS}/kaitai"
        "${BEATLINK_DEPS}/fmt/include"
        "${BEATLINK_DEPS}/utf8proc"
        "${BEATLINK_DEPS}/miniz/src"
        "${BEATLINK_DEPS}/miniz/build"
        "${BEATLINK_DEPS}/stb"
        "${BEATLINK_DEPS}/sqlite3")
    target_link_libraries(VJVision PRIVATE
        "${BEATLINK_ROOT}/lib/beatlink.lib"
        "${BEATLINK_ROOT}/lib/fmt.lib"
        "${BEATLINK_ROOT}/lib/kaitai_struct_cpp_stl_runtime.lib"
        "${BEATLINK_ROOT}/lib/utf8proc_static.lib"
        "${BEATLINK_ROOT}/lib/miniz.lib"
        ws2_32 mswsock iphlpapi)
    target_compile_definitions(VJVision PRIVATE VJVC_WITH_QT=1 UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 UTF8PROC_STATIC)
endif()

if(MSVC)
    target_compile_options(VJVision PRIVATE /W3 /utf-8 /EHsc)
    target_compile_definitions(VJVision PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # The app manifest is embedded through VJVision.rc (PerMonitorV2 DPI).
    target_link_options(VJVision PRIVATE /MANIFEST:NO)
    target_compile_options(pffft PRIVATE /W0)
    target_compile_options(sqlite3 PRIVATE /W0)
endif()
