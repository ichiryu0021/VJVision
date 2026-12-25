#!/bin/bash
# VJVision 3.0 — reproducible macOS (Apple silicon, arm64) build.
#
# Requirements: macOS 13+, Xcode 15+ (or the matching Command Line Tools).
# No CMake, Qt, Homebrew or network access is needed: the console/visual use
# the system WKWebView, the native shell is Swift/AppKit, the reused C++ core
# is built with the system clang++ and beat-link-cpp is vendored under
# third_party/beatlink-macos.
#
# Usage:
#   bash macos/build_macos.sh            # full build -> dist/VJVision.app
#   bash macos/build_macos.sh --clean    # clear object/link cache and app first
#   bash macos/build_macos.sh --skip-beatlink   # reuse macos/build/beatlink-macos
#   bash macos/build_macos.sh --no-zip   # leave only the .app in dist/
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/macos/build"
OBJ="$BUILD/obj"
OBJ_REL="macos/build/obj"
DIST="$ROOT/dist"
APP="$DIST/VJVision.app"
BEAT_OUT="$BUILD/beatlink-macos"
ZIP="$DIST/VJVision-3.0.0-macOS-arm64.zip"
TARGET="arm64-apple-macos13.0"
MIN_OS="13.0"
APP_BIN="$APP/Contents/MacOS/VJVision"

CLEAN=0
SKIP_BEATLINK=0
DO_ZIP=1
for arg in "$@"; do
  case "$arg" in
    --clean) CLEAN=1 ;;
    --skip-beatlink) SKIP_BEATLINK=1 ;;
    --no-zip) DO_ZIP=0 ;;
    -h|--help)
      sed -n '1,23p' "$0"
      exit 0
      ;;
    *) echo "Unknown argument: $arg" >&2; exit 2 ;;
  esac
done

if [ "$(uname -s)" != "Darwin" ]; then
  echo "This build is for macOS/Darwin only (found $(uname -s))." >&2
  exit 2
fi
if [ "$(uname -m)" != "arm64" ]; then
  echo "This build is arm64-only. Build it on an Apple silicon Mac." >&2
  exit 2
fi
if ! command -v xcrun >/dev/null 2>&1; then
  echo "xcrun not found; install Xcode or its Command Line Tools." >&2
  exit 2
fi

SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
CXX=(xcrun clang++)
SWIFTC=(xcrun swiftc)

