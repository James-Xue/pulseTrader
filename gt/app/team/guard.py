"""Leader-level dynamic stop guard — M2 (UeHao's 8/2/5U roster entry).

This module owns the whole "position management" rule set as a pure,
transport-free decision function:

* the leader feeds it marks and 1m SuperTrend readings;
* it returns :class:`GuardAction` objects (tighten a stop or close);
* the leader performs the actual ``modify_sl_tp`` / ``close_position`` calls.

Keeping the math out of the leader is what makes the 8/2/5U rules testable
without a socket, a clock, or a running engine.

Rules, per position and mirrored for long/short:

1. hard stop     — unrealized PnL <= -hard_stop_usd -> close.
2. peak drawdown — once the position's best PnL reached >= 0, a retrace of
                   peak_drawdown_usd from that best PnL -> close.
3. breakeven     — once the best PnL reached breakeven_trigger_usd, move the
                   stop to the entry price (both sides).
4. SuperTrend    — trail the stop at the 1m SuperTrend line minus a buffer for
                   a long (plus a buffer for a short), but only while the
                   position side agrees with the trend direction.
5. Tighten only  — a modify is emitted only when the new stop is strictly
                   better than the one the engine reports AND does not cross
                   the mark. A wider stop is never sent.

At most one action is returned per position per call; the two close rules win
over any tighten. Per-position peak state is dropped as soon as the position
is no longer in the snapshot handed to :meth:`TeamPositionGuard.evaluate`.

The guard never talks to the engine. The leader owns every side effect.
"""

from __future__ import annotations

from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any

from ..indicators import SuperTrend
from .model import GuardConfig

#: Two prices closer than this are the same level. Gold quotes carry two
#: decimals, so the epsilon only absorbs float noise from the PnL arithmetic.
_PRICE_EPS = 1e-9


@dataclass(frozen=True)
class GuardAction:
    """One instruction for the leader: tighten a stop or close a position.

    Attributes:
        kind        — ``"modify"`` (sl_price is set) or ``"close"``.
        position_id — engine position id the action applies to.
        sl_price    — new exchange-native stop for a modify; None for a close.
        reason      — stable tag for logs/tests (``guard_hard_stop``, ...).
    """

    kind: str
    position_id: str
    sl_price: float | None = None
    reason: str = ""


