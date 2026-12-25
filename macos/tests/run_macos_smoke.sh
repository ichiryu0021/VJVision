#!/bin/bash
# End-to-end macOS app smoke test. Build first:
#   bash macos/build_macos.sh
# Then:
#   bash macos/tests/run_macos_smoke.sh
#
# The app is launched with VJVISION_SMOKE_REPORT so MacSmokeHarness drives the
# real WKWebView console + AppModel, then exits with 0/1 and writes:
#   docs/3.0-macos/evidence/smoke-report.json
#   docs/3.0-macos/evidence/macos-*.png
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
APP="${1:-$ROOT/dist/VJVision.app}"
BIN="$APP/Contents/MacOS/VJVision"
SMOKE_ROOT="$ROOT/macos/build/smoke"
REPORT_DIR="$ROOT/docs/3.0-macos/evidence"
FIXTURES="$ROOT/macos/tests/fixtures"
MUSIC="$SMOKE_ROOT/music"
DATA="$SMOKE_ROOT/data"

if [ ! -x "$BIN" ]; then
  echo "App executable not found: $BIN" >&2
  echo "Run: bash macos/build_macos.sh" >&2
  exit 2
fi

# Only remove the dedicated test directory, never a computed path outside it.
case "$SMOKE_ROOT" in
  "$ROOT"/macos/build/smoke) rm -rf "$SMOKE_ROOT" ;;
  *) echo "Refusing to clear unexpected smoke path: $SMOKE_ROOT" >&2; exit 2 ;;
esac
mkdir -p "$SMOKE_ROOT" "$REPORT_DIR" "$MUSIC" "$DATA"

python3 "$ROOT/macos/tests/generate_fixtures.py" "$FIXTURES"
# The indexer recursively finds *.wav, so the query-only file stays outside the
# directory that is indexed (2 indexed tracks is the regression expectation).
# Track A is copied from the tagged twin (identical PCM + ID3 title/artist and
# APIC cover) so the overlay metadata path is verified too; the standalone
# engine smoke keeps using the untagged originals for its filename fallback.
cp "$FIXTURES/01_signal_anchor_tagged.wav" "$MUSIC/01_signal_anchor.wav"
cp "$FIXTURES/02_quiet_orb.wav" "$MUSIC/"

REPORT="$REPORT_DIR/smoke-report.json"
rm -f "$REPORT"
STDOUT_LOG="$SMOKE_ROOT/app-stdout.log"

# The app now warms the ProDJ Link stack at launch (Windows 3.0 parity), which
# would make a VirtualCdj claim on the real LAN. Smoke tests use the link
# fault-inject hook by default; set VJ_LINK_FAULT_INJECT=live to test real LAN.
export VJ_LINK_FAULT_INJECT="${VJ_LINK_FAULT_INJECT:-no-devices}"

VJVISION_DATA_DIR="$DATA" \
VJVISION_SMOKE_REPORT="$REPORT_DIR" \
VJVISION_SMOKE_MUSIC_DIR="$MUSIC" \
VJVISION_REPO_ROOT="$ROOT" \
"$BIN" >"$STDOUT_LOG" 2>&1 &
APP_PID=$!

echo "Smoke app pid=$APP_PID log=$STDOUT_LOG"
TIMEOUT=150
START=$(date +%s)
EXIT_SEEN=""
while [ $(( $(date +%s) - START )) -lt "$TIMEOUT" ]; do
  if [ -f "$REPORT" ]; then
    # Let the app finish its exit() after writing the report.
    sleep 0.4
    if ! kill -0 "$APP_PID" 2>/dev/null; then EXIT_SEEN=1; break; fi
  fi
  if ! kill -0 "$APP_PID" 2>/dev/null; then
    wait "$APP_PID" || true
    EXIT_SEEN=1
    break
  fi
  sleep 0.25
done

if kill -0 "$APP_PID" 2>/dev/null; then
  echo "Smoke run timed out after ${TIMEOUT}s; terminating app pid $APP_PID" >&2
  kill -TERM "$APP_PID" 2>/dev/null || true
  sleep 1
  kill -KILL "$APP_PID" 2>/dev/null || true
fi
wait "$APP_PID" 2>/dev/null || true

if [ ! -f "$REPORT" ]; then
  echo "SMOKE FAILED: no report at $REPORT" >&2
  tail -80 "$STDOUT_LOG" >&2 || true
  exit 1
fi

python3 - "$REPORT" <<'PY'
import json, sys
p=sys.argv[1]
with open(p, 'r', encoding='utf-8') as f:
    r=json.load(f)
for c in r.get('checks', []):
    print(('PASS ' if c.get('ok') else 'FAIL ') + str(c.get('name')) + (' — ' + str(c.get('detail')) if c.get('detail') else ''))
print('\nSUMMARY: ok=%s failures=%s elapsed=%ss screenshots=%s' % (r.get('ok'), r.get('failures'), r.get('elapsedSec'), len(r.get('screenshots', []))))
if not r.get('ok'):
    sys.exit(1)
PY

echo "SMOKE OK: $REPORT"
echo "Console log: $(ls -1 "$REPORT_DIR" | wc -l | tr -d ' ') files in evidence directory"
