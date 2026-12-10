#!/usr/bin/env bash
# Every automated test. Phone tests are skipped when no phone is on adb.
set -e
cd "$(dirname "$0")/.."
out=$(mktemp -d)
echo "== 1/4 state machine (15 scenarios)"
g++ -std=c++17 -O2 -Wall -Iinclude tests/fsm_test.cpp -o "$out/fsm" && "$out/fsm" | tail -1
echo "== 2/4 real recorded CSI through the firmware pipeline + synthetic rooms"
g++ -std=c++17 -O2 -Wall -Iinclude tests/replay_test.cpp -o "$out/replay" && "$out/replay" tests/data/still.log tests/data/busy.log tests/data/guided_demo.log | tail -1
echo "== 3/4 firmware builds, phone page in sync with the app"
pio run 2>&1 | grep -E "SUCCESS|FAILED|error"
if adb get-state >/dev/null 2>&1; then
  echo "== 4/4 app end-to-end on the phone WebView (mock ESP32)"
  uv run --offline --with playwright python -I tests/app_e2e.py | tail -1
else
  echo "== 4/4 skipped: no phone on adb"
fi
