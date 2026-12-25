#!/bin/bash
# build_beatlink_macos.sh — reproducible, CMake-free build of beat-link-cpp +
# the Qt-free VJVision ProDJ Link read-only service for macOS (arm64).
#
# Vendor tree:  third_party/beatlink-macos/   (EPL-2.0, see LICENSE.md / README.md)
# Sources:      macos/cpp/link_mac.h, macos/cpp/link_mac.cpp, macos/cpp/link_mac_smoke.cpp
# Outputs:      macos/build/beatlink-macos/{lib,bin,include,app-libs.txt,build-info.txt}
#
# Usage:
#   macos/scripts/build_beatlink_macos.sh                # incremental build
#   macos/scripts/build_beatlink_macos.sh --clean        # remove output dir first
#   macos/scripts/build_beatlink_macos.sh --test         # build, then run link_smoke 6s
#   macos/scripts/build_beatlink_macos.sh --test -- --fault-inject no-devices
#   JOBS=8 ARCH=arm64 macos/scripts/build_beatlink_macos.sh
#
# Environment:
#   JOBS        parallel compile jobs (default: hw.ncpu)
#   ARCH        target arch (default: host uname -m; the app is arm64)
#   BEATLINK_OUT override output dir (default: macos/build/beatlink-macos)
#   CC / CXX    compiler overrides (default: Xcode /usr/bin/clang[++])
#
# The generated static archive libbeatlink_macos.a is self-contained: it
# bundles beat-link-cpp, fmt, Kaitai runtime, utf8proc, miniz, SQLite 3.45 and
# the vj_link_* C API, with no main(). Only libc++/libSystem are needed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SRC="${ROOT}/third_party/beatlink-macos"
CPP_DIR="${ROOT}/macos/cpp"
OUT="${BEATLINK_OUT:-${ROOT}/macos/build/beatlink-macos}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
ARCH="${ARCH:-$(uname -m)}"
MIN_OS="${MACOSX_DEPLOYMENT_TARGET:-13.0}"
CC="${CC:-/usr/bin/clang}"
CXX="${CXX:-/usr/bin/clang++}"
AR="${AR:-/usr/bin/ar}"
RANLIB="${RANLIB:-/usr/bin/ranlib}"
LIBTOOL="${LIBTOOL:-/usr/bin/libtool}"

DO_CLEAN=0
DO_TEST=0
SMOKE_ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --clean) DO_CLEAN=1 ;;
        --test) DO_TEST=1 ;;
        -j|--jobs) JOBS="$2"; shift ;;
        --help|-h)
            sed -n '2,32p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        --)
            shift
            SMOKE_ARGS=("$@")
            break ;;
        *)
            echo "build_beatlink_macos.sh: unknown argument: $1 (try --help)" >&2
            exit 2 ;;
    esac
    shift
done

for tool in "$CC" "$CXX" "$AR" "$RANLIB" "$LIBTOOL"; do
    if [ ! -x "$tool" ]; then
        echo "build_beatlink_macos.sh: required tool not executable: $tool" >&2
        exit 1
    fi
done
for f in "$SRC/include/beatlink/BeatLink.hpp" "$SRC/src/VirtualCdj.cpp" \
         "$SRC/deps/fmt/src/format.cc" "$SRC/deps/sqlite3/sqlite3.c" \
         "$CPP_DIR/link_mac.h" "$CPP_DIR/link_mac.cpp"; do
    if [ ! -f "$f" ]; then
        echo "build_beatlink_macos.sh: missing required source: $f" >&2
        exit 1
    fi
done

if [ "$DO_CLEAN" = "1" ]; then
    # Verify the resolved target is the intended build directory before removing.
    case "$OUT" in
        */macos/build/beatlink-macos|*/macos/build/beatlink-macos-*) rm -rf -- "$OUT" ;;
        *) echo "refusing --clean for unexpected output dir: $OUT" >&2; exit 2 ;;
    esac
fi

# If the workspace moved, stale .d files/objects refer to old absolute paths.
if [ -f "$OUT/.root" ] && [ "$(cat "$OUT/.root")" != "$ROOT" ]; then
    rm -rf -- "$OUT/obj"
fi
mkdir -p "$OUT/obj/beatlink" "$OUT/obj/deps" "$OUT/obj/vjlink" "$OUT/obj/smoke" \
         "$OUT/lib" "$OUT/bin" "$OUT/include"
printf '%s\n' "$ROOT" > "$OUT/.root"

