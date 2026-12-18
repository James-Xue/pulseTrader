"""M3 — XAUUSD 15m trend-breakout member, version 2 (corrected breakout window).

Rules: ``docs/strategies/xauusd_15m_trend_v2.md`` (fix of v1). The v1 file
``app/strategies/xau_15m_trend.py`` is kept untouched for reproducibility and
A/B comparison (strategy versioning rule).

Why v2 exists: v1 computed its breakout window as ``bars[-breakout_bars:]``.
``_aggregate()`` appends the just-completed bucket to ``self._bars`` BEFORE
``_evaluate()`` runs, so the window included the current bar itself. A bar's
close can never exceed its own high (nor undercut its own low), which made
``close > prior_high`` and ``close < prior_low`` mathematically impossible and
kept the member at zero trades for its whole lifetime.

v2 differs from v1 in exactly one place: the breakout window contains the
PREVIOUS ``breakout_bars`` completed 15m bars and excludes the just-completed
bar. Aggregation, warm-up, indicators, entry gates, exits and parameters are
inherited unchanged from :class:`~app.strategies.xau_15m_trend.Xau15mTrend`.
``_evaluate`` is copied instead of delegating because v1 has no hook for the
window; v1 itself must not be edited.
"""

from __future__ import annotations

import math
from datetime import datetime, timezone
from types import SimpleNamespace
from typing import Any

from ..indicators import atr, ema_series
from ..team.member import MemberContext
from ..team.model import Intent
from .xau_15m_trend import MAX_BARS, Xau15mTrend


class Xau15mTrendV2(Xau15mTrend):
    """15m trend breakout with the breakout window excluding the current bar."""

    name = "xau_15m_trend_v2"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        # The window slice below needs at least one prior bar, and `_bars` is
        # a deque capped at MAX_BARS, so the prior window can hold at most
        # MAX_BARS - 1 bars. Reject a value that could never satisfy the
        # window check instead of silently trading never (the v1 failure mode).
        if not (0 < self.breakout_bars < MAX_BARS):
            raise ValueError(
                f"breakout_bars must be in [1, {MAX_BARS - 1}]"
            )

    # ------------------------------------------------------------------
    # Entry
    # ------------------------------------------------------------------

    def _evaluate(self, bar15: dict[str, float], ctx: MemberContext) -> Intent | None:
        """Evaluate one completed 15m bucket; v1 logic with the window fix.

        The caller is :meth:`Xau15mTrend.on_bar`, after ``_aggregate`` has
        appended ``bar15`` (the just-completed bucket) to ``self._bars``.
        Everything is identical to ``Xau15mTrend._evaluate`` except the
        breakout window slice: it takes the previous ``breakout_bars`` bars
        and excludes the current bar at ``bars[-1]``.
        """
        if len(self._bars) < self.warmup_bars:
            return None
        if ctx.positions:
            return None

        close = bar15["close"]
        if not math.isfinite(close):
            return None
        open_ms = int(bar15["open_time"])

        day = datetime.fromtimestamp(open_ms / 1000, tz=timezone.utc).date().isoformat()
        if day != self._day:
            self._day = day
            self._trades_today = 0
        if self._trades_today >= self.max_trades_per_day:
            return None
        if ctx.net_pnl_usdt <= -self.max_session_loss_usdt:
            return None

        bars = list(self._bars)
        # The buckets are dicts, while indicators.atr expects attribute access
        # (Kline-like objects). Convert at the boundary instead of teaching the
        # shared indicator about mappings.
        a = atr([SimpleNamespace(**b) for b in bars], self.atr_period)
        if a is None or not math.isfinite(a) or a <= 0.0:
            return None
        if a / close * 10_000.0 < self.min_atr_bp:
            return None

        closes = [b["close"] for b in bars]
        fast = ema_series(closes, self.ema_fast)
        slow = ema_series(closes, self.ema_slow)
        if not fast or not slow:
            return None
        ema_fast = fast[-1]
        ema_slow = slow[-1]

        # FIX (v1 bug): `_aggregate` has already appended the just-completed
        # bucket to `_bars`, so `bars[-1]` IS the current bar. The rule is
        # "break the PREVIOUS `breakout_bars` completed 15m bars", therefore
        # slice from `-breakout_bars - 1` to `-1` (exclusive of the current
        # bar). Including it made `close > prior_high` impossible because a
        # bar's close never exceeds its own high; the same holds for lows.
        window = bars[-self.breakout_bars - 1 : -1]
        if len(window) < self.breakout_bars:
            return None
        prior_high = max(b["high"] for b in window)
        prior_low = min(b["low"] for b in window)

        if ema_fast > ema_slow and close > prior_high:
            side, sl, tp = "buy", close - self.stop_atr * a, close + self.take_profit_atr * a
            reason = "breakout_long"
        elif ema_fast < ema_slow and close < prior_low:
            side, sl, tp = "sell", close + self.stop_atr * a, close - self.take_profit_atr * a
            reason = "breakout_short"
        else:
            return None

        if not (math.isfinite(sl) and math.isfinite(tp)) or sl <= 0.0 or tp <= 0.0:
            return None

        self._trades_today += 1
        self._signals += 1
        self._last_reason = reason
        self._plan = {
            "side": side,
            "entry": close,
            "sl": sl,
            "tp": tp,
            "atr": a,
        }
        ctx.log(
            "%s: %s entry=%.2f sl=%.2f tp=%.2f atr=%.2f fast=%.2f slow=%.2f",
            self.name,
            reason,
            close,
            sl,
            tp,
            a,
            ema_fast,
            ema_slow,
        )
        return Intent(
            symbol=self.symbol,
            side=side,
            quantity=self.lots,
            sl_price=sl,
            tp_price=tp,
            reason=reason,
        )

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        info = super().state()
        info["version"] = "v2"
        return info
