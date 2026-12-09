"""M0 — UeHao v10 gold 5m member (first paper port).

Source of truth: ``docs/strategies/xau_v10.md`` (draft, 2026-11-26) and the
v10 snapshot ``celue/strategy/history/xau_5m_strategy_v10.md``. The strategy
came from UeHao commit ``9363f05``.

Deliberate scope of THIS first version (all deviations are logged in
``state()`` so the operator can see them):

* **Entry**: v10's only path — 5m structure + 15m direction + retest of the
  5m EMA14/20 + 5m RSI overheat filter + R:R >= 1.5. MACD/EMA gates are v12/
  v13 and stay off, matching ``celue/version_configs/v10.json``.
* **Management**: the 1m fast-mode six-stage machine — the only executable
  reference in ``celue/xau_manage.py``: Stage 5 close, Stage 1b rebound close,
  Stage 1 profit-lock ladder, Stage 3/2 trailing, TP fixed.
* **No cross-market**: USIDX/XBRUSD have no GT/PT feed (see xau_v10.md §9.3).
  ``cross_targets`` is off.
* **1h/4h filters**: the engine buffer holds 500 x 1m bars, so 1h=8 and 4h=2
  bars. They are treated as "unknown" rather than blocking every entry; the
  first version trades on 5m/15m/30m direction. ``htf_ready`` in ``state()``
  reports the gap.
* **1m fast-window ENTRY** (session opens / data releases) is not ported yet;
  the 1m half is used for holding management only.
* **Risk**: fixed 0.01 lots, one position, per-trade risk cap 10 USD (the
  "selected" config) and R:R >= 1.5.

Nothing here claims v10 is profitable or validated: no in-repo backtest or
trade record exists (xau_v10.md §2.4).
"""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from typing import Any

from ..indicators import (
    SuperTrend,
    atr,
    ema_last,
    macd_hist_series,
    range_high,
    range_low,
    rsi,
)
from ..team.member import MemberContext, MemberTrader
from ..team.model import Intent

MAX_BARS = 500
LOT_STEP = 0.01

#: Beijing-time 1m fast windows (session opens/closes), minutes since 00:00.
#: v10 §7.1; the data-calendar windows are not ported yet.
_BEIJING = timezone(timedelta(hours=8))
_FAST_WINDOWS: tuple[tuple[int, int], ...] = (
    (6 * 60 + 50, 7 * 60 + 15),   # Australia open
    (12 * 60 + 50, 13 * 60 + 15), # Australia close
    (7 * 60 + 50, 8 * 60 + 15),   # Asia open
    (13 * 60 + 50, 14 * 60 + 15), # Asia close
    (15 * 60 + 50, 16 * 60 + 15), # Europe open
    (0 * 60 + 20, 0 * 60 + 45),   # Europe close
    (22 * 60 + 20, 22 * 60 + 45), # US open
    (4 * 60 + 50, 5 * 60 + 15),   # US close
)

#: Aggregation periods. 1m is the runner's native feed; the rest are built
#: from closed 1m bars, exactly like the M3 member.
PERIODS_MS: dict[str, int] = {
    "5m": 300_000,
    "15m": 900_000,
    "30m": 1_800_000,
    "1h": 3_600_000,
    "4h": 14_400_000,
}

#: v10 Stage 1 ladder (R multiples -> locked R).
LADDER: tuple[tuple[float, float], ...] = ((0.5, 0.3), (1.0, 0.8), (1.5, 1.2))


@dataclass
class _Bar:
    """A closed OHLCV bar; the shared indicator helpers use attributes."""

    open_time: int
    open: float
    high: float
    low: float
    close: float
    volume: float = 0.0
    closed: bool = True