if [ "$CLEAN" -eq 1 ]; then
  for path in "$OBJ" "$BEAT_OUT" "$APP" "$ZIP" "$DIST/SHA256SUMS-macOS.txt"; do
    case "$path" in
      "$ROOT"/*) ;;
      *) echo "Refusing to remove unexpected path: $path" >&2; exit 2 ;;
    esac
  done
  rm -rf "$OBJ" "$BEAT_OUT" "$APP"
  rm -f "$ZIP" "$DIST/SHA256SUMS-macOS.txt"
fi

mkdir -p "$OBJ" "$DIST" "$APP/Contents/MacOS" "$APP/Contents/Resources"

echo "== [1/5] beat-link-cpp + dependency archives =="
if [ "$SKIP_BEATLINK" -eq 0 ]; then
  if [ ! -f "$ROOT/macos/scripts/build_beatlink_macos.sh" ]; then
    echo "Missing macos/scripts/build_beatlink_macos.sh" >&2
    exit 2
  fi
  bash "$ROOT/macos/scripts/build_beatlink_macos.sh"
else
  echo "   (skipped: reusing $BEAT_OUT)"
fi
if [ ! -f "$BEAT_OUT/lib/libbeatlink_macos.a" ]; then
  echo "Expected $BEAT_OUT/lib/libbeatlink_macos.a after beat-link build." >&2
  echo "See macos/README.md for build details." >&2
  exit 2
fi

echo "== [2/5] compile shared C++ engine + macOS C ABI =="
# The shared engine sources are the original Windows sources compiled unchanged
# except for the explicit cross-platform guards in util/{path_util,wav,audio_file,tags}.
ENGINE_SOURCES=(
  "src/fp/stft.cpp"
  "src/fp/peaks.cpp"
  "src/fp/hashing.cpp"
  "src/fp/fp_db.cpp"
  "src/fp/align.cpp"
  "src/audio/spectrum.cpp"
  "src/audio/beat_tracker.cpp"
  "src/engine/indexer.cpp"
  "src/engine/charge_engine.cpp"
  "src/util/audio_file.cpp"
  "src/util/tags.cpp"
  "third_party/pffft/pffft.cpp"
  "macos/cpp/engine_core.cpp"
  "macos/cpp/engine_capture.mm"
)
INCLUDES=(
  -I "$ROOT/macos/cpp"
  -I "$ROOT/src"
  -I "$ROOT/third_party/pffft"
  -I "$ROOT/third_party/dr_libs"
  -I "$ROOT/third_party/beatlink-macos/include"
  -I "$ROOT/third_party/beatlink-macos/deps/asio/include"
  -I "$ROOT/third_party/beatlink-macos/deps/kaitai"
  -I "$ROOT/third_party/beatlink-macos/deps/fmt/include"
  -I "$ROOT/third_party/beatlink-macos/deps/utf8proc"
  -I "$ROOT/third_party/beatlink-macos/deps/miniz/src"
  -I "$ROOT/third_party/beatlink-macos/deps/stb"
  -I "$ROOT/third_party/beatlink-macos/deps/sqlite3"
  -I "$BEAT_OUT/include"
)
# -g0: release build carries no DWARF; object-file paths are passed relative at link below.
COMMON_CXX=(-std=c++17 -O2 -g0 -arch arm64 -mmacosx-version-min="$MIN_OS" -pthread "${INCLUDES[@]}" -Wno-deprecated-declarations
  "-ffile-prefix-map=$ROOT=/build" "-fmacro-prefix-map=$ROOT=/build" "-fdebug-prefix-map=$ROOT=/build")

compile_one() {
  local src="$1"
  local name="${src//\//_}"
  name="${name//./_}"
  local out="$OBJ/${name}.o"
  echo "   $src"
  local flags=("${COMMON_CXX[@]}")
  case "$src" in
    *.mm) flags+=(-fobjc-arc) ;;
  esac
  "${CXX[@]}" "${flags[@]}" -c "$ROOT/$src" -o "$out"
}

for src in "${ENGINE_SOURCES[@]}"; do
  if [ ! -f "$ROOT/$src" ]; then
    echo "Missing source: $ROOT/$src" >&2
    exit 2
  fi
  compile_one "$src"
done

echo "== [3/5] compile Swift/AppKit shell + link =="
SWIFT_SOURCES=()
while IFS= read -r swift_file; do
  SWIFT_SOURCES+=("$swift_file")
done < <(find "$ROOT/macos/Sources/App" "$ROOT/macos/Sources/Console" "$ROOT/macos/Sources/Visual" "$ROOT/macos/Sources/Update" -name '*.swift' -type f 2>/dev/null | sort)
if [ "${#SWIFT_SOURCES[@]}" -eq 0 ]; then
  echo "No Swift sources found." >&2
  exit 2
fi
SWIFT_SOURCES_REL=()
for src in "${SWIFT_SOURCES[@]}"; do
  SWIFT_SOURCES_REL+=("${src#"$ROOT"/}")
  echo "   ${src#"$ROOT"/}"
done

# Link with the single merged beat-link archive produced by the step above.
# libbeatlink_macos.a bundles beatlink+fmt+kaitai+utf8proc+miniz+SQLite 3.45+
# vj_link_*; do NOT also pass -lsqlite3 (its sqlite3.h is used for FpDb).
LINK_LIBS=(
  -L "$BEAT_OUT/lib"
  -lbeatlink_macos
  -lc++
  -lpthread
  -framework AppKit
  -framework WebKit
  -framework Foundation
  -framework AVFoundation
  -framework CoreAudio
  -framework AudioToolbox
  -framework CoreMedia
  -framework CoreVideo
  -framework IOKit
)

# SwiftPM's build flags are deliberately not used: the final .app is assembled
# explicitly so the exact layout and local-only resources are easy to audit.
# Run swiftc from the repo root with RELATIVE source paths: #filePath is then
# embedded as "macos/Sources/..." instead of exposing a developer's home path
# in the public binary (prefix-map does not affect Swift's #filePath literal).
(
  cd "$ROOT"
  "${SWIFTC[@]}" \
    -swift-version 5 -O -whole-module-optimization \
    -target "$TARGET" -sdk "$SDKROOT" \
    -import-objc-header "$ROOT/macos/cpp/VJVision-Bridging-Header.h" \
    -file-prefix-map "$ROOT=/build" -debug-prefix-map "$ROOT=/build" \
    -o "$APP_BIN" \
    "${SWIFT_SOURCES_REL[@]}" "$OBJ_REL"/*.o \
    "${LINK_LIBS[@]}"
)

echo "== [4/5] assemble app bundle resources + Info.plist =="
cp "$ROOT/macos/Resources/App/Info.plist" "$APP/Contents/Info.plist"
printf 'APPL????' > "$APP/Contents/PkgInfo"
cp "$ROOT/macos/Resources/App/VJVision.icns" "$APP/Contents/Resources/VJVision.icns"
rm -rf "$APP/Contents/Resources/ConsoleWeb" "$APP/Contents/Resources/Console" "$APP/Contents/Resources/Visual" "$APP/Contents/Resources/Licenses"
mkdir -p "$APP/Contents/Resources/ConsoleWeb" "$APP/Contents/Resources/Console" "$APP/Contents/Resources/Licenses"
# Same src/ui/web files as Windows (no fork of app.js/index.html/styles.css/i18n.js).
ditto "$ROOT/src/ui/web" "$APP/Contents/Resources/ConsoleWeb"
# Local WKWebView bridge shim + Mac-only copy overrides, not shipped on Windows.
ditto "$ROOT/macos/Resources/Console" "$APP/Contents/Resources/Console"
# Public-package privacy scrub (app copy only; src/ui/web stays byte-identical
# to Windows): a demo LAN address and a personal-name example in upstream
# comments are replaced with documentation/placeholder values in the bundle.
if [ -f "$APP/Contents/Resources/ConsoleWeb/app.js" ]; then
  sed -i '' -E 's/192[.]168[.][0-9]+[.][0-9]+/192.0.2.10/g' "$APP/Contents/Resources/ConsoleWeb/app.js"
fi
if [ -f "$APP/Contents/Resources/ConsoleWeb/viz/hero-lcd.js" ]; then
  sed -i '' -E 's/DJ [A-Z]+ \(10\)/DJ NAME (10)/' "$APP/Contents/Resources/ConsoleWeb/viz/hero-lcd.js"
fi
# The console already includes src/ui/web/viz (same as the Windows qrc layout).
# Expose it as Resources/Visual via a relative symlink instead of duplicating
# the ~30 MB font set; VisualWindowController resolves Contents/Resources/Visual normally.
ln -s ConsoleWeb/viz "$APP/Contents/Resources/Visual"
cp "$ROOT/LICENSE" "$APP/Contents/Resources/Licenses/VJVision-MIT.txt"
cp "$ROOT/third_party/beatlink-macos/LICENSE.md" "$APP/Contents/Resources/Licenses/beat-link-cpp-EPL-2.0.md" 2>/dev/null || true
# Do NOT ship private notes/evidence/readmes in the app zip; licenses only.
cp "$ROOT/third_party/beatlink/LICENSE.md" "$APP/Contents/Resources/Licenses/beatlink-windows-original-EPL-2.0.md" 2>/dev/null || true
for lic in "$ROOT"/third_party/beatlink-macos/deps/*/LICENSE*; do
  [ -f "$lic" ] || continue
  dep="$(basename "$(dirname "$lic")")"
  cp "$lic" "$APP/Contents/Resources/Licenses/beatlink-dep-$dep-$(basename "$lic")"
