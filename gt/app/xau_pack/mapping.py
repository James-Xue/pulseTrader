"""Signal validation and the reverse/position mapping for the XAU pack.

The vendored pack emits ``gold.exec/1`` signals (see
``vendor/xau_strategy_pack_v1/docs/03_signal_protocol.md``).  This module is the
pure part of the executor: it validates a signal, applies the operator's
REVERSE transform, and keeps the *strategy view* of a position separate from
the *actual* (possibly reversed) position.

Why two views matter: the pack's position manager keeps running against the
side it believes it opened.  A reversed position must therefore be reported to
the pack in its original orientation, while the real order carries the
reflected stop/target.  Reflecting each level around the entry produces the
role swap the operator asked for — the strategy's stop-loss becomes our
take-profit and vice versa.
"""

from __future__ import annotations

import datetime as dt
import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

TZ = dt.timezone(dt.timedelta(hours=8))

ACTIONS = {"none", "open", "modify", "close"}
STANCES = {"long", "short"}


class SignalError(Exception):
    """A rejected signal with a protocol rejection code."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


def parse_iso(text: str) -> dt.datetime:
    value = dt.datetime.fromisoformat(str(text).replace("Z", "+00:00"))
    if value.tzinfo is None:
        value = value.replace(tzinfo=TZ)
    return value


def now_tz() -> dt.datetime:
    return dt.datetime.now(TZ)


def opposite(side: str) -> str:
    return "short" if side == "long" else "long"


def reflection(level: float, pivot: float) -> float:
    """Mirror one price level around a pivot."""
    return 2.0 * pivot - level


def _positive(value: Any, name: str) -> float:
    try:
        number = float(value)
    except (TypeError, ValueError) as exc:
        raise SignalError("INVALID", f"{name} must be a number") from exc
    if number <= 0.0:
        raise SignalError("INVALID", f"{name} must be > 0")
    return number


def _first_target(signal: dict[str, Any]) -> float:
    targets = signal.get("targets")
    if not isinstance(targets, list) or not targets:
        raise SignalError("INVALID", "targets must be a non-empty array")
    return _positive(targets[0], "targets[0]")


def validate_signal(signal: dict[str, Any],
                    now: dt.datetime | None = None) -> None:
    """Raise :class:`SignalError` when the signal cannot be executed."""
    if not isinstance(signal, dict):
        raise SignalError("INVALID", "signal must be a JSON object")
    if signal.get("schema") != "gold.exec/1":
        raise SignalError("INVALID", "schema must be gold.exec/1")
    if not str(signal.get("signal_id") or "").strip():
        raise SignalError("INVALID", "signal_id is required")
    strategy_id = str(signal.get("strategy_id") or "").strip()
    if not strategy_id:
        raise SignalError("INVALID", "strategy_id is required")
    action = str(signal.get("action") or "")
    if action not in ACTIONS:
        raise SignalError("INVALID", f"unknown action {action!r}")

    current = now or now_tz()
    try:
        valid_until = parse_iso(signal.get("valid_until") or "")
    except (TypeError, ValueError) as exc:
        raise SignalError("INVALID", "valid_until must be ISO-8601") from exc
    if current > valid_until:
        raise SignalError("STALE", "signal expired before execution")

    if action == "none":
        return

    if action == "open":
        stance = str(signal.get("stance") or "")
        if stance not in STANCES:
            raise SignalError("INVALID", "open requires stance long/short")
        trigger = signal.get("trigger") or {}
        if trigger.get("confirmed") is not True:
            raise SignalError("INVALID", "trigger.confirmed must be true")
        reference = _positive(signal.get("reference_price"), "reference_price")
        stop = _positive(signal.get("stop"), "stop")
        target = _first_target(signal)
        if stance == "long":
            if not (stop < reference < target):
                raise SignalError(
                    "INVALID",
                    "long geometry requires stop < reference < target")
        else:
            if not (target < reference < stop):
                raise SignalError(
                    "INVALID",
                    "short geometry requires target < reference < stop")
        sizing = signal.get("sizing") or {}
        _positive(sizing.get("lots"), "sizing.lots")
        leverage = signal.get("leverage")
        if leverage is not None and float(leverage) < 1.0:
            raise SignalError("INVALID", "leverage must be >= 1")
        return

    if action == "modify":
        stance = str(signal.get("stance") or "")
        if stance not in STANCES:
            raise SignalError("INVALID", "modify requires stance long/short")
        has_stop = signal.get("stop") is not None
        has_target = bool(signal.get("targets"))
        if not has_stop and not has_target:
            raise SignalError("INVALID", "modify requires stop or targets")
        return

    # close: position_id may be empty when the strategy has exactly one
    # position; the executor resolves it by strategy_id.


@dataclass
class PositionView:
    """One position: the pack's view and the actual PT order."""

    strategy_id: str
    position_id: str
    entry: float
    lots: float
    reversed: bool
    view_stance: str          # long/short the pack believes it opened
    view_stop: float
    view_target: float
    actual_side: str          # buy/sell actually sent
    actual_stop: float
    actual_target: float
    real_position_id: str = ""
    opened_ms: int = 0
    extra: dict[str, Any] = field(default_factory=dict)

    @staticmethod
    def actual_levels(entry: float, reversed_: bool, stance: str,
                      stop: float, target: float) -> tuple[str, float, float]:
        if not reversed_:
            return ("buy" if stance == "long" else "sell"), stop, target
        return (
            "sell" if stance == "long" else "buy",
            reflection(stop, entry),
            reflection(target, entry),
        )

    @classmethod
    def from_open(cls, strategy_id: str, position_id: str, entry: float,
                  lots: float, reversed_: bool, stance: str, stop: float,
                  target: float, opened_ms: int = 0) -> "PositionView":
        side, actual_stop, actual_target = cls.actual_levels(
            entry, reversed_, stance, stop, target)
        return cls(
            strategy_id=strategy_id,
            position_id=position_id,
            entry=entry,
            lots=lots,
            reversed=reversed_,
            view_stance=stance,
            view_stop=stop,
            view_target=target,
            actual_side=side,
            actual_stop=actual_stop,
            actual_target=actual_target,
            opened_ms=opened_ms,
        )

    def apply_view_levels(self, stop: float | None,
                          target: float | None) -> None:
        if stop is not None:
            self.view_stop = stop
        if target is not None:
            self.view_target = target
        self.actual_side, self.actual_stop, self.actual_target = \
            self.actual_levels(self.entry, self.reversed, self.view_stance,
                               self.view_stop, self.view_target)

    def floating_view_pnl(self, actual_pnl: float) -> float:
        """PnL the pack expects to see for its original side."""
        return -actual_pnl if self.reversed else actual_pnl

    def to_dict(self) -> dict[str, Any]:
        return {
            "strategy_id": self.strategy_id,
            "position_id": self.position_id,
            "entry": self.entry,
            "lots": self.lots,
            "reversed": self.reversed,
            "view_stance": self.view_stance,
            "view_stop": self.view_stop,
            "view_target": self.view_target,
            "actual_side": self.actual_side,
            "actual_stop": self.actual_stop,
            "actual_target": self.actual_target,
            "real_position_id": self.real_position_id,
            "opened_ms": self.opened_ms,
            "extra": self.extra,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> "PositionView":
        return cls(
            strategy_id=str(data["strategy_id"]),
            position_id=str(data["position_id"]),
            entry=float(data["entry"]),
            lots=float(data["lots"]),
            reversed=bool(data["reversed"]),
            view_stance=str(data["view_stance"]),
            view_stop=float(data["view_stop"]),
            view_target=float(data["view_target"]),
            actual_side=str(data["actual_side"]),
            actual_stop=float(data["actual_stop"]),
            actual_target=float(data["actual_target"]),
            real_position_id=str(data.get("real_position_id") or ""),
            opened_ms=int(data.get("opened_ms") or 0),
            extra=dict(data.get("extra") or {}),
        )

    def external_state_row(self, actual_pnl: float) -> dict[str, Any]:
        """The row the pack's manager reads (its own orientation)."""
        return {
            "position_id": self.position_id,
            "id": self.position_id,
            "strategy_id": self.strategy_id,
            "side": self.view_stance,
            "lots": self.lots,
            "entry_price": self.entry,
            "stop_loss": self.view_stop,
            "take_profit": self.view_target,
            "opened_at_ms": self.opened_ms,
            "llm_reversed": False,
            "floating_pnl_usd": self.floating_view_pnl(actual_pnl),
        }


def load_signal(path: Path) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))
