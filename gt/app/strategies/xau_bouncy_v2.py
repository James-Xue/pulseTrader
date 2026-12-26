"""XAUUSD Bouncy V2 — stricter range entries plus a per-UTC-day cap.

The 2026-11-26 backtest of the 1m Bouncy member was NO EDGE (−7.59 bp/trade,
t=−56.26, 2,132 trades): it faded almost every edge touch and 2,046 of those
trades stopped out. The documented follow-up (docs/strategies/xau_bouncy.md
§11) was to reduce frequency before running another grid: more extreme RSI,
a narrower edge band, a wider cooldown and a daily entry cap.

This subclass applies exactly those knobs as defaults and leaves every other
mechanic (structural SL/TP, the 1R target check, trailing stop, max_risk_usd,
0.01 lots) inherited and untouched. It is a research/paper candidate, not a
validated edge: the frozen research gate still decides promotion.

Daily-cap semantics: a slot is charged only after the leader accepts and
submits the entry intent returned by ``on_bar`` (``on_entry_accepted``).
Plans rejected by ``_build_intent`` (geometry, minimum risk, R:R) never
return an intent, and intents the leader rejects (team pause, stale data,
risk/budget caps, engine veto) never trigger the hook, so neither consumes
the day. The first implementation charged inside the plan check and could
lock the member out with zero fills; charging at intent creation could also
burn all six slots on leader-rejected signals (observed 2026-12-22). The
count is per UTC date and resets lazily.
"""

from __future__ import annotations

from typing import Any

from ..team.member import MemberContext
from ..team.model import Intent
from .ema_macd_rsi import Snapshot
from .xau_bouncy import XauBouncy

#: UTC day length in milliseconds (Unix epoch days are UTC days).
DAY_MS = 86_400_000

#: V2 defaults, applied only when the caller/config does not override them.
V2_DEFAULTS: dict[str, Any] = {
    "rsi_oversold": 30.0,
    "rsi_overbought": 70.0,
    "edge_frac": 0.10,
    "range_max_usd": 20.0,
    "cooldown_sec": 900,
}


class XauBouncyV2(XauBouncy):
    """Range member with stricter entry defaults and a daily entry cap."""

    name = "xau_bouncy_v2_1m"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        merged = dict(params or {})
        for key, value in V2_DEFAULTS.items():
            merged.setdefault(key, value)
        super().__init__(merged)

        # 0 disables entries (every plan is rejected); negative is treated as
        # 0 so a malformed config fails safe rather than trading unbounded.
        self.max_trades_per_day = max(
            0, int(self.params.get("max_trades_per_day", 6))
        )
        self._entries_day: int | None = None
        self._entries_today = 0

    # ------------------------------------------------------------------
    # Entry gate
    # ------------------------------------------------------------------

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        """Run the inherited bar loop and gate entries on the daily cap.

        The base ``on_bar`` counts nothing; its ``_entry_plan`` is called
        before ``_build_intent`` applies geometry/risk, so charging the cap
        there would let six rejected plans consume the whole day. This copy
        keeps the base's aggregation/cooldown/warm-up semantics, checks the
        cap before the plan, and leaves the actual charge to
        :meth:`on_entry_accepted` once the leader accepts the intent.
        """
        if getattr(bar, "closed", False) is not True:
            return None
        if self._last_bar_ms == int(bar.open_time):
            return None
        self._last_bar_ms = int(bar.open_time)

        # 1. Track the position lifecycle exactly like the base so the
        #    cooldown starts on the first bar after a close.
        has_position = bool(ctx.positions)
        if self._had_position and not has_position:
            self._last_close_ms = int(
                getattr(bar, "close_time", int(bar.open_time) + 60_000)
            )
        self._had_position = has_position

        # 2. Fold the bar into the signal timeframe (1m for this member) and
        #    evaluate only completed buckets.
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

            # 3. UTC-day bookkeeping: reset lazily, then enforce the cap
            #    before spending any work on the inherited range rule.
            day = self._utc_day(int(getattr(aggregated, "open_time", 0)))
            if day != self._entries_day:
                self._entries_day = day
                self._entries_today = 0
            if self._entries_today >= self.max_trades_per_day:
                self._last_reason = "daily_cap"
                ctx.log(
                    "%s: daily cap %d reached for UTC day %d; plan rejected",
                    self.name,
                    self.max_trades_per_day,
                    day,
                )
                continue

            # 4. Return the intent without charging the cap: the leader may
            #    still reject it (team pause, risk caps, engine veto). The
            #    slot is charged in on_entry_accepted after acceptance.
            plan = self._entry_plan(snapshot, ctx)
            if plan is None:
                continue
            intent = self._build_intent(plan, snapshot, ctx)
            if intent is not None:
                return intent
        return None

    def on_entry_accepted(self) -> None:
        """Charge one daily slot after the leader accepts the entry."""
        self._entries_today += 1

    def _entry_plan(
        self, snapshot: Snapshot, ctx: MemberContext
    ) -> dict[str, Any] | None:
        """Apply the inherited range rule; the cap lives in :meth:`on_bar`."""
        return super()._entry_plan(snapshot, ctx)

    @staticmethod
    def _utc_day(open_time_ms: int) -> int:
        """UTC day index; epoch days start at 00:00 UTC."""
        return int(open_time_ms) // DAY_MS

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        info = super().state()
        info.update(
            {
                "name": self.name,
                "rsi_oversold": self.rsi_oversold,
                "rsi_overbought": self.rsi_overbought,
                "edge_frac": self.edge_frac,
                "range_max_usd": self.range_max_usd,
                "cooldown_sec": self.cooldown_ms // 1000,
                "max_trades_per_day": self.max_trades_per_day,
                "entries_today": self._entries_today,
                "utc_day": self._entries_day,
                "signals": self._signals,
                "last_reason": self._last_reason,
            }
        )
        return info
