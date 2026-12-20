#!/bin/bash
# Build & sign standalone `opd-updater` (CLI + root LaunchDaemon `opd-updaterd`) for OPD2515.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDUpdater}"
BIN="$OUT_DIR/opd-updater"
PLIST_OUT="$OUT_DIR/org.unixnu.opd-updaterd.plist"

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TARGET="arm64-apple-macos26.0"

mkdir -p "$OUT_DIR"

echo "==> [1/2] Compiling opd-updater (CLI + opd-updaterd daemon)..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" -O \
  "$SCRIPT_DIR/OPDUpdaterCore.swift" \
  "$SCRIPT_DIR/OPDUpdaterSystem.swift" \
  "$SCRIPT_DIR/main.swift" \
  -framework Foundation -framework CryptoKit -framework IOKit -framework Security \
  -o "$BIN"

cp "$SCRIPT_DIR/org.unixnu.opd-updaterd.plist" "$PLIST_OUT"

echo "==> [2/2] Signing opd-updater..."
SIGN_ID="${OPD_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="-"
fi
codesign --force --sign "$SIGN_ID" "$BIN"

echo "PASS: Built $BIN ($(du -sh "$BIN" | awk '{print $1}'))"
