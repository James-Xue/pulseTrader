"""Indicator math shared by the team members.

Why this module exists
----------------------
GT members must produce the same numbers as pulseTrader's own C++
implementations for the same bars, otherwise "this member mirrors the engine
strategy" is a claim rather than a property. Every function here is a direct
translation of the corresponding C++ routine:

* :func:`atr` — ``UnifiedScalper::computeAtr`` (simple mean of the last
  ``period`` true ranges; needs ``period + 1`` bars).
* :func:`ema_series` — ``UnifiedScalper::computeEma`` (seeded with the SMA of
  the first ``period`` closes).
* :class:`SuperTrend` — ``SuperTrendScalper::evaluateEntry`` (band tightening,
  trend persistence, flip detection, state committed by ``update``).

All functions are pure with respect to their inputs except :class:`SuperTrend`,
which is an explicit state machine and must be fed every bar in order.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Sequence


def true_range(high: float, low: float, prev_close: float) -> float:
    """One bar's true range: max(H-L, |H-prevC|, |L-prevC|)."""
    return max(high - low, abs(high - prev_close), abs(low - prev_close))


def atr(bars: Sequence[Any], period: int) -> float | None:
    """Simple-average ATR over the last ``period`` bars.

    ``bars`` is any sequence whose items expose ``high``/``low``/``close``
    (a ``pt_control.Kline`` works). Returns ``None`` while there are fewer
    than ``period + 1`` bars, matching the C++ contract.
    """
    if period <= 0 or len(bars) < period + 1:
        return None

    total = 0.0
    start = len(bars) - period
    for i in range(start, len(bars)):
        total += true_range(
            bars[i].high, bars[i].low, bars[i - 1].close
        )
    return total / float(period)


def ema_series(closes: Sequence[float], period: int) -> list[float]:
    """EMA values seeded with the SMA of the first ``period`` closes.

    Returns an empty list when there are fewer than ``period`` closes, which is
    the "not warmed up" signal callers check for.
    """
    if period <= 0 or len(closes) < period:
        return []

    k = 2.0 / (period + 1.0)
    seed = sum(closes[:period]) / float(period)
    out = [seed]
    for price in closes[period:]:
        out.append(price * k + out[-1] * (1.0 - k))
    return out


def ema_last(closes: Sequence[float], period: int) -> float | None:
    """Latest EMA value, or None while the series is too short."""
    series = ema_series(closes, period)
    return series[-1] if series else None


def rsi(closes: Sequence[float], period: int = 14) -> float | None:
    """Wilder RSI over closes; None until ``period + 1`` closes exist."""
    if period <= 0 or len(closes) < period + 1:
        return None

    gains = 0.0
    losses = 0.0
    for i in range(1, period + 1):
        delta = closes[i] - closes[i - 1]
        if delta >= 0.0:
            gains += delta
        else:
            losses -= delta
    avg_gain = gains / float(period)
    avg_loss = losses / float(period)

    for i in range(period + 1, len(closes)):
        delta = closes[i] - closes[i - 1]
        gain = max(delta, 0.0)
        loss = max(-delta, 0.0)
        avg_gain = (avg_gain * (period - 1) + gain) / float(period)
        avg_loss = (avg_loss * (period - 1) + loss) / float(period)

    if avg_loss <= 0.0:
        return 100.0
    rs = avg_gain / avg_loss
    return 100.0 - 100.0 / (1.0 + rs)


def _ema_full(values: Sequence[float], period: int) -> list[float | None]:
    """EMA aligned with ``values`` (None before the seed)."""
    if period <= 0 or len(values) < period:
        return []
    k = 2.0 / (period + 1.0)
    seed = sum(values[:period]) / float(period)
    out: list[float | None] = [None] * (period - 1) + [seed]
    for value in values[period:]:
        out.append(value * k + out[-1] * (1.0 - k))  # type: ignore[operator]
    return out


