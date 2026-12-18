#!/usr/bin/env python3
"""Silence alert for the SPC simulated account's embedded GT team.

WHAT THIS WATCHES: the simulated stack (127.0.0.1:8082) is co-hosted in the
SPC client. Its GT team runs inside the process and writes its runner log to
``$XDG_RUNTIME_DIR/pulseTrader/logs/gt/gt.log`` (typically
``/run/user/1000/pulseTrader/logs/gt/gt.log``). This daemon tails that log and
counts two kinds of activity:

* member entry signals: ``INFO gt.runner <member>: <reason> entry=...``
* leader intents: ``INFO gt.runner OPEN xau_team ...`` /
  ``INFO gt.runner REJECT xau_team ...`` (approved and rejected alike)

When the XAUUSD CFD market is open and no signal/intent has appeared for N
consecutive minutes (default 90), it sends one alert through the established
ntfy ``alerts`` channel (the same token/tunnel used by the phone bridge) and
optionally a desktop notification. It also reports TEAM PAUSED / TEAM KILL
events immediately so a circuit breaker is never silent.

WHY THE LOG: the GT runtime only publishes positions/ledger in
``get_gt_status``; member signals and intents are not exposed there. The log
is already the authoritative record written by the running process, so this
watchdog works without restarting the live client or changing its hot path.

MARKET GATE: XAUUSD CFD trades Sunday 18:00 ET through Friday 17:00 ET with a
daily 17:00-18:00 ET break (handled across DST with America/New_York). A
scheduled-open period also requires a closed 1m bar within
``PULSE_SIM_BAR_FRESH_SEC`` seconds, so holidays and closed sessions do not
produce false silence alerts. Silence is counted only while the market is
active; a session reopen starts a fresh silence window.

SAFETY: read-only. It never places, closes or modifies an order and only
reads the log, calls ``get_market`` / ``get_gt_status`` / ``get_status`` on the
sim control socket, and publishes notifications.

Usage:
    python3 scripts/sim_silence_notify.py            # run the poll loop
    python3 scripts/sim_silence_notify.py --status   # one evaluation, no send
    python3 scripts/sim_silence_notify.py --dry-run  # alias of --status
    python3 scripts/sim_silence_notify.py --test     # send one test alert
    python3 scripts/sim_silence_notify.py --once     # evaluate once, send if due

The systemd user unit is deploy/pulse-sim-silence.service.

Environment overrides (all optional):
    PULSE_SIM_SILENCE_MIN=90          silence threshold in minutes
    PULSE_SIM_SILENCE_REPEAT_MIN=0    0 = one alert per episode; >0 repeats
    PULSE_SIM_SILENCE_POLL_SEC=15     poll cadence
    PULSE_SIM_BAR_FRESH_SEC=300       last-bar freshness required to be "open"
    PULSE_SIM_LOG=<path>              GT log path
    PULSE_SIM_STATE=<path>            alert state JSON
    PULSE_SIM_CONTROL_HOST=127.0.0.1  sim control socket host
    PULSE_SIM_CONTROL_PORT=8082       sim control socket port
    PULSE_SIM_CONTROL_TOKEN=          optional control auth token
    PULSE_SIM_NTFY_ENV=~/1_Code/ntfy-agent/env
    PULSE_SIM_NTFY_BASE_URL=          overrides NTFY_BASE_URL from env file
    PULSE_SIM_NTFY_TOKEN=             overrides NTFY_WRITE_TOKEN
    PULSE_SIM_NTFY_TOPIC=alerts       ntfy topic
    PULSE_SIM_SILENCE_DESKTOP=0       1 = also notify-send locally
    PULSE_SIM_PAUSE_ALERTS=1          0 = suppress TEAM PAUSED / KILL alerts
    PULSE_SIM_RECOVERY_ALERTS=0       1 = notify when activity resumes
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from dataclasses import asdict, dataclass
from datetime import datetime, time as dtime, timedelta
from pathlib import Path
from typing import Any, Callable

try:
    from zoneinfo import ZoneInfo
except Exception:  # pragma: no cover - stdlib on the supported Ubuntu image
    ZoneInfo = None  # type: ignore[assignment]

APP_NAME = "pulse-sim-silence"
DEFAULT_THRESHOLD_MIN = 90.0
DEFAULT_POLL_SEC = 15.0
DEFAULT_REPEAT_MIN = 0.0
DEFAULT_BAR_FRESH_SEC = 300.0
DEFAULT_CONTROL_HOST = "127.0.0.1"
DEFAULT_CONTROL_PORT = 8082
DEFAULT_NTFY_ENV = os.path.expanduser("~/1_Code/ntfy-agent/env")
DEFAULT_NTFY_TOPIC = "alerts"

_XDG_RUNTIME = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
_XDG_STATE = os.environ.get("XDG_STATE_HOME") or os.path.expanduser(
    "~/.local/state"
)
DEFAULT_LOG = os.path.join(
    _XDG_RUNTIME, "pulseTrader", "logs", "gt", "gt.log"
)
DEFAULT_STATE = os.path.join(_XDG_STATE, APP_NAME, "state.json")

_ET = None
if ZoneInfo is not None:
    try:
        _ET = ZoneInfo("America/New_York")
    except Exception:  # pragma: no cover - missing tzdata
        _ET = None

_LOG_TS_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}),(\d{3})\s+")
_RUNNER_MARK = " INFO gt.runner "
_MEMBER_SIGNAL_RE = re.compile(r"^\S+: \S+ entry=")


def log(message: str) -> None:
    """Timestamped diagnostics; journald captures stderr."""
    print(time.strftime("%Y-%m-%d %H:%M:%S"), message, file=sys.stderr, flush=True)


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------


def _env_str(name: str, default: str) -> str:
    value = os.environ.get(name)
    if value is None or not value.strip():
        return default
    return value.strip()


def _env_float(name: str, default: float) -> float:
    raw = os.environ.get(name)
    if raw is None or not raw.strip():
        return float(default)
    try:
        return float(raw)
    except ValueError:
        log(f"invalid {name}={raw!r}; using default {default}")
        return float(default)


def _env_int(name: str, default: int) -> int:
    raw = os.environ.get(name)
    if raw is None or not raw.strip():
        return int(default)
    try:
        return int(raw)
    except ValueError:
        log(f"invalid {name}={raw!r}; using default {default}")
        return int(default)


def _env_bool(name: str, default: bool) -> bool:
    raw = os.environ.get(name)
    if raw is None:
        return default
    return raw.strip().lower() in ("1", "true", "yes", "on")


@dataclass
class Config:
    threshold_min: float = DEFAULT_THRESHOLD_MIN
    repeat_min: float = DEFAULT_REPEAT_MIN
    poll_sec: float = DEFAULT_POLL_SEC
    bar_fresh_sec: float = DEFAULT_BAR_FRESH_SEC
    log_path: str = DEFAULT_LOG
    state_path: str = DEFAULT_STATE
    control_host: str = DEFAULT_CONTROL_HOST
    control_port: int = DEFAULT_CONTROL_PORT
    control_token: str = ""
    ntfy_env_path: str = DEFAULT_NTFY_ENV
    ntfy_base_url: str = ""
    ntfy_token: str = ""
    ntfy_topic: str = DEFAULT_NTFY_TOPIC
    desktop: bool = False
    pause_alerts: bool = True
    recovery_alerts: bool = False

    @classmethod
    def from_env(cls) -> "Config":
        return cls(
            threshold_min=_env_float(
                "PULSE_SIM_SILENCE_MIN", DEFAULT_THRESHOLD_MIN
            ),
            repeat_min=_env_float(
                "PULSE_SIM_SILENCE_REPEAT_MIN", DEFAULT_REPEAT_MIN
            ),
            poll_sec=_env_float("PULSE_SIM_SILENCE_POLL_SEC", DEFAULT_POLL_SEC),
            bar_fresh_sec=_env_float(
                "PULSE_SIM_BAR_FRESH_SEC", DEFAULT_BAR_FRESH_SEC
            ),
            log_path=_env_str("PULSE_SIM_LOG", DEFAULT_LOG),
            state_path=_env_str("PULSE_SIM_STATE", DEFAULT_STATE),
            control_host=_env_str(
                "PULSE_SIM_CONTROL_HOST", DEFAULT_CONTROL_HOST
            ),
            control_port=_env_int("PULSE_SIM_CONTROL_PORT", DEFAULT_CONTROL_PORT),
            control_token=_env_str("PULSE_SIM_CONTROL_TOKEN", ""),
            ntfy_env_path=_env_str("PULSE_SIM_NTFY_ENV", DEFAULT_NTFY_ENV),
            ntfy_base_url=_env_str("PULSE_SIM_NTFY_BASE_URL", ""),
            ntfy_token=_env_str("PULSE_SIM_NTFY_TOKEN", ""),
            ntfy_topic=_env_str("PULSE_SIM_NTFY_TOPIC", DEFAULT_NTFY_TOPIC),
            desktop=_env_bool("PULSE_SIM_SILENCE_DESKTOP", False),
            pause_alerts=_env_bool("PULSE_SIM_PAUSE_ALERTS", True),
            recovery_alerts=_env_bool("PULSE_SIM_RECOVERY_ALERTS", False),
        )

    def validate(self) -> None:
        if self.threshold_min <= 0.0:
            raise ValueError("PULSE_SIM_SILENCE_MIN must be > 0")
        if self.poll_sec <= 0.0:
            raise ValueError("PULSE_SIM_SILENCE_POLL_SEC must be > 0")
        if self.repeat_min < 0.0:
            raise ValueError("PULSE_SIM_SILENCE_REPEAT_MIN must be >= 0")
        if self.bar_fresh_sec <= 0.0:
            raise ValueError("PULSE_SIM_BAR_FRESH_SEC must be > 0")


# ---------------------------------------------------------------------------
# Notifications
# ---------------------------------------------------------------------------


def read_env_file(path: str) -> dict[str, str]:
    """Parse a simple KEY=VALUE env file without logging any values."""
    values: dict[str, str] = {}
    if not path:
        return values
    try:
        text = Path(path).expanduser().read_text(encoding="utf-8")
    except OSError:
        return values
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        values[key.strip()] = value.strip().strip('"').strip("'")
    return values


def ntfy_target(cfg: Config) -> tuple[str, str, str]:
    """Return (base_url, write_token, topic); nothing here is ever logged."""
    env_file = read_env_file(cfg.ntfy_env_path)
    base = (
        cfg.ntfy_base_url
        or os.environ.get("PULSE_SIM_NTFY_BASE_URL")
        or env_file.get("NTFY_BASE_URL", "")
    )
    token = (
        cfg.ntfy_token
        or os.environ.get("PULSE_SIM_NTFY_TOKEN")
        or env_file.get("NTFY_WRITE_TOKEN", "")
    )
    topic = cfg.ntfy_topic or env_file.get("NTFY_OUT_TOPIC", "") or DEFAULT_NTFY_TOPIC
    return base.strip(), token.strip(), topic.strip() or DEFAULT_NTFY_TOPIC


def _truncate(text: str, limit: int = 3800) -> str:
    if len(text) <= limit:
        return text
    return text[: limit - 3] + "..."


def deliver_ntfy(
    cfg: Config,
    title: str,
    body: str,
    *,
    priority: int = 4,
    tags: list[str] | None = None,
) -> bool:
    """Publish to the ntfy alerts topic through the local SSH tunnel."""
    base, token, topic = ntfy_target(cfg)
    if not base or not token:
        log("ntfy not configured (NTFY_BASE_URL / NTFY_WRITE_TOKEN missing)")
        return False
    payload: dict[str, Any] = {
        "topic": topic,
        "title": title,
        "message": _truncate(body),
        "priority": int(priority),
    }
    if tags:
        payload["tags"] = list(tags)
    raw = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    request = urllib.request.Request(
        base.rstrip("/") + "/",
        data=raw,
        method="POST",
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json; charset=utf-8",
            # ntfy/Cloudflare reject the default Python-urllib User-Agent.
            "User-Agent": f"{APP_NAME}/1.0",
        },
    )
    # Empty ProxyHandler: Clash env vars must not hijack this alert path.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(request, timeout=10.0) as response:
            data = response.read()
            if response.status == 200 and b'"id"' in data:
                log(f"ntfy accepted title={title!r} topic={topic}")
                return True
            log(
                f"ntfy unexpected response status={response.status} "
                f"body={data[:160]!r}"
            )
            return False
    except urllib.error.HTTPError as exc:
        snippet = ""
        try:
            snippet = exc.read()[:160].decode("utf-8", "replace")
        except Exception:  # noqa: BLE001
            pass
        log(f"ntfy HTTP {exc.code}: {snippet}")
        return False
    except Exception as exc:  # noqa: BLE001 - alert delivery is best effort
        log(f"ntfy publish failed: {exc}")
        return False


def deliver_desktop(title: str, body: str, urgency: str = "normal") -> bool:
    """Best-effort local GNOME notification via notify-send."""
    if shutil.which("notify-send") is None:
        log("notify-send not found; desktop notification dropped")
        return False
    try:
        subprocess.run(
            ["notify-send", "-a", "pulseTrader", "-u", urgency, "-t", "10000",
             title, body],
            check=False,
            timeout=5,
        )
        return True
    except Exception as exc:  # noqa: BLE001
        log(f"notify-send failed: {exc}")
        return False


def notify(
    cfg: Config,
    title: str,
    body: str,
    *,
    priority: int = 4,
    urgency: str = "normal",
    tags: list[str] | None = None,
    dry_run: bool = False,
) -> bool:
    if dry_run:
        print(f"[dry-run notify] priority={priority} title={title!r}")
        print(body)
        print()
        return True
    ok = deliver_ntfy(cfg, title, body, priority=priority, tags=tags)
    if cfg.desktop:
        ok = deliver_desktop(title, body, urgency) or ok
    if not ok:
        log("notification failed; will retry on the next poll")
    return ok


# ---------------------------------------------------------------------------
# Market calendar and timestamp helpers
# ---------------------------------------------------------------------------


def market_is_open(epoch: float) -> bool:
    """True during Gate XAUUSD CFD trading hours (Sun 18:00 - Fri 17:00 ET).

    Daily break is 17:00-18:00 ET, Monday-Thursday (Friday closes at 17:00
    ET and reopens Sunday 18:00 ET). If tzdata is unavailable, returns True
    and leaves the decision to the bar-freshness gate.
    """
    if _ET is None:
        return True
    et = datetime.fromtimestamp(epoch, tz=_ET)
    weekday = et.weekday()  # Monday=0, Sunday=6
    minute = et.hour * 60 + et.minute
    if weekday == 6:
        return minute >= 18 * 60
    if weekday in (0, 1, 2, 3):
        return minute < 17 * 60 or minute >= 18 * 60
    if weekday == 4:
        return minute < 17 * 60
    return False


def market_open_since(epoch: float) -> float | None:
    """Epoch of the current session's 18:00 ET open, or None when closed."""
    if not market_is_open(epoch):
        return None
    if _ET is None:
        return epoch
    et = datetime.fromtimestamp(epoch, tz=_ET)
    weekday = et.weekday()
    minute = et.hour * 60 + et.minute

    def at_18(date_obj: Any) -> float:
        return datetime.combine(date_obj, dtime(18, 0), tzinfo=_ET).timestamp()

    day = et.date()
    if weekday == 6:  # Sunday evening session
        return at_18(day)
    if weekday == 4:  # Friday morning inherits Thursday's evening open
        return at_18(day - timedelta(days=1))
    if minute >= 18 * 60:
        return at_18(day)
    # Monday-Thursday before 17:00: the session opened the previous evening
    # (Monday -> Sunday 18:00; Tuesday..Thursday -> previous day 18:00).
    return at_18(day - timedelta(days=1))


