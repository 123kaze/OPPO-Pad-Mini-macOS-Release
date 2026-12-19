#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, install, and optionally deploy `opd-colorspace` + root LaunchDaemon
# (`org.unixnu.opd-colorspace`) for OPPO Pad Mini (OPD2515).
#
# Usage:
#   # On the tablet itself (as root / sudo):
#   sudo bash install-opd-colorspace.sh
#   sudo bash install-opd-colorspace.sh --uninstall
#
#   # From Mac host (builds arm64 binary and deploys over USB-C ECM IPv6 or --host):
#   bash install-opd-colorspace.sh --deploy [--host macos@<addr>] [--sudo-file <path>]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_C="${SCRIPT_DIR}/opd-colorspace.c"
BOOT_SH="${SCRIPT_DIR}/opd-colorspace-boot.sh"
PLIST="${SCRIPT_DIR}/org.unixnu.opd-colorspace.plist"

BIN_DST="/usr/local/bin/opd-colorspace"
HELPER_DST="/usr/local/libexec/opd-colorspace-boot.sh"
DAEMON_DST="/Library/LaunchDaemons/org.unixnu.opd-colorspace.plist"
LEGACY_AGENT_SYS="/Library/LaunchAgents/org.unixnu.opd-colorspace.plist"
LABEL="org.unixnu.opd-colorspace"

DEPLOY=0
UNINSTALL=0
SSH_HOST=""
SUDO_FILE=""
OUT_BIN=""

while [ $# -gt 0 ]; do
    case "$1" in
        --deploy) DEPLOY=1; shift ;;
        --uninstall) UNINSTALL=1; shift ;;
        --host) SSH_HOST="$2"; shift 2 ;;
        --sudo-file) SUDO_FILE="$2"; shift 2 ;;
        --bin) OUT_BIN="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,15p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

build_binary() {
    local dst="$1"
    echo "==> Building opd-colorspace (arm64) -> ${dst}"
    clang -arch arm64 -O2 -Wall -Wextra \
        -framework ApplicationServices \
        -framework ColorSync \
        -framework CoreFoundation \
        -o "$dst" "$SRC_C"
    codesign --force -s - "$dst" >/dev/null 2>&1 || true
}

install_local() {
    if [ "$(id -u)" -ne 0 ]; then
        echo "ERROR: local install requires root (run with sudo)." >&2
        exit 1
    fi

    if [ "$UNINSTALL" -eq 1 ]; then
        echo "==> Uninstalling ${LABEL}..."
        launchctl bootout "system/${LABEL}" 2>/dev/null || true
        launchctl bootout "gui/501/${LABEL}" 2>/dev/null || true
        rm -f "$DAEMON_DST" "$LEGACY_AGENT_SYS" "$HELPER_DST" "$BIN_DST"
        for f in /Users/*/Library/LaunchAgents/org.unixnu.opd-colorspace.plist; do
            [ -e "$f" ] && rm -f "$f"
        done
        echo "Uninstalled ${LABEL}."
        return 0
    fi

    if [ -z "$OUT_BIN" ]; then
        _TMP_LOCAL_BIN="$(mktemp /tmp/opd-colorspace.XXXXXX)"
        trap 'rm -f "${_TMP_LOCAL_BIN:-}"' EXIT
        build_binary "$_TMP_LOCAL_BIN"
        OUT_BIN="$_TMP_LOCAL_BIN"
    fi

    mkdir -p /usr/local/bin /usr/local/libexec /Library/LaunchDaemons

    # 1. Remove legacy LaunchAgent(s) to avoid BTM conflicts or duplicate runs.
    launchctl bootout "gui/501/${LABEL}" 2>/dev/null || true
    rm -f "$LEGACY_AGENT_SYS"
    for f in /Users/*/Library/LaunchAgents/org.unixnu.opd-colorspace.plist; do
        [ -e "$f" ] && rm -f "$f"
    done

    # 2. Install binary, root boot helper script, and LaunchDaemon plist atomically.
    install -o root -g wheel -m 0755 "$OUT_BIN" "$BIN_DST"
    install -o root -g wheel -m 0755 "$BOOT_SH" "$HELPER_DST"
    install -o root -g wheel -m 0644 "$PLIST" "$DAEMON_DST"

    # 3. Reload LaunchDaemon cleanly (bootout -> enable -> bootstrap).
    launchctl bootout "system/${LABEL}" 2>/dev/null || true
    launchctl enable "system/${LABEL}" 2>/dev/null || true
    launchctl bootstrap system "$DAEMON_DST"

    # 4. Wait briefly for one-shot boot helper to complete and verify status.
    sleep 1
    echo "==> launchctl print system/${LABEL} (summary):"
    launchctl print "system/${LABEL}" 2>&1 | grep -E 'state =|runs =|last exit code =|path =|program =' || true
    echo "==> opd-colorspace status (gui/501):"
    launchctl asuser 501 "$BIN_DST" status || true
    echo "PASS: Installed ${LABEL} LaunchDaemon."
}