def macd_hist_series(
    closes: Sequence[float],
    fast: int = 12,
    slow: int = 26,
    signal: int = 9,
) -> list[float]:
    """MACD histogram (DIF - DEA) series; empty until warmed up."""
    fast_ema = _ema_full(closes, fast)
    slow_ema = _ema_full(closes, slow)
    if not fast_ema or not slow_ema:
        return []

    dif: list[float] = []
    for i in range(min(len(fast_ema), len(slow_ema))):
        a = fast_ema[i]
        b = slow_ema[i]
        if a is not None and b is not None:
            dif.append(a - b)
    if len(dif) < signal:
        return []

    dea = _ema_full(dif, signal)
    hist: list[float] = []
    for d, s in zip(dif[-len(dea) :], dea):
        if s is not None:
            hist.append(d - s)
    return hist


def range_high(bars: Sequence[Any], period: int = 20) -> float | None:
    """Highest high of the last ``period`` bars."""
    if period <= 0 or len(bars) < period:
        return None
    return max(float(bar.high) for bar in bars[-period:])


def range_low(bars: Sequence[Any], period: int = 20) -> float | None:
    """Lowest low of the last ``period`` bars."""
    if period <= 0 or len(bars) < period:
        return None
    return min(float(bar.low) for bar in bars[-period:])


@dataclass(frozen=True)
class Trend:
    """One SuperTrend reading."""

    bullish: bool
    value: float
    flipped: bool
    previous_bullish: bool | None


class SuperTrend:
    """Stateful SuperTrend(period, multiplier), PT semantics.

    Usage::

        st = SuperTrend(10, 3.0)
        for bar in history:
            reading = st.update(bars_up_to_bar)

    ``update`` returns ``None`` until ``period + 1`` bars exist or while ATR is
    zero; in both cases the rolling state is NOT advanced (same as C++).
    """

    def __init__(self, period: int = 10, multiplier: float = 3.0) -> None:
        self.period = int(period)
        self.multiplier = float(multiplier)
        self._has_prev = False
        self._bullish = False
        self._upper = 0.0
        self._lower = 0.0
        self._prev_close = 0.0

    def update(self, bars: Sequence[Any]) -> Trend | None:
        """Consume the latest bar (the sequence must include its history)."""
        a = atr(bars, self.period)
        if a is None or a <= 0.0:
            return None

        latest = bars[-1]
        midpoint = (latest.high + latest.low) / 2.0
        basic_upper = midpoint + self.multiplier * a
        basic_lower = midpoint - self.multiplier * a

        if self._has_prev:
            # Bands only tighten: the upper never rises unless the previous
            # close broke above it, and the lower never falls unless the
            # previous close broke below it.
            if basic_upper < self._upper or self._prev_close > self._upper:
                final_upper = basic_upper
            else:
                final_upper = self._upper
            if basic_lower > self._lower or self._prev_close < self._lower:
                final_lower = basic_lower
            else:
                final_lower = self._lower
        else:
            final_upper = basic_upper
            final_lower = basic_lower

        previous_bullish = self._bullish if self._has_prev else None

        if not self._has_prev:
            # First reading: infer direction from the close vs the midpoint.
            bullish = latest.close >= midpoint
            value = final_lower if bullish else final_upper
        elif self._bullish and latest.close >= final_lower:
            bullish, value = True, final_lower
        elif (not self._bullish) and latest.close <= final_upper:
            bullish, value = False, final_upper
        elif self._bullish and latest.close < final_lower:
            bullish, value = False, final_upper
        else:  # bearish and close > final_upper
            bullish, value = True, final_lower

        flipped = (
            previous_bullish is not None and previous_bullish != bullish
        )

        self._has_prev = True
        self._bullish = bullish
        self._upper = final_upper
        self._lower = final_lower
        self._prev_close = latest.close

        return Trend(
            bullish=bullish,
            value=value,
            flipped=flipped,
            previous_bullish=previous_bullish,
        )
