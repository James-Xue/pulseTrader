"""Sunny (朝阳) — XAUUSD 5m EMA/MACD/RSI trend-breakout team member.

Rules: ``docs/strategies/xau_sunny.md``. Signal timeframe is 5m, aggregated
from the engine's closed 1m bars; position management runs on every 1m tick.
"""

from __future__ import annotations

from typing import Any

from ..indicators import range_high, range_low
from ..team.member import MemberContext
from .ema_macd_rsi import EmaMacdRsiMember, Snapshot


class XauSunny(EmaMacdRsiMember):
    """Trend member: EMA separation + MACD/RSI + prior-high/low breakout."""

    name = "xau_sunny_5m_1m"
    symbol = "XAUUSD"
    market_type = "cfd"
    priority = 10
    bar_ms = 300_000
    trail_lookback = 10

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.trend_sep_frac = float(self.params.get("trend_sep_frac", 0.25))
        self.tp_r = float(self.params.get("tp_r", 2.0))

    def _entry_plan(
        self, snapshot: Snapshot, ctx: MemberContext
    ) -> dict[str, Any] | None:
        if snapshot.range_width <= 0.0:
            return None
        separation = abs(snapshot.ema_fast - snapshot.ema_slow)
        if separation <= self.trend_sep_frac * snapshot.range_width:
            return None
        if len(snapshot.bars) < 2:
            return None
        previous_close = float(snapshot.bars[-2].close)

        # Freshness reference. `snapshot.prior_high/low` include the PREVIOUS
        # bar, so comparing the previous close against them is vacuously true
        # (a bar's close never exceeds its own window's high). Use the window
        # BEFORE the previous bar instead: the breakout must be new on the
        # current bar (2026-11-27 audit finding ④).
        reference = snapshot.bars[:-2]
        fresh_high = range_high(reference, self.lookback)
        fresh_low = range_low(reference, self.lookback)
        if fresh_high is None or fresh_low is None:
            return None

        long_ok = (
            snapshot.ema_fast > snapshot.ema_slow
            and snapshot.macd_hist > 0.0
            and snapshot.macd_hist > snapshot.macd_hist_prev
            and 50.0 <= snapshot.rsi_value <= 70.0
            and snapshot.close > snapshot.prior_high
            and previous_close <= fresh_high
        )
        short_ok = (
            snapshot.ema_fast < snapshot.ema_slow
            and snapshot.macd_hist < 0.0
            and snapshot.macd_hist < snapshot.macd_hist_prev
            and 30.0 <= snapshot.rsi_value <= 50.0
            and snapshot.close < snapshot.prior_low
            and previous_close >= fresh_low
        )

        if long_ok:
            return {
                "side": "buy",
                "structural_sl": snapshot.prior_low - self.sl_buffer,
                "reason": "sunny_breakout_long",
            }
        if short_ok:
            return {
                "side": "sell",
                "structural_sl": snapshot.prior_high + self.sl_buffer,
                "reason": "sunny_breakout_short",
            }
        return None

    def _exit_on_reversal(self, side: str, snapshot: Snapshot) -> bool:
        if side == "buy":
            return snapshot.ema_fast < snapshot.ema_slow or snapshot.macd_hist < 0.0
        return snapshot.ema_fast > snapshot.ema_slow or snapshot.macd_hist > 0.0
