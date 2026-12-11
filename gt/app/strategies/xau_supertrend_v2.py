"""XAUUSD SuperTrend V2 — 1m flips gated by a 5m EMA12/48 trend.

RESEARCH CANDIDATE, NOT A VALIDATED EDGE. The 2026-12-09 review of stored
1m SuperTrend round trips found that filtering flips by the 5m EMA12/EMA48
direction separated winners (n=41, +7.95 USDT) from losers (n=56, -95.28
USDT). That split is in-sample and has never been through the frozen
promotion gate in :mod:`app.research.gate`; this member exists to collect
out-of-sample paper evidence, not to claim an edge.

Rules: ``docs/strategies/xau_supertrend.md`` (the base member) plus the trend
gate above. The base class stays untouched; this subclass reuses its
SuperTrend state machine, fixed +-5 USD TP/SL, 60 s cooldown, 0.01 lots and
single-position rule.

Signal flow:
1. Each closed 1m bar is folded into its absolute 5m bucket
   (``open_time // 300_000``). A bucket contributes one EMA input only after
   all five 1m bars have arrived, so a partial bucket never leaks into the
   trend.
2. The inherited 1m SuperTrend decides WHEN a flip happens.
3. The 5m EMA12/EMA48 direction decides WHETHER that flip may trade: a buy
   needs EMA12 > EMA48, a sell needs EMA12 < EMA48. Before 48 completed 5m
   bars (240 one-minute bars) every flip is vetoed.
"""

from __future__ import annotations

from collections import deque
from typing import Any

from ..indicators import ema_last
from ..team.member import MemberContext
from ..team.model import Intent
from .xau_supertrend import XauSuperTrend

#: One 5m bucket, in milliseconds.
TREND_BAR_MS = 300_000
#: Closed 1m bars required to complete one 5m bucket.
TREND_BUCKET_BARS = TREND_BAR_MS // 60_000
#: Completed 5m closes kept for the EMA calculation (~3.5 days).
TREND_MAX_BARS = 1_000
#: One minute, in milliseconds.
ONE_MINUTE_MS = 60_000


