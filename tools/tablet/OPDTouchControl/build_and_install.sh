#!/bin/bash
# Build & package OPDTouchControl.app (Native macOS 26/27 Liquid Glass SwiftUI + NSGlassEffectView UI,
# ObjC++ IOKit HID bridge sharing Opd2515TouchGesture.h, and Control Center ControlWidget.appex).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDTouchControl}"
APP="$OUT_DIR/OPDTouchControl.app"
APPEX="$APP/Contents/PlugIns/OPDTouchControlWidget.appex"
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
AIMP="$TOOLCHAIN/usr/bin/appintentsmetadataprocessor"
ARCH="arm64"
TARGET="arm64-apple-macos26.0"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Helpers" "$APP/Contents/Library/LaunchDaemons" "$APPEX/Contents/MacOS" "$APPEX/Contents/Resources"

echo "==> [1/5] Compiling ObjC++ bridges (OPDHidBridge + OPDTelemetryBridge)..."
clang++ -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$REPO_ROOT/board/opd2515/package" \
  -I"$REPO_ROOT/tools/tablet/OPDUnlock" \
  -c "$SCRIPT_DIR/OPDHidBridge.mm" \
  -o "$OUT_DIR/OPDHidBridge.o"
clang++ -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$REPO_ROOT/board/opd2515/package" \
  -c "$SCRIPT_DIR/OPDTelemetryBridge.mm" \
  -o "$OUT_DIR/OPDTelemetryBridge.o"

echo "==> [2/5] Compiling Native macOS 26/27 Liquid Glass Control Center + Hardware Monitor app..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -import-objc-header "$SCRIPT_DIR/OPDHidBridge.h" \
  "$SCRIPT_DIR/OPDInteractionCore.swift" \
  "$SCRIPT_DIR/OPDRotationWindowAdapter.swift" \
  "$SCRIPT_DIR/OPDLiquidGlassUI.swift" \
  "$SCRIPT_DIR/OPDPopoverView.swift" \
  "$SCRIPT_DIR/OPDMainWindow.swift" \
  "$SCRIPT_DIR/OPDHardwareMonitorView.swift" \
  "$SCRIPT_DIR/OPDSettingsViews.swift" \
  "$SCRIPT_DIR/OPDLogSanitizer.swift" \
  "$SCRIPT_DIR/OPDDiagCore.swift" \
  "$SCRIPT_DIR/OPDLogRecorder.swift" \
  "$SCRIPT_DIR/OPDUnlockSettingsView.swift" \
  "$REPO_ROOT/tools/tablet/OPDUpdater/OPDUpdaterCore.swift" \
  "$SCRIPT_DIR/OPDUpdateStateCore.swift" \
  "$SCRIPT_DIR/OPDUpdateStore.swift" \
  "$SCRIPT_DIR/OPDUpdateView.swift" \
  "$SCRIPT_DIR/ControlWidgetReload.swift" \
  "$SCRIPT_DIR/Keyboard/OPDInputSourceManager.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardEngine.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardIPC.swift" \
  "$SCRIPT_DIR/Keyboard/OPDQuickTypeEngine.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardLayout.swift" \
  "$SCRIPT_DIR/Keyboard/OPDTopBarView.swift" \
  "$SCRIPT_DIR/Keyboard/OPDMultiTouchKeyView.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardPanel.swift" \
  "$SCRIPT_DIR/Keyboard/OPDFocusMonitor.swift" \
  "$SCRIPT_DIR/Onboarding/OPDOnboardingCore.swift" \
  "$SCRIPT_DIR/Onboarding/OPDOnboardingEnvironmentProbe.swift" \
  "$SCRIPT_DIR/Onboarding/OPDOnboardingAnimations.swift" \
  "$SCRIPT_DIR/Onboarding/OPDOnboardingViews.swift" \
  "$SCRIPT_DIR/Onboarding/OPDOnboardingWindowController.swift" \
  "$OUT_DIR/OPDHidBridge.o" \
  "$OUT_DIR/OPDTelemetryBridge.o" \
  -framework AppKit -framework SwiftUI -framework Combine -framework Charts -framework QuartzCore \
  -framework IOKit -framework CoreFoundation -framework WidgetKit -framework Carbon \
  -framework ApplicationServices -framework AVFoundation -framework CryptoKit -framework UniformTypeIdentifiers \
  -Xlinker -lc++ \
  -o "$APP/Contents/MacOS/OPDTouchControl"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDTouchControl</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDTouchControl</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPPO Pad 控制中心</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>3.0</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>MacOSX</string>
    </array>
    <key>CFBundleVersion</key>
    <string>3</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST
cp "$SCRIPT_DIR/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"

# Bundle crisp 256x256 @2x PNG snapshots of all four Liquid Glass OPD suite AppIcon.icns
# so Onboarding always renders authentic studio suite icons even before companion apps are updated.
mkdir -p "$APP/Contents/Resources/OnboardingIcons"
for suite_app in OPDTouchControl OPDInputMethod OPDPenBridge OPDMark; do
  suite_icns="$REPO_ROOT/tools/tablet/$suite_app/Resources/AppIcon.icns"
  if [ -f "$suite_icns" ]; then
    sips -s format png -z 256 256 "$suite_icns" \
      --out "$APP/Contents/Resources/OnboardingIcons/${suite_app}.png" >/dev/null 2>&1 || true
  fi
done

