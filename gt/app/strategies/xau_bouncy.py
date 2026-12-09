"""Bouncy (弹跳) — XAUUSD 1m EMA/MACD/RSI range-mean-reversion team member.

Rules: ``docs/strategies/xau_bouncy.md``. Works on closed 1m bars directly.
"""

from __future__ import annotations

from typing import Any

from ..team.member import MemberContext
from .ema_macd_rsi import EmaMacdRsiMember, Snapshot


class XauBouncy(EmaMacdRsiMember):
    """Range member: fade the prior low/high edge with RSI + MACD turning."""

    name = "xau_bouncy_1m"
    symbol = "XAUUSD"
    market_type = "cfd"
    priority = 20
    bar_ms = 60_000
    trail_lookback = 5

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.range_sep_frac = float(self.params.get("range_sep_frac", 0.25))
        self.range_max_usd = float(self.params.get("range_max_usd", 30.0))
        self.edge_frac = float(self.params.get("edge_frac", 0.15))
        self.rsi_oversold = float(self.params.get("rsi_oversold", 35.0))
        self.rsi_overbought = float(self.params.get("rsi_overbought", 65.0))

    def _entry_plan(
        self, snapshot: Snapshot, ctx: MemberContext
    ) -> dict[str, Any] | None:
        width = snapshot.range_width
        if width <= 0.0 or width > self.range_max_usd:
            return None
        if abs(snapshot.ema_fast - snapshot.ema_slow) > self.range_sep_frac * width:
            return None

        edge = self.edge_frac * width
        long_ok = (
            snapshot.prior_low <= snapshot.close <= snapshot.prior_low + edge
            and snapshot.rsi_value <= self.rsi_oversold
            and snapshot.macd_hist < 0.0
            and snapshot.macd_hist > snapshot.macd_hist_prev
        )
        short_ok = (
            snapshot.prior_high - edge <= snapshot.close <= snapshot.prior_high
            and snapshot.rsi_value >= self.rsi_overbought
            and snapshot.macd_hist > 0.0
            and snapshot.macd_hist < snapshot.macd_hist_prev
        )

        if long_ok:
            return {
                "side": "buy",
                "structural_sl": snapshot.prior_low - self.sl_buffer,
                "tp_price": snapshot.prior_high,
                "reason": "bouncy_range_long",
            }
        if short_ok:
            return {
                "side": "sell",
                "structural_sl": snapshot.prior_high + self.sl_buffer,
                "tp_price": snapshot.prior_low,
                "reason": "bouncy_range_short",
            }
        return None
