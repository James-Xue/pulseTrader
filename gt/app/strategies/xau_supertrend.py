"""M1 — XAUUSD SuperTrend flip member (team trader).

Rules: ``docs/strategies/xau_supertrend.md``.
Parameters mirror the UeHao simulated-venue adapter, verified against its
source on 2026-11-25:

    SuperTrend(ATR period 10, multiplier 3.0) on 1m bars
    entry on the 1m direction flip, TP/SL fixed +-5.0 USD, 60 s cooldown,
    0.01 lots, one position at a time.

Deliberate difference from UeHao: the flip is evaluated on CLOSED 1-minute
bars pushed by the engine, not on K-lines synthesised from a 1-second price
poll. ATR and the SuperTrend bands are therefore properties of the market, not
of the polling rate, and the indicator cannot flip back and forth inside one
bar.

This class does not place orders and does not know about budgets; it returns
an :class:`~app.team.model.Intent` and the team leader decides.
"""

from __future__ import annotations

from collections import deque
from typing import Any

from ..indicators import SuperTrend
from ..team.member import MemberContext, MemberTrader
from ..team.model import Intent

MAX_BARS = 500


class XauSuperTrend(MemberTrader):
    """1m SuperTrend flip, fixed-point TP/SL."""

    name = "xau_supertrend_1m"
    symbol = "XAUUSD"
    market_type = "cfd"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.period = int(self.params.get("supertrend_period", 10))
        self.multiplier = float(self.params.get("supertrend_multiplier", 3.0))
        self.tp_points = float(self.params.get("tp_points", 5.0))
        self.sl_points = float(self.params.get("sl_points", 5.0))
        self.cooldown_ms = int(float(self.params.get("cooldown_sec", 60)) * 1000)
        self.quantity = float(self.params.get("quantity_lots", 0.01))

        self._st = SuperTrend(self.period, self.multiplier)
        self._bars: deque[Any] = deque(maxlen=MAX_BARS)
        self._last_signal_ms: int | None = None
        self._last_bar_ms: int | None = None
        self._last_trend: str = "warmup"
        self._signals = 0
        self._last_reason = ""

    # ------------------------------------------------------------------
    # Hooks
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Replay history through the indicator without emitting signals."""
        for bar in bars:
            if getattr(bar, "closed", False) is not True:
                continue
            if self._last_bar_ms is not None and int(bar.open_time) <= self._last_bar_ms:
                continue
            self._bars.append(bar)
            trend = self._st.update(self._bars)
            if trend is not None:
                self._last_trend = "bull" if trend.bullish else "bear"
            self._last_bar_ms = int(bar.open_time)
        # Warm-up must not consume the live cooldown window.
        self._last_signal_ms = None

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None
        self._last_bar_ms = int(bar.open_time)

        self._bars.append(bar)
        trend = self._st.update(self._bars)
        if trend is None:
            self._last_trend = "warmup"
            return None

        self._last_trend = "bull" if trend.bullish else "bear"
        if not trend.flipped:
            return None
        # One position per member: do not emit an intent (and do not burn the
        # cooldown / signal counter) while a position is already open. The
        # indicator state above still updates every bar.
        if ctx.positions:
            return None

        now_ms = int(getattr(bar, "close_time", 0) or bar.open_time + 60_000)
        if (
            self._last_signal_ms is not None
            and now_ms - self._last_signal_ms < self.cooldown_ms
        ):
            ctx.log(
                "%s: flip %s ignored (cooldown %d ms left)",
                self.name,
                "bull" if trend.bullish else "bear",
                self.cooldown_ms - (now_ms - self._last_signal_ms),
            )
            return None

        entry = float(bar.close)
        if trend.bullish:
            side = "buy"
            sl_price = entry - self.sl_points
            tp_price = entry + self.tp_points
            reason = "st_flip_bull"
        else:
            side = "sell"
            sl_price = entry + self.sl_points
            tp_price = entry - self.tp_points
            reason = "st_flip_bear"

        if sl_price <= 0.0 or tp_price <= 0.0:
            ctx.log(
                "%s: flip at %.2f would produce a non-positive stop/target "
                "(sl=%.2f tp=%.2f); skipped",
                self.name,
                entry,
                sl_price,
                tp_price,
            )
            return None

        self._last_signal_ms = now_ms
        self._signals += 1
        self._last_reason = reason

        ctx.log(
            "%s: %s entry=%.2f sl=%.2f tp=%.2f st=%.2f",
            self.name,
            reason,
            entry,
            sl_price,
            tp_price,
            trend.value,
        )

        return Intent(
            symbol=self.symbol,
            side=side,
            quantity=self.quantity,
            sl_price=sl_price,
            tp_price=tp_price,
            reason=reason,
        )

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "trend": self._last_trend,
            "bars": len(self._bars),
            "signals": self._signals,
            "last_reason": self._last_reason,
        }
