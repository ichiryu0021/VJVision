#!/bin/bash
# Verify that a second process for the same data directory exits instead of
# starting another console window. It does NOT toggle ProDJ Link.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
APP="${1:-$ROOT/dist/VJVision.app}"
BIN="$APP/Contents/MacOS/VJVision"
TMP="$ROOT/macos/build/single-instance"
OUT="$ROOT/docs/3.0-macos/evidence/single-instance.txt"

if [ ! -x "$BIN" ]; then echo "Missing $BIN" >&2; exit 2; fi
case "$TMP" in "$ROOT"/macos/build/single-instance) rm -rf "$TMP" ;; *) echo "unexpected tmp path" >&2; exit 2 ;; esac
mkdir -p "$TMP/data" "$(dirname "$OUT")"
# Warm ProDJ Link startup would otherwise send a VirtualCdj claim in this UI
# guard test; use the deterministic no-device hook unless explicitly overridden.
export VJ_LINK_FAULT_INJECT="${VJ_LINK_FAULT_INJECT:-no-devices}"

P1=""
P2=""
cleanup() {
  for p in "$P2" "$P1"; do
    if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then kill -TERM "$p" 2>/dev/null || true; fi
  done
  sleep 0.5
  for p in "$P2" "$P1"; do
    if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then kill -KILL "$p" 2>/dev/null || true; fi
  done
}
trap cleanup EXIT

VJVISION_DATA_DIR="$TMP/data" VJVISION_NO_ACTIVATE=1 "$BIN" >"$TMP/first.log" 2>&1 &
P1=$!
# The single-instance lock is acquired before any WKWebView loading.
for i in $(seq 1 60); do
  [ -s "$TMP/data/.VJVision.lock" ] && break
  sleep 0.1
done
if [ ! -s "$TMP/data/.VJVision.lock" ]; then
  echo "FAIL: first instance did not create the single-instance lock" | tee "$OUT"
  tail -30 "$TMP/first.log" || true
  exit 1
fi
sleep 0.5

VJVISION_DATA_DIR="$TMP/data" VJVISION_NO_ACTIVATE=1 "$BIN" >"$TMP/second.log" 2>&1 &
P2=$!
SECOND_EXITED=0
for i in $(seq 1 60); do
  if ! kill -0 "$P2" 2>/dev/null; then SECOND_EXITED=1; break; fi
  sleep 0.1
done

FIRST_ALIVE=0
kill -0 "$P1" 2>/dev/null && FIRST_ALIVE=1
COUNT=$(pgrep -f "$BIN" 2>/dev/null | wc -l | tr -d ' ')
{
  echo "single-instance test: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  echo "lock=$(cat "$TMP/data/.VJVision.lock" 2>/dev/null || true)"
  echo "first_alive=$FIRST_ALIVE"
  echo "second_exited_within_6s=$SECOND_EXITED"
  echo "matching_process_count=$COUNT"
  echo "second_log_bytes=$(wc -c < "$TMP/second.log" | tr -d ' ')"
  echo "second_log=$(cat "$TMP/second.log")"
} | tee "$OUT"

if [ "$FIRST_ALIVE" -ne 1 ] || [ "$SECOND_EXITED" -ne 1 ] || [ "$COUNT" -ne 1 ]; then
  echo "FAIL: single instance guard did not behave as expected" >&2
  exit 1
fi
echo "PASS: second launch exited; only the first instance remains."
