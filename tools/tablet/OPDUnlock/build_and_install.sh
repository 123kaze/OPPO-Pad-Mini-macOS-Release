#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign & optionally deploy OPDUnlock (OPDUnlockPlugin.bundle + opd-unlockd + opd-unlock-ctl).
#
# Usage:
#   bash tools/tablet/OPDUnlock/build_and_install.sh [--deploy] [out_dir]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
DEPLOY=0
OUT_DIR=""

for arg in "$@"; do
  case "$arg" in
    --deploy) DEPLOY=1 ;;
    *) OUT_DIR="$arg" ;;
  esac
done
[ -z "$OUT_DIR" ] && OUT_DIR="$REPO_ROOT/out/OPDUnlock"

BUNDLE="$OUT_DIR/OPDUnlockPlugin.bundle"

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

mkdir -p "$OUT_DIR"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

echo "==> [1/4] Compiling opd-unlock-ctl & opd-unlockd..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlock-ctl.mm" \
  -framework Foundation -framework ApplicationServices -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/opd-unlock-ctl"

clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlockd.mm" \
  -framework Foundation -framework OpenDirectory -framework Security -framework IOKit -framework SystemConfiguration \
  -o "$OUT_DIR/opd-unlockd"

echo "==> [2/4] Compiling OPDUnlockPlugin (ObjC++ mechanism + Liquid Glass PIN/Pattern SwiftUI)..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Plugin" \
  -c "$SCRIPT_DIR/Plugin/OPDUnlockMechanism.mm" \
  -o "$OUT_DIR/OPDUnlockMechanism.o"

swiftc -parse-as-library -whole-module-optimization -target arm64-apple-macos26.0 -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -module-name OPDUnlockPlugin \
  -emit-object \
  "$SCRIPT_DIR/Plugin/OPDPatternGridView.swift" \
  "$SCRIPT_DIR/Plugin/OPDPinPadView.swift" \
  -o "$OUT_DIR/OPDUnlockSwiftUI.o"

echo "==> [3/4] Linking OPDUnlockPlugin.bundle..."
swiftc -target arm64-apple-macos26.0 -sdk "$SDK" \
  -Xlinker -bundle \
  "$OUT_DIR/OPDUnlockMechanism.o" "$OUT_DIR/OPDUnlockSwiftUI.o" \
  -framework Cocoa -framework SwiftUI -framework Combine -framework ImageIO \
  -framework Security -framework IOKit -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE/Contents/MacOS/OPDUnlockPlugin"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDUnlockPlugin</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDUnlockPlugin</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDUnlockPlugin</string>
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

echo "==> [4/4] Signing binaries & AuthorizationPlugin bundle..."
SIGN_ID="${OPD_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
[ -z "$SIGN_ID" ] && SIGN_ID="-"
echo "    Signing identity: $SIGN_ID"

codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlock-ctl"
codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlockd"
codesign --force --sign "$SIGN_ID" "$BUNDLE"

echo "PASS: Built OPDUnlockPlugin.bundle ($(du -sh "$BUNDLE" | awk '{print $1}')), opd-unlockd, opd-unlock-ctl"

if [ "$DEPLOY" -eq 1 ]; then
  echo "==> Deploying OPDUnlock suite to tablet over USB-C en1 SSH..."
  python3 - "$REPO_ROOT" "$OUT_DIR" "$SCRIPT_DIR" <<'PY'
import io, subprocess, sys, tarfile
from pathlib import Path
repo_root, out_dir, script_dir = sys.argv[1], sys.argv[2], sys.argv[3]
sys.path.insert(0, str(Path(repo_root) / "scripts"))
import ui_harness

_, target = ui_harness.discover_en1_ssh_target(wait_sec=10.0)
if not target:
    print("FAIL: tablet en1 IPv6 SSH not found", file=sys.stderr)
    sys.exit(1)
ssh = ui_harness.TabletSsh(target)
try:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        tf.add(f"{out_dir}/OPDUnlockPlugin.bundle", arcname="OPDUnlockPlugin.bundle")
        tf.add(f"{out_dir}/opd-unlockd", arcname="opd-unlockd")
        tf.add(f"{out_dir}/opd-unlock-ctl", arcname="opd-unlock-ctl")
        tf.add(f"{script_dir}/org.unixnu.opd-unlockd.plist", arcname="org.unixnu.opd-unlockd.plist")
        tf.add(f"{script_dir}/restore_authdb.sh", arcname="restore_authdb.sh")
    cmd = r'''
rm -rf /tmp/opd_unlock_stage && mkdir -p /tmp/opd_unlock_stage && tar -xf - -C /tmp/opd_unlock_stage
echo macos | sudo -S sh -c '
  mkdir -p "/Library/Application Support/org.unixnu.OPDUnlock" /usr/local/bin /Library/Security/SecurityAgentPlugins
  chmod 0700 "/Library/Application Support/org.unixnu.OPDUnlock"
  chown root:wheel "/Library/Application Support/org.unixnu.OPDUnlock"

  rm -rf /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
  cp -R /tmp/opd_unlock_stage/OPDUnlockPlugin.bundle /Library/Security/SecurityAgentPlugins/
  chown -R root:wheel /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
  chmod -R 755 /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle

  cp /tmp/opd_unlock_stage/opd-unlock-ctl /usr/local/bin/opd-unlock-ctl
  chown root:wheel /usr/local/bin/opd-unlock-ctl
  chmod 0755 /usr/local/bin/opd-unlock-ctl

  cp /tmp/opd_unlock_stage/restore_authdb.sh "/Library/Application Support/org.unixnu.OPDUnlock/restore_authdb.sh"
  chown root:wheel "/Library/Application Support/org.unixnu.OPDUnlock/restore_authdb.sh"
  chmod 0700 "/Library/Application Support/org.unixnu.OPDUnlock/restore_authdb.sh"

  cp /tmp/opd_unlock_stage/opd-unlockd "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd.new"
  chown root:wheel "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd.new"
  chmod 0700 "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd.new"
  mv -f "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd.new" "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd"

  cp /tmp/opd_unlock_stage/org.unixnu.opd-unlockd.plist /Library/LaunchDaemons/org.unixnu.opd-unlockd.plist
  chown root:wheel /Library/LaunchDaemons/org.unixnu.opd-unlockd.plist
  chmod 0644 /Library/LaunchDaemons/org.unixnu.opd-unlockd.plist

  launchctl enable system/org.unixnu.opd-unlockd 2>/dev/null || true
  if launchctl print system/org.unixnu.opd-unlockd >/dev/null 2>&1; then
    launchctl kickstart -k system/org.unixnu.opd-unlockd
  else
    launchctl bootstrap system /Library/LaunchDaemons/org.unixnu.opd-unlockd.plist
  fi
  sleep 0.6
  pgrep -x opd-unlockd >/dev/null || { echo "FAIL: opd-unlockd did not start" >&2; exit 1; }
  ls -la /var/run/org.unixnu.opdunlock.sock /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
'
rm -rf /tmp/opd_unlock_stage
'''
    p = subprocess.run(ssh.base_args() + [cmd], input=buf.getvalue(), capture_output=True, timeout=30)
    sys.stdout.write(p.stdout.decode(errors="replace"))
    if p.stderr:
        sys.stderr.write(p.stderr.decode(errors="replace"))
    sys.exit(p.returncode)
finally:
    ssh.close()
PY
fi