class TeamPositionGuard:
    """Deterministic 8/2/5U position manager for team-attributed positions.

    Thread-safety: not thread-safe. It is called from the runner's single
    strategy thread, like every other strategy hook.
    """

    def __init__(
        self,
        guard_config: GuardConfig,
        contract_volume: Mapping[str, float],
        supertrend: SuperTrend | None = None,
    ) -> None:
        self.config = guard_config
        self._contract_volume = dict(contract_volume)
        # Optional shared indicator instance. Decisions use the readings
        # pushed through update_supertrend (the leader owns the bar history);
        # the reference is kept so the owner can inspect or reuse it.
        self.supertrend = supertrend

        #: Latest mark per symbol, fed from closed bars.
        self._marks: dict[str, float] = {}
        #: Latest (bullish, line value) per symbol.
        self._supertrend: dict[str, tuple[bool, float]] = {}
        #: Best PnL seen per position id.
        self._peak_pnl: dict[str, float] = {}
        #: Stop level already requested but not yet visible in the snapshot.
        self._pending_sl: dict[str, float] = {}
        #: Positions with a close in flight; suppresses duplicate closes until
        #: the position disappears (or the leader re-arms it after a failure).
        self._closing: set[str] = set()
        self._last_eval_ms = 0

    # ------------------------------------------------------------------
    # Inputs
    # ------------------------------------------------------------------

    def update_mark(self, symbol: str, price: float) -> None:
        """Remember the latest mark for ``symbol``.

        A non-positive price is ignored: a malformed bar must not erase a
        usable mark, because the next evaluation would then fall back to the
        engine's (possibly staler) position mark.
        """
        value = float(price)
        if value > 0.0:
            self._marks[symbol] = value

    def update_supertrend(self, symbol: str, bullish: bool, value: float) -> None:
        """Publish the latest 1m SuperTrend reading for ``symbol``."""
        line = float(value)
        if line <= 0.0:
            return
        self._supertrend[symbol] = (bool(bullish), line)

    def note_action_failed(self, position_id: str) -> None:
        """Re-arm a position after the leader's engine call failed.

        Without this, a failed modify or close would be suppressed until the
        position disappears — exactly the wrong behaviour for a stop.
        """
        self._pending_sl.pop(position_id, None)
        self._closing.discard(position_id)

    # ------------------------------------------------------------------
    # Decision
    # ------------------------------------------------------------------

    def evaluate(
        self, positions: list[dict[str, Any]], now_ms: int
    ) -> list[GuardAction]:
        """Return at most one action per open position.

        ``positions`` is the team's current position snapshot (the leader
        filters attribution before calling). Only ids present in this list
        keep their peak/pending state, so a closed position is forgotten
        here. Positions missing an id, side, entry, quantity or usable mark
        are skipped: the guard acts only on data it can price exactly.
        """
        self._last_eval_ms = int(now_ms)

        live = {
            str(position.get("position_id") or "")
            for position in positions
            if str(position.get("position_id") or "")
        }
        self._prune(live)

        actions: list[GuardAction] = []
        for position in positions:
            action = self._evaluate_position(position)
            if action is not None:
                actions.append(action)
        return actions

    def _prune(self, live: set[str]) -> None:
        """Drop bookkeeping for positions the snapshot no longer contains."""
        for state in (self._peak_pnl, self._pending_sl):
            for position_id in [pid for pid in state if pid not in live]:
                del state[position_id]
        self._closing.intersection_update(live)

    def _evaluate_position(
        self, position: dict[str, Any]
    ) -> GuardAction | None:
        position_id = str(position.get("position_id") or "")
        if not position_id:
            return None
        if position_id in self._closing:
            # A close is already in flight. Emitting anything else would race
            # it; the position disappearing from the snapshot is the only
            # confirmation this guard trusts.
            return None

        side = str(position.get("side") or "")
        if side not in ("buy", "sell"):
            return None
        is_long = side == "buy"

        entry = _number(position.get("entry_price"))
        quantity = _number(position.get("quantity"))
        if entry <= 0.0 or quantity <= 0.0:
            return None

        mark = self._mark_of(position)
        if mark <= 0.0:
            return None

        symbol = str(position.get("symbol") or "")
        quanto = self._contract_volume.get(symbol, 1.0)
        if quanto <= 0.0:
            quanto = 1.0
        pnl = (
            (mark - entry) * quantity * quanto
            if is_long
            else (entry - mark) * quantity * quanto
        )

        # Peak tracking starts at the first PnL this guard sees for the
        # position. Seeding it with the current PnL (not zero) keeps an entry
        # that is already underwater from manufacturing a "peak" and tripping
        # the drawdown rule on the very first evaluation.
        peak = max(self._peak_pnl.get(position_id, pnl), pnl)
        self._peak_pnl[position_id] = peak

        # 1) Hard stop wins over every other rule.
        if pnl <= -self.config.hard_stop_usd:
            self._closing.add(position_id)
            return GuardAction("close", position_id, reason="guard_hard_stop")

        # 2) Give back too much of a peak that was at least flat.
        if peak >= 0.0 and peak - pnl >= self.config.peak_drawdown_usd:
            self._closing.add(position_id)
            return GuardAction(
                "close", position_id, reason="guard_peak_drawdown"
            )

        # 3-5) Tighten candidates and the tighten-only invariant.
        return self._tighten(position, position_id, is_long, entry, mark, peak)

    def _mark_of(self, position: dict[str, Any]) -> float:
        """Best available mark: the bar-fed price, else the engine's own.

        The fallback keeps an ``on_timer`` tick between bars useful without
        introducing any I/O — the position snapshot is a pure input too.
        """
        symbol = str(position.get("symbol") or "")
        mark = self._marks.get(symbol)
        if mark is not None and mark > 0.0:
            return mark
        return _number(
            position.get("current_price") or position.get("mark_price")
        )

    def _tighten(
        self,
        position: dict[str, Any],
        position_id: str,
        is_long: bool,
        entry: float,
        mark: float,
        peak: float,
    ) -> GuardAction | None:
        desired: float | None = None
        reason = ""

        # 3) Breakeven: once the best PnL reached the trigger, the entry price
        #    becomes the floor for both sides.
        if peak >= self.config.breakeven_trigger_usd:
            desired = entry
            reason = "guard_breakeven"

        # 4) SuperTrend trail, but only when the trend agrees with the
        #    position. The buffer sits between the line and the stop.
        symbol = str(position.get("symbol") or "")
        reading = self._supertrend.get(symbol)
        if reading is not None:
            bullish, line = reading
            if is_long == bullish:
                candidate = (
                    line - self.config.supertrend_buffer_usd
                    if is_long
                    else line + self.config.supertrend_buffer_usd
                )
                if (
                    desired is None
                    or (is_long and candidate > desired)
                    or (not is_long and candidate < desired)
                ):
                    desired = candidate
                    reason = "guard_supertrend"

        if desired is None:
            return None

        current_sl = _number(position.get("sl_price"))
        if current_sl <= 0.0:
            # No exchange-native stop to tighten. The engine's protective exit
            # stays the floor; this guard never CREATES a stop on its own,
            # because an external CFD position must keep its engine-approved
            # one until the exchange confirms the new value.
            return None

        # A request already sent must not be repeated while the snapshot still
        # shows the old stop; the engine poll (5 s) is the only confirmation.
        pending = self._pending_sl.get(position_id)
        if pending is not None:
            applied = (
                current_sl >= pending - _PRICE_EPS
                if is_long
                else current_sl <= pending + _PRICE_EPS
            )
            if applied:
                self._pending_sl.pop(position_id, None)
            elif abs(desired - pending) <= _PRICE_EPS:
                return None

        # 5) Tighten-only invariant: strictly better than the current stop,
        #    and never on or beyond the mark (that would pre-trigger a stop).
        if is_long:
            if not (
                desired > current_sl + _PRICE_EPS
                and desired < mark - _PRICE_EPS
            ):
                return None
        else:
            if not (
                desired < current_sl - _PRICE_EPS
                and desired > mark + _PRICE_EPS
            ):
                return None

        self._pending_sl[position_id] = desired
        return GuardAction(
            "modify", position_id, sl_price=desired, reason=reason
        )


def _number(value: Any) -> float:
    """Coerce a JSON-ish value to float, 0.0 on anything unusable."""
    try:
        return float(value or 0.0)
    except (TypeError, ValueError):
        return 0.0
