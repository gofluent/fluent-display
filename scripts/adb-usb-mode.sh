#!/usr/bin/env bash
# Enables USB/ADB transport for a connected Android tablet:
#  - adb reverse tcp:47800 tcp:47800 (control + RTP video over the USB tunnel)
#  - sets the Android app's usbAdb preference to true (if the app is installed/debuggable)
# Re-run after unplugging/replugging the USB cable. On the tablet the USB/ADB button can also toggle it.
set -euo pipefail
adb reverse tcp:47800 tcp:47800
adb reverse --list | grep "tcp:47800" || true
if adb shell pm path app.fluentdisplay.android >/dev/null 2>&1; then
  adb shell am force-stop app.fluentdisplay.android || true
  PREFS="$(adb shell "run-as app.fluentdisplay.android cat shared_prefs/fluent_display.xml" 2>/dev/null || true)"
  TMP="$(mktemp)"
  if [ -n "$PREFS" ]; then
    printf '%s' "$PREFS" > "$TMP"
    if grep -q 'name="usbAdb"' "$TMP"; then
      sed -i '' 's|<boolean name="usbAdb" value="[^"]*" />|<boolean name="usbAdb" value="true" />|' "$TMP"
    else
      sed -i '' 's|</map>|    <boolean name="usbAdb" value="true" />\n</map>|' "$TMP"
    fi
    adb push "$TMP" /data/local/tmp/fdprefs.xml >/dev/null
    adb shell "run-as app.fluentdisplay.android cp /data/local/tmp/fdprefs.xml shared_prefs/fluent_display.xml"
  fi
  rm -f "$TMP"
  adb shell am start -n app.fluentdisplay.android/.MainActivity >/dev/null
fi
echo "USB/ADB mode ready: tablet connects to 127.0.0.1:47800 through adb reverse."
