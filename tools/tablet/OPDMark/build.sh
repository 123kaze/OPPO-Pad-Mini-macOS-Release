#!/bin/bash
# One-click build & test script for OPDMark.app (pure Apple frameworks, zero third-party deps).
# Usage:
#   bash build.sh                 # Build out/OPDMark/OPDMark.app
#   bash build.sh --test          # Build OPDMark.app AND run host unit tests
#   bash build.sh --test-only     # Run host unit tests only
#   bash build.sh --out <dir>     # Custom output directory
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="$REPO_ROOT/out/OPDMark"
RUN_BUILD=1
RUN_TESTS=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --test)      RUN_TESTS=1; shift ;;
    --test-only) RUN_BUILD=0; RUN_TESTS=1; shift ;;
    --out)       OUT_DIR="$2"; shift 2 ;;
    -h|--help)
      echo "Usage: $0 [--test] [--test-only] [--out <dir>]"
      exit 0
      ;;
    *)
      OUT_DIR="$1"; shift
      ;;
  esac
done

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TARGET="arm64-apple-macos15.0"
APP="$OUT_DIR/OPDMark.app"

mkdir -p "$OUT_DIR"

if [ "$RUN_TESTS" -eq 1 ]; then
  echo "==> [Test] Compiling & running OPDMark shared-source host unit tests..."
  TEST_BIN="$OUT_DIR/opdmark_unit_tests"
  swiftc -swift-version 5 -parse-as-library -target "$TARGET" -sdk "$SDK" -O -Xcc -DACCELERATE_NEW_LAPACK \
    "$SCRIPT_DIR/Sources/Core/BenchmarkModels.swift" \
    "$SCRIPT_DIR/Sources/Core/ScoringEngine.swift" \
    "$SCRIPT_DIR/Sources/Core/SystemProbe.swift" \
    "$SCRIPT_DIR/Sources/Core/TelemetryMonitor.swift" \
    "$SCRIPT_DIR/Sources/Core/BenchmarkRunner.swift" \
    "$SCRIPT_DIR/Sources/UI/BenchmarkStageWindow.swift" \
    "$SCRIPT_DIR/Sources/Modules/CPUModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/ComputeModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/MemoryModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/GPUModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/WebModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/DisplayModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/MediaModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/AIVisionModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/NetworkModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/SystemModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/StressModule.swift" \
    "$SCRIPT_DIR/Tests/OPDMarkUnitTests.swift" \
    -framework Foundation -framework AppKit -framework Combine -framework QuartzCore \
    -framework Metal -framework MetalPerformanceShaders -framework Accelerate \
    -framework CryptoKit -lcompression -framework CoreImage \
    -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    -framework WebKit -framework JavaScriptCore -framework ColorSync \
    -framework CoreWLAN -framework CoreBluetooth -framework AVFoundation \
    -framework CoreAudio -framework IOKit -framework IOSurface \
    -lsqlite3 \
    -o "$TEST_BIN"
  "$TEST_BIN"
fi

if [ "$RUN_BUILD" -eq 1 ]; then
  rm -rf "$APP"
  mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

  echo "==> [1/4] Preparing Metal shaders (OPDMarkShaders.metal)..."
  AIR_FILE="$OUT_DIR/OPDMarkShaders.air"
  METALLIB="$APP/Contents/Resources/OPDMarkShaders.metallib"
  cp "$SCRIPT_DIR/Sources/Shaders/OPDMarkShaders.metal" "$APP/Contents/Resources/OPDMarkShaders.metal"
  if xcrun -sdk macosx metal -O2 -c "$SCRIPT_DIR/Sources/Shaders/OPDMarkShaders.metal" -o "$AIR_FILE" 2>/dev/null \
     && xcrun -sdk macosx metallib "$AIR_FILE" -o "$METALLIB" 2>/dev/null; then
    echo "    Compiled offline metallib: $METALLIB"
  else
    echo "    Offline MetalToolchain not installed; bundled OPDMarkShaders.metal for runtime MTLDevice compilation."
    rm -f "$AIR_FILE" "$METALLIB"
  fi
  cp "$SCRIPT_DIR/Resources/web_bench.html" "$APP/Contents/Resources/web_bench.html"
  cp "$SCRIPT_DIR/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
  cp "$SCRIPT_DIR/Info.plist" "$APP/Contents/Info.plist"

  echo "==> [2/4] Compiling OPDMark SwiftUI + CLI binary..."
  swiftc -swift-version 5 -parse-as-library -target "$TARGET" -sdk "$SDK" -O -Xcc -DACCELERATE_NEW_LAPACK \
    "$SCRIPT_DIR/Sources/Core/BenchmarkModels.swift" \
    "$SCRIPT_DIR/Sources/Core/ScoringEngine.swift" \
    "$SCRIPT_DIR/Sources/Core/SystemProbe.swift" \
    "$SCRIPT_DIR/Sources/Core/TelemetryMonitor.swift" \
    "$SCRIPT_DIR/Sources/Core/BenchmarkRunner.swift" \
    "$SCRIPT_DIR/Sources/Modules/CPUModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/ComputeModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/MemoryModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/GPUModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/WebModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/DisplayModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/MediaModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/AIVisionModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/NetworkModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/SystemModule.swift" \
    "$SCRIPT_DIR/Sources/Modules/StressModule.swift" \
    "$SCRIPT_DIR/Sources/UI/BenchmarkStageWindow.swift" \
    "$SCRIPT_DIR/Sources/UI/OPDMarkAppView.swift" \
    "$SCRIPT_DIR/Sources/UI/MainEntry.swift" \
    -framework Foundation -framework AppKit -framework SwiftUI -framework Combine -framework Charts \
    -framework QuartzCore -framework UniformTypeIdentifiers \
    -framework Metal -framework MetalPerformanceShaders -framework Accelerate \
    -framework CryptoKit -lcompression -framework CoreImage \
    -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    -framework WebKit -framework JavaScriptCore -framework ColorSync \
    -framework CoreWLAN -framework CoreBluetooth -framework AVFoundation \
    -framework CoreAudio -framework IOKit -framework IOSurface \
    -lsqlite3 \
    -o "$APP/Contents/MacOS/OPDMark"

  echo "==> [3/4] Code signing OPDMark.app..."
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
  codesign --force --sign "$SIGN_ID" "$APP"

  echo "==> [4/4] Verification..."
  ls -lh "$APP/Contents/MacOS/OPDMark" "$APP/Contents/Resources/OPDMarkShaders.metal"
  [ -f "$METALLIB" ] && ls -lh "$METALLIB"
  echo "PASS: Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
fi