class _Series:
    """Closed 1m bars folded into a higher-period bucket series."""

    def __init__(self, period_ms: int) -> None:
        self.period_ms = int(period_ms)
        self.bars: list[_Bar] = []
        self._bucket_ms: int | None = None
        self._bucket: _Bar | None = None

    def feed(self, bar: _Bar) -> _Bar | None:
        """Fold one 1m bar; return the COMPLETED bucket when a new one starts."""
        bucket_ms = bar.open_time // self.period_ms * self.period_ms
        if self._bucket_ms is None:
            self._bucket_ms = bucket_ms
            self._bucket = self._new(bucket_ms, bar)
            return None

        if bucket_ms != self._bucket_ms:
            completed = self._bucket
            if completed is not None:
                self.bars.append(completed)
                if len(self.bars) > MAX_BARS:
                    self.bars.pop(0)
            self._bucket_ms = bucket_ms
            self._bucket = self._new(bucket_ms, bar)
            return completed

        bucket = self._bucket
        if bucket is not None:
            bucket.high = max(bucket.high, bar.high)
            bucket.low = min(bucket.low, bar.low)
            bucket.close = bar.close
            bucket.volume += bar.volume
        return None

    @staticmethod
    def _new(bucket_ms: int, bar: _Bar) -> _Bar:
        return _Bar(
            open_time=bucket_ms,
            open=bar.open,
            high=bar.high,
            low=bar.low,
            close=bar.close,
            volume=bar.volume,
        )

    def closes(self) -> list[float]:
        return [bar.close for bar in self.bars]


class _Period:
    """Bucket series + SuperTrend state for one higher period."""

    def __init__(self, period_ms: int) -> None:
        self.series = _Series(period_ms)
        self.st = SuperTrend(10, 3.0)
        self.trend = None

    def feed(self, bar: _Bar) -> _Bar | None:
        completed = self.series.feed(bar)
        if completed is not None:
            self.trend = self.st.update(self.series.bars)
        return completed