def parse_log_ts(line: str) -> float | None:
    """Parse ``YYYY-MM-DD HH:MM:SS,mmm`` in the process's local timezone."""
    match = _LOG_TS_RE.match(line)
    if match is None:
        return None
    try:
        moment = datetime.strptime(match.group(1), "%Y-%m-%d %H:%M:%S")
    except ValueError:
        return None
    moment = moment.replace(microsecond=int(match.group(2)) * 1000)
    return moment.timestamp()


def format_local(ts: float | None) -> str:
    if ts is None:
        return "?"
    return datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")


def short_text(text: str, limit: int = 180) -> str:
    clean = " ".join(str(text).split())
    return clean if len(clean) <= limit else clean[: limit - 3] + "..."


# ---------------------------------------------------------------------------
# GT log parsing
# ---------------------------------------------------------------------------


@dataclass
class ActivityEvent:
    kind: str  # start | signal | intent | pause | kill | resume
    ts: float
    text: str = ""
    reason: str = ""


def parse_event(line: str) -> ActivityEvent | None:
    """Extract one relevant GT runner event from a log line, if any."""
    ts = parse_log_ts(line)
    if ts is None or _RUNNER_MARK not in line:
        return None
    message = line.split(_RUNNER_MARK, 1)[1].rstrip("\r\n")
    if message.startswith("team ") and " started:" in message:
        return ActivityEvent("start", ts, text=message)
    if message.startswith("TEAM PAUSED:"):
        reason = message[len("TEAM PAUSED:"):].strip()
        return ActivityEvent("pause", ts, text=message, reason=reason)
    if message.startswith("TEAM KILL:"):
        reason = "kill:" + message[len("TEAM KILL:"):].strip()
        return ActivityEvent("kill", ts, text=message, reason=reason)
    if message.startswith("TEAM RESUMED:"):
        return ActivityEvent("resume", ts, text=message)
    if message.startswith("OPEN ") or message.startswith("REJECT "):
        return ActivityEvent("intent", ts, text=message)
    if _MEMBER_SIGNAL_RE.match(message):
        # e.g. "xau_supertrend_1m: st_flip_bear entry=..." or
        # "xau_bouncy_v2_1m: bouncy_range_long entry=...".
        return ActivityEvent("signal", ts, text=message)
    return None


