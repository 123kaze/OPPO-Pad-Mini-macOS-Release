#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Materialize /System/Volumes/Data/Library/Apple on existing cross-container ROSV
# macOS Data volumes so Apple-signed .pkg installers can write .bom receipts and
# installer sandboxes without hitting EROFS through the read-only template symlink.
#
# Uses only standard macOS CLI tools (no python3 dependency, safe before CLT install).
#
# Usage:
#   bash opd-materialize-library-apple.sh --check   # exit 0 if OK, 1 if migration needed
#   sudo bash opd-materialize-library-apple.sh      # materialize & restore symlink on failure
set -euo pipefail

DATA_ROOT="/System/Volumes/Data"
TARGET="${DATA_ROOT}/Library/Apple"
TEMPLATE_PREFIX="/System/Library/Templates/Data/"
TEMPLATE_TARGET="${TEMPLATE_PREFIX}Library/Apple"
SF_RESTRICTED_HEX="80000"

REQUIRED_DIRS=(
  "${TARGET}"
  "${TARGET}/System"
  "${TARGET}/System/Library"
  "${TARGET}/System/Library/Extensions"
  "${TARGET}/System/Library/LaunchAgents"
  "${TARGET}/System/Library/LaunchDaemons"
  "${TARGET}/System/Library/Receipts"
  "${TARGET}/System/Library/InstallerSandboxes"
)

MODE="apply"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --check) MODE="check"; shift ;;
    -h|--help)
      sed -n '2,12p' "$0"
      exit 0
      ;;
    *)
      echo "ERROR: unknown option: $1" >&2
      exit 2
      ;;
  esac
done

check_state() {
  local reason=""
  local d
  if [[ ! -d "${DATA_ROOT}/Library" ]]; then
    reason="missing ${DATA_ROOT}/Library"
  elif [[ -L "${TARGET}" ]]; then
    reason="${TARGET} is a symlink -> $(readlink "${TARGET}" 2>/dev/null || echo '?')"
  elif [[ ! -d "${TARGET}" ]]; then
    reason="${TARGET} does not exist"
  else
    for d in "${REQUIRED_DIRS[@]}"; do
      if [[ -L "${d}" ]]; then
        reason="${d} is a symlink -> $(readlink "${d}" 2>/dev/null || echo '?')"
        break
      elif [[ ! -d "${d}" ]]; then
        reason="${d} is missing"
        break
      fi
    done
  fi

  if [[ -n "${reason}" ]]; then
    echo "NEEDS_MIGRATION: ${reason}"
    return 1
  fi
  echo "OK: ${TARGET} is materialized (Receipts & InstallerSandboxes are real directories)"
  return 0
}

is_template_symlink() {
  local p="$1"
  [[ -L "${p}" ]] || return 1
  local dest
  dest="$(readlink "${p}" 2>/dev/null || true)"
  [[ "${dest}" == "${TEMPLATE_PREFIX}"* ]]
}