# ---------------------------------------------------------------------------
# Source lists (mirrors beat-link-cpp CMakeLists.txt at commit 0405b47)
# ---------------------------------------------------------------------------
BEATLINK_SOURCES=(
    src/Util.cpp
    src/DeviceAnnouncement.cpp
    src/DeviceFinder.cpp
    src/Beat.cpp
    src/BeatFinder.cpp
    src/DeviceUpdate.cpp
    src/CdjStatus.cpp
    src/MixerStatus.cpp
    src/Metronome.cpp
    src/PrecisePosition.cpp
    src/MediaDetails.cpp
    src/data/SlotReference.cpp
    src/data/CueList.cpp
    src/data/TrackMetadata.cpp
    src/data/WaveformPreview.cpp
    src/data/WaveformDetail.cpp
    src/data/MetadataFinder.cpp
    src/data/BeatGridFinder.cpp
    src/data/WaveformFinder.cpp
    src/data/ArtFinder.cpp
    src/data/AnalysisTagFinder.cpp
    src/data/CrateDigger.cpp
    src/data/MenuLoader.cpp
    src/data/SignatureFinder.cpp
    src/data/TimeFinder.cpp
    src/data/OpusProvider.cpp
    src/data/ZipArchive.cpp
    src/data/SqliteConnection.cpp
    src/data/AnlzParser.cpp
    src/data/PdbParser.cpp
    src/data/AlbumArt.cpp
    src/dbserver/DataReader.cpp
    src/dbserver/Field.cpp
    src/dbserver/NumberField.cpp
    src/dbserver/StringField.cpp
    src/dbserver/BinaryField.cpp
    src/dbserver/Message.cpp
    src/dbserver/Client.cpp
    src/dbserver/ConnectionManager.cpp
    src/VirtualRekordbox.cpp
    src/VirtualCdj.cpp
    src/generated/rekordbox_anlz.cpp
    src/generated/rekordbox_pdb.cpp
)

