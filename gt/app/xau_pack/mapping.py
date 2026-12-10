"""Signal validation and the reverse/position mapping for the XAU pack.

The vendored pack emits ``gold.exec/1`` signals (see
``vendor/xau_strategy_pack_v1/docs/03_signal_protocol.md``).  This module is the
pure part of the executor: it validates a signal and keeps the *strategy view*
of a position separate from the optional *real-account mirror*.

The simulated position always follows the strategy unchanged — same side, same
stop, same target.  The operator's ``reverse`` switch only turns the real
mirror around: the real order opens the opposite side and its stop/target are
reflected around the entry, which swaps the roles the operator asked for (the
strategy's stop-loss becomes the real position's take-profit and vice versa).

Why two views still matter: the pack's position manager keeps running against
the simulated position, so it must be reported in its original orientation
(``external_state.json``).  The real mirror is bookkeeping the pack never
sees.  ``sim_reversed`` is a legacy flag: state written before the switch
split reversed the simulated position itself, and those records must keep
being managed the way they were opened until they close.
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
    """One position: the strategy/simulated view and the real mirror.

    The simulated position carries the pack's own side, stop and target, so
    the pack's position manager keeps working unchanged.  The real mirror is
    the only place the operator switches act: ``real_reversed`` records
    whether it was opened on the opposite side (levels reflected around the
    entry) and is latched at open time, so flipping the switch later cannot
    silently re-orient a live position.

    ``sim_reversed`` is the legacy pre-switch-split flag: state written by the
    old executor has the simulated position itself reversed.  Those records
    keep the old mapping until they close; new positions always carry false.
    """

    strategy_id: str
    position_id: str
    entry: float
    lots: float
    view_stance: str          # long/short the pack believes it opened
    view_stop: float
    view_target: float
    sim_reversed: bool = False   # legacy: the simulated position was mirrored
    real_reversed: bool = False  # the real mirror was opened opposite
    real_position_id: str = ""
    opened_ms: int = 0
    extra: dict[str, Any] = field(default_factory=dict)

    @staticmethod
    def mirror_levels(entry: float, reversed_: bool, stance: str,
                      stop: float, target: float) -> tuple[str, float, float]:
        """Side/stop/target for one orientation around the entry.

        Reversing reflects both levels around the entry and flips the side:
        the strategy's stop-loss becomes the actual take-profit and the
        strategy's target becomes the actual stop-loss.
        """
        if not reversed_:
            return ("buy" if stance == "long" else "sell"), stop, target
        return (
            "sell" if stance == "long" else "buy",
            reflection(stop, entry),
            reflection(target, entry),
        )

    @classmethod
    def from_open(cls, strategy_id: str, position_id: str, entry: float,
                  lots: float, *, stance: str, stop: float, target: float,
                  real_reversed: bool = False,
                  opened_ms: int = 0) -> "PositionView":
        return cls(
            strategy_id=strategy_id,
            position_id=position_id,
            entry=entry,
            lots=lots,
            view_stance=stance,
            view_stop=stop,
            view_target=target,
            real_reversed=real_reversed,
            opened_ms=opened_ms,
        )

    def sim_levels(self) -> tuple[str, float, float]:
        """Side/stop/target the simulated position carries."""
        return self.mirror_levels(self.entry, self.sim_reversed,
                                  self.view_stance, self.view_stop,
                                  self.view_target)

    def real_levels(self) -> tuple[str, float, float]:
        """Side/stop/target the real mirror carries (no id = none)."""
        return self.mirror_levels(self.entry, self.real_reversed,
                                  self.view_stance, self.view_stop,
                                  self.view_target)

    def apply_view_levels(self, stop: float | None,
                          target: float | None) -> None:
        """Adopt the pack's new levels; sim/real levels derive from them."""
        if stop is not None:
            self.view_stop = stop
        if target is not None:
            self.view_target = target

    def floating_view_pnl(self, actual_pnl: float) -> float:
        """PnL the pack expects to see for its original side."""
        return -actual_pnl if self.sim_reversed else actual_pnl

    def to_dict(self) -> dict[str, Any]:
        return {
            "strategy_id": self.strategy_id,
            "position_id": self.position_id,
            "entry": self.entry,
            "lots": self.lots,
            "sim_reversed": self.sim_reversed,
            "view_stance": self.view_stance,
            "view_stop": self.view_stop,
            "view_target": self.view_target,
            "real_reversed": self.real_reversed,
            "real_position_id": self.real_position_id,
            "opened_ms": self.opened_ms,
            "extra": self.extra,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> "PositionView":
        # Pre-2026-12-10 state has no sim_reversed/real_reversed pair; its
        # single `reversed` flag described both the simulated position and
        # the real mirror (the old executor mirrored the same side), so both
        # new flags inherit it.
        legacy_reversed = bool(data.get("reversed", False))
        return cls(
            strategy_id=str(data["strategy_id"]),
            position_id=str(data["position_id"]),
            entry=float(data["entry"]),
            lots=float(data["lots"]),
            view_stance=str(data["view_stance"]),
            view_stop=float(data["view_stop"]),
            view_target=float(data["view_target"]),
            sim_reversed=bool(data.get("sim_reversed", legacy_reversed)),
            real_reversed=bool(data.get("real_reversed", legacy_reversed)),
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
