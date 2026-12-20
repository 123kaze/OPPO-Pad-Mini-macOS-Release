#!/bin/bash
# Build & package self-contained OPDInputMethod.app (InputMethodKit + librime + rime-ice).
# Bundles librime and all transitive Homebrew dylibs into Contents/Frameworks/ with rewritten
# @executable_path/../Frameworks/ install names so OPD2515 requires zero Homebrew packages.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
WORKSPACE_ROOT="$(cd "$REPO_ROOT/.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDInputMethod}"
APP="$OUT_DIR/OPDInputMethod.app"

RIME_PREFIX="${RIME_PREFIX:-$(brew --prefix librime 2>/dev/null || echo /opt/homebrew/opt/librime)}"
RIME_ICE_DIR="${RIME_ICE_DIR:-$WORKSPACE_ROOT/inputs/rime/rime-ice}"
if [ ! -d "$RIME_ICE_DIR" ]; then
  RIME_ICE_DIR="$REPO_ROOT/inputs/rime/rime-ice"
fi

if [ ! -f "$RIME_PREFIX/include/rime_api.h" ]; then
  echo "ERROR: librime not found at $RIME_PREFIX (run: brew install librime)" >&2
  exit 1
fi
if [ ! -d "$RIME_ICE_DIR" ]; then
  echo "ERROR: rime-ice not found at $RIME_ICE_DIR (clone https://github.com/iDvel/rime-ice.git)" >&2
  exit 1
fi

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
ARCH="arm64"
TARGET="arm64-apple-macos26.0"

rm -rf "$APP" "$OUT_DIR/OPDRimeBridge.o"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Frameworks" "$APP/Contents/SharedSupport"

echo "==> [1/5] Compiling OPDRimeBridge.mm against librime ($RIME_PREFIX)..."
clang++ -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$RIME_PREFIX/include" \
  -c "$SCRIPT_DIR/OPDRimeBridge.mm" \
  -o "$OUT_DIR/OPDRimeBridge.o"

echo "==> [2/5] Compiling OPDInputMethod Swift + InputMethodKit binary..."
swiftc -target "$TARGET" -sdk "$SDK" -O \
  -import-objc-header "$SCRIPT_DIR/OPDRimeBridge.h" \
  "$SCRIPT_DIR/../OPDTouchControl/Keyboard/OPDKeyboardIPC.swift" \
  "$SCRIPT_DIR/OPDInputMethodController.swift" \
  "$SCRIPT_DIR/main.swift" \
  "$OUT_DIR/OPDRimeBridge.o" \
  -L"$RIME_PREFIX/lib" -lrime \
  -framework Cocoa -framework InputMethodKit -framework Carbon \
  -Xlinker -rpath -Xlinker @executable_path/../Frameworks \
  -Xlinker -lc++ \
  -o "$APP/Contents/MacOS/OPDInputMethod"

echo "==> [3/5] Bundling transitive Homebrew dylibs & rime-plugins into Contents/Frameworks/..."
if [ -d "$RIME_PREFIX/lib/rime-plugins" ]; then
  mkdir -p "$APP/Contents/Frameworks/rime-plugins"
  cp -L "$RIME_PREFIX/lib/rime-plugins/"*.dylib "$APP/Contents/Frameworks/rime-plugins/" 2>/dev/null || true
  chmod 755 "$APP/Contents/Frameworks/rime-plugins/"*.dylib 2>/dev/null || true
fi
python3 - "$APP/Contents/MacOS/OPDInputMethod" "$APP/Contents/Frameworks" <<'PY'
import glob, os, shutil, subprocess, sys

main_bin = sys.argv[1]
fw_dir = sys.argv[2]

def otool_deps(path):
    out = subprocess.check_output(["otool", "-L", path], text=True)
    deps = []
    for line in out.splitlines()[1:]:
        dep = line.strip().split(" (")[0]
        if dep.startswith("/opt/homebrew/") or dep.startswith("/usr/local/"):
            deps.append(dep)
    return deps

seen = {}
plugins = sorted(glob.glob(os.path.join(fw_dir, "rime-plugins", "*.dylib")))
for p in plugins:
    base = os.path.basename(p)
    subprocess.check_call(["install_name_tool", "-id", f"@executable_path/../Frameworks/rime-plugins/{base}", p])