@dataclass
class ScanSummary:
    run_start_ts: float | None = None
    last_activity_ts: float | None = None
    last_activity_kind: str = ""
    last_activity_text: str = ""
    paused_reason: str = ""


def scan_events(lines: list[str]) -> ScanSummary:
    """Summarize the current runtime run from a batch of log lines."""
    summary = ScanSummary()
    for line in lines:
        event = parse_event(line)
        if event is None:
            continue
        if event.kind == "start":
            summary.run_start_ts = event.ts
            summary.last_activity_ts = event.ts
            summary.last_activity_kind = "start"
            summary.last_activity_text = event.text
            summary.paused_reason = ""
        elif event.kind in ("signal", "intent"):
            if (
                summary.last_activity_ts is None
                or event.ts >= summary.last_activity_ts
            ):
                summary.last_activity_ts = event.ts
                summary.last_activity_kind = event.kind
                summary.last_activity_text = event.text
        elif event.kind in ("pause", "kill"):
            summary.paused_reason = event.reason
        elif event.kind == "resume":
            summary.paused_reason = ""
    return summary


class LogTailer:
    """Incremental tail of the GT log with rotation/truncation handling."""

    def __init__(self, path: str) -> None:
        self.path = Path(path).expanduser()
        self._identity: tuple[int, int] | None = None
        self._offset = 0
        self._partial = b""

    def read_latest_run(self, max_bytes: int = 1_048_576) -> list[str]:
        """Return lines of the latest runtime run (from its last start line)."""
        try:
            stat = self.path.stat()
            with self.path.open("rb") as handle:
                start = max(0, stat.st_size - max_bytes)
                handle.seek(start)
                data = handle.read()
                end_offset = handle.tell()
        except OSError:
            return []
        self._identity = (stat.st_dev, stat.st_ino)
        # Use the post-read offset: the file may have grown between stat()
        # and read(), and re-reading those bytes next poll would duplicate
        # events (harmless but noisy).
        self._offset = end_offset
        self._partial = b""
        if start > 0 and b"\n" in data:
            # Drop the partial first line so parse failures cannot occur.
            data = data.split(b"\n", 1)[1]
        lines = data.decode("utf-8", "replace").splitlines()
        last_start = -1
        for index, line in enumerate(lines):
            event = parse_event(line)
            if event is not None and event.kind == "start":
                last_start = index
        return lines[last_start:] if last_start >= 0 else lines

    def poll(self) -> list[str]:
        """Return complete new lines appended since the previous call."""
        try:
            stat = self.path.stat()
        except OSError:
            return []
        identity = (stat.st_dev, stat.st_ino)
        if self._identity != identity or stat.st_size < self._offset:
            # File replaced or truncated: restart from byte 0. The parser
            # treats a fresh start line as a new run boundary.
            self._identity = identity
            self._offset = 0
            self._partial = b""
        if stat.st_size == self._offset:
            return []
        try:
            with self.path.open("rb") as handle:
                handle.seek(self._offset)
                data = handle.read()
        except OSError:
            return []
        self._offset += len(data)
        data = self._partial + data
        lines: list[str] = []
        while b"\n" in data:
            raw, data = data.split(b"\n", 1)
            lines.append(raw.decode("utf-8", "replace"))
        self._partial = data
        return lines