materialize_symlink() {
  local path="$1"
  local orig_target
  orig_target="$(readlink "${path}")"
  if [[ -z "${orig_target}" || ! -d "${orig_target}" ]]; then
    echo "ERROR: symlink ${path} points to missing/non-directory target: ${orig_target}" >&2
    return 1
  fi

  local parent base tmp backup errlog
  parent="$(dirname "${path}")"
  base="$(basename "${path}")"
  tmp="${parent}/.${base}.materialize.$$"
  backup="${parent}/.${base}.orig-symlink.$$"
  errlog="/tmp/opd-materialize-ditto.$$.err"

  rm -rf "${tmp}" "${backup}" "${errlog}"
  trap 'rm -rf "${tmp:-}" "${errlog:-}"' RETURN

  echo "==> Copying ${orig_target} -> ${tmp}..."
  local ditto_rc=0
  /usr/bin/ditto "${orig_target}" "${tmp}" 2>"${errlog}" || ditto_rc=$?

  local skipped_restricted=0
  local fatal_lines=0
  local line dest rel src_item flags_hex
  while IFS= read -r line || [[ -n "${line}" ]]; do
    [[ -z "${line}" ]] && continue
    if [[ "${line}" == "ditto: "*": Operation not permitted" ]]; then
      dest="${line#ditto: }"
      dest="${dest%: Operation not permitted}"
      rel="${dest#${tmp}}"
      src_item="${orig_target}${rel}"
      if [[ -e "${src_item}" || -L "${src_item}" ]]; then
        flags_hex="$(/usr/bin/stat -f '%Xf' "${src_item}" 2>/dev/null || echo 0)"
        if (( (16#${flags_hex} & 16#${SF_RESTRICTED_HEX}) != 0 )); then
          skipped_restricted=$((skipped_restricted + 1))
          continue
        fi
      fi
    fi
    echo "ERROR: ditto: ${line}" >&2
    fatal_lines=$((fatal_lines + 1))
  done < "${errlog}"

  if [[ "${fatal_lines}" -gt 0 ]] || { [[ "${ditto_rc}" -ne 0 ]] && [[ "${skipped_restricted}" -eq 0 ]]; }; then
    echo "ERROR: ditto failed (rc=${ditto_rc}, fatal=${fatal_lines}, restricted=${skipped_restricted})" >&2
    return 1
  fi
  if [[ "${skipped_restricted}" -gt 0 ]]; then
    echo "    Note: ignored ${skipped_restricted} harmless SF_RESTRICTED flag warning(s) from ditto."
  fi

  if [[ ! -d "${tmp}" ]]; then
    echo "ERROR: staging directory missing after ditto: ${tmp}" >&2
    return 1
  fi

  echo "==> Replacing symlink ${path} with materialized directory..."
  if ! /bin/mv -f "${path}" "${backup}"; then
    echo "ERROR: failed to move original symlink ${path} aside" >&2
    echo "Hint: macOS SIP (rootless.conf) protects /Library/Apple in userspace." >&2
    echo "      Boot a kernel containing patch 0030 (which auto-materializes Library/Apple at early boot)" >&2
    echo "      and re-run with --check, or run this script with SIP disabled / from Recovery." >&2
    return 1
  fi
  if ! /bin/mv "${tmp}" "${path}"; then
    echo "ERROR: failed to move ${tmp} into place; restoring original symlink" >&2
    /bin/mv -f "${backup}" "${path}" 2>/dev/null || /bin/ln -s "${orig_target}" "${path}" || true
    return 1
  fi
  /bin/rm -f "${backup}"
  tmp=""
  echo "    Replaced ${path} successfully."
  return 0
}

if [[ "${MODE}" == "check" ]]; then
  check_state
  exit $?
fi

if [[ "$(/usr/bin/id -u)" -ne 0 ]]; then
  echo "ERROR: must run as root (use: sudo bash $0)" >&2
  exit 1
fi

if [[ ! -d "${DATA_ROOT}/Library" ]]; then
  echo "ERROR: ${DATA_ROOT}/Library not found; is this a macOS ROSV system?" >&2
  exit 1
fi

# 1. Materialize /System/Volumes/Data/Library/Apple if it is a symlink.
if [[ -L "${TARGET}" ]]; then
  if is_template_symlink "${TARGET}"; then
    materialize_symlink "${TARGET}"
  else
    echo "ERROR: refusing to replace unexpected non-template symlink ${TARGET} -> $(readlink "${TARGET}")" >&2
    exit 1
  fi
elif [[ ! -e "${TARGET}" ]]; then
  if [[ -d "${TEMPLATE_TARGET}" ]]; then
    echo "==> Creating missing ${TARGET} from ${TEMPLATE_TARGET}..."
    /bin/mkdir -p "${TARGET}"
    /usr/bin/ditto "${TEMPLATE_TARGET}" "${TARGET}" 2>/dev/null || true
  else
    /bin/mkdir -p "${TARGET}"
  fi
fi

# 2. Materialize any template symlinks along required subpaths.
for sub in \
  "${TARGET}/System" \
  "${TARGET}/System/Library" \
  "${TARGET}/System/Library/Extensions" \
  "${TARGET}/System/Library/LaunchAgents" \
  "${TARGET}/System/Library/LaunchDaemons" \
  "${TARGET}/System/Library/Receipts" \
  "${TARGET}/System/Library/InstallerSandboxes"; do
  if is_template_symlink "${sub}"; then
    materialize_symlink "${sub}"
  elif [[ -L "${sub}" ]]; then
    echo "ERROR: unexpected non-template symlink ${sub} -> $(readlink "${sub}")" >&2
    exit 1
  fi
done

# 3. Ensure Receipts and InstallerSandboxes exist as root:wheel 0755 real directories.
/bin/mkdir -p \
  "${TARGET}/System/Library/Receipts" \
  "${TARGET}/System/Library/InstallerSandboxes"
/usr/sbin/chown root:wheel \
  "${TARGET}" \
  "${TARGET}/System" \
  "${TARGET}/System/Library" \
  "${TARGET}/System/Library/Receipts" \
  "${TARGET}/System/Library/InstallerSandboxes"
/bin/chmod 0755 \
  "${TARGET}/System/Library/Receipts" \
  "${TARGET}/System/Library/InstallerSandboxes"

check_state