# ---------------------------------------------------------------------------
# Generate a small Makefile so parallel/incremental builds work with the
# stock macOS /usr/bin/make (GNU make 3.81) — no CMake, no Homebrew.
# ---------------------------------------------------------------------------
MAKEFILE="$OUT/Makefile"
{
cat <<MAKE
# Generated by macos/scripts/build_beatlink_macos.sh — do not edit by hand.
SHELL := /bin/bash
ROOT := ${ROOT}
SRC := ${SRC}
OUT := ${OUT}
CC := ${CC}
CXX := ${CXX}
AR := ${AR}
RANLIB := ${RANLIB}
LIBTOOL := ${LIBTOOL}
ARCH := ${ARCH}
MIN_OS := ${MIN_OS}

CXX_COMMON := -std=c++17 -O2 -g0 -fPIC -arch \$(ARCH) -mmacosx-version-min=\$(MIN_OS) -DNDEBUG
CFLAGS := -std=c11 -O2 -g0 -fPIC -arch \$(ARCH) -mmacosx-version-min=\$(MIN_OS) -DNDEBUG -w -I\$(SRC)/deps/utf8proc -I\$(SRC)/deps/miniz/src -I\$(SRC)/deps/miniz/build -I\$(SRC)/deps/sqlite3
CXXFLAGS := \$(CXX_COMMON) -DASIO_STANDALONE -D_DARWIN_C_SOURCE -DUTF8PROC_STATIC -DKS_STR_ENCODING_ICONV \\
    -I\$(SRC)/include -I\$(SRC)/src/generated -I\$(SRC)/deps/asio/include \\
    -I\$(SRC)/deps/fmt/include -I\$(SRC)/deps/kaitai -I\$(SRC)/deps/utf8proc \\
    -I\$(SRC)/deps/miniz/src -I\$(SRC)/deps/miniz/build -I\$(SRC)/deps/stb -I\$(SRC)/deps/sqlite3 \\
    -I\$(ROOT)/macos/cpp \\
    -Wno-deprecated-declarations -Wno-unused-parameter -Wno-unused-variable \\
    -Wno-sign-compare -Wno-missing-field-initializers -Wno-unknown-warning-option \
    -Wno-deprecated-literal-operator

BL_CPP := ${BEATLINK_SOURCES[*]}
BL_OBJ := \$(patsubst %.cpp,\$(OUT)/obj/beatlink/%.o,\$(BL_CPP))

FMT_OBJ := \$(OUT)/obj/deps/fmt/src/format.o \$(OUT)/obj/deps/fmt/src/os.o
KAITAI_OBJ := \$(OUT)/obj/deps/kaitai/kaitai/kaitaistream.o
UTF8PROC_OBJ := \$(OUT)/obj/deps/utf8proc/utf8proc.o
MINIZ_OBJ := \$(OUT)/obj/deps/miniz/src/miniz.o \$(OUT)/obj/deps/miniz/src/miniz_zip.o \\
             \$(OUT)/obj/deps/miniz/src/miniz_tinfl.o \$(OUT)/obj/deps/miniz/src/miniz_tdef.o
SQLITE_OBJ := \$(OUT)/obj/deps/sqlite3/sqlite3.o
VJLINK_OBJ := \$(OUT)/obj/vjlink/link_mac.o
SMOKE_OBJ := \$(OUT)/obj/smoke/link_mac_smoke.o
COMBINED_OBJ := \$(BL_OBJ) \$(FMT_OBJ) \$(KAITAI_OBJ) \$(UTF8PROC_OBJ) \$(MINIZ_OBJ) \$(SQLITE_OBJ) \$(VJLINK_OBJ)

.PHONY: all libs clean
all: libs smoke

\$(OUT)/obj/beatlink/%.o: \$(SRC)/%.cpp
	@mkdir -p \$(dir \$@)
	@echo "  CXX  beatlink/\$*"
	@\$(CXX) \$(CXXFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/obj/deps/%.o: \$(SRC)/deps/%.cc
	@mkdir -p \$(dir \$@)
	@echo "  CXX  deps/\$*"
	@\$(CXX) \$(CXXFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/obj/deps/%.o: \$(SRC)/deps/%.cpp
	@mkdir -p \$(dir \$@)
	@echo "  CXX  deps/\$*"
	@\$(CXX) \$(CXXFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/obj/deps/%.o: \$(SRC)/deps/%.c
	@mkdir -p \$(dir \$@)
	@echo "  CC   deps/\$*"
	@\$(CC) \$(CFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/obj/deps/sqlite3/sqlite3.o: CFLAGS += -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION

\$(OUT)/obj/vjlink/link_mac.o: \$(ROOT)/macos/cpp/link_mac.cpp \$(ROOT)/macos/cpp/link_mac.h
	@mkdir -p \$(dir \$@)
	@echo "  CXX  vjlink/link_mac.cpp"
	@\$(CXX) \$(CXXFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/obj/smoke/link_mac_smoke.o: \$(ROOT)/macos/cpp/link_mac_smoke.cpp \$(ROOT)/macos/cpp/link_mac.h
	@mkdir -p \$(dir \$@)
	@echo "  CXX  smoke/link_mac_smoke.cpp"
	@\$(CXX) \$(CXXFLAGS) -MMD -MP -c \$< -o \$@

\$(OUT)/lib/libbeatlink.a: \$(BL_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libbeatlink.a"

\$(OUT)/lib/libfmt.a: \$(FMT_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libfmt.a"

\$(OUT)/lib/libkaitai.a: \$(KAITAI_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libkaitai.a"

\$(OUT)/lib/libutf8proc.a: \$(UTF8PROC_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libutf8proc.a"

\$(OUT)/lib/libminiz.a: \$(MINIZ_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libminiz.a"

\$(OUT)/lib/libsqlite3.a: \$(SQLITE_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libsqlite3.a"

\$(OUT)/lib/libvjlink.a: \$(VJLINK_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(AR) rcs \$@ \$^ && \$(RANLIB) \$@
	@echo "  AR   lib/libvjlink.a"

# One self-contained archive for the Swift app: beatlink + all deps + vj_link_*.
# Built with Apple libtool so member names never collide; contains NO main().
\$(OUT)/lib/libbeatlink_macos.a: \$(COMBINED_OBJ)
	@mkdir -p \$(dir \$@)
	@rm -f \$@
	@\$(LIBTOOL) -static -o \$@ \$^
	@echo "  LIBTOOL lib/libbeatlink_macos.a"

libs: \$(OUT)/lib/libbeatlink_macos.a

\$(OUT)/bin/link_smoke: \$(SMOKE_OBJ) \$(OUT)/lib/libbeatlink_macos.a
	@mkdir -p \$(dir \$@)
	@echo "  LINK bin/link_smoke"
	@\$(CXX) \$(CXX_COMMON) \$(SMOKE_OBJ) \$(OUT)/lib/libbeatlink_macos.a -o \$@ -lpthread -liconv

smoke: \$(OUT)/bin/link_smoke

-include \$(BL_OBJ:.o=.d) \$(FMT_OBJ:.o=.d) \$(KAITAI_OBJ:.o=.d) \$(UTF8PROC_OBJ:.o=.d) \\
    \$(MINIZ_OBJ:.o=.d) \$(SQLITE_OBJ:.o=.d) \$(VJLINK_OBJ:.o=.d) \$(SMOKE_OBJ:.o=.d)
MAKE
} > "$MAKEFILE"

echo "== beatlink macOS build"
echo "   root:   $ROOT"
echo "   vendor: $SRC"
echo "   output: $OUT"
echo "   arch:   $ARCH (min macOS $MIN_OS), jobs: $JOBS"

LOG="$OUT/build.log"
if ! make -f "$MAKEFILE" -j"$JOBS" all > "$LOG" 2>&1; then
    echo "BUILD FAILED — last 60 lines of $LOG:" >&2
    tail -60 "$LOG" >&2
    exit 1
fi
grep -E '^(  (CXX|CC|AR|LINK|LIBTOOL)|.*error:)' "$LOG" || true

# ---------------------------------------------------------------------------
# Merged include tree for consumers that want one -I flag (optional).
# The app only needs macos/cpp/link_mac.h; these are for C++ consumers.
# ---------------------------------------------------------------------------
INC_OUT="$OUT/include"
rm -rf -- "$INC_OUT"
mkdir -p "$INC_OUT"
cp -R "$SRC/include/beatlink" "$INC_OUT/beatlink"
cp -R "$SRC/deps/fmt/include/fmt" "$INC_OUT/fmt"
cp -R "$SRC/deps/asio/include/asio" "$INC_OUT/asio"
cp "$SRC/deps/asio/include/asio.hpp" "$INC_OUT/asio.hpp"
cp -R "$SRC/deps/kaitai/kaitai" "$INC_OUT/kaitai"
cp "$SRC/deps/utf8proc/utf8proc.h" "$INC_OUT/utf8proc.h"
cp "$SRC/deps/stb/stb_image.h" "$SRC/deps/stb/stb_image_write.h" "$INC_OUT/"
cp "$SRC/deps/miniz/src/miniz.h" "$SRC/deps/miniz/src/miniz_common.h" \
   "$SRC/deps/miniz/src/miniz_tdef.h" "$SRC/deps/miniz/src/miniz_tinfl.h" \
   "$SRC/deps/miniz/src/miniz_zip.h" "$SRC/deps/miniz/build/miniz_export.h" "$INC_OUT/"
cp "$SRC/deps/sqlite3/sqlite3.h" "$INC_OUT/sqlite3.h"

# ---------------------------------------------------------------------------
# Fixed link configuration for the Swift app (one flag per line).
# libbeatlink_macos.a is self-contained: beatlink + fmt + kaitai + utf8proc +
# miniz + SQLite 3.45 + vj_link_* (no main()).
# ---------------------------------------------------------------------------
LIBS_TXT="$OUT/app-libs.txt"
cat > "$LIBS_TXT" <<EOF
-I${ROOT}/macos/cpp
-I${INC_OUT}
-L${OUT}/lib
-lbeatlink_macos
-lc++
-lpthread
EOF

# Exact command-line form for quick copy/paste into a build script.
cat > "$OUT/app-link-flags.txt" <<EOF
-I${ROOT}/macos/cpp -I${INC_OUT} -L${OUT}/lib -lbeatlink_macos -lc++ -lpthread
EOF

# ---------------------------------------------------------------------------
# Build metadata
# ---------------------------------------------------------------------------
SDK_VER="$(xcrun --show-sdk-version 2>/dev/null || echo unknown)"
{
    echo "built_at:        $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
    echo "root:            $ROOT"
    echo "vendor_tree:     $SRC"
    echo "upstream:        daitomanabe/beat-link-cpp @ 0405b47 (see PROVENANCE.md)"
    echo "compiler:        $("$CXX" --version | head -1)"
    echo "sdk:             $SDK_VER"
    echo "arch:            $ARCH"
    echo "min_macos:       $MIN_OS"
    echo "sqlite:          $(grep -m1 '#define SQLITE_VERSION ' "$SRC/deps/sqlite3/sqlite3.h" | sed 's/.*"\(.*\)"/\1/')"
    echo "fmt:             $(grep -m1 '#define FMT_VERSION ' "$SRC/deps/fmt/include/fmt/core.h" | awk '{print $3}')"
    echo "outputs:"
    ls -l "$OUT/lib"/*.a | awk '{printf "  %-32s %10s bytes\n", $9, $5}'
    echo "  $OUT/bin/link_smoke"
    echo "link_options:    $(cat "$OUT/app-link-flags.txt")"
    echo "note:            libbeatlink_macos.a includes sqlite3.o, so do NOT also compile/link"
    echo "                 another sqlite3.c into the same app (duplicate symbols); omit -lsqlite3."
} > "$OUT/build-info.txt"

echo "== build OK"
cat "$OUT/build-info.txt"

if [ "$DO_TEST" = "1" ]; then
    echo "== running link_smoke ${SMOKE_ARGS[*]:-}"
    "$OUT/bin/link_smoke" ${SMOKE_ARGS[@]+"${SMOKE_ARGS[@]}"}
fi