queue = [main_bin] + plugins
while queue:
    cur = queue.pop(0)
    for dep in otool_deps(cur):
        base = os.path.basename(dep)
        dst = os.path.join(fw_dir, base)
        if base not in seen:
            real = os.path.realpath(dep)
            shutil.copy2(real, dst)
            os.chmod(dst, 0o755)
            seen[base] = dst
            subprocess.check_call(["install_name_tool", "-id", f"@executable_path/../Frameworks/{base}", dst])
            queue.append(dst)
        subprocess.check_call(["install_name_tool", "-change", dep, f"@executable_path/../Frameworks/{base}", cur])

print(f"    Bundled {len(seen)} self-contained dylibs + {len(plugins)} plugins: {', '.join(sorted(seen.keys()))}")
PY

echo "==> [4/5] Copying rime-ice (雾凇拼音) schema & dicts into Contents/SharedSupport/..."
cp -R "$RIME_ICE_DIR/"*.yaml "$APP/Contents/SharedSupport/" 2>/dev/null || true
for d in cn_dicts en_dicts opencc lua others; do
  if [ -d "$RIME_ICE_DIR/$d" ]; then
    cp -R "$RIME_ICE_DIR/$d" "$APP/Contents/SharedSupport/$d"
  fi
done
cp "$SCRIPT_DIR/default.custom.yaml" "$APP/Contents/SharedSupport/default.custom.yaml"
if [ -x "$RIME_PREFIX/bin/rime_deployer" ]; then
  echo "    Pre-compiling rime-ice dictionaries for instant cold start on tablet..."
  mkdir -p "$OUT_DIR/rime-build-tmp"
  cp "$SCRIPT_DIR/default.custom.yaml" "$OUT_DIR/rime-build-tmp/default.custom.yaml"
  "$RIME_PREFIX/bin/rime_deployer" --build "$OUT_DIR/rime-build-tmp" "$APP/Contents/SharedSupport" "$APP/Contents/SharedSupport/build" >/tmp/opd-rime-deploy.log 2>&1 || true
  rm -rf "$OUT_DIR/rime-build-tmp"
fi

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDInputMethod</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPD 拼音</string>
    <key>CFBundleDisplayName</key>
    <string>OPD 拼音（雾凇）</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSUIElement</key>
    <string>1</string>
    <key>NSPrincipalClass</key>
    <string>NSApplication</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>InputMethodConnectionName</key>
    <string>OPDRime_Connection</string>
    <key>InputMethodServerControllerClass</key>
    <string>OPDInputMethodController</string>
    <key>TISIntendedLanguage</key>
    <string>zh-Hans</string>
    <key>tisInputSourceID</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>TISInputSourceID</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>ComponentInputModeDict</key>
    <dict>
        <key>tsInputModeListKey</key>
        <dict>
            <key>org.unixnu.inputmethod.OPDRime.Pinyin</key>
            <dict>
                <key>TISInputSourceID</key>
                <string>org.unixnu.inputmethod.OPDRime.Pinyin</string>
                <key>TISIntendedLanguage</key>
                <string>zh-Hans</string>
                <key>TISIconLabels</key>
                <dict>
                    <key>Primary</key>
                    <string>拼</string>
                </dict>
                <key>tsInputModeDefaultStateKey</key>
                <true/>
                <key>tsInputModeIsVisibleKey</key>
                <true/>
                <key>tsInputModeMenuIconFileKey</key>
                <string>OPDPinyin.tiff</string>
                <key>tsInputModePaletteIconFileKey</key>
                <string>OPDPinyin.tiff</string>
                <key>tsInputModePrimaryInScriptKey</key>
                <true/>
                <key>tsInputModeScriptKey</key>
                <string>smSimpChinese</string>
            </dict>
        </dict>
        <key>tsVisibleInputModeOrderedArrayKey</key>
        <array>
            <string>org.unixnu.inputmethod.OPDRime.Pinyin</string>
        </array>
    </dict>
    <key>tsInputMethodCharacterRepertoireKey</key>
    <array>
        <string>Hans</string>
    </array>
    <key>tsInputMethodIconFileKey</key>
    <string>OPDPinyin.tiff</string>
    <key>TISIconLabels</key>
    <dict>
        <key>Primary</key>
        <string>拼</string>
    </dict>
