#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-worktree physical device lease, FIFO queue, build lock & tablet state ledger for OPD2515.

Zero third-party dependencies (Python 3 stdlib only).
Designed so multiple concurrent T3 Code threads / Git worktrees share one physical
OPPO Pad Mini (OPD2515) safely with maximum hardware utilization:

  - Global state directory: $OPD_LEASE_DIR or <git-common-dir>/opd2515-lease
    (lives inside the repo's shared .git directory on the external drive, so it
    travels portably across Macs and is shared across main repo + all .t3/worktrees/*).
  - Device lease modes (ordered by strength):
      * exclusive-boot (L3): reboot, fastboot boot, Android switch, serial, SSH
      * exclusive-ui   (L2): screen/UI/perf benchmarks, serial commands, userland deploy (NO reboot)
      * shared-ro      (L1): non-perf-sensitive read-only SSH inspection (NO serial, NO reboot)
  - Separate build-tree mutex (--resource build, keyed by canonical build root path)
    so compilation NEVER holds the physical tablet lease while still preventing two
    threads from clobbering the same work/UniXNU/out tree.
  - Re-entrant via OPD_LEASE_TOKEN / OPD_BUILD_LEASE_TOKEN env vars so outer wrappers
    (dev_cycle.sh -> boot_and_probe.sh -> usb_console.py) never self-deadlock.
  - Crash-proof: FIFO ticket queue + PID liveness probing + TTL expiration + heartbeat renewal.
  - Emergency escape hatch: OPD_LEASE_BYPASS=1 (device) / OPD_BUILD_LOCK_BYPASS=1 (build).
"""
from __future__ import annotations

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time
import uuid
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterator

DEVICE_MODES = ("shared-ro", "exclusive-ui", "exclusive-boot")
BUILD_MODES = ("exclusive-build",)
MODE_RANK = {
    "shared-ro": 1,
    "exclusive-ui": 2,
    "exclusive-boot": 3,
    "exclusive-build": 3,
}

EXIT_BUSY = 75  # sysexits EX_TEMPFAIL
QUEUE_STALE_SEC = 15.0
DEFAULT_WAIT_SEC = 300.0
DEFAULT_TTL = {
    "shared-ro": 120.0,
    "exclusive-ui": 180.0,
    "exclusive-boot": 300.0,
    "exclusive-build": 600.0,
}


class LeaseError(RuntimeError):
    """Base error for device/build lease operations."""


class LeaseBusyError(LeaseError):
    """Raised when a lease cannot be acquired within wait_sec or in --try mode."""

    def __init__(self, message: str, snapshot: dict[str, Any] | None = None):
        super().__init__(message)
        self.snapshot = snapshot or {}


class LeaseStrengthError(LeaseError):
    """Raised when an inherited lease is too weak for the requested operation."""


def _hostname() -> str:
    try:
        return socket.gethostname()
    except Exception:
        return "unknown-host"


def _resolve_git_common_dir(repo_root: Path) -> Path | None:
    """Resolve the shared .git common dir in pure Python (works in main repo & any git worktree)."""
    dot_git = repo_root / ".git"
    if dot_git.is_dir():
        return dot_git.resolve()
    if dot_git.is_file():
        try:
            text = dot_git.read_text(encoding="utf-8", errors="replace").strip()
            if text.startswith("gitdir:"):
                raw_gd = text.split(":", 1)[1].strip()
                gitdir = Path(raw_gd)
                if not gitdir.is_absolute():
                    gitdir = (repo_root / gitdir).resolve()
                commondir_file = gitdir / "commondir"
                if commondir_file.is_file():
                    cd_raw = commondir_file.read_text(encoding="utf-8", errors="replace").strip()
                    cd = Path(cd_raw)
                    if not cd.is_absolute():
                        cd = (gitdir / cd).resolve()
                    return cd.resolve()
                return gitdir.resolve()
        except Exception:
            pass
    return None


def default_lease_dir(repo_root: Path | None = None) -> Path:
    root = (repo_root or Path(__file__).resolve().parent.parent).resolve()
    common_git = _resolve_git_common_dir(root)
    if common_git is not None:
        return common_git / "opd2515-lease"
    return root / ".opd2515-lease"


def lease_dir() -> Path:
    raw = os.environ.get("OPD_LEASE_DIR")
    base = Path(raw).expanduser() if raw else default_lease_dir()
    base.mkdir(parents=True, exist_ok=True)
    return base


def _resource_key(resource: str, build_root: str | Path | None = None) -> str:
    if resource == "device":
        return "device"
    if resource == "build":
        if build_root is None:
            build_root = Path(__file__).resolve().parent.parent / "work" / "UniXNU"
        canon = os.path.realpath(str(build_root))
        digest = hashlib.sha256(canon.encode("utf-8")).hexdigest()[:12]
        return f"build-{digest}"
    raise ValueError(f"Unknown resource: {resource!r}")


def _token_env_var(resource: str) -> str:
    return "OPD_BUILD_LEASE_TOKEN" if resource == "build" else "OPD_LEASE_TOKEN"


def _bypass_enabled(resource: str) -> bool:
    if resource == "build":
        return os.environ.get("OPD_BUILD_LOCK_BYPASS", "") in ("1", "true", "TRUE", "yes")
    return os.environ.get("OPD_LEASE_BYPASS", "") in ("1", "true", "TRUE", "yes")


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False


def _now() -> float:
    return time.time()


def _fmt_iso(ts: float | None) -> str:
    if not ts:
        return "-"
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime(ts))


def _atomic_write_json(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{uuid.uuid4().hex[:8]}.tmp")
    payload = json.dumps(data, indent=2, sort_keys=True) + "\n"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(payload)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _read_json(path: Path, default: dict[str, Any]) -> dict[str, Any]:
    if not path.is_file():
        return json.loads(json.dumps(default))
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            return data
    except Exception:
        pass
    return json.loads(json.dumps(default))


@contextlib.contextmanager
def _coord_lock(key: str) -> Iterator[Path]:
    d = lease_dir()
    lock_path = d / f"{key}.coord.lock"
    state_path = d / f"{key}.leases.json"
    with open(lock_path, "a+", encoding="utf-8") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        try:
            yield state_path
        finally:
            fcntl.flock(lf.fileno(), fcntl.LOCK_UN)


def _default_owner(hint: str = "") -> str:
    env_owner = os.environ.get("OPD_LEASE_OWNER", "").strip()
    if env_owner:
        return env_owner
    parts: list[str] = []
    thread_id = os.environ.get("T3_THREAD_ID", "").strip()
    if thread_id:
        parts.append(thread_id[:12])
    else:
        try:
            br = subprocess.check_output(
                ["git", "rev-parse", "--abbrev-ref", "HEAD"],
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=1.5,
            ).strip()
            if br:
                parts.append(br)
        except Exception:
            pass
    if hint:
        parts.append(hint)
    parts.append(f"pid={os.getpid()}")
    return ":".join(parts)


def _prune_state(state: dict[str, Any], now: float) -> bool:
    changed = False
    cur_host = _hostname()
    leases = state.setdefault("leases", {})
    dead_tokens = []
    for tok, info in leases.items():
        pid = int(info.get("pid", 0))
        exp = float(info.get("expires_at", 0.0))
        host = info.get("host")
        wrong_host = bool(host) and host != cur_host
        if wrong_host or (not _pid_alive(pid)) or (now > exp):
            dead_tokens.append(tok)
    for tok in dead_tokens:
        leases.pop(tok, None)
        changed = True

    queue = state.setdefault("queue", [])
    alive_q = []
    for item in queue:
        pid = int(item.get("pid", 0))
        last_seen = float(item.get("last_seen", item.get("enqueued_at", 0.0)))
        host = item.get("host")
        wrong_host = bool(host) and host != cur_host
        if (not wrong_host) and _pid_alive(pid) and (now - last_seen) <= QUEUE_STALE_SEC:
            alive_q.append(item)
        else:
            changed = True
    if len(alive_q) != len(queue):
        state["queue"] = alive_q
    return changed


def _modes_compatible(active_leases: dict[str, dict[str, Any]], req_mode: str) -> bool:
    if not active_leases:
        return True
    if req_mode != "shared-ro":
        return False
    return all(info.get("mode") == "shared-ro" for info in active_leases.values())


def _is_turn_in_queue(queue: list[dict[str, Any]], ticket: str, req_mode: str) -> bool:
    if not queue:
        return True
    for item in queue:
        if item.get("ticket") == ticket:
            return True
        # An earlier waiter is ahead of us. Only allow bypassing if BOTH we and all
        # waiters ahead of us are shared-ro (preventing exclusive starvation).
        if not (req_mode == "shared-ro" and item.get("mode") == "shared-ro"):
            return False
    return True


def _format_busy_summary(resource: str, req_mode: str, state: dict[str, Any], now: float) -> str:
    leases = state.get("leases", {})
    holders = []
    for info in leases.values():
        rem = max(0.0, float(info.get("expires_at", now)) - now)
        el = max(0.0, now - float(info.get("acquired_at", now)))
        holders.append(
            f"{info.get('owner', '?')}({info.get('mode', '?')}, pid={info.get('pid')}, "
            f"held={el:.0f}s, ttl_left={rem:.0f}s)"
        )
    holder_str = ", ".join(holders) if holders else "queued-waiter-ahead"
    qlen = len(state.get("queue", []))
    return (
        f"[{resource}-lease] BUSY for mode={req_mode}: active=[{holder_str}], "
        f"queue_len={qlen}"
    )


def _check_inherited_token(
    resource: str,
    req_mode: str,
    build_root: str | Path | None = None,
) -> tuple[str | None, dict[str, Any] | None]:
    env_var = _token_env_var(resource)
    tok = os.environ.get(env_var, "").strip()
    if not tok:
        return None, None
    key = _resource_key(resource, build_root)
    now = _now()
    with _coord_lock(key) as state_path:
        state = _read_json(state_path, {"leases": {}, "queue": []})
        if _prune_state(state, now):
            _atomic_write_json(state_path, state)
        info = state.get("leases", {}).get(tok)
        if not info:
            return None, None
        held_mode = str(info.get("mode", ""))
        if MODE_RANK.get(held_mode, 0) < MODE_RANK.get(req_mode, 0):
            raise LeaseStrengthError(
                f"Inherited {resource} lease mode '{held_mode}' (owner={info.get('owner')}) "
                f"cannot satisfy stronger mode '{req_mode}' (e.g. shared-ro cannot access serial or reboot)."
            )
        return tok, info


def acquire_lease(
    mode: str,
    *,
    resource: str = "device",
    build_root: str | Path | None = None,
    owner: str | None = None,
    wait_sec: float = DEFAULT_WAIT_SEC,
    try_only: bool = False,
    ttl_sec: float | None = None,
    holder_pid: int | None = None,
    poll_sec: float = 0.25,
    verbose: bool = True,
) -> tuple[str, bool]:
    """Acquire a device or build lease.

    Returns (token, inherited).
    """
    valid_modes = BUILD_MODES if resource == "build" else DEVICE_MODES
    if mode not in valid_modes:
        raise ValueError(f"Invalid mode {mode!r} for resource {resource!r}; expected one of {valid_modes}")

    if _bypass_enabled(resource):
        if verbose:
            print(f"[{resource}-lease] WARNING: bypass enabled via env; proceeding unlocked", file=sys.stderr, flush=True)
        return "bypass", True

    tok, info = _check_inherited_token(resource, mode, build_root)
    if tok is not None and info is not None:
        return tok, True

    eff_ttl = float(ttl_sec if ttl_sec is not None else DEFAULT_TTL[mode])
    eff_owner = owner or _default_owner()
    eff_pid = int(holder_pid if holder_pid is not None else os.getpid())
    key = _resource_key(resource, build_root)
    ticket = uuid.uuid4().hex
    deadline = time.monotonic() + (0.0 if try_only else max(0.0, float(wait_sec)))
    announced_wait = False
    last_log_t = 0.0

    try:
        while True:
            now = _now()
            with _coord_lock(key) as state_path:
                state = _read_json(state_path, {"leases": {}, "queue": []})
                if resource == "build" and build_root is not None:
                    state["build_root"] = os.path.realpath(str(build_root))
                _prune_state(state, now)

                queue = state.setdefault("queue", [])
                if not try_only:
                    found = False
                    for item in queue:
                        if item.get("ticket") == ticket:
                            item["last_seen"] = now
                            found = True
                            break
                    if not found:
                        queue.append({
                            "ticket": ticket,
                            "owner": eff_owner,
                            "pid": eff_pid,
                            "host": _hostname(),
                            "mode": mode,
                            "enqueued_at": now,
                            "last_seen": now,
                        })

                active = state.setdefault("leases", {})
                can_take = _modes_compatible(active, mode) and (
                    (not queue) if try_only else _is_turn_in_queue(queue, ticket, mode)
                )
                if can_take:
                    new_token = uuid.uuid4().hex
                    state["queue"] = [q for q in queue if q.get("ticket") != ticket]
                    active[new_token] = {
                        "token": new_token,
                        "resource": resource,
                        "mode": mode,
                        "owner": eff_owner,
                        "pid": eff_pid,
                        "host": _hostname(),
                        "acquired_at": now,
                        "renewed_at": now,
                        "expires_at": now + eff_ttl,
                        "ttl_sec": eff_ttl,
                    }
                    _atomic_write_json(state_path, state)
                    if announced_wait and verbose:
                        print(
                            f"[{resource}-lease] ACQUIRED mode={mode} owner={eff_owner} ttl={eff_ttl:.0f}s",
                            file=sys.stderr,
                            flush=True,
                        )
                    return new_token, False

                _atomic_write_json(state_path, state)
                busy_msg = _format_busy_summary(resource, mode, state, now)
                snapshot = json.loads(json.dumps(state))

            if try_only or time.monotonic() >= deadline:
                raise LeaseBusyError(busy_msg, snapshot=snapshot)

            mono = time.monotonic()
            if verbose and (not announced_wait or (mono - last_log_t) >= 10.0):
                rem_wait = max(0.0, deadline - mono)
                print(
                    f"{busy_msg} (waiting up to {rem_wait:.0f}s as owner={eff_owner}...)",
                    file=sys.stderr,
                    flush=True,
                )
                announced_wait = True
                last_log_t = mono

            time.sleep(min(poll_sec, max(0.05, deadline - time.monotonic())))
    finally:
        # Clean up our queue ticket if we exited via exception/timeout/SIGINT
        if not try_only:
            try:
                with _coord_lock(key) as state_path:
                    state = _read_json(state_path, {"leases": {}, "queue": []})
                    before = len(state.get("queue", []))
                    state["queue"] = [q for q in state.get("queue", []) if q.get("ticket") != ticket]
                    if len(state["queue"]) != before:
                        _atomic_write_json(state_path, state)
            except Exception:
                pass


def renew_lease(
    token: str,
    *,
    resource: str = "device",
    build_root: str | Path | None = None,
    ttl_sec: float | None = None,
) -> bool:
    if not token or token == "bypass":
        return True
    key = _resource_key(resource, build_root)
    now = _now()
    with _coord_lock(key) as state_path:
        state = _read_json(state_path, {"leases": {}, "queue": []})
        info = state.get("leases", {}).get(token)
        if not info:
            return False
        eff_ttl = float(ttl_sec if ttl_sec is not None else info.get("ttl_sec", 180.0))
        info["renewed_at"] = now
        info["expires_at"] = now + eff_ttl
        info["ttl_sec"] = eff_ttl
        _atomic_write_json(state_path, state)
        return True


def release_lease(
    token: str,
    *,
    resource: str = "device",
    build_root: str | Path | None = None,
) -> bool:
    if not token or token == "bypass":
        return True
    key = _resource_key(resource, build_root)
    with _coord_lock(key) as state_path:
        state = _read_json(state_path, {"leases": {}, "queue": []})
        removed = state.get("leases", {}).pop(token, None) is not None
        if removed:
            _atomic_write_json(state_path, state)
        return removed


@dataclass
class DeviceLease:
    """Context manager holding a device or build lease with automatic heartbeat renewal."""

    mode: str = "exclusive-ui"
    owner: str | None = None
    resource: str = "device"
    build_root: str | Path | None = None
    wait_sec: float = DEFAULT_WAIT_SEC
    try_only: bool = False
    ttl_sec: float | None = None
    verbose: bool = True

    token: str = ""
    inherited: bool = False
    _prev_env: str | None = None
    _stop_evt: threading.Event | None = None
    _hb_thread: threading.Thread | None = None

    def __enter__(self) -> "DeviceLease":
        self.token, self.inherited = acquire_lease(
            self.mode,
            resource=self.resource,
            build_root=self.build_root,
            owner=self.owner,
            wait_sec=self.wait_sec,
            try_only=self.try_only,
            ttl_sec=self.ttl_sec,
            verbose=self.verbose,
        )
        if not self.inherited:
            env_var = _token_env_var(self.resource)
            self._prev_env = os.environ.get(env_var)
            os.environ[env_var] = self.token
            eff_ttl = float(self.ttl_sec if self.ttl_sec is not None else DEFAULT_TTL[self.mode])
            interval = max(2.0, min(30.0, eff_ttl / 3.0))
            self._stop_evt = threading.Event()

            def _hb() -> None:
                while self._stop_evt and not self._stop_evt.wait(interval):
                    try:
                        renew_lease(
                            self.token,
                            resource=self.resource,
                            build_root=self.build_root,
                            ttl_sec=eff_ttl,
                        )
                    except Exception:
                        pass

            self._hb_thread = threading.Thread(target=_hb, daemon=True)
            self._hb_thread.start()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if self._stop_evt is not None:
            self._stop_evt.set()
        if self._hb_thread is not None:
            self._hb_thread.join(timeout=1.0)
        if not self.inherited and self.token:
            env_var = _token_env_var(self.resource)
            if self._prev_env is None:
                os.environ.pop(env_var, None)
            else:
                os.environ[env_var] = self._prev_env
            release_lease(self.token, resource=self.resource, build_root=self.build_root)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _git_kernel_fingerprint(repo_root: Path) -> dict[str, str]:
    info: dict[str, str] = {}
    try:
        info["git_branch"] = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--abbrev-ref", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=3.0,
        ).strip()
        info["git_commit"] = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--short=12", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=3.0,
        ).strip()
        diff_out = subprocess.check_output(
            ["git", "-C", str(repo_root), "diff", "HEAD", "--", "board/opd2515"],
            stderr=subprocess.DEVNULL,
            timeout=5.0,
        )
        info["kernel_dirty_hash"] = (
            "clean" if not diff_out else hashlib.sha256(diff_out).hexdigest()[:16]
        )
    except Exception:
        pass
    return info


def read_tablet_state() -> dict[str, Any]:
    return _read_json(lease_dir() / "tablet_state.json", {})


def update_tablet_state(
    *,
    os_name: str | None = None,
    img_path: str | Path | None = None,
    repo_root: str | Path | None = None,
    owner: str | None = None,
    overlays: list[str] | None = None,
    clear_overlays: bool = False,
) -> dict[str, Any]:
    now = _now()
    with _coord_lock("tablet_state") as _:
        state_path = lease_dir() / "tablet_state.json"
        cur = _read_json(state_path, {})
        if os_name:
            cur["os"] = os_name
        if img_path:
            p = Path(img_path).expanduser().resolve()
            cur["kernel_img_path"] = str(p)
            if p.is_file():
                cur["kernel_img_sha256"] = _sha256_file(p)
                cur["kernel_img_size"] = p.stat().st_size
        if repo_root:
            cur.update(_git_kernel_fingerprint(Path(repo_root).expanduser().resolve()))
        if clear_overlays:
            cur["userland_overlays"] = {}
        if overlays:
            ov = cur.setdefault("userland_overlays", {})
            for pair in overlays:
                if "=" in pair:
                    k, v = pair.split("=", 1)
                    ov[k.strip()] = v.strip()
        cur["updated_at"] = now
        cur["updated_at_iso"] = _fmt_iso(now)
        cur["updated_by"] = owner or _default_owner("state")
        _atomic_write_json(state_path, cur)
        return cur


def get_status() -> dict[str, Any]:
    now = _now()
    d = lease_dir()
    out: dict[str, Any] = {
        "lease_dir": str(d),
        "timestamp": now,
        "timestamp_iso": _fmt_iso(now),
        "device": {"leases": [], "queue": []},
        "builds": {},
        "tablet_state": read_tablet_state(),
    }

    with _coord_lock("device") as state_path:
        st = _read_json(state_path, {"leases": {}, "queue": []})
        if _prune_state(st, now):
            _atomic_write_json(state_path, st)
        for info in st.get("leases", {}).values():
            rec = dict(info)
            rec["held_sec"] = round(max(0.0, now - float(info.get("acquired_at", now))), 1)
            rec["ttl_left_sec"] = round(max(0.0, float(info.get("expires_at", now)) - now), 1)
            out["device"]["leases"].append(rec)
        for q in st.get("queue", []):
            qrec = dict(q)
            qrec["waited_sec"] = round(max(0.0, now - float(q.get("enqueued_at", now))), 1)
            out["device"]["queue"].append(qrec)

    for p in sorted(d.glob("build-*.leases.json")):
        key = p.name.removesuffix(".leases.json")
        with _coord_lock(key) as state_path:
            st = _read_json(state_path, {"leases": {}, "queue": []})
            if _prune_state(st, now):
                _atomic_write_json(state_path, st)
            if st.get("leases") or st.get("queue"):
                out["builds"][key] = {
                    "build_root": st.get("build_root", key),
                    "leases": list(st.get("leases", {}).values()),
                    "queue": list(st.get("queue", [])),
                }
    return out


def _cmd_run(args: argparse.Namespace) -> int:
    cmd = list(args.cmd)
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd:
        print("ERROR: 'run' requires a command after '--'", file=sys.stderr)
        return 2

    mode = args.mode
    if args.resource == "build" and mode is None:
        mode = "exclusive-build"
    if mode is None:
        mode = "exclusive-ui"

    try:
        with DeviceLease(
            mode=mode,
            owner=args.owner,
            resource=args.resource,
            build_root=args.build_root,
            wait_sec=args.wait,
            try_only=args.try_only,
            ttl_sec=args.ttl,
            verbose=not args.quiet,
        ) as lease:
            env = os.environ.copy()
            env[_token_env_var(args.resource)] = lease.token
            if args.resource == "device":
                env["OPD_LEASE_MODE"] = mode
                if args.owner:
                    env["OPD_LEASE_OWNER"] = args.owner

            proc = subprocess.Popen(cmd, env=env)
            prev_int = signal.getsignal(signal.SIGINT)
            prev_term = signal.getsignal(signal.SIGTERM)

            def _forward(signum, _frame):
                try:
                    proc.send_signal(signum)
                except ProcessLookupError:
                    pass

            signal.signal(signal.SIGINT, _forward)
            signal.signal(signal.SIGTERM, _forward)
            try:
                return proc.wait()
            finally:
                signal.signal(signal.SIGINT, prev_int)
                signal.signal(signal.SIGTERM, prev_term)
    except LeaseBusyError as exc:
        print(str(exc), file=sys.stderr, flush=True)
        return EXIT_BUSY
    except LeaseStrengthError as exc:
        print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return 2


def _cmd_acquire(args: argparse.Namespace) -> int:
    mode = args.mode or ("exclusive-build" if args.resource == "build" else "exclusive-ui")
    try:
        token, inherited = acquire_lease(
            mode,
            resource=args.resource,
            build_root=args.build_root,
            owner=args.owner,
            wait_sec=args.wait,
            try_only=args.try_only,
            ttl_sec=args.ttl,
            holder_pid=args.holder_pid,
            verbose=not args.quiet,
        )
        if args.json:
            print(json.dumps({"token": token, "inherited": inherited, "mode": mode, "resource": args.resource}))
        else:
            print(token)
        return 0
    except LeaseBusyError as exc:
        print(str(exc), file=sys.stderr, flush=True)
        return EXIT_BUSY
    except LeaseStrengthError as exc:
        print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return 2


def _cmd_release(args: argparse.Namespace) -> int:
    ok = release_lease(args.token, resource=args.resource, build_root=args.build_root)
    return 0 if ok else 1


def _cmd_renew(args: argparse.Namespace) -> int:
    ok = renew_lease(args.token, resource=args.resource, build_root=args.build_root, ttl_sec=args.ttl)
    return 0 if ok else 1


def _cmd_status(args: argparse.Namespace) -> int:
    st = get_status()
    if args.json:
        print(json.dumps(st, indent=2, sort_keys=True))
        return 0

    print(f"=== OPD2515 Device Lease Status ({st['timestamp_iso']}) ===")
    print(f"Lease dir: {st['lease_dir']}")

    dev_leases = st["device"]["leases"]
    dev_queue = st["device"]["queue"]
    if dev_leases:
        print("Active device lease(s):")
        for rec in dev_leases:
            print(
                f"  - mode={rec['mode']} owner={rec['owner']} pid={rec['pid']} "
                f"held={rec['held_sec']}s ttl_left={rec['ttl_left_sec']}s"
            )
    else:
        print("Active device lease(s): IDLE")

    if dev_queue:
        print(f"Device FIFO queue ({len(dev_queue)}):")
        for idx, q in enumerate(dev_queue, 1):
            print(f"  {idx}. mode={q['mode']} owner={q['owner']} pid={q['pid']} waited={q['waited_sec']}s")
    else:
        print("Device FIFO queue: empty")

    if st["builds"]:
        print("Active build lock(s):")
        for k, b in st["builds"].items():
            owners = [f"{x['owner']}(pid={x['pid']})" for x in b["leases"]]
            print(f"  - {b['build_root']} ({k}): active={owners} queued={len(b['queue'])}")
    else:
        print("Active build lock(s): IDLE")

    ts = st["tablet_state"]
    if ts:
        print("Tablet state ledger:")
        print(
            f"  - os={ts.get('os', '?')} branch={ts.get('git_branch', '?')} "
            f"commit={ts.get('git_commit', '?')} dirty={ts.get('kernel_dirty_hash', '?')}"
        )
        if ts.get("kernel_img_sha256"):
            print(
                f"  - img={ts.get('kernel_img_path', '?')} sha256={ts['kernel_img_sha256'][:16]}..."
            )
        if ts.get("userland_overlays"):
            print(f"  - overlays={json.dumps(ts['userland_overlays'], sort_keys=True)}")
        print(f"  - updated={ts.get('updated_at_iso', '?')} by {ts.get('updated_by', '?')}")
    else:
        print("Tablet state ledger: (unrecorded)")
    return 0


def _cmd_state_set(args: argparse.Namespace) -> int:
    cur = update_tablet_state(
        os_name=args.os,
        img_path=args.img,
        repo_root=args.repo_root,
        owner=args.owner,
        overlays=args.overlay,
        clear_overlays=args.clear_overlays,
    )
    if args.json:
        print(json.dumps(cur, indent=2, sort_keys=True))
    return 0


def _cmd_state_check(args: argparse.Namespace) -> int:
    cur = read_tablet_state()
    mismatches: list[str] = []
    if args.expect_os and cur.get("os") != args.expect_os:
        mismatches.append(f"os={cur.get('os')!r} != {args.expect_os!r}")
    if args.img:
        p = Path(args.img).expanduser().resolve()
        if not p.is_file():
            mismatches.append(f"img not found: {p}")
        else:
            want_sha = _sha256_file(p)
            if cur.get("kernel_img_sha256") != want_sha:
                mismatches.append(
                    f"img_sha256={str(cur.get('kernel_img_sha256', ''))[:16]} != {want_sha[:16]}"
                )
    if args.repo_root:
        fp = _git_kernel_fingerprint(Path(args.repo_root).expanduser().resolve())
        for k in ("git_commit", "kernel_dirty_hash"):
            if fp.get(k) and cur.get(k) != fp.get(k):
                mismatches.append(f"{k}={cur.get(k)!r} != {fp.get(k)!r}")
    if mismatches:
        print("STATE MISMATCH: " + "; ".join(mismatches), file=sys.stderr)
        return 1
    if not args.quiet:
        print("STATE MATCH")
    return 0


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="OPD2515 multi-thread device lease & build lock manager")
    sub = ap.add_subparsers(dest="subcmd", required=True)

    def _add_common(p: argparse.ArgumentParser) -> None:
        p.add_argument("--resource", choices=("device", "build"), default="device")
        p.add_argument("--build-root", default=None, help="Canonical build tree path for --resource build")
        p.add_argument("--mode", default=None, help="device: exclusive-boot|exclusive-ui|shared-ro; build: exclusive-build")
        p.add_argument("--owner", default=None, help="Human-readable owner tag (defaults to branch:pid)")
        p.add_argument("--wait", type=float, default=DEFAULT_WAIT_SEC, help="Max wait seconds in FIFO queue")
        p.add_argument("--try", dest="try_only", action="store_true", help="Non-blocking acquire (exit 75 if busy)")
        p.add_argument("--ttl", type=float, default=None, help="Lease TTL seconds (auto-renewed during 'run')")
        p.add_argument("--quiet", action="store_true")

    p_run = sub.add_parser("run", help="Acquire lease, execute command with heartbeat renewal, release on exit")
    _add_common(p_run)
    p_run.add_argument("cmd", nargs=argparse.REMAINDER)
    p_run.set_defaults(func=_cmd_run)

    p_acq = sub.add_parser("acquire", help="Acquire lease and print token (for shell trap workflows)")
    _add_common(p_acq)
    p_acq.add_argument("--holder-pid", type=int, default=None, help="PID to monitor for crash reclamation (e.g. $$)")
    p_acq.add_argument("--json", action="store_true")
    p_acq.set_defaults(func=_cmd_acquire)

    p_rel = sub.add_parser("release", help="Release an acquired lease token")
    p_rel.add_argument("--resource", choices=("device", "build"), default="device")
    p_rel.add_argument("--build-root", default=None)
    p_rel.add_argument("token")
    p_rel.set_defaults(func=_cmd_release)

    p_ren = sub.add_parser("renew", help="Renew an active lease token's TTL")
    p_ren.add_argument("--resource", choices=("device", "build"), default="device")
    p_ren.add_argument("--build-root", default=None)
    p_ren.add_argument("--ttl", type=float, default=None)
    p_ren.add_argument("token")
    p_ren.set_defaults(func=_cmd_renew)

    p_st = sub.add_parser("status", help="Show active leases, FIFO queue, build locks, and tablet state")
    p_st.add_argument("--json", action="store_true")
    p_st.set_defaults(func=_cmd_status)

    p_state = sub.add_parser("state", help="Read/update/verify shared tablet_state.json ledger")
    st_sub = p_state.add_subparsers(dest="state_cmd", required=True)

    p_sset = st_sub.add_parser("set", help="Record current tablet OS / kernel image / overlay metadata")
    p_sset.add_argument("--os", choices=("macos", "android", "fastboot"), default=None)
    p_sset.add_argument("--img", default=None, help="Booted boot image path (hashes sha256)")
    p_sset.add_argument("--repo-root", default=None, help="Git repo root for branch/commit/dirty fingerprint")
    p_sset.add_argument("--owner", default=None)
    p_sset.add_argument("--overlay", action="append", default=[], help="Record userland overlay KEY=VALUE")
    p_sset.add_argument("--clear-overlays", action="store_true")
    p_sset.add_argument("--json", action="store_true")
    p_sset.set_defaults(func=_cmd_state_set)

    p_schk = st_sub.add_parser("check", help="Exit 0 if tablet state matches expectation (zero-reboot gate)")
    p_schk.add_argument("--expect-os", default=None)
    p_schk.add_argument("--img", default=None)
    p_schk.add_argument("--repo-root", default=None)
    p_schk.add_argument("--quiet", action="store_true")
    p_schk.set_defaults(func=_cmd_state_check)

    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
