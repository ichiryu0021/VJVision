#!/bin/sh
# Build & run the VJVision macOS audio engine smoke test.
#
#   sh macos/cpp/tests/run_smoke.sh [--keep] [--no-fixtures] [--capture]
#
# No CMake, no Qt, no Homebrew, no Swift.  Uses the Xcode command-line clang++
# and the macOS SDK (AVFoundation / AudioToolbox / CoreAudio / Foundation) plus
# the system libsqlite3 (the vendored third_party/sqlite3_extract/sqlite3.c is
# missing from this checkout — see engine_sources.txt / audio-notes.md).
#
# Two build flavours:
#   * default (standalone, no beatlink): engine_core.cpp is compiled WITHOUT
#     beatlink headers -> the ProDJ reference-waveform provider is compiled out
#     and the test drives the same gain math through
#     vj_engine_test_set_reference().  Uses -lsqlite3.
#   * VJ_SMOKE_WITH_BEATLINK=1: adds the beatlink include dirs and links the
#     ProDJ Link archive at macos/build/beatlink-macos (override with
#     VJ_BEATLINK_OUT=<dir>), like the real app build.  This validates that the
#     production WaveformFinder/VirtualCdj/MetadataFinder/TimeFinder code path
#     compiles, links and runs safely with no link worker active.  The archive
#     bundles SQLite, so -lsqlite3 is not passed in this mode.
#
# The compiler output goes to $VJ_SMOKE_BUILD_DIR (default: a temp dir).
# The engine's own test output is saved to macos/cpp/tests/smoke-last-run.log
# and echoed to stdout; exit code is the smoke test's exit code (0 = pass).
set -u

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$ROOT" || exit 1

CXX="${CXX:-clang++}"
BUILD="${VJ_SMOKE_BUILD_DIR:-${TMPDIR:-/tmp}/vj_audio_core_smoke_build}"
WITH_BEATLINK="${VJ_SMOKE_WITH_BEATLINK:-0}"
BEATLINK_OUT="${VJ_BEATLINK_OUT:-$ROOT/macos/build/beatlink-macos}"
mkdir -p "$BUILD" || exit 1

COMMON="-std=c++17 -O2 -fPIC -mmacosx-version-min=13.0 -Wall -Wextra -Wno-unused-parameter"
INCLUDES="-Isrc -Ithird_party/pffft -Ithird_party/sqlite3_extract/sqlite-amalgamation-3490100 -Imacos/cpp"
EXTRA_LINK=""
SQLITE_LINK="-lsqlite3"

if [ "$WITH_BEATLINK" = "1" ]; then
    if [ ! -f "$BEATLINK_OUT/lib/libbeatlink_macos.a" ]; then
        echo "VJ_SMOKE_WITH_BEATLINK=1 but $BEATLINK_OUT/lib/libbeatlink_macos.a is missing." >&2
        echo "Build it first:  bash macos/scripts/build_beatlink_macos.sh   (or drop VJ_SMOKE_WITH_BEATLINK)" >&2
        exit 2
    fi
    echo "[mode] beatlink-enabled (reference-waveform provider compiled in; link worker not started)"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/include"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/asio/include"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/kaitai"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/fmt/include"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/utf8proc"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/miniz/src"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/stb"
    INCLUDES="$INCLUDES -I$ROOT/third_party/beatlink-macos/deps/sqlite3"
    INCLUDES="$INCLUDES -I$BEATLINK_OUT/include"
    COMMON="$COMMON -Wno-deprecated-declarations -DVJ_ENGINE_WITH_BEATLINK=1"
    # The beatlink archive bundles beatlink+fmt+kaitai+utf8proc+miniz+SQLite;
    # do NOT also pass -lsqlite3 in this mode.
    SQLITE_LINK=""
    EXTRA_LINK="-L $BEATLINK_OUT/lib -lbeatlink_macos -lpthread -framework IOKit -framework CoreFoundation -framework Security"
else
    echo "[mode] standalone (no beatlink; reference-waveform provider driven by the test override)"
fi

# Shared C++ core (the same objects the final app links) + engine + capture.
SHARED_CPP="third_party/pffft/pffft.cpp
src/fp/stft.cpp
src/fp/peaks.cpp
src/fp/hashing.cpp
src/fp/fp_db.cpp
src/fp/align.cpp
src/audio/spectrum.cpp
src/audio/beat_tracker.cpp
src/engine/indexer.cpp
src/engine/charge_engine.cpp
src/util/audio_file.cpp
src/util/tags.cpp
macos/cpp/engine_core.cpp"

OBJS=""
for src in $SHARED_CPP; do
    obj="$BUILD/$(basename "$src" .cpp).o"
    echo "[build] $src"
    # shellcheck disable=SC2086
    "$CXX" $COMMON $INCLUDES -c "$src" -o "$obj" || exit 1
    OBJS="$OBJS $obj"
done

echo "[build] macos/cpp/engine_capture.mm"
# shellcheck disable=SC2086
"$CXX" $COMMON -fobjc-arc $INCLUDES -c macos/cpp/engine_capture.mm -o "$BUILD/engine_capture.o" || exit 1
OBJS="$OBJS $BUILD/engine_capture.o"

echo "[build] macos/cpp/tests/engine_smoke.cpp"
# shellcheck disable=SC2086
"$CXX" $COMMON $INCLUDES -c macos/cpp/tests/engine_smoke.cpp -o "$BUILD/engine_smoke.o" || exit 1
OBJS="$OBJS $BUILD/engine_smoke.o"

echo "[link] engine_smoke"
# shellcheck disable=SC2086
"$CXX" -mmacosx-version-min=13.0 $OBJS \
    $SQLITE_LINK $EXTRA_LINK \
    -framework AVFoundation -framework AudioToolbox -framework CoreAudio -framework Foundation \
    -o "$BUILD/engine_smoke" || exit 1

if [ "$WITH_BEATLINK" = "1" ]; then
    LOG="$ROOT/macos/cpp/tests/smoke-last-run-beatlink.log"
else
    LOG="$ROOT/macos/cpp/tests/smoke-last-run.log"
fi
echo "[run] $BUILD/engine_smoke $*"
rc=0
"$BUILD/engine_smoke" "$@" > "$LOG" 2>&1 || rc=$?
cat "$LOG"
echo "[done] exit code: $rc (full output saved to $LOG)"
exit $rc
