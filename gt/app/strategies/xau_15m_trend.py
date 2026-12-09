"""M3 — XAUUSD 15m trend-breakout member (team trader).

Rules: ``docs/strategies/xauusd_15m_trend.md`` (confirmed 2026-11-25).

    aggregate closed 1m bars into 15m
    EMA(12) / EMA(48) direction filter, ATR(14) cost gate
    breakout of the previous 12 15m highs/lows
    stop 2xATR (exchange-native sl_price), target 4xATR, max hold 24 h
    0.01 lots, at most 6 entries per UTC day, session loss cap 2 USD

Exits: the exchange stop is the hard floor; the member closes on target,
trend reversal or max hold through the leader-provided close callback.
"""

from __future__ import annotations

from collections import deque
from datetime import datetime, timezone
from types import SimpleNamespace
from typing import Any

from ..indicators import atr, ema_series
from ..team.member import MemberContext, MemberTrader
from ..team.model import Intent

MAX_BARS = 500


class Xau15mTrend(MemberTrader):
    """15m trend breakout with ATR stop/target."""

    name = "xau_15m_trend"
    symbol = "XAUUSD"
    market_type = "cfd"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.bar_ms = int(self.params.get("bar_ms", 900_000))
        self.ema_fast = int(self.params.get("ema_fast", 12))
        self.ema_slow = int(self.params.get("ema_slow", 48))
        self.atr_period = int(self.params.get("atr_period", 14))
        self.breakout_bars = int(self.params.get("breakout_bars", 12))
        self.warmup_bars = int(self.params.get("warmup_bars", 60))
        self.min_atr_bp = float(self.params.get("min_atr_bp", 10.0))
        self.stop_atr = float(self.params.get("stop_atr", 2.0))
        self.take_profit_atr = float(self.params.get("take_profit_atr", 4.0))
        self.max_hold_bars = int(self.params.get("max_hold_bars", 96))
        self.max_trades_per_day = int(self.params.get("max_trades_per_day", 6))
        self.max_session_loss_usdt = float(
            self.params.get("max_session_loss_usdt", 2.0)
        )
        self.lots = float(self.params.get("lots", 0.01))

        self._bars: deque[dict[str, float]] = deque(maxlen=MAX_BARS)
        self._bucket_ms: int | None = None
        self._bucket: dict[str, float] | None = None

        self._day: str = ""
        self._trades_today = 0

        self._plan: dict[str, dict[str, float | str]] | None = None
        self._closing: set[str] = set()

        self._last_bar_ms: int | None = None
        self._signals = 0
        self._last_reason = ""

    # ------------------------------------------------------------------
    # Bars
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Aggregate history into 15m buckets without evaluating entries."""
        for bar in bars:
            if getattr(bar, "closed", False) is not True:
                continue
            if self._last_bar_ms is not None and int(bar.open_time) <= self._last_bar_ms:
                continue
            self._aggregate(bar)
            self._last_bar_ms = int(bar.open_time)

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None
        self._last_bar_ms = int(bar.open_time)

        signal = self._aggregate(bar)
        if signal is None:
            return None
        return self._evaluate(signal, ctx)

    def _aggregate(self, bar: Any) -> dict[str, float] | None:
        """Fold one closed 1m bar into the 15m bucket.

        Returns the COMPLETED bucket when a new one starts, else None.
        """
        open_ms = int(bar.open_time)
        bucket_ms = open_ms // self.bar_ms * self.bar_ms

        completed: dict[str, float] | None = None
        if self._bucket_ms is None:
            self._bucket_ms = bucket_ms
            self._bucket = self._new_bucket(bucket_ms, bar)
            return None

        if bucket_ms != self._bucket_ms:
            completed = self._bucket
            if completed is not None:
                self._bars.append(completed)
            self._bucket_ms = bucket_ms
            self._bucket = self._new_bucket(bucket_ms, bar)
            return completed

        bucket = self._bucket
        if bucket is not None:
            bucket["high"] = max(bucket["high"], float(bar.high))
            bucket["low"] = min(bucket["low"], float(bar.low))
            bucket["close"] = float(bar.close)
            bucket["volume"] += float(getattr(bar, "volume", 0.0) or 0.0)
        return None

    def _new_bucket(self, bucket_ms: int, bar: Any) -> dict[str, float]:
        return {
            "open_time": float(bucket_ms),
            "open": float(bar.open),
            "high": float(bar.high),
            "low": float(bar.low),
            "close": float(bar.close),
            "volume": float(getattr(bar, "volume", 0.0) or 0.0),
        }

    # ------------------------------------------------------------------
    # Entry
    # ------------------------------------------------------------------

    def _evaluate(self, bar15: dict[str, float], ctx: MemberContext) -> Intent | None:
        if len(self._bars) < self.warmup_bars:
            return None
        if ctx.positions:
            return None

        close = bar15["close"]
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
        if a is None or a <= 0.0:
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

        window = bars[-self.breakout_bars :]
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

        if sl <= 0.0 or tp <= 0.0:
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
    # Exits
    # ------------------------------------------------------------------

    def on_position(self, position: dict[str, Any], ctx: MemberContext) -> None:
        position_id = str(position.get("position_id") or "")
        if not position_id or position_id in self._closing:
            return

        side = str(position.get("side") or "")
        entry = float(position.get("entry_price") or 0.0)
        current = float(position.get("current_price") or 0.0)
        open_ms = int(position.get("open_time") or 0)

        plan = self._plan
        if not plan or plan.get("side") != side:
            return

        reason = ""
        if plan.get("tp") is not None and current > 0.0:
            tp = float(plan["tp"])
            if (side == "buy" and current >= tp) or (side == "sell" and current <= tp):
                reason = "take_profit"

        if not reason and open_ms > 0 and ctx.now_ms - open_ms >= self.max_hold_bars * self.bar_ms:
            reason = "max_hold"

        if not reason:
            reason = self._reversal_reason(side)

        if not reason:
            return

        self._closing.add(position_id)
        ctx.log(
            "%s: close %s (%s) entry=%.2f mark=%.2f",
            self.name,
            position_id,
            reason,
            entry,
            current,
        )
        if ctx.close_position is not None:
            try:
                ctx.close_position(position_id)
            except Exception as exc:  # pragma: no cover - defensive
                ctx.log("%s: close failed: %s", self.name, exc)
                self._closing.discard(position_id)

    def _reversal_reason(self, side: str) -> str:
        if len(self._bars) < max(self.ema_fast, self.ema_slow):
            return ""
        closes = [b["close"] for b in self._bars]
        fast = ema_series(closes, self.ema_fast)
        slow = ema_series(closes, self.ema_slow)
        if not fast or not slow:
            return ""
        if side == "buy" and fast[-1] < slow[-1]:
            return "trend_reversal"
        if side == "sell" and fast[-1] > slow[-1]:
            return "trend_reversal"
        return ""

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "bars_15m": len(self._bars),
            "trades_today": self._trades_today,
            "signals": self._signals,
            "last_reason": self._last_reason,
            "plan": self._plan,
        }