class XauSuperTrendV2(XauSuperTrend):
    """1m SuperTrend flips, vetoed unless the 5m EMA12/48 agrees."""

    name = "xau_supertrend_v2_1m"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.trend_gate = bool(self.params.get("trend_gate", True))
        self.trend_ema_fast = int(self.params.get("trend_ema_fast", 12))
        self.trend_ema_slow = int(self.params.get("trend_ema_slow", 48))
        if self.trend_ema_fast <= 0 or self.trend_ema_slow <= 0:
            raise ValueError("trend EMA periods must be positive")

        # 5m aggregation state. Closes are appended only on a complete bucket,
        # so an incomplete/partial bucket can never influence the trend.
        self._trend_closes: deque[float] = deque(maxlen=TREND_MAX_BARS)
        self._trend_bucket_start: int | None = None
        self._trend_bucket: dict[int, float] = {}
        self._trend_last_bar_ms: int | None = None
        #: Bucket of the last COMPLETED 5m bar. A jump of more than one
        #: bucket means whole buckets were missed (socket outage, weekend
        #: gap); the pre-gap closes must not blend into the post-gap EMA.
        self._trend_last_completed_bucket: int | None = None
        #: How many times a data gap forced the 5m EMA to re-warm.
        self._trend_resets = 0

        #: Flips rejected by the trend gate (never emitted as intents).
        self._blocked_flips = 0

    # ------------------------------------------------------------------
    # Hooks
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Replay history through the 1m SuperTrend and the 5m EMA.

        The base warm-up stays the only owner of the 1m state machine, so it
        runs first. The 5m aggregation then consumes the same closed,
        strictly-increasing bars. Warm-up never emits an intent.
        """
        history = list(bars)
        super().warmup(history)
        for bar in history:
            if getattr(bar, "closed", False) is not True:
                continue
            self._feed_trend_bar(bar)

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        """Evaluate one closed 1m bar; apply the 5m gate to any flip."""
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None

        # Feed the 5m aggregator exactly once per bar the base will process.
        self._feed_trend_bar(bar)

        # Snapshot the base's signal bookkeeping so a veto can undo it. A
        # blocked flip is not an entry: it must not start the 60 s cooldown or
        # inflate the signal counter, otherwise a valid flip one bar later
        # would be suppressed by a trade that never happened.
        previous_signal_ms = self._last_signal_ms
        previous_signals = self._signals
        intent = super().on_bar(bar, ctx)
        if intent is None or not self.trend_gate:
            return intent
        if self._trend_allows(intent.side):
            return intent

        self._last_signal_ms = previous_signal_ms
        self._signals = previous_signals
        self._blocked_flips += 1
        self._last_reason = "blocked_trend_gate"
        ctx.log(
            "%s: %s flip vetoed by the 5m trend (%s)",
            self.name,
            intent.side,
            self._trend_label(),
        )
        return None

    # ------------------------------------------------------------------
    # 5m aggregation and trend gate
    # ------------------------------------------------------------------

    def _feed_trend_bar(self, bar: Any) -> None:
        """Fold one closed 1m bar into its absolute 5m bucket.

        Completion requires all five offsets (0..4 minutes) inside the same
        ``open_time // 300_000`` bucket. A partial bucket (startup, a data
        gap, or an out-of-order bar) is discarded rather than closed on fewer
        than five bars.
        """
        open_time = int(bar.open_time)
        if (
            self._trend_last_bar_ms is not None
            and open_time <= self._trend_last_bar_ms
        ):
            return
        self._trend_last_bar_ms = open_time

        bucket = open_time // TREND_BAR_MS * TREND_BAR_MS

        # A gap that skips one or more whole 5m buckets makes the EMA12/48 a
        # blend of pre-gap and post-gap prices for up to 48 completed buckets
        # (~4 h), which would veto new-trend flips. Clear the closes and force
        # a re-warm; the gate stays closed until the trend is ready again.
        if (
            self._trend_last_completed_bucket is not None
            and bucket > self._trend_last_completed_bucket + TREND_BAR_MS
        ):
            self._trend_closes.clear()
            self._trend_last_completed_bucket = None
            self._trend_bucket_start = None
            self._trend_bucket = {}
            self._trend_resets += 1

        if bucket != self._trend_bucket_start:
            self._trend_bucket_start = bucket
            self._trend_bucket = {}
        self._trend_bucket[open_time - bucket] = float(bar.close)

        if len(self._trend_bucket) < TREND_BUCKET_BARS:
            return
        required = {index * ONE_MINUTE_MS for index in range(TREND_BUCKET_BARS)}
        if set(self._trend_bucket) != required:
            return

        # The 5m close is the close of the bucket's final 1m bar (offset 4m).
        final_offset = (TREND_BUCKET_BARS - 1) * ONE_MINUTE_MS
        self._trend_closes.append(self._trend_bucket[final_offset])
        self._trend_last_completed_bucket = bucket
        self._trend_bucket_start = None
        self._trend_bucket = {}

    def _trend_values(self) -> tuple[float | None, float | None]:
        """(EMA fast, EMA slow) on completed 5m closes, or ``(None, None)``."""
        closes = list(self._trend_closes)
        if len(closes) < self.trend_ema_slow:
            return None, None
        fast = ema_last(closes, self.trend_ema_fast)
        slow = ema_last(closes, self.trend_ema_slow)
        if fast is None or slow is None:
            return None, None
        return fast, slow

    def _trend_label(self) -> str:
        """``bull``/``bear``/``flat`` when ready, otherwise ``warmup``."""
        fast, slow = self._trend_values()
        if fast is None or slow is None:
            return "warmup"
        if fast > slow:
            return "bull"
        if fast < slow:
            return "bear"
        return "flat"

    def _trend_allows(self, side: str) -> bool:
        """True when ``side`` agrees with the 5m trend (or the gate is off)."""
        if not self.trend_gate:
            return True
        fast, slow = self._trend_values()
        if fast is None or slow is None:
            return False
        if side == "buy":
            return fast > slow
        if side == "sell":
            return fast < slow
        return False

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        info = super().state()
        fast, slow = self._trend_values()
        info.update(
            {
                "trend_5m": self._trend_label(),
                "trend_ready": fast is not None and slow is not None,
                "trend_5m_fast": fast,
                "trend_5m_slow": slow,
                "bars_5m": len(self._trend_closes),
                "trend_resets": self._trend_resets,
                "signals": self._signals,
                "blocked_flips": self._blocked_flips,
                "last_reason": self._last_reason,
            }
        )
        return info
