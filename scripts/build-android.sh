#!/usr/bin/env bash
# Builds the Android client (debug APK + unit tests). Requires Android SDK and JDK 17.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/client/android"
export JAVA_HOME="${JAVA_HOME:-/opt/homebrew/opt/openjdk@17}"
export PATH="$JAVA_HOME/bin:$PATH"
./gradlew --no-daemon :app:testDebugUnitTest :app:assembleDebug
echo "APK: $ROOT/client/android/app/build/outputs/apk/debug/app-debug.apk"