deploy_remote() {
    _TMP_DEPLOY_DIR="$(mktemp -d /tmp/opd-colorspace-deploy.XXXXXX)"
    trap 'rm -rf "${_TMP_DEPLOY_DIR:-}"' EXIT

    local bin_path="${_TMP_DEPLOY_DIR}/opd-colorspace"
    build_binary "$bin_path"

    local target="$SSH_HOST"
    if [ -z "$target" ]; then
        # Try workspace ui_harness discovery (outer workspace or parent of Release repo)
        local parent_scripts
        for cand in "${SCRIPT_DIR}/../../../scripts" "${SCRIPT_DIR}/../../scripts"; do
            if [ -f "${cand}/ui_harness.py" ]; then
                parent_scripts="$(cd "$cand" && pwd)"
                target="$(python3 -c "import sys; sys.path.insert(0, '${parent_scripts}'); from ui_harness import discover_en1_ssh_target; _, t = discover_en1_ssh_target(10.0); print('macos@' + t if t else '')")"
                break
            fi
        done
    fi
    if [ -z "$target" ]; then
        echo "ERROR: could not discover tablet SSH target; pass --host macos@<addr>" >&2
        exit 1
    fi

    local ssh_opts=(-o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=8)
    if [[ "$target" == *:* ]]; then
        ssh_opts=(-6 "${ssh_opts[@]}")
    fi

    local sudo_pw=""
    if [ -n "$SUDO_FILE" ]; then
        sudo_pw="$(cat "$SUDO_FILE")"
    elif [ -n "${OPD_SUDO_PW:-}" ]; then
        sudo_pw="${OPD_SUDO_PW}"
    fi

    echo "==> Deploying opd-colorspace LaunchDaemon to ${target}..."
    tar -C "$_TMP_DEPLOY_DIR" -cf "${_TMP_DEPLOY_DIR}/payload.tar" opd-colorspace
    tar -C "$SCRIPT_DIR" -rf "${_TMP_DEPLOY_DIR}/payload.tar" opd-colorspace-boot.sh org.unixnu.opd-colorspace.plist

    ssh "${ssh_opts[@]}" "$target" "rm -rf /tmp/opd_cs_stage && mkdir -p /tmp/opd_cs_stage && tar -xf - -C /tmp/opd_cs_stage" < "${_TMP_DEPLOY_DIR}/payload.tar"

    local remote_install='
set -eu
mkdir -p /usr/local/bin /usr/local/libexec /Library/LaunchDaemons
launchctl bootout gui/501/org.unixnu.opd-colorspace 2>/dev/null || true
rm -f /Library/LaunchAgents/org.unixnu.opd-colorspace.plist
for f in /Users/*/Library/LaunchAgents/org.unixnu.opd-colorspace.plist; do
    [ -e "$f" ] && rm -f "$f"
done
install -o root -g wheel -m 0755 /tmp/opd_cs_stage/opd-colorspace /usr/local/bin/opd-colorspace
install -o root -g wheel -m 0755 /tmp/opd_cs_stage/opd-colorspace-boot.sh /usr/local/libexec/opd-colorspace-boot.sh
install -o root -g wheel -m 0644 /tmp/opd_cs_stage/org.unixnu.opd-colorspace.plist /Library/LaunchDaemons/org.unixnu.opd-colorspace.plist
rm -rf /tmp/opd_cs_stage
launchctl bootout system/org.unixnu.opd-colorspace 2>/dev/null || true
launchctl enable system/org.unixnu.opd-colorspace 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/org.unixnu.opd-colorspace.plist
sleep 5
echo "=== launchctl print system/org.unixnu.opd-colorspace ==="
launchctl print system/org.unixnu.opd-colorspace 2>&1 | grep -E "state =|runs =|last exit code =|path =|program =" || true
echo "=== /var/log/opd-colorspace.log (tail) ==="
tail -n 10 /var/log/opd-colorspace.log 2>/dev/null || true
echo "=== opd-colorspace status ==="
launchctl asuser 501 /usr/local/bin/opd-colorspace status
'

    if [ -n "$sudo_pw" ]; then
        printf '%s\n' "$sudo_pw" | ssh "${ssh_opts[@]}" "$target" "sudo -S -p '' /bin/sh -c $(printf '%q' "$remote_install")"
    else
        ssh -t "${ssh_opts[@]}" "$target" "sudo /bin/sh -c $(printf '%q' "$remote_install")"
    fi
}

if [ "$DEPLOY" -eq 1 ]; then
    deploy_remote
else
    install_local
fi
