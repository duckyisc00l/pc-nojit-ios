#!/bin/bash
# Run an app in the iPhone Simulator and save its log and a screenshot.
# Usage: ci/sim_run.sh <path to .app> <bundle id> <out dir> [seconds]
set -u
APP="$1"; BID="$2"; OUT="$3"; SECS="${4:-60}"
mkdir -p "$OUT"
UDID=$(xcrun simctl list devices available -j | python3 -c '
import json,sys
d=json.load(sys.stdin)["devices"]
for rt in sorted(d, reverse=True):
    if "iOS" in rt:
        for dev in d[rt]:
            if dev["name"].startswith("iPhone"):
                print(dev["udid"]); sys.exit()')
echo "device $UDID"
xcrun simctl boot "$UDID" 2>/dev/null; xcrun simctl bootstatus "$UDID" -b
sleep 15
xcrun simctl install "$UDID" "$APP" 2> "$OUT/install-err.txt" || { { echo "INSTALL FAILED"; cat "$OUT/install-err.txt"; } > "$OUT/sim.md"; cat "$OUT/sim.md"; exit 0; }
xcrun simctl terminate "$UDID" "$BID" 2>/dev/null || true
OLD=$(xcrun simctl get_app_container "$UDID" "$BID" data 2>/dev/null) && rm -f "$OLD/Documents/x2_log.txt" "$OLD/Documents/x2_interp_targets.txt"
# skip the settings screen; extra variables come from SIM_ENV ("A=1 B=2"), passed with SIMCTL_CHILD_
export SIMCTL_CHILD_X2_LAUNCHER=0
for kv in ${SIM_ENV:-}; do export "SIMCTL_CHILD_$kv"; done
xcrun simctl launch --stdout="$PWD/$OUT/stdout.txt" --stderr="$PWD/$OUT/stderr.txt" "$UDID" "$BID" | tee "$OUT/launch.txt"
DATA=$(xcrun simctl get_app_container "$UDID" "$BID" data)
for i in $(seq 1 "$SECS"); do
  if [ -f "$DATA/Documents/x2_log.txt" ] && grep -qE "PASS|FAIL|returned" "$DATA/Documents/x2_log.txt"; then break; fi
  sleep 1
done
sleep 2
cp "$DATA/Documents/x2_log.txt" "$OUT/x2_log.txt" 2>/dev/null || echo "(no x2_log.txt)" > "$OUT/x2_log.txt"
cp "$DATA/Documents/x2_interp_targets.txt" "$OUT/" 2>/dev/null || true
xcrun simctl io "$UDID" screenshot "$OUT/screen.png" >/dev/null 2>&1
RUNNING=$(xcrun simctl spawn "$UDID" launchctl list | grep -c "UIKitApplication:$BID" || true)
EXE=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$APP/Info.plist")
xcrun simctl spawn "$UDID" log show --last 5m --predicate "process == \"$EXE\"" --style compact 2>/dev/null | tail -200 > "$OUT/syslog.txt"
cp ~/Library/Logs/DiagnosticReports/${EXE}*.ips "$OUT/" 2>/dev/null || true
{
  RESULT=$(grep -E "M[0-9][A-Z]* (PASS|FAIL)" "$OUT/x2_log.txt" | tail -1)
  echo "SUMMARY: ${RESULT:-no result line} (still running: $RUNNING)"
  echo
  echo '```'; tail -80 "$OUT/x2_log.txt"; echo '```'
  [ -f "$OUT/x2_interp_targets.txt" ] && echo "interpreted functions: $(wc -l < "$OUT/x2_interp_targets.txt")"
  echo '```'; grep -h "x2 interp\|x2:" "$OUT/stderr.txt" | head -20; echo '```'
} > "$OUT/sim.md"
cat "$OUT/sim.md"
