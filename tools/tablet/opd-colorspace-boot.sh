#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Root LaunchDaemon helper for OPPO Pad Mini (OPD2515) Display P3 colorspace persistence.
#
# Installed at: /usr/local/libexec/opd-colorspace-boot.sh
# Invoked by:   /Library/LaunchDaemons/org.unixnu.opd-colorspace.plist (as root, RunAtLoad)
#
# Why root LaunchDaemon + `launchctl asuser <uid>` instead of LaunchAgent:
#   - `/Library/LaunchAgents/org.unixnu.opd-colorspace.plist` running as uid 501 is subject
#     to macOS Background Task Management (BTM) gating and early-login races before CoreDisplay
#     finishes attaching the synthetic BOE/0x2515 EDID display, leaving `cs_name=(null)` after
#     cold boot.
#   - Running as a root LaunchDaemon via `/bin/sh` avoids user LaunchAgent BTM blocking, polls
#     cleanly for WindowServer + Aqua user session readiness, runs `opd-colorspace ensure` in
#     the active Aqua GUI session, and performs a post-settle re-check to guard against late
#     `ColorSyncUtilsUpdateDisplayProfiles` races before exiting 0 (no KeepAlive loop).

set -u

OPD_CS_BIN="${OPD_CS_BIN:-/usr/local/bin/opd-colorspace}"
OPD_CS_UID="${OPD_CS_UID:-501}"
OPD_CS_TIMEOUT_S="${OPD_CS_TIMEOUT_S:-180}"
OPD_CS_SETTLE_S="${OPD_CS_SETTLE_S:-3}"

log() {
    printf '[%s] opd-colorspace-boot: %s\n' "$(/bin/date '+%Y-%m-%d %H:%M:%S')" "$*"
}

if [ ! -x "$OPD_CS_BIN" ]; then
    log "ERROR: binary not found or not executable: $OPD_CS_BIN"
    exit 1
fi

resolve_target_uid() {
    c_uid="$(/usr/bin/stat -f '%u' /dev/console 2>/dev/null || echo '')"
    case "$c_uid" in
        ''|*[!0-9]*)
            echo "$OPD_CS_UID"
            ;;
        *)
            if [ "$c_uid" -ge 501 ]; then
                echo "$c_uid"
            else
                echo "$OPD_CS_UID"
            fi
            ;;
    esac
}

is_named_valid() {
    # Expects `did=<nonzero> ... cs_name=<non-(null)>`
    echo "$1" | /usr/bin/grep -Eq 'did=[1-9][0-9]*' || return 1
    echo "$1" | /usr/bin/grep -Eq 'cs_name=' || return 1
    echo "$1" | /usr/bin/grep -Fq 'cs_name=(null)' && return 1
    return 0
}

log "starting (default_uid=${OPD_CS_UID} timeout=${OPD_CS_TIMEOUT_S}s settle=${OPD_CS_SETTLE_S}s)"

# Phase 1: Wait for WindowServer and an active Aqua desktop session.
elapsed=0
TARGET_UID="$OPD_CS_UID"
while [ "$elapsed" -lt "$OPD_CS_TIMEOUT_S" ]; do
    if /usr/bin/pgrep -x WindowServer >/dev/null 2>&1; then
        TARGET_UID="$(resolve_target_uid)"
        if /bin/launchctl print "gui/${TARGET_UID}" >/dev/null 2>&1; then
            if /usr/bin/pgrep -u "$TARGET_UID" -x Dock >/dev/null 2>&1 || \
               /usr/bin/pgrep -u "$TARGET_UID" -x Finder >/dev/null 2>&1; then
                log "WindowServer and Aqua session gui/${TARGET_UID} ready after ${elapsed}s"
                break
            fi
        fi
    fi
    /bin/sleep 1
    elapsed=$((elapsed + 1))
done

if [ "$elapsed" -ge "$OPD_CS_TIMEOUT_S" ]; then
    log "ERROR: timed out after ${OPD_CS_TIMEOUT_S}s waiting for WindowServer + gui/${TARGET_UID} Aqua session"
    exit 1
fi

# Phase 2: Apply Display P3 profile via `launchctl asuser <uid>` with short retry for CoreDisplay init.
attempt=1
max_attempts=15
applied=0
last_out=""
while [ "$attempt" -le "$max_attempts" ]; do
    last_out="$(/bin/launchctl asuser "$TARGET_UID" "$OPD_CS_BIN" ensure 2>&1)"
    rc=$?
    if [ "$rc" -eq 0 ] && is_named_valid "$last_out"; then
        log "ensure ok on attempt ${attempt}: ${last_out}"
        applied=1
        break
    fi
    log "attempt ${attempt}/${max_attempts} pending (rc=${rc}): ${last_out}"
    /bin/sleep 1
    attempt=$((attempt + 1))
done

if [ "$applied" -ne 1 ]; then
    log "ERROR: failed to enforce Display P3 after ${max_attempts} attempts (last='${last_out}')"
    exit 1
fi

# Phase 3: Post-settle double-check to defeat late CoreDisplay/ColorSync profile reload races.
if [ "$OPD_CS_SETTLE_S" -gt 0 ]; then
    /bin/sleep "$OPD_CS_SETTLE_S"
fi
status_out="$(/bin/launchctl asuser "$TARGET_UID" "$OPD_CS_BIN" status 2>&1)"
if is_named_valid "$status_out"; then
    log "verified after ${OPD_CS_SETTLE_S}s settle: ${status_out}"
    exit 0
fi

log "detected post-settle revert (${status_out}); re-running ensure"
retry_out="$(/bin/launchctl asuser "$TARGET_UID" "$OPD_CS_BIN" ensure 2>&1)"
retry_rc=$?
if [ "$retry_rc" -eq 0 ] && is_named_valid "$retry_out"; then
    log "post-settle recovery ok: ${retry_out}"
    exit 0
fi

log "ERROR: post-settle recovery failed (rc=${retry_rc}): ${retry_out}"
exit 1