# ---------------------------------------------------------------------------
# Sim control socket (closed-bar / runtime status reads only)
# ---------------------------------------------------------------------------


class SimControl:
    """Minimal read-only JSON-RPC client for the sim control socket."""

    def __init__(
        self,
        host: str,
        port: int,
        token: str = "",
        timeout: float = 5.0,
    ) -> None:
        self.host = host
        self.port = int(port)
        self.token = token
        self.timeout = float(timeout)

    @staticmethod
    def _roundtrip(
        sock: socket.socket,
        reader: Any,
        request_id: int,
        method: str,
        params: dict[str, Any],
    ) -> Any:
        payload = json.dumps(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "method": method,
                "params": params,
            },
            ensure_ascii=False,
        ) + "\n"
        sock.sendall(payload.encode("utf-8"))
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            raw = reader.readline()
            if not raw:
                raise RuntimeError("control socket closed before reply")
            try:
                message = json.loads(raw.decode("utf-8", "replace"))
            except json.JSONDecodeError:
                continue
            if message.get("id") != request_id:
                continue  # push notification or a different reply
            if "error" in message:
                error = message["error"] or {}
                raise RuntimeError(
                    f"{method}: {error.get('message') or error}"
                )
            return message.get("result")
        raise TimeoutError(f"{method}: no reply within 5s")

    def call(self, method: str, params: dict[str, Any] | None = None) -> Any:
        with socket.create_connection(
            (self.host, self.port), timeout=self.timeout
        ) as sock:
            sock.settimeout(self.timeout)
            reader = sock.makefile("rb")
            try:
                if self.token:
                    self._roundtrip(
                        sock, reader, 0, "auth", {"token": self.token}
                    )
                return self._roundtrip(
                    sock, reader, 1, method, params or {}
                )
            finally:
                reader.close()


