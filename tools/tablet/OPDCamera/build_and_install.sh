#!/bin/bash
# Build, sign, register in owner trust cache, and deploy OPPO Pad Mini native macOS 27.3
# CoreMediaIO Camera Extension (OPDCamera — Front 8MP SC820CS + Rear 13MP SC1320CS).
#
# Usage:
#   bash build_and_install.sh [--build-only]
#                             [--update-trustcache <owner-trust.bundle>]
#                             [--deploy-user <user@host>]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="/tmp/opd_camera_build"
SYSEX="$OUT_DIR/OPDCamera.systemextension"
BIN="$SYSEX/Contents/MacOS/OPDCamera"
BUNDLE_ID="org.unixnu.opd-camera"
SIGN_ID="${OPD_SIGN_ID:-Developer ID Application: GuangYi Ding (NCZGHKR266)}"

BUILD_ONLY=0
TRUST_BUNDLE=""
SSH_USER_TARGET=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-only)         BUILD_ONLY=1; shift ;;
        --update-trustcache)  TRUST_BUNDLE="$2"; shift 2 ;;
        --deploy-user)        SSH_USER_TARGET="$2"; shift 2 ;;
        *)                    echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

rm -rf "$OUT_DIR"
mkdir -p "$SYSEX/Contents/MacOS"

echo "==> Compiling OPDCameraExtension.mm (arm64 macOS 27.3 CoreMediaIO + IOKit)..."
clang++ -std=c++17 -O3 -arch arm64 -fobjc-arc -Wall -Wextra -Wno-unused-parameter \
    "$SCRIPT_DIR/OPDCameraExtension.mm" \
    -framework Foundation \
    -framework CoreMedia \
    -framework CoreMediaIO \
    -framework CoreVideo \
    -framework IOKit \
    -o "$BIN"

cat > "$SYSEX/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>OPPO Pad Mini Camera</string>
    <key>CFBundleExecutable</key>
    <string>OPDCamera</string>
    <key>CFBundleIdentifier</key>
    <string>${BUNDLE_ID}</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDCamera</string>
    <key>CFBundlePackageType</key>
    <string>SYSX</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.0</string>
    <key>NSSystemExtensionUsageDescription</key>
    <string>OPPO Pad Mini Built-in Front &amp; Rear Cameras</string>
    <key>CMIOExtension</key>
    <dict>
        <key>CMIOExtensionMachServiceName</key>
        <string>${BUNDLE_ID}</string>
    </dict>
</dict>
</plist>
EOF

cat > "$OUT_DIR/opd-camera.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>com.apple.private.cmio.extension.configuration</key>
    <true/>
    <key>com.apple.private.tcc.manager.check-by-audit-token</key>
    <array>
        <string>kTCCServiceCamera</string>
    </array>
    <key>com.apple.security.exception.iokit-user-client-class</key>
    <array>
        <string>Opd2515CameraUserClient</string>
        <string>IOSurfaceRootUserClient</string>
    </array>
    <key>com.apple.systemstatus.publisher.domains</key>
    <array>
        <string>media</string>
    </array>
</dict>
</plist>
EOF

cat > "$OUT_DIR/${BUNDLE_ID}.user.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>EnablePressuredExit</key>
    <true/>
    <key>EnableTransactions</key>
    <true/>
    <key>Label</key>
    <string>${BUNDLE_ID}</string>
    <key>LaunchEvents</key>
    <dict>
        <key>com.apple.cmio.registerassistantservice.system-extensions.matching</key>
        <dict>
            <key>${BUNDLE_ID}</key>
            <dict>
                <key>CMIOExtensionBundleIdentifier</key>
                <string>${BUNDLE_ID}</string>
            </dict>
        </dict>
    </dict>
    <key>MachServices</key>
    <dict>
        <key>${BUNDLE_ID}</key>
        <true/>
    </dict>
    <key>POSIXSpawnType</key>
    <string>Interactive</string>
    <key>ProgramArguments</key>
    <array>
        <string>/Users/macos/Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera</string>
    </array>
</dict>
</plist>
EOF

