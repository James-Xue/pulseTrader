"""M0 — UeHao v13 gold 5m member (MACD gate + EMA-rebound entry).

This is the upgrade of :class:`~app.strategies.xau_v10.XauV10`. The inherited
v10 entry is the "structural setup": 5m structure + 15m direction + retest of
the 5m EMA14/20 + 5m RSI overheat filter + R:R >= 1.5. v13 keeps that setup
unchanged and *additionally* requires ONE of two entry gates:

* **v12 MACD gate** — 5m golden-cross window (or secondary expansion), a
  1m momentum confirmation, a 15m/30m background check and a no-chase cap.
* **v13 EMA rebound** — a pullback into a two-EMA support cluster, confirmed
  by the closed 1m bar, with its own cluster stop and a >= 1.5 R:R target.

Source of truth:
``celue/strategy/xau_5m_strategy.md`` sections "MACD 开仓闸门（v12 新增…）"
and "EMA 反弹预测入场（v13 新增…）", plus ``docs/strategies/xau_v10.md``
(the version map and the open questions).

Design constraints from the task this file implements:

1. ``XauV10`` is NOT edited; every change lives in this subclass.
2. The inherited risk envelope (0.01 lots, one position, ``max_risk_usd``,
   R:R >= 1.5), the v9 band-stop guard and the six-stage management stay
   mandatory and are never loosened.
3. ``_evaluate`` is overridden *without* calling ``super()._evaluate()``:
   the base mutates ``_signals`` / ``_plan`` / ``_last_entry_key`` before it
   returns, so the structural block is copied and those fields are committed
   only after a gate passes.
4. 1m fast-window entries are disabled here — see ``_DEVIATIONS`` and
   :meth:`XauV13.state`. The inherited ``_evaluate_fast`` commits its intent
   state before returning, so the v12 1m gate cannot be layered on top
   without editing the base class.

Nothing here claims v13 is profitable or validated: the v10 in-repo backtest
reported NO EDGE and v12/v13 add no in-repo performance evidence.
"""

from __future__ import annotations

from datetime import datetime, timezone
from typing import Any

from ..indicators import (
    atr,
    ema_last,
    macd_hist_series,
    range_high,
    range_low,
    rsi,
)
from ..team.member import MemberContext
from ..team.model import Intent
from .xau_v10 import XauV10

#: Every deliberate deviation from ``celue/strategy/xau_5m_strategy.md``.
#: ``state()["deviations"]`` returns a copy so the operator can see them.
_DEVIATIONS: tuple[str, ...] = (
    "1m fast-window entries are disabled: the inherited _evaluate_fast "
    "commits _signals/_plan before it returns, so the v12 1m gate cannot be "
    "applied without editing XauV10; the 5m close is the only entry trigger.",
    "The 15m/30m MACD background check is skipped while a histogram is not "
    "warmed (it needs 34 closed bars = 510 x 1m for 15m); an unwarmed period "
    "is treated as not-blocking, matching the inherited htf_ready policy.",
    "Secondary expansion has no bar-age cap because the strategy text has "
    "none; celue/xau_model.py additionally caps it at 10 bars.",
    "The doc's refinement 'when one of 15m/30m is two solid red only a "
    "secondary cross after a pullback is allowed' is not implemented; only "
    "the both-periods prohibition is enforced.",
    "EMA-rebound take-profit keeps the nearest EMA resistance / prior high "
    "that still yields R:R >= 1.5 (the same candidate filter as the base); "
    "no such level means no trade.",
    "The EMA-rebound path uses the cluster stop defined by the v13 text "
    "instead of the structural stop; max risk, R:R, the band guard and the "
    "one-position envelope still apply.",
)


def _signed_hist(hist: list[float], sign: float) -> list[float]:
    """Flip a histogram so a positive value always means 'with the trade'.

    A long trade reads red bars as positive; a short trade therefore reads
    ``-hist`` so that green bars become the positive, "with the side" legs.
    """
    return [sign * value for value in hist]


def _expanding_bar(legs: list[float], index: int) -> bool:
    """True when ``legs[index]`` is a same-direction bar longer than the last.

    Step 1 of the definition: an "空心" (hollow) bar is a same-direction bar
    that expands. In the sign-adjusted series that is simply a positive value
    that grew versus the previous bar.
    """
    if index < 1:
        return False
    return legs[index] > 0.0 and legs[index] > legs[index - 1]


