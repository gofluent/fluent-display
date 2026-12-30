#!/usr/bin/env bash
# Runs the macOS host test suite. Hardware-dependent tests skip themselves when the
# environment lacks the private API or Screen Recording permission, and run for real
# on a GUI session with permission.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/host/macos"

echo "==> swift test"
swift test

echo "==> done"
