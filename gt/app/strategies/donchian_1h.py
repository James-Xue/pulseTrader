"""Reference BTC strategy: 1-hour Donchian breakout with an ATR stop.

Why this shape, and not 1-minute scalping: the measured cost/volatility floor
(2026-11-14, Gate 1m data) puts the median 1-minute move on BTC at ~2.2 bp
against a 10 bp round trip, so a 1-minute strategy starts every trade 4-5x
under water. The median 1-hour move is ~15 bp -- above the round trip, but not
comfortably. This strategy therefore:

1. only trades when the hour's typical range (ATR) clears the round-trip cost
   plus a margin (``fee_bp + edge_buffer_bp``), so dead hours are skipped;
2. only enters on a breakout of the prior ``lookback_hours`` range, which is
   the kind of move that can pay for the cost;
3. risks a fixed ATR multiple with a hard stop, checked on every closed
   1-minute bar rather than only at the hour;
4. records every exit reason so the ledger's net PnL can be read per reason.

It is a template, not a recommendation: the parameters are guesses, and the
strategy has no out-of-sample validation. Change the logic, keep the plumbing
(fee gate, stop, attribution, exit reasons).

Wire it up with::

    .venv/bin/python -m app.runner --strategy app.strategies.donchian_1h:Donchian1h --dry-run
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, TYPE_CHECKING

from .base import StrategyBase
from ..pt_control import Kline

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext

HOUR_MS = 3_600_000


@dataclass
class HourBar:
    """One aggregated 1-hour bar built from closed 1-minute bars."""

    open_time: int
    open: float
    high: float
    low: float
    close: float
    volume: float

    def update(self, bar: Kline) -> None:
        self.high = max(self.high, bar.high)
        self.low = min(self.low, bar.low)
        self.close = bar.close
        self.volume += bar.volume


class Donchian1h(StrategyBase):
    """Breakout of the prior N-hour range, ATR-sized stop, fee-gated entries."""

    name = "btc_donchian_1h"
    symbols = ["BTC_USDT"]
    market_type = "futures"
    quanto_multiplier = 0.0001

    # --- tunables ---------------------------------------------------------
    lookback_hours = 20
    atr_hours = 14
    stop_atr = 2.0
    max_hours_held = 48
    fee_bp = 10.0        # round trip at taker rates
    edge_buffer_bp = 5.0 # require the hourly range to clear cost by this much
    contracts = 1        # BTC_USDT USDT-M minimum is 1 contract (0.0001 BTC)

    def __init__(self) -> None:
        self._hour: HourBar | None = None
        self._hours: list[HourBar] = []
        # Position state. ``position_id`` is filled in by on_position once the
        # engine reports the fill; exits need the engine's id, not our guess.
        self._side: str | None = None
        self._entry: float | None = None
        self._stop: float | None = None
        self._position_id: str | None = None
        self._hours_held = 0
        self._stop_locked = False
        self.last_exit_reason: str | None = None

    # --- hooks ------------------------------------------------------------

    def on_start(self, ctx: RunContext) -> None:
        ctx.log(
            "%s: lookback=%dh atr=%dh stop=%.1fATR fee=%.0fbp buffer=%.0fbp "
            "contracts=%d",
            self.name,
            self.lookback_hours,
            self.atr_hours,
            self.stop_atr,
            self.fee_bp,
            self.edge_buffer_bp,
            self.contracts,
        )

    def on_bar(self, bar: Kline, ctx: RunContext) -> None:
        # 1. Aggregate the 1-minute bar into its UTC hour.
        bucket = bar.open_time - (bar.open_time % HOUR_MS)
        if self._hour is None:
            self._hour = HourBar(
                open_time=bucket,
                open=bar.open,
                high=bar.high,
                low=bar.low,
                close=bar.close,
                volume=bar.volume,
            )
        elif bucket == self._hour.open_time:
            self._hour.update(bar)
        else:
            # 2. A new hour started: the previous one is final.
            self._hours.append(self._hour)
            if len(self._hours) > 4 * (self.lookback_hours + self.atr_hours):
                self._hours = self._hours[-2 * (self.lookback_hours + self.atr_hours):]
            self._hour = HourBar(
                open_time=bucket,
                open=bar.open,
                high=bar.high,
                low=bar.low,
                close=bar.close,
                volume=bar.volume,
            )
            self._on_hour_close(ctx)

        # 3. Intrabar risk: the stop is checked on every closed 1-minute bar.
        self._check_stop(bar, ctx)

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        """Adopt the engine's fill price and position id once available."""
        if self._side is None:
            return
        position_id = str(position.get("position_id") or "")
        if position_id:
            self._position_id = position_id
        entry = float(position.get("entry_price") or 0.0)
        if not self._stop_locked and entry > 0.0:
            atr = self._atr()
            if atr is not None:
                direction = 1.0 if "buy" == self._side else -1.0
                self._entry = entry
                self._stop = entry - direction * atr * self.stop_atr
                self._stop_locked = True
                ctx.log(
                    "%s: fill adopted entry=%.2f stop=%.2f",
                    self.name,
                    entry,
                    self._stop,
                )

    def on_stop(self, ctx: RunContext) -> None:
        ctx.log("%s: last exit reason=%s", self.name, self.last_exit_reason)

    # --- decision ---------------------------------------------------------

    def _on_hour_close(self, ctx: RunContext) -> None:
        if self._side is not None:
            self._hours_held += 1
            if self._hours_held >= self.max_hours_held:
                self._exit(ctx, "time")
            return

        atr = self._atr()
        last = self._hours[-1] if self._hours else None
        if atr is None or last is None or len(self._hours) <= self.lookback_hours:
            return

        # Fee gate: the hour must move enough that a 10 bp round trip is a
        # minority of the typical range. This is what kills 1-minute trading.
        atr_bp = atr / last.close * 10_000.0
        if atr_bp < self.fee_bp + self.edge_buffer_bp:
            return

        window = self._hours[-self.lookback_hours - 1:-1]
        upper = max(h.high for h in window)
        lower = min(h.low for h in window)

        if last.close > upper:
            self._enter("buy", ctx, reason="breakout")
        elif last.close < lower:
            self._enter("sell", ctx, reason="breakout")

    def _enter(self, side: str, ctx: RunContext, *, reason: str) -> None:
        try:
            # order_type is required: the engine's OrderRequest defaults to a
            # GTC limit at price 0, which Gate rejects. See btc_pulse._enter.
            ctx.open_order(
                self.symbols[0], side, float(self.contracts), order_type="market"
            )
        except Exception as exc:  # noqa: BLE001 - never let a veto corrupt state
            ctx.log("%s: entry vetoed/failed: %s", self.name, exc)
            return
        self._side = side
        self._entry = None
        self._stop = None
        self._position_id = None
        self._hours_held = 0
        self._stop_locked = False
        ctx.log("%s: entering %s (%s)", self.name, side, reason)

    def _check_stop(self, bar: Kline, ctx: RunContext) -> None:
        if self._side is None or self._stop is None:
            return
        if "buy" == self._side and bar.low <= self._stop:
            self._exit(ctx, "stop")
        elif "sell" == self._side and bar.high >= self._stop:
            self._exit(ctx, "stop")

    def _exit(self, ctx: RunContext, reason: str) -> None:
        position_id = self._position_id or self._find_position_id(ctx)
        if position_id is None:
            # The fill has not surfaced yet; retry on the next poll or bar.
            return
        try:
            ctx.close_position(position_id)
        except Exception as exc:  # noqa: BLE001
            ctx.log("%s: close failed: %s", self.name, exc)
            return
        ctx.log("%s: exit (%s)", self.name, reason)
        self.last_exit_reason = reason
        self._side = None
        self._entry = None
        self._stop = None
        self._position_id = None
        self._hours_held = 0
        self._stop_locked = False

    def _find_position_id(self, ctx: RunContext) -> str | None:
        prefix = f"{self.name}:"
        for position in ctx.positions():
            if str(position.get("strategy_id") or "").startswith(prefix):
                return str(position.get("position_id") or "") or None
        return None

    def _atr(self) -> float | None:
        if len(self._hours) <= self.atr_hours:
            return None
        window = self._hours[-self.atr_hours - 1:]
        ranges: list[float] = []
        for previous, current in zip(window, window[1:]):
            true_range = max(
                current.high - current.low,
                abs(current.high - previous.close),
                abs(current.low - previous.close),
            )
            ranges.append(true_range)
        if not ranges:
            return None
        return sum(ranges) / len(ranges)