def fetch_market_state(
    control: SimControl,
) -> tuple[dict[str, Any] | None, str]:
    """Read the newest closed 1m bar from the sim stack."""
    try:
        snapshot = control.call(
            "get_market",
            {"symbol": "XAUUSD", "market_type": "cfd", "klines": 1},
        )
        rows = (snapshot or {}).get("klines") or []
        if not rows:
            return None, "get_market returned no klines"
        row = rows[-1]
        return {
            "open_time_ms": int(row.get("open_time") or 0),
            "close_time_ms": int(row.get("close_time") or 0),
            "close": float(row.get("close") or 0.0),
        }, ""
    except Exception as exc:  # noqa: BLE001 - control may be down/restarting
        return None, str(exc)


def fetch_stack_state(control: SimControl) -> tuple[dict[str, Any], str]:
    """Read positions/equity and the embedded GT runtime liveness."""
    state: dict[str, Any] = {}
    errors: list[str] = []
    try:
        gt = control.call("get_gt_status") or {}
        snapshot = gt.get("snapshot") or {}
        team = snapshot.get("team") or {}
        state.update(
            {
                "gt_available": bool(gt.get("available")),
                "gt_running": bool(gt.get("running")),
                "gt_last_error": str(gt.get("last_error") or ""),
                "gt_snapshot_age_ms": gt.get("snapshot_age_ms"),
                "gt_team_connected": bool(team.get("connected")),
                "gt_team_positions": len(team.get("positions") or []),
                "gt_team_last_error": str(team.get("last_error") or ""),
                "gt_components": [
                    {
                        "name": str(item.get("name") or ""),
                        "alive": bool(item.get("alive")),
                        "fatal": bool(item.get("fatal")),
                    }
                    for item in (snapshot.get("components") or [])
                ],
            }
        )
    except Exception as exc:  # noqa: BLE001
        errors.append(f"get_gt_status: {exc}")
    try:
        status = control.call("get_status") or {}
        paper = status.get("paper") or {}
        state.update(
            {
                "open_positions": int(status.get("open_positions") or 0),
                "trading_halted": bool(status.get("trading_halted")),
                "paper_equity_usdt": paper.get("equity_usdt"),
                "external_orders_enabled": bool(
                    status.get("external_orders_enabled")
                ),
            }
        )
    except Exception as exc:  # noqa: BLE001
        errors.append(f"get_status: {exc}")
    return state, "; ".join(errors)


# ---------------------------------------------------------------------------
# Persistent alert state
# ---------------------------------------------------------------------------


@dataclass
class State:
    run_start_ts: float | None = None
    last_activity_ts: float | None = None
    last_activity_kind: str = ""
    last_activity_text: str = ""
    paused_reason: str = ""
    pause_alerted_reason: str = ""
    last_alert_ref: float | None = None
    last_alert_ts: float | None = None


