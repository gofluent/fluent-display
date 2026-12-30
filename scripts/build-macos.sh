#!/usr/bin/env bash
# Builds the macOS host (release), assembles FluentDisplay.app and reports artifacts.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST="$ROOT/host/macos"
APP_DIR="$HOST/build/FluentDisplay.app"

cd "$HOST"
echo "==> swift build -c release"
swift build -c release

BIN_DIR="$(swift build -c release --show-bin-path)"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"
cp "$BIN_DIR/FluentDisplayHost" "$APP_DIR/Contents/MacOS/FluentDisplayHost"
cp "$HOST/Resources/Info.plist" "$APP_DIR/Contents/Info.plist"
cp "$HOST/Resources/AppIcon.icns" "$APP_DIR/Contents/Resources/AppIcon.icns"

echo "==> codesign"
SIGN_HASH="$(security find-identity -v -p codesigning 2>/dev/null | grep "Fluent Display Local Signing" | head -1 | awk '{print $2}' || true)"
if [ -n "${SIGN_HASH:-}" ]; then
  # Stable local identity: macOS keeps Screen Recording permission across rebuilds.
  codesign --force --sign "$SIGN_HASH" --timestamp=none "$APP_DIR" >/dev/null 2>&1 && echo "signed with local identity Fluent Display Local Signing ($SIGN_HASH)" || echo "warning: local identity signing failed"
else
  codesign --force --sign - --timestamp=none "$APP_DIR" >/dev/null 2>&1 && echo "ad-hoc signed (run scripts/create-local-signing-cert.sh for a stable identity)" || echo "warning: ad-hoc codesign failed"
fi

echo "==> artifacts"
echo "  app: $APP_DIR"
echo "  cli: $BIN_DIR/fluent-display-cli"
