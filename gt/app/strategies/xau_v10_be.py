"""XAUUSD v10 + early breakeven stop (V10-BE) team member.

Rules: ``docs/strategies/xau_v10_be.md`` (confirmed 2026-12-17).

This subclass keeps every entry, stop/target geometry, position-size and
repeat-entry rule of :class:`~app.strategies.xau_v10.XauV10` untouched and
adds one management stage (Stage 1a) ahead of the existing 0.5R ladder:

1. Trigger once the peak floating profit reaches ``be_trigger_r`` (default
   0.20R).  The peak is the larger of the sampled mark ``pnl_r`` and the
   engine's true maximum favourable excursion ``mfe_usd``, so a spike between
   the runner's 5 s position polls is not missed.
2. Tighten the exchange-native stop to ``entry +/- be_buffer_usd`` (default
   0.12 USD for 0.01 lot = 1 oz: covers the ~0.06 USD round-trip commission
   plus spread/slippage).  Stops only ever tighten; TP is passed through.
3. If the mark has already crossed back through that breakeven level when
   the trigger is seen, close at market (``breakeven_market``) instead of
   sending an invalid stop on the wrong side of the price.
4. Everything else is inherited unchanged: Stage 5 emergency close, Stage 1b
   rebound exit (still requires pnl_r >= 0.5), the 0.5R/1.0R/1.5R profit-lock
   ladder, Stage 2/3 trailing and Stage 4 TP.  At 0.5R the ladder locks
   +0.3R (1.4-2.7 USD for the current risk sizes), far above the 0.12 USD
   breakeven buffer, so it naturally takes over.

The old ``XauV10`` class is deliberately not modified (strategy versioning
rule: keep the old implementation intact for backtests and A/B comparison).
"""

from __future__ import annotations

from typing import Any

from ..indicators import atr
from ..team.member import MemberContext
from .xau_v10 import XauV10


class XauV10BE(XauV10):
    """v10 member with an early fee-covered breakeven stop."""

    name = "xau_v10_5m_1m_be"

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)
        self.be_trigger_r = float(self.params.get("be_trigger_r", 0.20))
        self.be_buffer_usd = float(self.params.get("be_buffer_usd", 0.12))

    # ------------------------------------------------------------------
    # Position management (mirrors XauV10.on_position + Stage 1a)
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

        # Stage 5 (inherited): emergency close first.
        if self._stage5(side):
            self._close(pid, ctx, "stage5")
            return

        # Stage 1b (inherited): rebound exit after 0.5R.
        if pnl_r >= 0.5 and self._stage1b(side):
            self._close(pid, ctx, "stage1b_rebound")
            return

        # Stage 1a (new): early fee-covered breakeven once the peak reaches
        # be_trigger_r.  The engine's mfe_usd captures a spike that happened
        # between position polls; quantity/quanto_multiplier are absent in
        # some test contexts and fall back to the sampled mark only.
        peak_r = pnl_r
        mfe_usd = float(position.get("mfe_usd") or 0.0)
        risk_usd = (
            risk0
            * float(position.get("quantity") or 0.0)
            * float(position.get("quanto_multiplier") or 0.0)
        )
        if mfe_usd > 0.0 and risk_usd > 0.0:
            peak_r = max(peak_r, mfe_usd / risk_usd)

        be_sl: float | None = None
        if peak_r >= self.be_trigger_r:
            be_sl = entry + sign * self.be_buffer_usd
            # A stop on the wrong side of the mark is invalid (and would
            # pre-trigger).  When the market already crossed back through
            # the breakeven level after the peak, realise the breakeven
            # outcome at market instead.
            safe_side = (
                px > be_sl + 1e-9 if sign > 0.0 else px < be_sl - 1e-9
            )
            if not safe_side:
                self._close(pid, ctx, "breakeven_market")
                return

        current_sl = float(memo["last_sl"])
        a1 = atr(self._m1, self.atr_period)
        if a1 is None or a1 <= 0.0:
            return

        # Stage 1 ladder (inherited).
        ladder_sl = self._ladder_sl(side, entry, risk0, pnl_r)
        # Stage 3 then Stage 2 trailing (inherited).
        trailing_sl = self._trailing_sl(side, entry, px, current_sl, a1)

        # Tightest candidate wins: long takes max, short takes min.
        candidate: float | None = None
        for value in (ladder_sl, trailing_sl, be_sl):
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
        # The ladder and the early-breakeven lock may cross the anti-sweep
        # gap when they improve by >= 0.1 A1; a plain trailing stop needs
        # 0.3 A1 (the gap check inside _trailing_sl already applied).
        is_ladder_or_be = (
            (ladder_sl is not None and candidate == ladder_sl)
            or (be_sl is not None and candidate == be_sl)
        )
        allowed = 0.1 if is_ladder_or_be else 0.3
        if improvement < allowed * a1:
            return

        tp = float(memo.get("tp") or 0.0)
        try:
            if ctx.modify_sl_tp is not None:
                ctx.modify_sl_tp(pid, sl_price=candidate, tp_price=tp or None)
                memo["last_sl"] = candidate
                if be_sl is not None and candidate == be_sl:
                    self._last_reason = "modify_be"
                elif ladder_sl is not None and candidate == ladder_sl:
                    self._last_reason = "modify_ladder"
                else:
                    self._last_reason = "modify_trail"
                ctx.log(
                    "%s: modify %s sl %.2f -> %.2f (px=%.2f pnlR=%.2f "
                    "peakR=%.2f)",
                    self.name,
                    pid,
                    current_sl,
                    candidate,
                    px,
                    pnl_r,
                    peak_r,
                )
            else:
                ctx.log(
                    "%s: no modify_sl_tp capability; ladder skipped", self.name
                )
        except Exception as exc:  # pragma: no cover - defensive
            ctx.log("%s: modify failed: %s", self.name, exc)

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        out = super().state()
        out.update(
            {
                "version": "v10_be",
                "be_trigger_r": self.be_trigger_r,
                "be_buffer_usd": self.be_buffer_usd,
            }
        )
        return out