class XauV10(MemberTrader):
    """UeHao v10 gold 5m structure + 1m six-stage stop management."""

    name = "xau_v10_5m_1m"
    symbol = "XAUUSD"
    market_type = "cfd"
    priority = 0

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.lots = float(self.params.get("lots", LOT_STEP))
        self.retest_atr = float(self.params.get("retest_distance_atr", 1.0))
        self.max_risk_usd = float(self.params.get("max_risk_usd", 10.0))
        self.st_period = int(self.params.get("supertrend_period", 10))
        self.st_mult = float(self.params.get("supertrend_multiplier", 3.0))
        self.rsi_period = int(self.params.get("rsi_period", 14))
        self.atr_period = int(self.params.get("atr_period", 14))
        self.range_period = int(self.params.get("range_period", 20))

        self._periods: dict[str, _Period] = {
            name: _Period(ms) for name, ms in PERIODS_MS.items()
        }
        self._m1: list[_Bar] = []
        self._st1 = SuperTrend(self.st_period, self.st_mult)
        self._trend1 = None
        self._last_bar_ms: int | None = None

        self._plan: dict[str, Any] | None = None
        self._memos: dict[str, dict[str, Any]] = {}
        self._had_position = False
        self._pnl_at_entry = 0.0
        self._last_entry_key: tuple[str, str, int] | None = None
        self._band_stops: dict[tuple[str, str, int], int] = {}
        self._blocked_bands: dict[tuple[str, str, int], float] = {}

        self._day = ""
        self._signals = 0
        self._fast_signals = 0
        self._last_reason = ""
        self._warming = False

    # ------------------------------------------------------------------
    # Bars
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Rebuild every period and indicator; never emits an intent."""
        self._warming = True
        try:
            for bar in bars:
                if getattr(bar, "closed", False) is not True:
                    continue
                if (
                    self._last_bar_ms is not None
                    and int(bar.open_time) <= self._last_bar_ms
                ):
                    continue
                self._feed(bar)
        finally:
            self._warming = False

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None

        completed = self._feed(bar)
        self._track_closed_position(ctx)
        if self._warming:
            return None

        # v10 §7: inside a session open/close window the 1m chart drives the
        # entry (the 5m structure only supplies the direction filter). This is
        # the path the operator was missing when judging v10 from a 1m chart.
        if not ctx.positions and self._in_fast_window(int(bar.open_time)):
            intent = self._evaluate_fast(ctx)
            if intent is not None:
                return intent

        # Outside the windows, entry is evaluated on the 5m close.
        if "5m" not in completed:
            return None
        return self._evaluate(ctx)

    @staticmethod
    def _in_fast_window(open_time_ms: int) -> bool:
        """True inside one of the Beijing-time session-open/close windows."""
        moment = datetime.fromtimestamp(
            open_time_ms / 1000.0, tz=timezone.utc
        ).astimezone(_BEIJING)
        minutes = moment.hour * 60 + moment.minute
        return any(start <= minutes <= end for start, end in _FAST_WINDOWS)

    def _feed(self, bar: Any) -> set[str]:
        """Fold one closed 1m bar into every period; return completed names."""
        b = _Bar(
            open_time=int(bar.open_time),
            open=float(bar.open),
            high=float(bar.high),
            low=float(bar.low),
            close=float(bar.close),
            volume=float(getattr(bar, "volume", 0.0) or 0.0),
            closed=True,
        )
        self._last_bar_ms = b.open_time
        self._m1.append(b)
        if len(self._m1) > MAX_BARS:
            self._m1.pop(0)
        self._trend1 = self._st1.update(self._m1)

        completed: set[str] = set()
        for name, period in self._periods.items():
            if period.feed(b) is not None:
                completed.add(name)
        return completed

    # ------------------------------------------------------------------
    # Entry (v10: 5m structure + 15m direction + retest + R:R)
    # ------------------------------------------------------------------

    def _evaluate(self, ctx: MemberContext) -> Intent | None:
        if ctx.positions or len(self._m1) < self.atr_period + 1:
            return None

        p5 = self._periods["5m"]
        p15 = self._periods["15m"]
        if len(p5.series.bars) < max(self.range_period, 25):
            return None
        if len(p15.series.bars) < 15 or p15.trend is None:
            return None
        if p5.trend is None or self._trend1 is None:
            return None

        bars5 = p5.series.bars
        closes5 = p5.series.closes()
        close5 = closes5[-1]
        a5 = atr(bars5, self.atr_period)
        if a5 is None or a5 <= 0.0:
            return None
        ema14_5 = ema_last(closes5, 14)
        ema20_5 = ema_last(closes5, 20)
        if ema14_5 is None or ema20_5 is None:
            return None
        rsi5 = rsi(closes5, self.rsi_period)
        if rsi5 is None:
            return None

        entry = float(self._m1[-1].close)
        a1 = atr(self._m1, self.atr_period)
        closes1 = [bar.close for bar in self._m1]
        ema14_1 = ema_last(closes1, 14)
        if a1 is None or a1 <= 0.0 or ema14_1 is None:
            return None

        long_ok = (
            p5.trend.bullish
            and p15.trend.bullish
            and close5 > ema20_5
            and rsi5 <= 70.0
            and entry > ema14_1
            and entry >= ema14_5 - 0.2 * a5
        )
        short_ok = (
            not p5.trend.bullish
            and not p15.trend.bullish
            and close5 < ema20_5
            and rsi5 >= 30.0
            and entry < ema14_1
            and entry <= ema14_5 + 0.2 * a5
        )
        if not long_ok and not short_ok:
            return None

        # Retest: 5m close must sit near the 5m EMA14/20 (code-derived value).
        if min(abs(close5 - ema14_5), abs(close5 - ema20_5)) > self.retest_atr * a5:
            return None

        side = "buy" if long_ok else "sell"
        day = datetime.fromtimestamp(
            self._m1[-1].open_time / 1000.0, tz=timezone.utc
        )
        day_key = day.date().isoformat()
        if day_key != self._day:
            self._day = day_key
            self._band_stops.clear()
            self._blocked_bands.clear()

        band = int(round(entry / (0.5 * a5)))
        key = (day_key, side, band)
        if key in self._blocked_bands:
            ref = self._blocked_bands[key]
            if abs(close5 - ref) < a5:
                return None
            del self._blocked_bands[key]

        # Stage 0: structural stop, widened to at least 0.5 A5.
        if side == "buy":
            struct_low = range_low(bars5, self.range_period)
            if struct_low is None:
                return None
            sl = struct_low - 0.3 * a1
            risk = entry - sl
            if risk < 0.5 * a5:
                risk = 0.5 * a5
                sl = entry - risk
        else:
            struct_high = range_high(bars5, self.range_period)
            if struct_high is None:
                return None
            sl = struct_high + 0.3 * a1
            risk = sl - entry
            if risk < 0.5 * a5:
                risk = 0.5 * a5
                sl = entry + risk
        if risk <= 0.0 or risk > self.max_risk_usd:
            return None

        # TP: nearest resistance/support beyond 1.5R; default exactly 1.5R.
        candidates: list[float] = []
        high5 = range_high(bars5, self.range_period)
        low5 = range_low(bars5, self.range_period)
        ema20_15 = ema_last(p15.series.closes(), 20)
        p30 = self._periods["30m"]
        ema20_30 = (
            ema_last(p30.series.closes(), 20)
            if len(p30.series.bars) >= 20
            else None
        )
        if side == "buy":
            for level in (high5, ema20_15, ema20_30):
                if level is not None and level >= entry + 1.5 * risk:
                    candidates.append(float(level))
            tp = min(candidates) if candidates else entry + 1.5 * risk
        else:
            for level in (low5, ema20_15, ema20_30):
                if level is not None and level <= entry - 1.5 * risk:
                    candidates.append(float(level))
            tp = max(candidates) if candidates else entry - 1.5 * risk
        if tp <= 0.0 or abs(tp - entry) < 1.5 * risk - 1e-9:
            return None

        self._signals += 1
        self._last_reason = f"v10_{'long' if side == 'buy' else 'short'}"
        self._last_entry_key = key
        self._pnl_at_entry = ctx.net_pnl_usdt
        self._plan = {
            "side": side,
            "entry": entry,
            "sl": sl,
            "tp": tp,
            "risk": risk,
            "a1": a1,
            "a5": a5,
            "band": band,
            "day": day_key,
        }
        ctx.log(
            "%s: %s entry=%.2f sl=%.2f tp=%.2f risk=%.2f rr=%.2f a5=%.2f "
            "a1=%.2f rsi5=%.1f",
            self.name,
            self._last_reason,
            entry,
            sl,
            tp,
            risk,
            abs(tp - entry) / risk,
            a5,
            a1,
            rsi5,
        )
        return Intent(
            symbol=self.symbol,
            side=side,
            quantity=self.lots,
            sl_price=sl,
            tp_price=tp,
            reason=self._last_reason,
        )

    # ------------------------------------------------------------------
    # 1m fast-window entry (v10 §7.2)
    # ------------------------------------------------------------------

    def _evaluate_fast(self, ctx: MemberContext) -> Intent | None:
        """Entry on the 1m chart inside a session-open/close window."""
        if ctx.positions or len(self._m1) < 25:
            return None
        p5 = self._periods["5m"]
        if (
            len(p5.series.bars) < 25
            or p5.trend is None
            or self._trend1 is None
        ):
            return None

        closes5 = p5.series.closes()
        close5 = closes5[-1]
        ema20_5 = ema_last(closes5, 20)
        a5 = atr(p5.series.bars, self.atr_period)
        closes1 = [bar.close for bar in self._m1]
        ema14_1 = ema_last(closes1, 14)
        ema20_1 = ema_last(closes1, 20)
        a1 = atr(self._m1, self.atr_period)
        if (
            ema20_5 is None
            or a5 is None
            or a5 <= 0.0
            or ema14_1 is None
            or ema20_1 is None
            or a1 is None
            or a1 <= 0.0
        ):
            return None

        last1 = closes1[-1]
        long_ok = (
            p5.trend.bullish
            and close5 > ema20_5
            and last1 > ema20_1
            and self._m1[-1].low >= ema14_1 - 0.6 * a1
        )
        short_ok = (
            not p5.trend.bullish
            and close5 < ema20_5
            and last1 < ema20_1
            and self._m1[-1].high <= ema14_1 + 0.6 * a1
        )
        if not long_ok and not short_ok:
            return None

        side = "buy" if long_ok else "sell"
        entry = last1
        sign = 1.0 if side == "buy" else -1.0

        # Stop: 1m SuperTrend or the recent 1m structure, whichever is tighter
        # but still outside the entry.
        if side == "buy":
            candidates: list[float] = []
            if self._trend1.bullish:
                candidates.append(float(self._trend1.value))
            low1 = range_low(self._m1, self.range_period)
            if low1 is not None:
                candidates.append(low1 - 0.3 * a1)
            below = [value for value in candidates if value < entry]
            if not below:
                return None
            sl = max(below)
        else:
            candidates = []
            if not self._trend1.bullish:
                candidates.append(float(self._trend1.value))
            high1 = range_high(self._m1, self.range_period)
            if high1 is not None:
                candidates.append(high1 + 0.3 * a1)
            above = [value for value in candidates if value > entry]
            if not above:
                return None
            sl = min(above)

        distance = abs(entry - sl)
        if distance < 0.6 * a1:
            sl = entry - sign * 0.6 * a1
            distance = 0.6 * a1
        if distance > 1.5 * a1 or distance > self.max_risk_usd:
            return None

        tp = entry + sign * 1.5 * distance
        if tp <= 0.0:
            return None

        day = datetime.fromtimestamp(
            self._m1[-1].open_time / 1000.0, tz=timezone.utc
        )
        day_key = day.date().isoformat()
        if day_key != self._day:
            self._day = day_key
            self._band_stops.clear()
            self._blocked_bands.clear()
        band = int(round(entry / (0.5 * a5)))
        key = (day_key, side, band)
        if key in self._blocked_bands:
            ref = self._blocked_bands[key]
            if abs(close5 - ref) < a5:
                return None
            del self._blocked_bands[key]

        self._signals += 1
        self._fast_signals += 1
        self._last_reason = f"v10_fast_{'long' if side == 'buy' else 'short'}"
        self._last_entry_key = key
        self._pnl_at_entry = ctx.net_pnl_usdt
        self._plan = {
            "side": side,
            "entry": entry,
            "sl": sl,
            "tp": tp,
            "risk": distance,
            "a1": a1,
            "a5": a5,
            "band": band,
            "day": day_key,
        }
        ctx.log(
            "%s: %s entry=%.2f sl=%.2f tp=%.2f risk=%.2f rr=%.2f a1=%.2f",
            self.name,
            self._last_reason,
            entry,
            sl,
            tp,
            distance,
            abs(tp - entry) / distance,
            a1,
        )
        return Intent(
            symbol=self.symbol,
            side=side,
            quantity=self.lots,
            sl_price=sl,
            tp_price=tp,
            reason=self._last_reason,
        )

    # ------------------------------------------------------------------
    # Six-stage management (1m fast-mode parameters)
    # ------------------------------------------------------------------

    def on_position(self, position: dict[str, Any], ctx: MemberContext) -> None:
        pid = str(position.get("position_id") or "")
        if not pid:
            return
        side = str(position.get("side") or "")
        if side not in ("buy", "sell"):
            return

        entry = float(position.get("entry_price") or 0.0)
        sl0 = float(position.get("sl_price") or 0.0)
        if entry <= 0.0 or sl0 <= 0.0:
            return
        memo = self._memos.get(pid)
        if memo is None:
            risk0 = abs(entry - sl0)
            if risk0 <= 0.0:
                return
            memo = {
                "side": side,
                "entry": entry,
                "risk0": risk0,
                "last_sl": sl0,
                "tp": float(position.get("tp_price") or 0.0),
                "closing": False,
            }
            self._memos[pid] = memo
        if memo["closing"]:
            return

        px = float(position.get("current_price") or 0.0)
        if px <= 0.0:
            px = float(self._m1[-1].close) if self._m1 else 0.0
        if px <= 0.0:
            return

        sign = 1.0 if side == "buy" else -1.0
        risk0 = float(memo["risk0"])
        pnl_r = (px - entry) * sign / risk0

        # Stage 5 (1m parameters): emergency close first.
        if self._stage5(side):
            self._close(pid, ctx, "stage5")
            return

        # Stage 1b: rebound exit after 0.5R.
        if pnl_r >= 0.5 and self._stage1b(side):
            self._close(pid, ctx, "stage1b_rebound")
            return

        current_sl = float(memo["last_sl"])
        a1 = atr(self._m1, self.atr_period)
        if a1 is None or a1 <= 0.0:
            return

        # Stage 1 ladder.
        ladder_sl = self._ladder_sl(side, entry, risk0, pnl_r)
        # Stage 3 then Stage 2 trailing.
        trailing_sl = self._trailing_sl(side, entry, px, current_sl, a1)

        candidate: float | None = None
        for value in (ladder_sl, trailing_sl):
            if value is None:
                continue
            if candidate is None:
                candidate = value
            elif side == "buy":
                candidate = max(candidate, value)
            else:
                candidate = min(candidate, value)
        if candidate is None:
            return

        improvement = (candidate - current_sl) * sign
        if improvement <= 0.0:
            return
        # The ladder may cross the anti-sweep gap when it improves by >=0.1 A1;
        # a plain trailing stop needs 0.3 A1 (and the gap check inside
        # _trailing_sl already applied).
        allowed = 0.1 if ladder_sl is not None and candidate == ladder_sl else 0.3
        if improvement < allowed * a1:
            return

        tp = float(memo.get("tp") or 0.0)
        try:
            if ctx.modify_sl_tp is not None:
                ctx.modify_sl_tp(pid, sl_price=candidate, tp_price=tp or None)
                memo["last_sl"] = candidate
                self._last_reason = f"modify_{'ladder' if candidate == ladder_sl else 'trail'}"
                ctx.log(
                    "%s: modify %s sl %.2f -> %.2f (px=%.2f pnlR=%.2f)",
                    self.name,
                    pid,
                    current_sl,
                    candidate,
                    px,
                    pnl_r,
                )
            else:
                ctx.log("%s: no modify_sl_tp capability; ladder skipped", self.name)
        except Exception as exc:  # pragma: no cover - defensive
            ctx.log("%s: modify failed: %s", self.name, exc)

    def _stage5(self, side: str) -> bool:
        p5 = self._periods["5m"]
        if self._trend1 is None or p5.trend is None or not self._m1:
            return False
        last1 = self._m1[-1].close
        ema20_5 = ema_last(p5.series.closes(), 20)
        if ema20_5 is None:
            return False
        if side == "buy":
            return (
                (not self._trend1.bullish and not p5.trend.bullish)
                or last1 < ema20_5
            )
        return (
            (self._trend1.bullish and p5.trend.bullish)
            or last1 > ema20_5
        )

    def _stage1b(self, side: str) -> bool:
        if not self._m1:
            return False
        closes1 = [bar.close for bar in self._m1]
        ema14 = ema_last(closes1, 14)
        if ema14 is None:
            return False
        last1 = closes1[-1]
        return last1 < ema14 if side == "buy" else last1 > ema14

    def _ladder_sl(
        self, side: str, entry: float, risk0: float, pnl_r: float
    ) -> float | None:
        locked: float | None = None
        for trigger, lock in LADDER:
            if pnl_r >= trigger:
                locked = lock
        if locked is None:
            return None
        return entry + locked * risk0 if side == "buy" else entry - locked * risk0

    def _trailing_sl(
        self, side: str, entry: float, px: float, current_sl: float, a1: float
    ) -> float | None:
        p5 = self._periods["5m"]
        if self._trend1 is None or p5.trend is None or not self._m1:
            return None

        closes1 = [bar.close for bar in self._m1]
        ema20_1 = ema_last(closes1, 20)
        ema7_1 = ema_last(closes1, 7)
        range_low_1 = range_low(self._m1, self.range_period)
        range_high_1 = range_high(self._m1, self.range_period)
        rsi1 = rsi(closes1, self.rsi_period)
        hist1 = macd_hist_series(closes1)
        ema20_5 = ema_last(p5.series.closes(), 20)
        if (
            ema20_1 is None
            or ema7_1 is None
            or range_low_1 is None
            or range_high_1 is None
        ):
            return None

        # Stage 3: 1m overheat + two shrinking histogram bars -> fast EMA7.
        accelerated = False
        if rsi1 is not None and len(hist1) >= 2:
            if side == "buy" and rsi1 >= 75.0 and hist1[-2] < hist1[-1]:
                accelerated = True
            if side == "sell" and rsi1 <= 25.0 and hist1[-2] > hist1[-1]:
                accelerated = True

        if side == "buy":
            candidates = [
                self._trend1.value if self._trend1.bullish else None,
                ema20_1,
                p5.trend.value if p5.trend.bullish else None,
                range_low_1,
            ]
            if accelerated:
                candidates = [ema7_1, self._trend1.value] + candidates
            values = [v for v in candidates if v is not None]
            if not values:
                return None
            tsl = max(values)
            if px - tsl < 0.8 * a1:
                return None
            if tsl < current_sl + 0.3 * a1:
                return None
            if tsl < entry:
                return None
            return tsl

        candidates = [
            self._trend1.value if not self._trend1.bullish else None,
            ema20_1,
            p5.trend.value if not p5.trend.bullish else None,
            range_high_1,
        ]
        if accelerated:
            candidates = [ema7_1, self._trend1.value] + candidates
        values = [v for v in candidates if v is not None]
        if not values:
            return None
        tsl = min(values)
        if tsl - px < 0.8 * a1:
            return None
        if tsl > current_sl - 0.3 * a1:
            return None
        if tsl > entry:
            return None
        return tsl

    # ------------------------------------------------------------------
    # Close / bookkeeping
    # ------------------------------------------------------------------

    def _close(self, pid: str, ctx: MemberContext, reason: str) -> None:
        memo = self._memos.get(pid)
        if memo is not None:
            memo["closing"] = True
        self._last_reason = reason
        ctx.log("%s: close %s (%s)", self.name, pid, reason)
        if ctx.close_position is None:
            return
        try:
            ctx.close_position(pid)
        except Exception as exc:  # pragma: no cover - defensive
            ctx.log("%s: close failed: %s", self.name, exc)
            if memo is not None:
                memo["closing"] = False

    def _track_closed_position(self, ctx: MemberContext) -> None:
        """Update the v9 repeat-entry guard when a position disappears."""
        has_position = bool(ctx.positions)
        if self._had_position and not has_position:
            key = self._last_entry_key
            if key is not None:
                if ctx.net_pnl_usdt < self._pnl_at_entry:
                    self._band_stops[key] = self._band_stops.get(key, 0) + 1
                    if self._band_stops[key] >= 2:
                        plan = self._plan or {}
                        center = float(plan.get("entry") or 0.0)
                        if center > 0.0:
                            self._blocked_bands[key] = center
                            self._last_reason = "band_blocked"
            # Drop memos for positions that vanished.
            open_ids = {
                str(p.get("position_id") or "") for p in ctx.positions
            }
            for pid in list(self._memos):
                if pid not in open_ids:
                    self._memos.pop(pid, None)
        self._had_position = has_position

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        ready = {
            name: len(period.series.bars)
            for name, period in self._periods.items()
        }
        p1 = self._periods["5m"]
        return {
            "name": self.name,
            "bars_5m": len(p1.series.bars),
            "bars_1m": len(self._m1),
            "period_bars": ready,
            "htf_ready": ready["1h"] >= 11 and ready["4h"] >= 11,
            "positions": len(self._memos),
            "signals": self._signals,
            "fast_signals": self._fast_signals,
            "fast_window": self._in_fast_window(self._last_bar_ms or 0),
            "last_reason": self._last_reason,
            "band_blocks": len(self._blocked_bands),
        }
