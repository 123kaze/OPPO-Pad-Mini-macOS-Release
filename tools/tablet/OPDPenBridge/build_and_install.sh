#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DIR/../../.." && pwd)"
OUT="$ROOT/out/OPDPenBridge.app"
rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS" "$OUT/Contents/Resources"
cp "$DIR/Resources/AppIcon.icns" "$OUT/Contents/Resources/AppIcon.icns"

cat > "$OUT/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key>
  <string>OPDPenBridge</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundleIdentifier</key>
  <string>org.unixnu.opd-pen-bridge</string>
  <key>CFBundleName</key>
  <string>OPDPenBridge</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>1.0</string>
  <key>CFBundleVersion</key>
  <string>1</string>
  <key>LSUIElement</key>
  <true/>
  <key>NSBluetoothAlwaysUsageDescription</key>
  <string>Connect to OPPO Pencil 3 for battery level, pressure, and stylus sync.</string>
</dict>
</plist>
PLIST

clang -arch arm64 -fobjc-arc -O2 -Wall -Wextra \
  -framework Foundation -framework Cocoa -framework QuartzCore -framework CoreBluetooth \
  "$DIR/PenHUD.m" "$DIR/main.m" -o "$OUT/Contents/MacOS/OPDPenBridge"

SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
if [[ -z "$SIGN_ID" ]]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
if [[ -n "$SIGN_ID" ]]; then
  codesign --force --sign "$SIGN_ID" "$OUT"
  echo "Signed $OUT with: $SIGN_ID"
else
  codesign --force --sign - "$OUT"
  echo "Ad-hoc signed $OUT"
fi

if [[ "${1:-}" == "--deploy" || "${1:-}" == "--install" ]]; then
  TARGET="$(python3 -c "import sys; sys.path.insert(0,'$ROOT/scripts'); from ui_harness import discover_en1_ssh_target; _, t = discover_en1_ssh_target(5.0); print(t or '')")"
  if [[ -z "$TARGET" ]]; then
    echo "ERROR: could not discover en1 SSH target" >&2
    exit 1
  fi
  if [[ "${1:-}" == "--install" ]]; then
    tar -C "$ROOT/out" -cf - OPDPenBridge.app | ssh -6 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "macos@${TARGET}" \
      "rm -rf /Applications/OPDPenBridge.app && tar -C /Applications -xf - && mkdir -p ~/Library/LaunchAgents"
    scp -6 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "$DIR/org.unixnu.opd-pen-bridge.plist" "macos@[${TARGET}]:~/Library/LaunchAgents/"
    ssh -6 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "macos@${TARGET}" \
      "launchctl bootout gui/\$(id -u)/org.unixnu.opd-pen-bridge 2>/dev/null || true; pkill -f OPDPenBridge 2>/dev/null || true; sleep 0.2; launchctl bootstrap gui/\$(id -u) ~/Library/LaunchAgents/org.unixnu.opd-pen-bridge.plist"
    echo "Installed /Applications/OPDPenBridge.app + LaunchAgent on ${TARGET}"
  else
    tar -C "$ROOT/out" -cf - OPDPenBridge.app | ssh -6 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "macos@${TARGET}" "rm -rf /tmp/OPDPenBridge.app && tar -C /tmp -xf -"
    echo "Deployed to /tmp/OPDPenBridge.app on ${TARGET}"
  fi
fi
