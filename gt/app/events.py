"""Operator-approved event blackout windows (P1 deterministic layer).

The LLM may PROPOSE a calendar (FOMC/CPI/NFP/geopolitics), but only a file a
human approved is read here. The team leader rejects NEW entries while a
window is active; existing positions and their exits are untouched.

Design rules (docs/llm-strategy-integration.md):

1. Fail-open on a missing/invalid file. The calendar is an optimisation, not
   a safety interlock; a bad path must not stop trading.
2. UTC only. Timestamps are ISO-8601 with a trailing ``Z``; the parser rejects
   anything else rather than guessing a timezone.
3. Windows are pre-expanded by the compiler (e.g. T-30m..T+15m). This module
   does no event-scheduling maths.
4. Reload is mtime-driven and throttled: the leader may call ``active()`` on
   every intent without paying a file read each time.
"""

from __future__ import annotations

import json
import logging
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

log = logging.getLogger("gt.events")

SCHEMA = "gt.events/1"
DEFAULT_REFRESH_MS = 60_000


@dataclass(frozen=True)
class EventWindow:
    name: str
    start_ms: int
    end_ms: int
    severity: str = "medium"


def parse_utc_ms(text: Any) -> int | None:
    """Parse ``YYYY-MM-DDTHH:MM:SSZ`` as UTC milliseconds.

    Returns None for anything else; a timezone-less timestamp is deliberately
    rejected instead of being interpreted in the local zone.
    """
    if not isinstance(text, str) or not text.endswith("Z"):
        return None
    try:
        moment = datetime.strptime(text, "%Y-%m-%dT%H:%M:%SZ")
    except ValueError:
        return None
    return int(moment.replace(tzinfo=timezone.utc).timestamp() * 1000)


def windows_from_payload(payload: Any) -> list[EventWindow]:
    """Validate one parsed ``gt.events/1`` payload.

    Invalid rows are skipped individually; a malformed top level yields an
    empty list (fail-open).
    """
    if not isinstance(payload, dict):
        return []
    raw_windows = payload.get("windows")
    if not isinstance(raw_windows, list):
        return []

    windows: list[EventWindow] = []
    for raw in raw_windows:
        if not isinstance(raw, dict):
            continue
        start = parse_utc_ms(raw.get("start_utc"))
        end = parse_utc_ms(raw.get("end_utc"))
        name = str(raw.get("name") or "").strip()
        severity = str(raw.get("severity") or "medium").lower()
        if not name or start is None or end is None or start >= end:
            log.warning("event window skipped (invalid): %s", raw)
            continue
        if severity not in ("high", "medium", "low"):
            severity = "medium"
        windows.append(EventWindow(name, start, end, severity))
    return windows


def load_windows(path: str | Path) -> list[EventWindow]:
    """Read and validate an approved calendar file. Missing/invalid => []."""
    file_path = Path(path)
    try:
        payload = json.loads(file_path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return []
    except (OSError, json.JSONDecodeError) as exc:
        log.warning("event calendar unreadable (%s): %s", file_path, exc)
        return []
    return windows_from_payload(payload)


def active_window(windows: list[EventWindow], now_ms: int) -> EventWindow | None:
    """Return the first window containing ``now_ms`` (start inclusive)."""
    for window in windows:
        if window.start_ms <= now_ms < window.end_ms:
            return window
    return None


class EventCalendar:
    """mtime-throttled view of one approved calendar file."""

    def __init__(self, path: str | Path,
                 refresh_ms: int = DEFAULT_REFRESH_MS) -> None:
        self.path = Path(path)
        self.refresh_ms = max(0, int(refresh_ms))
        self._windows: list[EventWindow] = []
        self._loaded_ms = 0
        self._mtime_ns: int | None = None

    def _reload(self, now_ms: int) -> None:
        try:
            mtime_ns = self.path.stat().st_mtime_ns
        except OSError:
            mtime_ns = None
        # Reload when the throttle elapsed or the file changed on disk.
        if (now_ms - self._loaded_ms < self.refresh_ms
                and mtime_ns == self._mtime_ns):
            return
        self._windows = load_windows(self.path) if mtime_ns is not None else []
        self._mtime_ns = mtime_ns
        self._loaded_ms = now_ms
        if self._windows:
            log.info("event calendar loaded: %d window(s) from %s",
                     len(self._windows), self.path)

    def active(self, now_ms: int) -> EventWindow | None:
        self._reload(now_ms)
        return active_window(self._windows, now_ms)