done

plutil -lint "$APP/Contents/Info.plist" >/dev/null

echo "== [5/5] ad-hoc sign + archive =="
# Ad-hoc signature is enough for local use; it is not Developer ID notarization.
codesign --force --deep --sign - "$APP" >/dev/null
codesign --verify --deep --strict --verbose=2 "$APP" 2>&1 | tail -3

if [ "$DO_ZIP" -eq 1 ]; then
  rm -f "$ZIP"
  # Clean privacy/packaging: remove macOS provenance xattrs (otherwise ditto
  # writes AppleDouble ._* entries into the public zip), then create a zip that
  # keeps the Visual symlink and stores no extended attributes/resource forks.
  xattr -cr "$APP" 2>/dev/null || true
  ( cd "$DIST" && COPYFILE_DISABLE=1 /usr/bin/zip -q -r -X -y "$ZIP" "VJVision.app" )
fi
(
  cd "$DIST"
  shasum -a 256 "VJVision.app/Contents/MacOS/VJVision" > SHA256SUMS-macOS.txt
  if [ -f "$ZIP" ]; then shasum -a 256 "$(basename "$ZIP")" >> SHA256SUMS-macOS.txt; fi
)

echo
echo "Built: $APP"
echo "Binary: $APP_BIN"
if [ -f "$ZIP" ]; then echo "Archive: $ZIP"; fi
echo "Checksums: $DIST/SHA256SUMS-macOS.txt"
echo "Next: bash macos/tests/run_macos_smoke.sh"