def _shrinking_bar(legs: list[float], index: int) -> bool:
    """True when ``legs[index]`` is a "实心" (solid) bar: red but shrinking.

    Requires both the current and the previous leg to be with the side, so a
    fresh cross (previous <= 0) can never be mistaken for a shrinking bar.
    """
    if index < 1:
        return False
    return 0.0 < legs[index] < legs[index - 1]


def _cross_index(legs: list[float]) -> int | None:
    """Index of the most recent <=0 -> >0 cross, or None."""
    for index in range(len(legs) - 1, 0, -1):
        if legs[index] > 0.0 and legs[index - 1] <= 0.0:
            return index
    return None


def _two_shrinking(hist: list[float], sign: float) -> bool | None:
    """True when the last two closed bars are both shrinking-with-the-side.

    Returns ``None`` when the series is too short to judge, so the caller can
    distinguish "not red" from "unknown".
    """
    if len(hist) < 3:
        return None
    legs = _signed_hist(hist, sign)
    return _shrinking_bar(legs, len(legs) - 1) and _shrinking_bar(
        legs, len(legs) - 2
    )


class XauV13(XauV10):
    """v10 structure plus the v12 MACD gate or the v13 EMA-rebound entry."""

    name = "xau_v13_5m_1m"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        # Diagnostics for state(): the outcome of the last gate evaluation and
        # how many entries each path produced. They never affect the decision.
        self._gate_macd_ok = False
        self._gate_ema_ok = False
        self._gate_note = ""
        self._gate_path = ""
        self._macd_signals = 0
        self._ema_signals = 0

    # ------------------------------------------------------------------
    # Entry: v10 structural setup + (v12 MACD gate OR v13 EMA rebound)
    # ------------------------------------------------------------------

    def _evaluate(self, ctx: MemberContext) -> Intent | None:
        """Evaluate one closed 5m bar; commit entry state only on a gate pass.

        The structural block below is a copy of :meth:`XauV10._evaluate`. It is
        copied instead of delegated because the base writes ``_signals`` /
        ``_plan`` / ``_last_entry_key`` before returning, which would leak a
        rejected entry into the band-stop bookkeeping.
        """
        # 1. Warm-up and structure guards (identical to v10).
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

        # 2. Inherited structural direction gate (v10 §5.1, unchanged).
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

        # 3. Retest: the 5m close must sit near the 5m EMA14/20.
        if min(abs(close5 - ema14_5), abs(close5 - ema20_5)) > self.retest_atr * a5:
            return None

        side = "buy" if long_ok else "sell"

        # 4. v9 band-stop guard bookkeeping (no intent state is written yet).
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

        # 5. Structural Stage 0 stop (v10 §6.2, widened to at least 0.5 A5).
        #    This stop is what the MACD path trades; the EMA path computes its
        #    own cluster stop below but still has to pass the same risk caps.
        if side == "buy":
            struct_low = range_low(bars5, self.range_period)
            if struct_low is None:
                return None
            struct_sl = struct_low - 0.3 * a1
            struct_risk = entry - struct_sl
            if struct_risk < 0.5 * a5:
                struct_risk = 0.5 * a5
                struct_sl = entry - struct_risk
        else:
            struct_high = range_high(bars5, self.range_period)
            if struct_high is None:
                return None
            struct_sl = struct_high + 0.3 * a1
            struct_risk = struct_sl - entry
            if struct_risk < 0.5 * a5:
                struct_risk = 0.5 * a5
                struct_sl = entry + struct_risk

        # 6. v13 upgrade: ONE of the two gates must pass. The MACD path is
        #    preferred, but a structural risk/target that fails its cap must
        #    NOT suppress the EMA-rebound fallback: the cluster stop can be
        #    tighter and still satisfy the spec's "either path" rule.
        macd_ok = self._macd_gate(side, entry, a1, a5)
        self._gate_macd_ok = macd_ok
        self._gate_ema_ok = False
        sl = 0.0
        tp = 0.0
        risk = 0.0
        path = ""
        if macd_ok:
            # The MACD gate adds momentum/timing only; v10 geometry still
            # governs the stop and target, including the inherited risk cap.
            if 0.0 < struct_risk <= self.max_risk_usd:
                candidate = self._structural_target(
                    side, entry, struct_risk, bars5, p15
                )
                if candidate is not None:
                    sl = struct_sl
                    risk = struct_risk
                    tp = candidate
                    path = "macd"
        if not path:
            plan = self._ema_rebound(side, entry, a1, a5)
            self._gate_ema_ok = plan is not None
            if plan is not None:
                sl = plan["sl"]
                tp = plan["tp"]
                risk = plan["risk"]
                path = "ema"
        if not path:
            return None
        self._gate_path = path

        # 7. Shared final envelope: caps, geometry and R:R >= 1.5.
        if risk <= 0.0 or risk > self.max_risk_usd:
            return None
        if abs(tp - entry) < 1.5 * risk - 1e-9:
            return None
        if tp <= 0.0:
            return None

        # 8. Commit entry state only now, so a rejected gate leaves no trace.
        self._signals += 1
        if path == "macd":
            self._macd_signals += 1
        else:
            self._ema_signals += 1
        direction = "long" if side == "buy" else "short"
        self._last_reason = f"v13_{path}_{direction}"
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
            "gate": path,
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

    def _structural_target(
        self,
        side: str,
        entry: float,
        risk: float,
        bars5: list[Any],
        p15: Any,
    ) -> float | None:
        """v10 Stage 0 target for the MACD path: nearest level >= 1.5R away.

        Byte-for-byte the base's target block, extracted so the overridden
        ``_evaluate`` stays readable next to the two added gates.
        """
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
        return tp

    # ------------------------------------------------------------------
    # v12 MACD entry gate
    # ------------------------------------------------------------------

    def _macd_gate(
        self, side: str, entry: float, a1: float, a5: float
    ) -> bool:
        """Return True when the v12 MACD gate passes for ``side``.

        Steps (long; short is the same series multiplied by -1):

        1. The 5m histogram crossed from <= 0 to > 0 within the last three
           closed bars, or it crossed earlier and then showed at least one
           shrinking ("solid") red bar followed by a new expansion.
        2. The last two 5m bars are not both shrinking red.
        3. The last closed 1m bar is red and expanding (a cross bar counts),
           and ``|1m hist| >= 0.25 * A1``.
        4. 15m and 30m are not BOTH in >= 2 consecutive shrinking red bars.
        5. The price is not more than ``1.0 * A5`` beyond the cross bar close.
        """
        sign = 1.0 if side == "buy" else -1.0
        bars5 = self._periods["5m"].series.bars
        closes5 = self._periods["5m"].series.closes()

        # Step 1a: need a cross and at least one bar after it plus one before.
        hist5 = macd_hist_series(closes5)
        if len(hist5) < 4:
            self._gate_note = "5m_hist_unwarmed"
            return False
        legs5 = _signed_hist(hist5, sign)
        cross = _cross_index(legs5)
        if cross is None:
            self._gate_note = "no_5m_cross"
            return False

        # The latest bar must still be on the trade's side; otherwise a fresh
        # up-cross that has already faded would wrongly pass the window test.
        if legs5[-1] <= 0.0:
            self._gate_note = "5m_back_below_zero"
            return False

        # Step 1b: fresh cross (cross bar counts as bar 1) or secondary
        # expansion (at least one shrinking bar, then a new expansion).
        age = len(legs5) - 1 - cross
        if age <= 2:
            expansion_ok = True
        else:
            shrink_seen = any(
                _shrinking_bar(legs5, index)
                for index in range(cross + 1, len(legs5) - 1)
            )
            expansion_ok = shrink_seen and _expanding_bar(
                legs5, len(legs5) - 1
            )
        if not expansion_ok:
            self._gate_note = "stale_5m_cross"
            return False

        # Step 2: two consecutive shrinking red bars brake the entry.
        if _shrinking_bar(legs5, len(legs5) - 1) and _shrinking_bar(
            legs5, len(legs5) - 2
        ):
            self._gate_note = "5m_two_solid"
            return False

        # Step 3: 1m timing. An expanding latest bar also covers the cross bar
        # and excludes "two consecutive solid red" on the 1m series.
        hist1 = macd_hist_series([bar.close for bar in self._m1])
        if len(hist1) < 3:
            self._gate_note = "1m_hist_unwarmed"
            return False
        legs1 = _signed_hist(hist1, sign)
        if not _expanding_bar(legs1, len(legs1) - 1):
            self._gate_note = "1m_timing"
            return False
        if abs(hist1[-1]) < 0.25 * a1:
            self._gate_note = "1m_hist_too_small"
            return False

        # Step 4: 15m/30m background; an unwarmed period is unknown, not red.
        solid15 = _two_shrinking(
            macd_hist_series(self._periods["15m"].series.closes()), sign
        )
        solid30 = _two_shrinking(
            macd_hist_series(self._periods["30m"].series.closes()), sign
        )
        if solid15 is True and solid30 is True:
            self._gate_note = "15m_30m_two_solid"
            return False

        # Step 5: no chasing beyond the 5m cross bar close by more than A5.
        # The histogram is aligned with the tail of the bar series, so the
        # bar index of hist[cross] is ``cross + offset``.
        offset = len(bars5) - len(hist5)
        cross_close = float(bars5[cross + offset].close)
        if side == "buy" and entry > cross_close + 1.0 * a5:
            self._gate_note = "chase_5m"
            return False
        if side == "sell" and entry < cross_close - 1.0 * a5:
            self._gate_note = "chase_5m"
            return False

        self._gate_note = "macd_ok"
        return True

    # ------------------------------------------------------------------
    # v13 EMA-rebound entry path
    # ------------------------------------------------------------------

    def _ema_rebound(
        self, side: str, entry: float, a1: float, a5: float
    ) -> dict[str, float] | None:
        """Return a cluster stop/target plan, or None when the path fails.

        Steps (long; short mirrors the inequalities):

        1. Direction: 5m SuperTrend with the side and 5m RSI <= 70.
        2. Support cluster: the two nearest EMAs below price among 1m EMA20,
           5m EMA14 and 5m EMA20, each within ``0.5 * A1`` of price. A price
           below all three (bearish arrangement) is not a long.
        3. Closed 1m trigger: low touches the cluster top, close holds the
           cluster bottom, and the bar is bullish.
        4. Momentum: 1m histogram contracts versus the previous bar or turns
           positive.
        5. Stop: ``cluster_low - 0.3 * A1``; risk <= 1.5 * A1 and <= the
           inherited ``max_risk_usd``.
        6. Target: nearest EMA resistance / prior high that still yields
           R:R >= 1.5.
        7. Background: not both 5m and 15m in two consecutive solid red bars.
        """
        sign = 1.0 if side == "buy" else -1.0
        p5 = self._periods["5m"]
        if p5.trend is None or not self._m1:
            return None

        closes5 = p5.series.closes()
        closes1 = [bar.close for bar in self._m1]
        ema14_5 = ema_last(closes5, 14)
        ema20_5 = ema_last(closes5, 20)
        ema20_1 = ema_last(closes1, 20)
        rsi5 = rsi(closes5, self.rsi_period)
        if (
            ema14_5 is None
            or ema20_5 is None
            or ema20_1 is None
            or rsi5 is None
        ):
            return None

        # Step 1: side direction.
        if side == "buy":
            if not p5.trend.bullish or rsi5 > 70.0:
                return None
        else:
            if p5.trend.bullish or rsi5 < 30.0:
                return None

        # Step 2: the two nearest EMAs on the support (long) / resistance
        # (short) side, each within 0.5 A1 of price.
        levels = (ema20_1, ema14_5, ema20_5)
        if side == "buy":
            near = sorted(
                (
                    level
                    for level in levels
                    if level < entry and entry - level <= 0.5 * a1
                ),
                key=lambda level: entry - level,
            )
            if len(near) < 2:
                return None
            # near[0] is the closest (highest) level; near[1] is the lower one.
            cluster_high = near[0]
            cluster_low = near[1]
        else:
            near = sorted(
                (
                    level
                    for level in levels
                    if level > entry and level - entry <= 0.5 * a1
                ),
                key=lambda level: level - entry,
            )
            if len(near) < 2:
                return None
            cluster_low = near[0]
            cluster_high = near[1]

        # Step 3: closed 1m bar must touch the cluster and close with the side.
        bar1 = self._m1[-1]
        if side == "buy":
            touched = float(bar1.low) <= cluster_high + 0.3 * a1
            held = float(bar1.close) >= cluster_low - 0.2 * a1
            directional = float(bar1.close) > float(bar1.open)
            if not (touched and held and directional):
                return None
            sl = cluster_low - 0.3 * a1
            risk = entry - sl
        else:
            touched = float(bar1.high) >= cluster_low - 0.3 * a1
            held = float(bar1.close) <= cluster_high + 0.2 * a1
            directional = float(bar1.close) < float(bar1.open)
            if not (touched and held and directional):
                return None
            sl = cluster_high + 0.3 * a1
            risk = sl - entry

        # Step 5: stop distance caps. The inherited max risk still applies.
        if risk <= 0.0 or risk > 1.5 * a1 or risk > self.max_risk_usd:
            return None

        # Step 4: 1m momentum — same-direction contraction or a turn toward
        # the trade's side. Signed comparisons are required: a +1.0 -> -0.2
        # flip shrinks |hist| but is bearish momentum and must not qualify a
        # long (the earlier |hist| comparison accepted it).
        hist1 = macd_hist_series(closes1)
        if len(hist1) < 2:
            return None
        if side == "buy":
            momentum_ok = (
                (hist1[-2] > 0.0 and 0.0 < hist1[-1] < hist1[-2])
                or (hist1[-2] <= 0.0 and hist1[-1] > hist1[-2])
            )
        else:
            momentum_ok = (
                (hist1[-2] < 0.0 and hist1[-2] < hist1[-1] < 0.0)
                or (hist1[-2] >= 0.0 and hist1[-1] < hist1[-2])
            )
        if not momentum_ok:
            return None

        # Step 7: 5m and 15m must not both be two solid red bars.
        solid5 = _two_shrinking(macd_hist_series(closes5), sign)
        solid15 = _two_shrinking(
            macd_hist_series(self._periods["15m"].series.closes()), sign
        )
        if solid5 is True and solid15 is True:
            return None

        # Step 6: nearest EMA resistance / prior high with R:R >= 1.5.
        if side == "buy":
            targets = [
                level for level in levels if level >= entry + 1.5 * risk
            ]
            prior5 = range_high(p5.series.bars, self.range_period)
            prior1 = range_high(self._m1, self.range_period)
            for prior in (prior5, prior1):
                if prior is not None and prior >= entry + 1.5 * risk:
                    targets.append(float(prior))
            if not targets:
                return None
            tp = min(targets)
        else:
            targets = [
                level for level in levels if level <= entry - 1.5 * risk
            ]
            prior5 = range_low(p5.series.bars, self.range_period)
            prior1 = range_low(self._m1, self.range_period)
            for prior in (prior5, prior1):
                if prior is not None and prior <= entry - 1.5 * risk:
                    targets.append(float(prior))
            if not targets:
                return None
            tp = max(targets)
        if tp <= 0.0 or abs(tp - entry) < 1.5 * risk - 1e-9:
            return None

        return {
            "sl": sl,
            "tp": tp,
            "risk": risk,
            "cluster_low": cluster_low,
            "cluster_high": cluster_high,
        }

    # ------------------------------------------------------------------
    # Fast-window entries
    # ------------------------------------------------------------------

    def _evaluate_fast(self, ctx: MemberContext) -> Intent | None:
        """Fast-window 1m entries are OFF in v13 — see ``_DEVIATIONS``.

        The inherited implementation writes ``_signals`` / ``_plan`` before it
        returns, so the v12 1m gate cannot be layered on without editing
        ``XauV10``. Returning None here lets ``on_bar`` fall through to the 5m
        close evaluation, so the member still trades, just only on 5m closes.
        """
        return None

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        """Member diagnostics, including the v13 gate status and deviations."""
        data = super().state()
        data.update(
            {
                "version": "v13",
                "gate_macd_ok": self._gate_macd_ok,
                "gate_ema_ok": self._gate_ema_ok,
                "gate_path": self._gate_path,
                "gate_note": self._gate_note,
                "macd_signals": self._macd_signals,
                "ema_signals": self._ema_signals,
                "fast_entry": "disabled",
                "deviations": list(_DEVIATIONS),
            }
        )
        return data