</dict>
</plist>
PLIST
cp "$SCRIPT_DIR/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"

echo "    Generating monochrome template menu bar icon (OPDPinyin.tiff + OPDPinyin@2x.pdf)..."
swift - "$APP/Contents/Resources/OPDPinyin.tiff" "$APP/Contents/Resources/OPDPinyin@2x.pdf" <<'SWIFT'
import AppKit
import CoreGraphics
import Foundation

let tiffPath = CommandLine.arguments[1]
let pdfPath = CommandLine.arguments[2]

func drawBadge(in rect: CGRect) {
    let inset = rect.insetBy(dx: rect.width * 0.06, dy: rect.height * 0.06)
    let radius = inset.width * 0.22
    let path = NSBezierPath(roundedRect: inset, xRadius: radius, yRadius: radius)
    path.lineWidth = max(1.0, rect.width * 0.085)
    NSColor.black.setStroke()
    path.stroke()

    let font = NSFont(name: "PingFangSC-Medium", size: rect.width * 0.62)
        ?? NSFont.systemFont(ofSize: rect.width * 0.62, weight: .medium)
    let attrs: [NSAttributedString.Key: Any] = [
        .font: font,
        .foregroundColor: NSColor.black,
    ]
    let str = NSAttributedString(string: "拼", attributes: attrs)
    let sz = str.size()
    let pt = NSPoint(
        x: rect.midX - sz.width * 0.5,
        y: rect.midY - sz.height * 0.5 + rect.height * 0.03
    )
    str.draw(at: pt)
}

func makeRep(px: Int) -> NSBitmapImageRep {
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .calibratedRGB, bytesPerRow: 0, bitsPerPixel: 0
    )!
    rep.size = NSSize(width: 16, height: 16)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    drawBadge(in: CGRect(x: 0, y: 0, width: 16, height: 16))
    NSGraphicsContext.restoreGraphicsState()
    return rep
}

let img = NSImage(size: NSSize(width: 16, height: 16))
img.addRepresentation(makeRep(px: 16))
img.addRepresentation(makeRep(px: 32))
img.addRepresentation(makeRep(px: 48))
img.isTemplate = true
if let data = img.tiffRepresentation(using: .lzw, factor: 0) {
    try data.write(to: URL(fileURLWithPath: tiffPath))
}

var mediaBox = CGRect(x: 0, y: 0, width: 16, height: 16)
if let consumer = CGDataConsumer(url: URL(fileURLWithPath: pdfPath) as CFURL),
   let ctx = CGContext(consumer: consumer, mediaBox: &mediaBox, nil) {
    ctx.beginPDFPage(nil)
    let gctx = NSGraphicsContext(cgContext: ctx, flipped: false)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = gctx
    drawBadge(in: mediaBox)
    NSGraphicsContext.restoreGraphicsState()
    ctx.endPDFPage()
    ctx.closePDF()
}
SWIFT

mkdir -p "$APP/Contents/Resources/zh-Hans.lproj" "$APP/Contents/Resources/Base.lproj"
printf '"org.unixnu.inputmethod.OPDRime.Pinyin" = "OPD 拼音（雾凇）";\n"CFBundleName" = "OPD 拼音";\n' > "$APP/Contents/Resources/zh-Hans.lproj/InfoPlist.strings"
printf '"org.unixnu.inputmethod.OPDRime.Pinyin" = "OPD Pinyin";\n"CFBundleName" = "OPD Pinyin";\n' > "$APP/Contents/Resources/Base.lproj/InfoPlist.strings"

echo "==> [5/5] Signing Frameworks & OPDInputMethod.app..."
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
for dylib in "$APP/Contents/Frameworks/"*.dylib "$APP/Contents/Frameworks/rime-plugins/"*.dylib; do
  [ -f "$dylib" ] && codesign --force --sign "$SIGN_ID" "$dylib"
done
codesign --force --sign "$SIGN_ID" "$APP"

echo "PASS: Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
