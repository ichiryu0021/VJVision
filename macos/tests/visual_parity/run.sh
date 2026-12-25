#!/bin/bash
# ============================================================================
# VJVision 3.0 macOS parity — visual harness runner
#
#   macos/tests/visual_parity/run.sh [main|bundle|all]   (default: all)
#
# Builds (in /tmp/vjvisual-parity, never in the repo):
#   • visual-parity  — real WKWebView harness for src/ui/web/viz hosted by
#                      macos/Sources/Visual/VisualWindowController.swift
#                      → 96 checks + screenshots macos/docs/visual-parity-*.png
#                        + report macos/docs/visual-parity-report.json
#   • VJParity.app   — throw-away bundle layout to verify the no-argument
#                      VisualWindowController() locator finds
#                      Contents/Resources/Visual (same path as the built app).
#
# Environment: macOS arm64, Xcode command line tools (swiftc). No network,
# no third-party dependencies, no CUA / no other app is touched; the harness
# only opens its own temporary AppKit test window.
# ============================================================================
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
SRC="$ROOT/macos/Sources/Visual/VisualWindowController.swift"
HERE="$ROOT/macos/tests/visual_parity"
TMP="/tmp/vjvisual-parity"
LOG="$TMP/full.log"
BUNDLE_LOG="$TMP/bundle.log"
MODE="${1:-all}"

mkdir -p "$TMP"

build_harness() {
  echo "== build: visual-parity =="
  swiftc -swift-version 5 -O -framework AppKit -framework WebKit -framework CryptoKit \
    "$SRC" "$HERE/main.swift" -o "$TMP/visual-parity" || return 1
  echo "build_exit=0"
}

run_main() {
  echo "== run: visual-parity (cwd=$ROOT, real WKWebView, ~100s) =="
  ( cd "$ROOT" && "$TMP/visual-parity" ) > "$LOG" 2>&1
  local rc=$?
  echo "run_exit=$rc  log=$LOG"
  tail -5 "$LOG"
  return $rc
}

run_bundle() {
  echo "== build + run: VJParity.app bundle-locator check =="
  local APP="$TMP/VJParity.app"
  rm -rf "$APP"
  mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/Visual"
  ditto "$ROOT/src/ui/web/viz" "$APP/Contents/Resources/Visual" || return 1
  cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleExecutable</key><string>VJVision</string>
  <key>CFBundleIdentifier</key><string>local.vjvision.parity-harness</string>
  <key>CFBundleName</key><string>VJParity</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>3.0.0</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSPrincipalClass</key><string>NSApplication</string>
</dict></plist>
PLIST
  swiftc -swift-version 5 -O -framework AppKit -framework WebKit \
    "$SRC" "$HERE/bundle/main.swift" -o "$APP/Contents/MacOS/VJVision" || return 1
  codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true
  ( cd /tmp && "$APP/Contents/MacOS/VJVision" ) > "$BUNDLE_LOG" 2>&1
  local rc=$?
  echo "bundle_exit=$rc  log=$BUNDLE_LOG"
  tail -6 "$BUNDLE_LOG"
  return $rc
}

RC=0
case "$MODE" in
  main)   build_harness && run_main || RC=$? ;;
  bundle) run_bundle || RC=$? ;;
  all)    build_harness && run_main || RC=$?; run_bundle || RC=$? ;;
  *) echo "usage: $0 [main|bundle|all]"; exit 2 ;;
esac
echo "== done (exit $RC) =="
exit $RC
