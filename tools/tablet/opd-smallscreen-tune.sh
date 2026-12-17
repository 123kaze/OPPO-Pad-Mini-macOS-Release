#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# OPD2515 8.8-inch Small-Screen macOS 27.3 Touch UX Tuning Profile (Phase T1.1 + T1.2)
# Reversible user-space tuning pack (zero system volume modification).
#
# Usage:
#   opd-smallscreen-tune.sh status
#   opd-smallscreen-tune.sh apply [--scale 2.5] [--stage-manager]
#   opd-smallscreen-tune.sh reset

set -euo pipefail

SCALE_BIN="${SCALE_BIN:-/Users/macos/bin/opd-display-scale}"

show_status() {
    echo "=== OPD2515 8.8\" Small-Screen UX Status ==="
    [ -x "$SCALE_BIN" ] && "$SCALE_BIN" status || echo "scale: (opd-display-scale not installed)"
    echo "Sidebar icon size (1=S,2=M,3=L): $(defaults read -g NSTableViewDefaultSizeMode 2>/dev/null || echo default)"
    echo "Menu bar large text (1=L):       $(defaults read com.apple.universalaccess reduceTransparency 2>/dev/null >/dev/null; defaults read -g AppleMenuBarFontSize 2>/dev/null || echo default)"
    echo "Dock tile size (pt):             $(defaults read com.apple.dock tilesize 2>/dev/null || echo default)"
    echo "Dock autohide:                   $(defaults read com.apple.dock autohide 2>/dev/null || echo 0)"
    echo "Stage Manager enabled:           $(defaults read com.apple.WindowManager GloballyEnabled 2>/dev/null || echo 0)"
    echo "Always show scrollbars:          $(defaults read -g AppleShowScrollBars 2>/dev/null || echo Automatic)"
}

apply_profile() {
    local target_scale="2.5"
    local stage_mgr=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --scale) target_scale="$2"; shift 2 ;;
            --stage-manager) stage_mgr=1; shift ;;
            *) shift ;;
        esac
    done

    echo "==> Applying OPD2515 8.8\" touch-friendly profile (scale=${target_scale}x)..."
    # 1. Native built-in HiDPI 2.50x sweet spot (672x1008 pt portrait / 1008x672 pt landscape @ 120Hz)
    if [ -x "$SCALE_BIN" ]; then
        "$SCALE_BIN" "$target_scale" --persist || true
    fi
    # 2. Large Finder / System Settings sidebar icons (3 = Large)
    defaults write -g NSTableViewDefaultSizeMode -int 3
    # 3. Generous Dock icon size (48pt) + autohide optional (keep visible by default; user can swipe up)
    defaults write com.apple.dock tilesize -int 48
    # 4. Tap-to-click & two-finger right-click defaults aligned with VirtualTrackpad
    defaults write com.apple.driver.AppleBluetoothMultitouch.trackpad Clicking -bool true
    defaults write com.apple.AppleMultitouchTrackpad Clicking -bool true
    # 5. Optional Stage Manager for fast 1-tap window switching on 8.8" screen
    if [ "$stage_mgr" -eq 1 ]; then
        defaults write com.apple.WindowManager GloballyEnabled -bool true
    fi
    killall Dock 2>/dev/null || true
    echo "OK: Applied. Tip: Use 3-finger double-tap anytime to hot-switch Direct Touch <-> Virtual Trackpad."
    echo "    For radial quick-action menu (Cmd+W / Cmd+M / Cmd+Tab / Copy / Paste / On-Screen Keyboard),"
    echo "    enable System Settings -> Accessibility -> Keyboard -> Accessibility Keyboard (Panel Editor)"
    echo "    or install Kando (https://kando.menu)."
}

reset_profile() {
    echo "==> Resetting OPD2515 small-screen UX profile to macOS defaults..."
    if [ -x "$SCALE_BIN" ]; then
        "$SCALE_BIN" 2.0 --persist || true
    fi
    defaults delete -g NSTableViewDefaultSizeMode 2>/dev/null || true
    defaults delete com.apple.dock tilesize 2>/dev/null || true
    defaults write com.apple.WindowManager GloballyEnabled -bool false 2>/dev/null || true
    killall Dock 2>/dev/null || true
    echo "OK: Reset complete."
}

case "${1:-status}" in
    status) show_status ;;
    apply)  shift; apply_profile "$@" ;;
    reset)  reset_profile ;;
    *)      echo "Usage: $0 {status|apply [--scale 2.0|2.5|2.625] [--stage-manager]|reset}" >&2; exit 2 ;;
esac