def load_state(path: str) -> State:
    try:
        payload = json.loads(Path(path).expanduser().read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return State()
    if not isinstance(payload, dict):
        return State()
    state = State()
    for field in (
        "run_start_ts", "last_activity_ts", "last_alert_ref", "last_alert_ts",
    ):
        value = payload.get(field)
        if value is not None:
            setattr(state, field, float(value))
    for field in (
        "last_activity_kind", "last_activity_text", "paused_reason",
        "pause_alerted_reason",
    ):
        value = payload.get(field)
        if value is not None:
            setattr(state, field, str(value))
    return state


def save_state(path: str, state: State) -> None:
    target = Path(path).expanduser()
    try:
        target.parent.mkdir(parents=True, exist_ok=True)
        temp = target.with_name(target.name + ".tmp")
        temp.write_text(
            json.dumps(asdict(state), indent=1, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
        temp.replace(target)
    except OSError as exc:
        log(f"state write failed ({target}): {exc}")


# ---------------------------------------------------------------------------
# Silence monitor
# ---------------------------------------------------------------------------


class SilenceMonitor:
    """Evaluate GT signal/intent silence and fire throttled alerts."""

    def __init__(
        self,
        cfg: Config,
        *,
        tailer: LogTailer | None = None,
        control: SimControl | None = None,
        now_fn: Callable[[], float] = time.time,
    ) -> None:
        self.cfg = cfg
        self.tailer = tailer or LogTailer(cfg.log_path)
        self.control = control or SimControl(
            cfg.control_host, cfg.control_port, cfg.control_token
        )
        self.now_fn = now_fn
        self.state = State()
        self._last_error_log = 0.0
        self._last_saved: str = ""

    # -- state -------------------------------------------------------------

    def _save(self) -> None:
        text = json.dumps(asdict(self.state), sort_keys=True)
        if text == self._last_saved:
            return
        save_state(self.cfg.state_path, self.state)
        self._last_saved = text

    def _log_error(self, message: str, now: float) -> None:
        if now - self._last_error_log >= 60.0:
            log(message)
            self._last_error_log = now

    def initialize(self, now: float | None = None, *, persist: bool = True) -> None:
        """Recover the current state from saved JSON + the GT log tail."""
        now = self.now_fn() if now is None else float(now)
        saved = load_state(self.cfg.state_path)
        scan = scan_events(self.tailer.read_latest_run())
        state = State()

        if scan.run_start_ts is not None:
            state.run_start_ts = scan.run_start_ts
            same_run = (
                saved.run_start_ts is not None
                and abs(saved.run_start_ts - scan.run_start_ts) < 0.001
            )
            state.last_activity_ts = scan.last_activity_ts
            state.last_activity_kind = scan.last_activity_kind
            state.last_activity_text = scan.last_activity_text
            if (
                same_run
                and saved.last_activity_ts is not None
                and (
                    state.last_activity_ts is None
                    or saved.last_activity_ts > state.last_activity_ts
                )
            ):
                state.last_activity_ts = saved.last_activity_ts
                state.last_activity_kind = saved.last_activity_kind
                state.last_activity_text = saved.last_activity_text
            state.paused_reason = scan.paused_reason
            if same_run:
                if saved.paused_reason == state.paused_reason:
                    state.pause_alerted_reason = saved.pause_alerted_reason
                if (
                    saved.last_alert_ref is not None
                    and saved.last_activity_ts == state.last_activity_ts
                ):
                    state.last_alert_ref = saved.last_alert_ref
                    state.last_alert_ts = saved.last_alert_ts
        elif saved.run_start_ts is not None and scan.last_activity_ts is None:
            state = saved
        else:
            state.run_start_ts = (
                scan.last_activity_ts
                if scan.last_activity_ts is not None
                else now
            )
            state.last_activity_ts = scan.last_activity_ts or state.run_start_ts
            state.last_activity_kind = scan.last_activity_kind or "start"
            state.last_activity_text = (
                scan.last_activity_text or "no GT log or saved state yet"
            )
            state.paused_reason = scan.paused_reason

        if state.run_start_ts is None:
            state.run_start_ts = now
        if state.last_activity_ts is None:
            state.last_activity_ts = state.run_start_ts
            state.last_activity_kind = state.last_activity_kind or "start"
        self.state = state
        self._last_saved = ""
        if persist:
            self._save()

    # -- message builders --------------------------------------------------

    def _stack_summary(self, stack: dict[str, Any], last_bar: dict[str, Any] | None,
                       now: float) -> str:
        parts: list[str] = []
        if "open_positions" in stack:
            parts.append(f"positions={stack['open_positions']}")
        equity = stack.get("paper_equity_usdt")
        if equity is not None:
            parts.append(f"paper_equity={float(equity):.2f} USD")
        if "gt_running" in stack:
            parts.append(f"gt_running={stack['gt_running']}")
        if "gt_snapshot_age_ms" in stack and stack["gt_snapshot_age_ms"] is not None:
            parts.append(f"snapshot_age={stack['gt_snapshot_age_ms']}ms")
        if "trading_halted" in stack:
            parts.append(f"trading_halted={stack['trading_halted']}")
        if last_bar and last_bar.get("close_time_ms"):
            age = max(0.0, now - last_bar["close_time_ms"] / 1000.0)
            bar_time = datetime.fromtimestamp(
                last_bar["close_time_ms"] / 1000.0
            ).strftime("%H:%M")
            parts.append(
                f"last_bar={bar_time} close={last_bar.get('close', 0.0):.2f} "
                f"({age:.0f}s old)"
            )
        return ", ".join(parts) if parts else "control socket unavailable"

    def _last_activity_line(self) -> str:
        ts = self.state.last_activity_ts
        kind = self.state.last_activity_kind or "activity"
        text = short_text(self.state.last_activity_text, 200)
        if kind == "start":
            return f"{format_local(ts)} runtime start (no signal/intent yet)"
        return f"{format_local(ts)} {kind} - {text}"

    def _silence_message(
        self, now: float, ref: float, last_bar: dict[str, Any] | None,
        stack: dict[str, Any],
    ) -> tuple[str, str]:
        minutes = max(0.0, (now - ref) / 60.0)
        title = (
            f"pulseTrader SIM: {minutes:.0f} min without signal/intent"
        )
        paused = self.state.paused_reason or "no"
        body = (
            "Sim account (GT team) has had no member signal or leader "
            f"intent for {minutes:.0f} min "
            f"(threshold {self.cfg.threshold_min:g} min).\n"
            f"Last activity: {self._last_activity_line()}\n"
            f"Market: XAUUSD open; {self._stack_summary(stack, last_bar, now)}\n"
            f"Team paused: {paused}\n"
            "The stack is alive; this is a signal-silence reminder, not a "
            "circuit breaker unless a TEAM PAUSED/KILL alert was sent."
        )
        return title, body

    def _pause_message(
        self, now: float, last_bar: dict[str, Any] | None,
        stack: dict[str, Any],
    ) -> tuple[str, str, int, str]:
        reason = self.state.paused_reason
        is_kill = reason.startswith("kill:")
        title = "pulseTrader SIM: TEAM KILL" if is_kill else (
            "pulseTrader SIM: TEAM PAUSED"
        )
        body = (
            f"GT team brake fired at {format_local(now)}: {reason}\n"
            f"Last activity: {self._last_activity_line()}\n"
            f"Stack: {self._stack_summary(stack, last_bar, now)}\n"
            "Entries are blocked until the brake clears (daily_loss resets at "
            "the next UTC day; max_drawdown/kill stay latched)."
        )
        return title, body, (5 if is_kill else 4), ("rotating_light")

    def _recovery_message(
        self, previous_alert_ts: float | None, last_bar: dict[str, Any] | None,
        stack: dict[str, Any], now: float,
    ) -> tuple[str, str]:
        gap = ""
        if previous_alert_ts is not None:
            gap = f" after {max(0.0, (now - previous_alert_ts) / 60.0):.0f} min"
        title = "pulseTrader SIM: signal/intent activity resumed"
        body = (
            f"Signal/intent activity is back{gap}.\n"
            f"Latest: {self._last_activity_line()}\n"
            f"Stack: {self._stack_summary(stack, last_bar, now)}"
        )
        return title, body

    # -- evaluation --------------------------------------------------------

    def poll_once(
        self,
        now: float | None = None,
        *,
        send: bool = True,
        persist: bool = True,
    ) -> dict[str, Any]:
        now = self.now_fn() if now is None else float(now)
        changed = False
        recovered_from_alert_ts: float | None = None

        # 1) Apply new log events.
        for line in self.tailer.poll():
            event = parse_event(line)
            if event is None:
                continue
            if event.kind == "start":
                self.state.run_start_ts = event.ts
                self.state.last_activity_ts = event.ts
                self.state.last_activity_kind = "start"
                self.state.last_activity_text = event.text
                self.state.paused_reason = ""
                self.state.pause_alerted_reason = ""
                self.state.last_alert_ref = None
                self.state.last_alert_ts = None
                changed = True
            elif event.kind in ("signal", "intent"):
                previous = self.state.last_activity_ts
                if previous is None or event.ts >= previous:
                    if previous is None or event.ts > previous:
                        if self.state.last_alert_ref is not None:
                            recovered_from_alert_ts = self.state.last_alert_ts
                        self.state.last_alert_ref = None
                        self.state.last_alert_ts = None
                    self.state.last_activity_ts = event.ts
                    self.state.last_activity_kind = event.kind
                    self.state.last_activity_text = event.text
                    changed = True
            elif event.kind in ("pause", "kill"):
                if self.state.paused_reason != event.reason:
                    self.state.paused_reason = event.reason
                    changed = True
            elif event.kind == "resume":
                if self.state.paused_reason:
                    self.state.paused_reason = ""
                    self.state.pause_alerted_reason = ""
                    changed = True

        # 2) Read market/runtime state (also used by notifications).
        last_bar, market_error = fetch_market_state(self.control)
        stack, stack_error = fetch_stack_state(self.control)
        if send and (market_error or stack_error):
            self._log_error(
                f"control read error: {market_error or stack_error}", now
            )

        # 3) TEAM PAUSED / KILL alerts (immediate, independent of silence).
        pause_alert_pending = bool(
            self.cfg.pause_alerts
            and self.state.paused_reason
            and self.state.pause_alerted_reason != self.state.paused_reason
        )
        if pause_alert_pending and send:
            title, body, priority, tags = self._pause_message(
                now, last_bar, stack
            )
            if notify(
                self.cfg, title, body, priority=priority, urgency="critical",
                tags=[tags],
            ):
                self.state.pause_alerted_reason = self.state.paused_reason
                pause_alert_pending = False
                changed = True

        # 4) Recovery notice (optional) when activity returns after an alert.
        if recovered_from_alert_ts is not None and send and self.cfg.recovery_alerts:
            title, body = self._recovery_message(
                recovered_from_alert_ts, last_bar, stack, now
            )
            notify(
                self.cfg, title, body, priority=3, urgency="normal",
                tags=["white_check_mark"],
            )

        # 5) Market-active gate and silence evaluation.
        scheduled_open = market_is_open(now)
        open_since = market_open_since(now) if scheduled_open else None
        bar_fresh: bool | None = None
        if last_bar and last_bar.get("close_time_ms"):
            bar_age = now - last_bar["close_time_ms"] / 1000.0
            bar_fresh = bar_age <= self.cfg.bar_fresh_sec
        # If the control socket is unavailable, trust the calendar alone so a
        # dead client still produces a silence reminder after N minutes.
        market_active = bool(
            scheduled_open and (bar_fresh is not False)
        )
        if scheduled_open and bar_fresh is False and send:
            self._log_error(
                "calendar says open but the newest 1m bar is stale; "
                "treating the market as inactive", now
            )

        ref: float | None = None
        silence_sec = 0.0
        if market_active:
            candidates = [
                value for value in (self.state.last_activity_ts, open_since)
                if value is not None
            ]
            ref = max(candidates) if candidates else now
            ref = min(ref, now)
            silence_sec = max(0.0, now - ref)
        else:
            # Re-arm on session close / break so reopening starts a fresh
            # silence window instead of immediately alerting.
            if self.state.last_alert_ref is not None:
                self.state.last_alert_ref = None
                self.state.last_alert_ts = None
                changed = True

        threshold_sec = self.cfg.threshold_min * 60.0
        silence_due = bool(
            market_active
            and ref is not None
            and silence_sec >= threshold_sec
            and not self.state.paused_reason
        )
        need_alert = False
        if silence_due and ref is not None:
            if (
                self.state.last_alert_ref is None
                or abs(self.state.last_alert_ref - ref) > 0.5
            ):
                need_alert = True
            elif (
                self.cfg.repeat_min > 0.0
                and self.state.last_alert_ts is not None
                and now - self.state.last_alert_ts >= self.cfg.repeat_min * 60.0
            ):
                need_alert = True

        alert_sent = False
        if need_alert and ref is not None and send:
            title, body = self._silence_message(now, ref, last_bar, stack)
            if notify(
                self.cfg, title, body, priority=4, urgency="normal",
                tags=["warning", "bell"],
            ):
                self.state.last_alert_ref = ref
                self.state.last_alert_ts = now
                changed = True
                alert_sent = True
                log(
                    f"silence alert sent: {silence_sec / 60.0:.1f} min "
                    f"since {format_local(self.state.last_activity_ts)}"
                )

        if changed and persist:
            self._save()

        return {
            "now": format_local(now),
            "threshold_min": self.cfg.threshold_min,
            "log_path": self.cfg.log_path,
            "market_scheduled_open": scheduled_open,
            "market_open_since": format_local(open_since),
            "bar_fresh": bar_fresh,
            "market_active": market_active,
            "run_start": format_local(self.state.run_start_ts),
            "last_activity": self._last_activity_line(),
            "silence_min": round(silence_sec / 60.0, 1),
            "would_alert": bool(silence_due and (need_alert or alert_sent)),
            "alert_sent": alert_sent,
            "paused_reason": self.state.paused_reason,
            "pause_alert_pending": pause_alert_pending,
            "last_bar": last_bar,
            "stack": stack,
            "control_errors": "; ".join(
                part for part in (market_error, stack_error) if part
            ),
        }


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def _apply_cli_overrides(cfg: Config, args: argparse.Namespace) -> None:
    if args.threshold_min is not None:
        cfg.threshold_min = float(args.threshold_min)
    if args.poll is not None:
        cfg.poll_sec = float(args.poll)
    if args.log_path:
        cfg.log_path = args.log_path
    if args.state_path:
        cfg.state_path = args.state_path
    if args.control_port is not None:
        cfg.control_port = int(args.control_port)
    if args.ntfy_env:
        cfg.ntfy_env_path = args.ntfy_env
    if args.desktop:
        cfg.desktop = True


def _test_notification(cfg: Config) -> int:
    base, _token, topic = ntfy_target(cfg)
    body = (
        "The SPC sim-stack silence watchdog is configured.\n"
        f"Threshold: {cfg.threshold_min:g} min without signal/intent\n"
        f"GT log: {cfg.log_path}\n"
        f"Sim control: {cfg.control_host}:{cfg.control_port}\n"
        f"ntfy: {base or '(not configured)'} topic={topic}\n"
        "Read-only: it never places, closes or modifies an order."
    )
    ok = notify(
        cfg, "pulseTrader SIM silence watchdog test", body, priority=3,
        urgency="normal", tags=["white_check_mark"],
    )
    return 0 if ok else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--test", action="store_true", help="send one test notification and exit"
    )
    parser.add_argument(
        "--status", "--dry-run", dest="status", action="store_true",
        help="evaluate once and print state without sending",
    )
    parser.add_argument(
        "--once", action="store_true",
        help="evaluate once and send alerts if due, then exit",
    )
    parser.add_argument(
        "--threshold-min", type=float, default=None,
        help=f"silence threshold in minutes (default {DEFAULT_THRESHOLD_MIN:g})",
    )
    parser.add_argument(
        "--poll", type=float, default=None,
        help=f"poll interval seconds (default {DEFAULT_POLL_SEC:g})",
    )
    parser.add_argument("--log", dest="log_path", default=None)
    parser.add_argument("--state", dest="state_path", default=None)
    parser.add_argument("--control-port", type=int, default=None)
    parser.add_argument("--ntfy-env", default=None)
    parser.add_argument("--desktop", action="store_true")
    args = parser.parse_args(argv)

    try:
        cfg = Config.from_env()
        _apply_cli_overrides(cfg, args)
        cfg.validate()
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if args.test:
        return _test_notification(cfg)

    base, _token, topic = ntfy_target(cfg)
    log(
        f"{APP_NAME} starting: threshold={cfg.threshold_min:g}min "
        f"poll={cfg.poll_sec:g}s log={cfg.log_path} "
        f"control={cfg.control_host}:{cfg.control_port} "
        f"ntfy={base or '(not configured)'} topic={topic} "
        f"desktop={int(cfg.desktop)}"
    )

    monitor = SilenceMonitor(cfg)
    monitor.initialize(persist=not args.status)

    if args.status:
        summary = monitor.poll_once(send=False, persist=False)
        print(json.dumps(summary, indent=1, ensure_ascii=False))
        return 0
    if args.once:
        summary = monitor.poll_once(send=True, persist=True)
        print(json.dumps(summary, indent=1, ensure_ascii=False))
        return 0

    stop_event = threading.Event()

    def _stop(signum: int, _frame: Any) -> None:
        log(f"signal {signum} received; stopping")
        stop_event.set()

    for signum in (signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, _stop)

    while not stop_event.is_set():
        try:
            summary = monitor.poll_once(send=True, persist=True)
            if summary["alert_sent"] or summary["pause_alert_pending"]:
                log(
                    f"state: silence={summary['silence_min']:.1f}min "
                    f"active={summary['market_active']} "
                    f"paused={summary['paused_reason'] or '-'}"
                )
        except Exception as exc:  # noqa: BLE001 - keep the watchdog alive
            log(f"poll failed: {exc}")
        stop_event.wait(cfg.poll_sec)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        sys.exit(0)