echo "==> Signing OPDCamera.systemextension with '$SIGN_ID'..."
codesign --force --sign "$SIGN_ID" --entitlements "$OUT_DIR/opd-camera.entitlements" "$SYSEX"
CDHASH="$(codesign -dvvv "$SYSEX" 2>&1 | awk -F= '/^CDHash=/{h=$2} END{print h}')"
if [[ ${#CDHASH} -ne 40 ]]; then
    echo "ERROR: failed to read 40-hex CDHash from $SYSEX (got '$CDHASH')" >&2
    exit 1
fi
echo "==> Signed OK: CDHash=$CDHASH"

if [[ -n "$TRUST_BUNDLE" ]]; then
    echo "==> Updating owner trust bundle: $TRUST_BUNDLE"
    python3 - "$TRUST_BUNDLE" "$CDHASH" <<'PY'
import pathlib, shutil, struct, sys, uuid

bundle_path = pathlib.Path(sys.argv[1])
cdhash = bytes.fromhex(sys.argv[2])
assert len(cdhash) == 20

bak = bundle_path.with_name(bundle_path.name + ".pre-camera.bak")
if not bak.exists():
    shutil.copy2(bundle_path, bak)
    print(f"    Backed up original bundle to {bak.name}")

data = bundle_path.read_bytes()
cnt = struct.unpack_from("<I", data, 0)[0]
offs = list(struct.unpack_from(f"<{cnt}I", data, 4))
modules = []
cam_uuid = uuid.uuid5(uuid.NAMESPACE_URL, "org.unixnu.opd-camera:trust-module").bytes

for i in range(cnt):
    start = offs[i]
    end = offs[i + 1] if i + 1 < cnt else len(data)
    mod = data[start:end]
    # Replace previous OPDCamera trust module if already present (idempotent!)
    if len(mod) >= 24 and mod[4:20] == cam_uuid:
        continue
    modules.append(mod)

# Append version-2 trust cache module for OPDCamera (hash_type=2, flags=0)
cam_mod = struct.pack("<I16sI", 2, cam_uuid, 1) + cdhash + bytes([2, 0, 0, 0])
modules.append(cam_mod)

new_cnt = len(modules)
header_sz = 4 + 4 * new_cnt
cursor = header_sz
starts = []
for m in modules:
    starts.append(cursor)
    cursor += len(m)
new_bundle = struct.pack(f"<I{new_cnt}I", new_cnt, *starts) + b"".join(modules)

# Validate identically to DarwinBoot.c ValidTrustCaches
assert 0 < new_cnt <= 128
for i in range(new_cnt):
    s = starts[i]
    e = starts[i + 1] if i + 1 < new_cnt else len(new_bundle)
    assert s >= header_sz and (s & 3) == 0 and e <= len(new_bundle) and e - s >= 24
    assert struct.unpack_from("<I", new_bundle, s)[0] == 2
    n_ent = struct.unpack_from("<I", new_bundle, s + 20)[0]
    assert e - s == 24 + n_ent * 24
    for j in range(n_ent):
        at = s + 24 + j * 24
        assert 1 <= new_bundle[at + 20] <= 4
        if j > 0:
            assert new_bundle[at - 24:at - 4] < new_bundle[at:at + 20]

bundle_path.write_bytes(new_bundle)
print(f"    Updated {bundle_path.name}: {new_cnt} modules, {len(new_bundle)} bytes (OPDCamera CDHash={cdhash.hex()})")
PY
fi

if [[ "$BUILD_ONLY" -eq 1 && -z "$SSH_USER_TARGET" ]]; then
    echo "OK: built $SYSEX"
    exit 0
fi

if [[ -n "$SSH_USER_TARGET" ]]; then
    echo "==> Deploying user-domain CMIOExtension LaunchAgent to $SSH_USER_TARGET (zero sudo)..."
    tar -C "$OUT_DIR" -cf - OPDCamera.systemextension "${BUNDLE_ID}.user.plist" | \
        ssh -o ConnectTimeout=8 "$SSH_USER_TARGET" '
            set -euo pipefail
            UID_NUM=$(id -u)
            launchctl bootout "gui/${UID_NUM}/org.unixnu.opd-camera" 2>/dev/null || true
            rm -rf /tmp/opd_cam_stage ~/Library/OPDCamera/OPDCamera.systemextension
            mkdir -p /tmp/opd_cam_stage ~/Library/OPDCamera ~/Library/LaunchAgents
            tar -C /tmp/opd_cam_stage -xf -
            mv /tmp/opd_cam_stage/OPDCamera.systemextension ~/Library/OPDCamera/OPDCamera.systemextension
            mv /tmp/opd_cam_stage/org.unixnu.opd-camera.user.plist ~/Library/LaunchAgents/org.unixnu.opd-camera.plist
            rm -rf /tmp/opd_cam_stage
            echo "Installed ~/Library/OPDCamera/OPDCamera.systemextension & ~/Library/LaunchAgents/org.unixnu.opd-camera.plist"
        '
fi