echo "==> [3/5] Compiling Control Center ControlWidget extension (.appex) + swiftconstvalues..."
cat > "$OUT_DIR/protocols.json" <<'JSON'
[
  "AppIntent",
  "SetValueIntent",
  "WidgetConfigurationIntent",
  "ControlConfigurationIntent",
  "AppEntity",
  "AppEnum",
  "AppShortcutsProvider",
  "ControlWidget",
  "Widget",
  "WidgetBundle"
]
JSON
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -application-extension \
  -module-name OPDTouchControlWidget \
  -Xfrontend -const-gather-protocols-file -Xfrontend "$OUT_DIR/protocols.json" \
  -Xfrontend -emit-const-values-path -Xfrontend "$OUT_DIR/widget.swiftconstvalues" \
  "$SCRIPT_DIR/OPDTouchControlWidget.swift" \
  -framework WidgetKit -framework SwiftUI -framework AppIntents -framework Foundation \
  -Xlinker -e -Xlinker _NSExtensionMain \
  -o "$APPEX/Contents/MacOS/OPDTouchControlWidget"

cat > "$APPEX/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleDisplayName</key>
    <string>OPPO Pad 控制项</string>
    <key>CFBundleExecutable</key>
    <string>OPDTouchControlWidget</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDTouchControl.Widget</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDTouchControlWidget</string>
    <key>CFBundlePackageType</key>
    <string>XPC!</string>
    <key>CFBundleShortVersionString</key>
    <string>2.0</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>MacOSX</string>
    </array>
    <key>CFBundleVersion</key>
    <string>2</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>NSExtension</key>
    <dict>
        <key>NSExtensionPointIdentifier</key>
        <string>com.apple.widgetkit-extension</string>
    </dict>
</dict>
</plist>
PLIST

echo "==> [4/5] Generating AppIntents Metadata.appintents for Control Center..."
printf "%s\n" "$SCRIPT_DIR/OPDTouchControlWidget.swift" > "$OUT_DIR/src.list"
printf "%s\n" "$OUT_DIR/widget.swiftconstvalues" > "$OUT_DIR/constvals.list"
if [ -x "$AIMP" ]; then
  "$AIMP" \
    --output "$APPEX/Contents/Resources" \
    --toolchain-dir "$TOOLCHAIN" \
    --module-name OPDTouchControlWidget \
    --sdk-root "$SDK" \
    --xcode-version 27A200c \
    --platform-family macOS \
    --deployment-target 26.0 \
    --target-triple "$TARGET" \
    --source-file-list "$OUT_DIR/src.list" \
    --swift-const-vals-list "$OUT_DIR/constvals.list" \
    --binary-file "$APPEX/Contents/MacOS/OPDTouchControlWidget" \
    --force \
    --no-app-shortcuts-localization 2>&1 || true
fi

cat > "$OUT_DIR/widget.entitlements" <<'ENT'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>com.apple.security.app-sandbox</key>
    <true/>
    <key>com.apple.security.temporary-exception.files.absolute-path.read-write</key>
    <array>
        <string>/tmp/opd2515_control_state.json</string>
        <string>/tmp/opd2515_touch_mode.txt</string>
    </array>
</dict>
</plist>
ENT

echo "==> [4.5/5] Building & bundling opd-updater CLI/daemon + ota_local_build.py + LaunchDaemon plist..."
UPDATER_STAGE="$OUT_DIR/OPDUpdater"
bash "$REPO_ROOT/tools/tablet/OPDUpdater/build_and_install.sh" "$UPDATER_STAGE"
cp "$UPDATER_STAGE/opd-updater" "$APP/Contents/Helpers/opd-updater"
mkdir -p "$APP/Contents/Resources/ota"
cp "$REPO_ROOT/scripts/ota_local_build.py" "$APP/Contents/Resources/ota/ota_local_build.py"
cp "$REPO_ROOT/scripts/firmware_pins.py" "$APP/Contents/Resources/ota/firmware_pins.py"
cp "$REPO_ROOT/scripts/prepare_esp_upgrade.py" "$APP/Contents/Resources/ota/prepare_esp_upgrade.py"
cp "$REPO_ROOT/scripts/prepare_runtime_inputs.py" "$APP/Contents/Resources/ota/prepare_runtime_inputs.py"
chmod 644 "$APP/Contents/Resources/ota/firmware_pins.py" "$APP/Contents/Resources/ota/ota_local_build.py" "$APP/Contents/Resources/ota/prepare_esp_upgrade.py" "$APP/Contents/Resources/ota/prepare_runtime_inputs.py"
cp "$UPDATER_STAGE/org.unixnu.opd-updaterd.plist" "$APP/Contents/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist"

echo "==> [5/5] Signing appex, opd-updater helper & app..."
# Prefer a stable local signing identity so macOS TCC (Accessibility / Device Control)
# binds by Team ID + Bundle ID instead of volatile ad-hoc CDHash across rebuilds.
# Override explicitly via OPD_CODESIGN_ID="-" for ad-hoc or a specific SHA-1/name.
SIGN_ID="${OPD_CODESIGN_ID:-}"
SIGN_DESC="explicit"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
  [ -n "$SIGN_ID" ] && SIGN_DESC="Developer ID Application (stable TCC identity)"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
  [ -n "$SIGN_ID" ] && SIGN_DESC="Apple Development (stable TCC identity)"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="-"
  SIGN_DESC="ad-hoc (fallback)"
fi
echo "    Signing mode: $SIGN_DESC"
codesign --force --sign "$SIGN_ID" "$APP/Contents/Helpers/opd-updater"
codesign --force --sign "$SIGN_ID" --entitlements "$OUT_DIR/widget.entitlements" "$APPEX"
codesign --force --sign "$SIGN_ID" "$APP"

echo "PASS: Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
