#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Emergency 1-second AuthorizationDB recovery script for OPPO Pad Mini (OPD2515).
#
# Usage:
#   On tablet (as root):
#     sudo bash restore_authdb.sh [--no-restart] [--keep-plugin] [--enable-autologin]
#   From Mac host over USB-C en1 IPv6 SSH:
#     bash tools/tablet/OPDUnlock/restore_authdb.sh --remote [--no-restart] [--keep-plugin] [--enable-autologin]

set -euo pipefail

BACKUP_DIR="/Library/Application Support/org.unixnu.OPDUnlock/backup"
PLUGIN_DIR="/Library/Security/SecurityAgentPlugins"

MODE="local"
NO_RESTART=0
KEEP_PLUGIN=0
ENABLE_AUTOLOGIN=0

for arg in "$@"; do
  case "$arg" in
    --remote) MODE="remote" ;;
    --no-restart) NO_RESTART=1 ;;
    --keep-plugin) KEEP_PLUGIN=1 ;;
    --enable-autologin) ENABLE_AUTOLOGIN=1 ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

if [ "$MODE" = "remote" ]; then
  SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
  REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
  REMOTE_FLAGS=""
  [ "$NO_RESTART" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --no-restart"
  [ "$KEEP_PLUGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --keep-plugin"
  [ "$ENABLE_AUTOLOGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --enable-autologin"
  python3 - "$REPO_ROOT" "$SCRIPT_DIR/restore_authdb.sh" "$REMOTE_FLAGS" <<'PY'
import subprocess, sys, time
from pathlib import Path
repo_root, script_path, flags = sys.argv[1], sys.argv[2], sys.argv[3]
sys.path.insert(0, str(Path(repo_root) / "scripts"))
import ui_harness

t0 = time.monotonic()
iface, target = ui_harness.discover_en1_ssh_target(wait_sec=10.0)
if not target:
    print("FAIL: tablet USB-C en1 IPv6 SSH not found", file=sys.stderr)
    sys.exit(1)
ssh = ui_harness.TabletSsh(target)
try:
    script_bytes = Path(script_path).read_bytes()
    remote_cmd = (
        "cat > /tmp/opd_restore_authdb.sh && chmod 700 /tmp/opd_restore_authdb.sh && "
        f"echo macos | sudo -S bash /tmp/opd_restore_authdb.sh {flags} && "
        "rm -f /tmp/opd_restore_authdb.sh"
    )
    p = subprocess.run(ssh.base_args() + [remote_cmd], input=script_bytes, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15.0)
    sys.stdout.write(p.stdout.decode(errors="replace"))
    if p.stderr:
        sys.stderr.write(p.stderr.decode(errors="replace"))
    dt = time.monotonic() - t0
    print(f"[restore_authdb --remote] total elapsed={dt:.2f}s rc={p.returncode}")
    sys.exit(p.returncode)
finally:
    ssh.close()
PY
  exit $?
fi

# --- Local (on tablet) execution ---
if [ "$(id -u)" -ne 0 ]; then
  echo "FAIL: restore_authdb.sh must run as root (use sudo)" >&2
  exit 1
fi

START_MS=$(perl -MTime::HiRes=time -e 'printf "%.0f\n", time()*1000')

CONSOLE_BAK="$BACKUP_DIR/system.login.console.plist"
SCREENSAVER_BAK="$BACKUP_DIR/system.login.screensaver.plist"

if [ ! -f "$CONSOLE_BAK" ] || [ ! -f "$SCREENSAVER_BAK" ]; then
  echo "FAIL: missing AuthorizationDB backup files in $BACKUP_DIR" >&2
  exit 1
fi

normalize_plist_sha256() {
  local src="$1"
  local tmp
  tmp="$(mktemp /tmp/opd_authdb_norm.XXXXXX)"
  cp "$src" "$tmp"
  /usr/libexec/PlistBuddy -c "Delete :created" "$tmp" >/dev/null 2>&1 || true
  /usr/libexec/PlistBuddy -c "Delete :modified" "$tmp" >/dev/null 2>&1 || true
  /usr/bin/plutil -convert xml1 "$tmp"
  local sha
  sha="$(/usr/bin/shasum -a 256 "$tmp" | awk '{print $1}')"
  rm -f "$tmp"
  printf "%s" "$sha"
}

restore_one() {
  local right="$1"
  local bak="$2"
  local cur_tmp
  cur_tmp="$(mktemp /tmp/opd_authdb_cur.XXXXXX)"

  /usr/bin/security authorizationdb write "$right" < "$bak" >/dev/null 2>&1
  /usr/bin/security authorizationdb read "$right" > "$cur_tmp" 2>/dev/null

  local exp_sha got_sha
  exp_sha="$(normalize_plist_sha256 "$bak")"
  got_sha="$(normalize_plist_sha256 "$cur_tmp")"
  rm -f "$cur_tmp"

  if [ "$exp_sha" != "$got_sha" ]; then
    echo "FAIL: restored $right normalized SHA256 mismatch! expected=$exp_sha got=$got_sha" >&2
    exit 1
  fi
  echo "OK: restored $right (normalized SHA256=$got_sha)"
}

restore_one "system.login.console" "$CONSOLE_BAK"
restore_one "system.login.screensaver" "$SCREENSAVER_BAK"

if [ "$KEEP_PLUGIN" -eq 0 ]; then
  rm -rf "$PLUGIN_DIR/OPDUnlockPlugin.bundle" "$PLUGIN_DIR/OPDUnlockProbe.bundle"
  echo "OK: removed OPDUnlock*.bundle from $PLUGIN_DIR"
fi

if [ "$ENABLE_AUTOLOGIN" -eq 1 ]; then
  /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow autoLoginUser -string "macos"
  echo "OK: re-enabled autoLoginUser=macos"
fi

if [ "$NO_RESTART" -eq 0 ]; then
  /usr/bin/killall -9 SecurityAgent authorizationhosthelper 2>/dev/null || true
  /usr/bin/killall -HUP loginwindow 2>/dev/null || /usr/bin/killall -9 loginwindow 2>/dev/null || true
  echo "OK: signaled SecurityAgent & loginwindow restart"
fi

END_MS=$(perl -MTime::HiRes=time -e 'printf "%.0f\n", time()*1000')
ELAPSED_MS=$((END_MS - START_MS))
echo "PASS: restore_authdb.sh completed in ${ELAPSED_MS} ms"
