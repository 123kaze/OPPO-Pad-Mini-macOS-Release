#!/bin/bash
# Build OPDUnlockProbe.bundle (U1.3 S1 probe) and opd-lock-ctl helper.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDUnlockProbe}"
SIGN_ID="${OPD_PROBE_SIGN_ID:--}"
BUNDLE="$OUT_DIR/OPDUnlockProbe.bundle"

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TOOLCHAIN="/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain"
PLATFORM_PLUGINS="$(cd "$(dirname "$SDK")/../usr/lib/swift/host/plugins" 2>/dev/null && pwd || true)"
PLUGIN_ARGS=()
if [ -n "$PLATFORM_PLUGINS" ] && [ -d "$PLATFORM_PLUGINS" ] && [ -x "$TOOLCHAIN/usr/bin/swift-plugin-server" ]; then
  PLUGIN_ARGS=(-external-plugin-path "$PLATFORM_PLUGINS#$TOOLCHAIN/usr/bin/swift-plugin-server")
fi

rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS"

echo "==> Compiling OPDUnlockProbe.mm..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$REPO_ROOT/board/opd2515/package" \
  -c "$SCRIPT_DIR/OPDUnlockProbe.mm" \
  -o "$OUT_DIR/OPDUnlockProbe.o"

echo "==> Compiling OPDUnlockProbeView.swift..."
swiftc -parse-as-library -target arm64-apple-macos26.0 -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -emit-object "$SCRIPT_DIR/OPDUnlockProbeView.swift" \
  -o "$OUT_DIR/OPDUnlockProbeView.o"

echo "==> Linking OPDUnlockProbe.bundle (Mach-O bundle)..."
swiftc -target arm64-apple-macos26.0 -sdk "$SDK" \
  -Xlinker -bundle \
  "$OUT_DIR/OPDUnlockProbe.o" "$OUT_DIR/OPDUnlockProbeView.o" \
  -framework Cocoa -framework SwiftUI -framework Security -framework SecurityInterface \
  -framework IOKit -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE/Contents/MacOS/OPDUnlockProbe"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDUnlockProbe</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDUnlockProbe</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDUnlockProbe</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
</dict>
</plist>
PLIST

codesign --force --sign "$SIGN_ID" "$BUNDLE"
echo "PASS: Built $BUNDLE (sign=$SIGN_ID)"

echo "==> Compiling opd-lock-ctl..."
clang -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" -O2 -Wall -Wextra \
  "$SCRIPT_DIR/opd-lock-ctl.c" -o "$OUT_DIR/opd-lock-ctl"
codesign --force --sign "-" "$OUT_DIR/opd-lock-ctl"
echo "PASS: Built $OUT_DIR/opd-lock-ctl"
