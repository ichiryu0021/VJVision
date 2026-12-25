#!/bin/bash
# macOS auto-updater test suite (task-9). Isolated temp dirs only; never
# touches dist/ or creates a GitHub Release.
#
# Usage:
#   bash macos/tests/update/run_update_tests.sh
#   bash macos/tests/update/run_update_tests.sh --only logic,e2e-top
#   bash macos/tests/update/run_update_tests.sh --skip-github --keep
#
# Requires: macOS arm64, Xcode/Command Line Tools (xcrun swiftc), python3, ditto.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$HERE/run_update_tests.py" "$@"
