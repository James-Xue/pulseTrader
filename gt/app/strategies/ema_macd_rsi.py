"""Shared machinery for the EMA/MACD/RSI team members.

Sunny (trend, 5m) and Bouncy (range, 1m) use the same indicator set and the
same trailing-stop mechanics; only the regime filter and the entry conditions
differ. This base keeps the aggregation, geometry, cooldown and trailing code
in one tested place.

Both members receive closed 1m bars from the team leader. `bar_ms` controls
the signal timeframe: Bouncy uses 1m directly, Sunny aggregates five 1m bars
into one 5m bar and only decides when that fifth bar closes.

The member never places orders itself: `on_bar` returns an
:class:`~app.team.model.Intent`, and the leader executes it.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass
from types import SimpleNamespace
from typing import Any

from ..indicators import ema_last, macd_hist_series, range_high, range_low, rsi
from ..team.member import MemberContext, MemberTrader
from ..team.model import Intent

MAX_BARS = 500
MIN_WARMUP_BARS = 60


@dataclass(frozen=True)
class Snapshot:
    """Indicators and structure at the close of one signal bar."""

    bar: Any
    bars: list[Any]
    close: float
    ema_fast: float
    ema_slow: float
    macd_hist: float
    macd_hist_prev: float
    rsi_value: float
    prior_high: float
    prior_low: float
    range_width: float


class EmaMacdRsiMember(MemberTrader):
    """EMA/MACD/RSI member base: aggregation, cooldown, geometry, trailing."""

    #: Signal timeframe. 60_000 = 1m; 300_000 = 5m (aggregated from 1m).
    bar_ms = 60_000
    #: Bars used for the trailing structural stop.
    trail_lookback = 5

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.ema_fast = int(self.params.get("ema_fast", 9))
        self.ema_slow = int(self.params.get("ema_slow", 21))
        self.macd_fast = int(self.params.get("macd_fast", 12))
        self.macd_slow = int(self.params.get("macd_slow", 26))
        self.macd_signal = int(self.params.get("macd_signal", 9))
        self.rsi_period = int(self.params.get("rsi_period", 14))
        self.lookback = int(self.params.get("lookback", 20))
        self.max_risk_usd = float(self.params.get("max_risk_usd", 10.0))
        self.min_risk_usd = float(self.params.get("min_risk_usd", 0.5))
        self.lots = float(
            self.params.get("lots", self.params.get("quantity_lots", 0.01))
        )
        self.cooldown_ms = int(float(self.params.get("cooldown_sec", 300)) * 1000)
        self.be_r = float(self.params.get("be_r", 0.5))
        self.be_buffer = float(self.params.get("be_buffer_usd", 0.10))
        self.trail_after_r = float(self.params.get("trail_after_r", 1.0))
        self.sl_buffer = float(self.params.get("sl_buffer_usd", 0.30))
        self.min_tp_r = float(self.params.get("min_tp_r", 1.0))
        self.tp_r = float(self.params.get("tp_r", 2.0))

        self._bars: deque[Any] = deque(maxlen=MAX_BARS)
        self._bucket_start: int | None = None
        self._bucket_bars: list[Any] = []
        self._bucket_complete = False
        self._last_bar_ms: int | None = None
        self._last_close_ms: int | None = None
        self._had_position = False
        self._memos: dict[str, dict[str, Any]] = {}
        self._signals = 0
        self._last_reason = ""

    # ------------------------------------------------------------------
    # Hooks
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Feed history through the aggregation without emitting signals."""
        for bar in bars:
            if getattr(bar, "closed", False) is not True:
                continue
            if (
                self._last_bar_ms is not None
                and int(bar.open_time) <= self._last_bar_ms
            ):
                continue
            self._last_bar_ms = int(bar.open_time)
            for aggregated in self._feed(bar):
                self._bars.append(aggregated)
        self._last_close_ms = None
        self._had_position = False

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None
        self._last_bar_ms = int(bar.open_time)

        has_position = bool(ctx.positions)
        if self._had_position and not has_position:
            self._last_close_ms = int(
                getattr(bar, "close_time", int(bar.open_time) + 60_000)
            )
        self._had_position = has_position

        for aggregated in self._feed(bar):
            self._bars.append(aggregated)
            snapshot = self._snapshot()
            if snapshot is None:
                continue
            if ctx.positions:
                continue
            now_ms = int(getattr(bar, "close_time", int(bar.open_time) + 60_000))
            if (
                self._last_close_ms is not None
                and now_ms - self._last_close_ms < self.cooldown_ms
            ):
                continue
            plan = self._entry_plan(snapshot, ctx)
            if plan is None:
                continue
            intent = self._build_intent(plan, snapshot, ctx)
            if intent is not None:
                return intent
        return None

    def on_position(self, position: dict[str, Any], ctx: MemberContext) -> None:
        """Break-even and trailing stop, plus the optional reversal exit."""
        pid = str(position.get("position_id") or "")
        side = str(position.get("side") or "")
        if not pid or side not in ("buy", "sell"):
            return
        entry = float(position.get("entry_price") or 0.0)
        current_sl = float(position.get("sl_price") or 0.0)
        if entry <= 0.0 or current_sl <= 0.0:
            return
        risk0 = abs(entry - current_sl)
        if risk0 <= 0.0:
            return

        price = float(position.get("current_price") or 0.0)
        if price <= 0.0 and self._bars:
            price = float(self._bars[-1].close)
        if price <= 0.0:
            return

        memo = self._memos.setdefault(
            pid, {"closing": False, "last_sl": current_sl}
        )
        if memo["closing"]:
            return

        snapshot = self._snapshot()
        if snapshot is not None and self._exit_on_reversal(side, snapshot):
            memo["closing"] = True
            try:
                ctx.close_position(pid)
                self._last_reason = "reversal_exit"
                ctx.log("%s: close %s (reversal)", self.name, pid)
            except Exception as exc:  # noqa: BLE001 - keep the position
                memo["closing"] = False
                ctx.log("%s: reversal close failed: %s", self.name, exc)
            return

        sign = 1.0 if side == "buy" else -1.0
        pnl_r = (price - entry) * sign / risk0

        # The engine tracks the position's true peak excursion (mfe_usd); the
        # sampled mark can miss a spike between position pushes. Convert it to
        # R with the position's own multiplier so the breakeven fires even
        # when the peak was never observed at a poll (2026-12-14: a 0.57R peak
        # was missed, the 0.5R breakeven never fired, and the trade took the
        # full structural stop).
        peak_r = pnl_r
        mfe_usd = float(position.get("mfe_usd") or 0.0)
        usd_per_price = (
            float(position.get("quantity") or 0.0)
            * float(position.get("quanto_multiplier") or 0.0)
        )
        risk_usd = risk0 * usd_per_price
        if mfe_usd > 0.0 and risk_usd > 0.0:
            peak_r = max(peak_r, mfe_usd / risk_usd)

        if peak_r >= self.be_r:
            breakeven = entry + sign * self.be_buffer
            # A stop on/behind the mark is invalid (and would pre-trigger).
            # When the market already crossed the breakeven level after the
            # peak, realise the breakeven outcome at market instead of sending
            # an impossible stop.
            safe_side = (
                price > breakeven + 1e-9
                if sign > 0.0
                else price < breakeven - 1e-9
            )
            if not safe_side:
                memo["closing"] = True
                try:
                    ctx.close_position(pid)
                    self._last_reason = "breakeven_market"
                    ctx.log("%s: close %s (breakeven market)", self.name, pid)
                except Exception as exc:  # noqa: BLE001 - keep the position
                    memo["closing"] = False
                    ctx.log("%s: breakeven close failed: %s", self.name, exc)
                return
            if (breakeven - memo["last_sl"]) * sign > 1e-9:
                self._modify(pid, breakeven, memo, ctx, "breakeven")

        if pnl_r >= self.trail_after_r and len(self._bars) >= self.trail_lookback:
            recent = list(self._bars)[-self.trail_lookback :]
            if side == "buy":
                candidate = min(float(b.low) for b in recent) - self.sl_buffer
                improvement = candidate - max(memo["last_sl"], current_sl)
            else:
                candidate = max(float(b.high) for b in recent) + self.sl_buffer
                improvement = min(memo["last_sl"], current_sl) - candidate
            if improvement > 1e-9:
                self._modify(pid, candidate, memo, ctx, "trail")

    def state(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "timeframe_ms": self.bar_ms,
            "bars": len(self._bars),
            "signals": self._signals,
            "last_reason": self._last_reason,
        }

    # ------------------------------------------------------------------
    # Subclass hooks
    # ------------------------------------------------------------------

    def _entry_plan(
        self, snapshot: Snapshot, ctx: MemberContext
    ) -> dict[str, Any] | None:
        """Return ``{side, structural_sl, tp_price?, reason}`` or None."""
        raise NotImplementedError

    def _exit_on_reversal(self, side: str, snapshot: Snapshot) -> bool:
        """True when the member wants to close before the trailing stop."""
        return False

    # ------------------------------------------------------------------
    # Aggregation and indicators
    # ------------------------------------------------------------------

    def _feed(self, bar: Any) -> list[Any]:
        """Fold one 1m bar into the signal timeframe; return completed bars."""
        if self.bar_ms <= 60_000:
            return [bar]

        expected = self.bar_ms // 60_000
        open_time = int(bar.open_time)
        bucket = open_time // self.bar_ms * self.bar_ms
        offset = open_time - bucket

        if bucket != self._bucket_start:
            self._bucket_start = bucket
            self._bucket_bars = []
            self._bucket_complete = offset == 0

        if offset == 0:
            self._bucket_bars = [bar]
            self._bucket_complete = True
        elif self._bucket_complete and offset == len(self._bucket_bars) * 60_000:
            self._bucket_bars.append(bar)
        else:
            self._bucket_complete = False

        completed: list[Any] = []
        if offset == (expected - 1) * 60_000:
            if self._bucket_complete and len(self._bucket_bars) == expected:
                completed.append(
                    SimpleNamespace(
                        open_time=bucket,
                        close_time=bucket + self.bar_ms,
                        open=float(self._bucket_bars[0].open),
                        high=max(float(b.high) for b in self._bucket_bars),
                        low=min(float(b.low) for b in self._bucket_bars),
                        close=float(self._bucket_bars[-1].close),
                        volume=sum(
                            float(getattr(b, "volume", 0.0) or 0.0)
                            for b in self._bucket_bars
                        ),
                        closed=True,
                    )
                )
            self._bucket_start = None
            self._bucket_bars = []
            self._bucket_complete = False
        return completed

    def _snapshot(self) -> Snapshot | None:
        if len(self._bars) < max(MIN_WARMUP_BARS, self.lookback + 2):
            return None
        bars = list(self._bars)
        closes = [float(b.close) for b in bars]
        ema_fast = ema_last(closes, self.ema_fast)
        ema_slow = ema_last(closes, self.ema_slow)
        hist = macd_hist_series(
            closes, self.macd_fast, self.macd_slow, self.macd_signal
        )
        rsi_value = rsi(closes, self.rsi_period)
        prior = bars[:-1]
        prior_high = range_high(prior, self.lookback)
        prior_low = range_low(prior, self.lookback)
        if (
            ema_fast is None
            or ema_slow is None
            or rsi_value is None
            or prior_high is None
            or prior_low is None
            or len(hist) < 2
        ):
            return None
        return Snapshot(
            bar=bars[-1],
            bars=bars,
            close=float(bars[-1].close),
            ema_fast=float(ema_fast),
            ema_slow=float(ema_slow),
            macd_hist=float(hist[-1]),
            macd_hist_prev=float(hist[-2]),
            rsi_value=float(rsi_value),
            prior_high=float(prior_high),
            prior_low=float(prior_low),
            range_width=float(prior_high) - float(prior_low),
        )

    # ------------------------------------------------------------------
    # Order geometry and trailing
    # ------------------------------------------------------------------

    def _build_intent(
        self, plan: dict[str, Any], snapshot: Snapshot, ctx: MemberContext
    ) -> Intent | None:
        side = str(plan["side"])
        entry = snapshot.close
        structural_sl = float(plan["structural_sl"])
        if side == "buy":
            distance = entry - structural_sl
            if distance <= 0.0:
                return None
            risk = min(distance, self.max_risk_usd)
            if risk < self.min_risk_usd:
                return None
            sl_price = entry - risk
            tp_price = plan.get("tp_price")
            tp_price = (
                float(tp_price) if tp_price is not None
                else entry + self.tp_r * risk
            )
            if not (sl_price < entry < tp_price):
                return None
            if tp_price - entry < self.min_tp_r * risk - 1e-9:
                return None
        elif side == "sell":
            distance = structural_sl - entry
            if distance <= 0.0:
                return None
            risk = min(distance, self.max_risk_usd)
            if risk < self.min_risk_usd:
                return None
            sl_price = entry + risk
            tp_price = plan.get("tp_price")
            tp_price = (
                float(tp_price) if tp_price is not None
                else entry - self.tp_r * risk
            )
            if not (tp_price < entry < sl_price):
                return None
            if entry - tp_price < self.min_tp_r * risk - 1e-9:
                return None
        else:
            return None

        reason = str(plan.get("reason") or "")
        self._signals += 1
        self._last_reason = reason
        ctx.log(
            "%s: %s entry=%.2f sl=%.2f tp=%.2f risk=%.2f",
            self.name,
            reason,
            entry,
            sl_price,
            tp_price,
            risk,
        )
        return Intent(
            symbol=self.symbol,
            side=side,
            quantity=self.lots,
            sl_price=sl_price,
            tp_price=tp_price,
            reason=reason,
        )

    def _modify(
        self,
        position_id: str,
        sl_price: float,
        memo: dict[str, Any],
        ctx: MemberContext,
        reason: str,
    ) -> None:
        try:
            ctx.modify_sl_tp(position_id, sl_price=sl_price)
            memo["last_sl"] = sl_price
            self._last_reason = reason
            ctx.log(
                "%s: modify %s sl %.2f (%s)",
                self.name,
                position_id,
                sl_price,
                reason,
            )
        except Exception as exc:  # noqa: BLE001 - keep the position
            ctx.log("%s: modify failed: %s", self.name, exc)
