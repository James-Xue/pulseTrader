"""XAUUSD YSB ``fade_short`` — upper-edge range mean-reversion short member.

Rules: ``docs/strategies/xau_fade_short.md`` (2026-12-21).

This member implements the ``fade_short`` branch of the 2026-12-18 YSB
manual-order research on closed 1-minute bars.  The research's 5-day tick
window evaluated the same signal conditions at the first tick after each 1m
bar close ("bar-close" cadence); the team framework delivers closed 1m bars
only, so the signal cadence matches while the range/move features use the
research's documented bar approximation:

* ``pos30`` — position of the bar close in the rolling 30-bar high/low range
  (bar highs/lows, inclusive of the current bar); 0.5 when the range is zero.
* ``rsi14`` — Wilder RSI(14) of bar closes.
* ``move_5m`` — ``close[i] - close[i - 5]`` in USD.
* ``mid_vs_ema50`` — ``close[i] - EMA50(closes)`` in USD.

Entry conditions (short only, one position at a time):
  pos30 >= pos_min (0.60), rsi14 >= rsi_min (52.0),
  move_5m >= move_5m_min (0.20), close - EMA50 <= ema50_max (4.0).

Exit: exchange-native TP ``entry - 1.0`` / SL ``entry + 1.5`` USD, plus a
300 s market time stop evaluated in :meth:`on_position`.  After a position
closes there is a 120 s cooldown and the entry condition must print a full
false bar before the next signal is accepted (the bar analogue of the
research's 30 s false-run reset).

Session filter (Beijing, UTC+8), evaluated at the bar's CLOSE time:
[10:00, 12:00), [13:30, 16:45), [21:00, 24:00).  The research's tick base
mask also required bid/ask spread <= 0.15 USD and a non-degenerate last bar;
the latter is checked here, while bid/ask is not exposed to team members.

The member never places orders itself: :meth:`on_bar` returns an
:class:`~app.team.model.Intent`, and the team leader runs the approval chain
and places the order.

The 2026-12-18 research warned that this rule is sample-internal (5-day tick
window +21.52 USD) and strongly negative on the 3.5-month HistData 1m sample
(-356.06 USD); the operator explicitly chose to add it to the team for live
observation on 2026-12-21.  Do not treat this implementation as a validated
edge.
"""

from __future__ import annotations

from collections import deque
from typing import Any

from ..indicators import ema_last, rsi
from ..team.member import MemberContext, MemberTrader
from ..team.model import Intent

MAX_BARS = 500

#: Beijing-time (UTC+8) active sessions in minutes of day, half-open.
SESSION_WINDOWS_MIN: tuple[tuple[int, int], ...] = (
    (10 * 60, 12 * 60),
    (13 * 60 + 30, 16 * 60 + 45),
    (21 * 60, 24 * 60),
)
BEIJING_OFFSET_MS = 8 * 3_600_000
BAR_MS = 60_000


class XauFadeShort(MemberTrader):
    """Upper-edge range fade short, fixed USD TP/SL and a 300 s time stop."""

    name = "xau_fade_short"
    symbol = "XAUUSD"
    market_type = "cfd"
    priority = 30

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        super().__init__(params)

        # Entry thresholds (defaults are the research's fade_short values).
        self.pos_min = float(self.params.get("pos_min", 0.60))
        self.rsi_period = int(self.params.get("rsi_period", 14))
        self.rsi_min = float(self.params.get("rsi_min", 52.0))
        self.move_bars = int(self.params.get("move_bars", 5))
        self.move_5m_min = float(self.params.get("move_5m_min", 0.20))
        self.ema_period = int(self.params.get("ema_period", 50))
        self.ema50_max = float(self.params.get("ema50_max", 4.0))
        self.range_bars = int(self.params.get("range_bars", 30))
        self.min_bars = int(
            self.params.get("min_bars", max(50, self.ema_period))
        )

        # Exit / sizing parameters.
        self.lots = float(
            self.params.get("lots", self.params.get("quantity_lots", 0.01))
        )
        self.tp_usd = float(self.params.get("tp_usd", 1.0))
        self.sl_usd = float(self.params.get("sl_usd", 1.5))
        self.max_hold_ms = int(
            float(self.params.get("max_hold_s", 300.0)) * 1000.0
        )
        self.cooldown_ms = int(
            float(self.params.get("cooldown_s", 120.0)) * 1000.0
        )
        self.reset_ms = int(float(self.params.get("reset_s", 30.0)) * 1000.0)

        self._bars: deque[Any] = deque(maxlen=MAX_BARS)
        self._last_bar_ms: int | None = None
        self._had_position = False
        self._last_close_ms: int | None = None
        self._pending_close_ms: int | None = None
        self._armed = True
        self._closing: set[str] = set()
        self._signals = 0
        self._last_reason = ""
        self._last_metrics: dict[str, Any] = {}

    # ------------------------------------------------------------------
    # Hooks
    # ------------------------------------------------------------------

    def warmup(self, bars: list[Any]) -> None:
        """Seed the bar history without emitting any intent.

        Warm-up is state-only: replaying history must never open a position.
        A warm-up bar must be closed and strictly newer than the last bar
        already stored.
        """
        for bar in bars:
            if getattr(bar, "closed", False) is not True:
                continue
            open_ms = int(getattr(bar, "open_time", 0) or 0)
            if open_ms <= 0:
                continue
            if self._last_bar_ms is not None and open_ms <= self._last_bar_ms:
                continue
            self._bars.append(bar)
            self._last_bar_ms = open_ms

        self._had_position = False
        self._last_close_ms = None
        self._pending_close_ms = None
        self._armed = True
        self._closing.clear()
        self._last_metrics = self._snapshot() or {}

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        """Evaluate one CLOSED 1m bar at its close; never trade while open."""
        if getattr(bar, "closed", False) is not True:
            return None
        open_ms = int(getattr(bar, "open_time", 0) or 0)
        if open_ms <= 0 or self._last_bar_ms == open_ms:
            return None
        if self._last_bar_ms is not None and open_ms < self._last_bar_ms:
            return None
        self._last_bar_ms = open_ms

        self._bars.append(bar)
        close_ms = int(
            getattr(bar, "close_time", 0) or (open_ms + BAR_MS)
        )

        # 1. Track the position lifecycle so cooldown starts on the first bar
        #    observed after the position leaves the book.
        has_position = bool(ctx.positions)
        exit_detected = False
        if self._had_position and not has_position:
            anchor = self._pending_close_ms
            self._last_close_ms = anchor if anchor is not None else close_ms
            self._pending_close_ms = None
            self._armed = False
            exit_detected = True
        elif self._had_position and has_position:
            self._pending_close_ms = None
        self._had_position = has_position

        # Drop close-guard entries for positions that are no longer listed.
        if self._closing:
            live_ids = {
                str(p.get("position_id") or "") for p in ctx.positions
            }
            self._closing.intersection_update(live_ids)

        snapshot = self._snapshot()
        self._last_metrics = snapshot or {}
        if exit_detected:
            # The exit-detection bar starts the cooldown/reset cycle; it is
            # not itself a candidate for a new entry.
            self._last_reason = "cooldown"
            return None
        if has_position:
            # The single-position rule: no new entries while a position is
            # still open.  The leader also enforces max_open_positions.
            self._last_reason = "in_position" if snapshot is not None else "warmup"
            return None

        if snapshot is None:
            self._last_reason = "warmup"
            return None

        signal = snapshot["signal_ready"]
        if not signal:
            # Any flat bar without a live setup satisfies the reset condition
            # (one full false bar after an exit, the bar analogue of the
            # research's 30 s false run).
            self._armed = True
            self._last_reason = snapshot["invalid_reason"] or "no_setup"
            return None

        if not self._armed:
            self._last_reason = "reset_wait"
            return None
        if (
            self._last_close_ms is not None
            and close_ms - self._last_close_ms < self.cooldown_ms
        ):
            self._last_reason = "cooldown"
            return None

        # 2. All conditions hold: emit a short intent at the bar close.
        #    SL/TP are fixed USD distances; the engine/venue owns the exit
        #    trigger and on_position handles the 300 s time stop.
        close = float(snapshot["close"])
        sl_price = round(close + self.sl_usd, 8)
        tp_price = round(close - self.tp_usd, 8)
        if sl_price <= close or tp_price >= close or tp_price <= 0.0:
            self._last_reason = "bad_geometry"
            return None

        self._armed = False
        self._signals += 1
        self._last_reason = "fade_short_entry"
        ctx.log(
            "%s: short entry=%.2f sl=%.2f tp=%.2f pos30=%.2f rsi=%.1f "
            "move5m=%.2f vs_ema50=%.2f",
            self.name,
            close,
            sl_price,
            tp_price,
            snapshot["pos30"],
            snapshot["rsi14"],
            snapshot["move_5m"],
            snapshot["mid_vs_ema50"],
        )
        return Intent(
            symbol=self.symbol,
            side="sell",
            quantity=self.lots,
            sl_price=sl_price,
            tp_price=tp_price,
            reason="fade_short_edge_short",
        )

    def on_position(self, position: dict[str, Any], ctx: MemberContext) -> None:
        """Apply the 300 s market time stop; TP/SL live on the venue."""
        pid = str(position.get("position_id") or "")
        if not pid or pid in self._closing:
            return
        open_ms = int(position.get("open_time") or 0)
        now_ms = int(ctx.now_ms or 0)
        if open_ms <= 0 or now_ms <= 0:
            return
        if now_ms - open_ms < self.max_hold_ms:
            return
        if ctx.close_position is None:
            return

        self._closing.add(pid)
        self._pending_close_ms = now_ms
        self._last_reason = "max_hold"
        ctx.log(
            "%s: time stop close %s held=%ds >= %ds",
            self.name,
            pid,
            int((now_ms - open_ms) / 1000),
            int(self.max_hold_ms / 1000),
        )
        try:
            ctx.close_position(pid)
        except Exception as exc:  # noqa: BLE001 - keep the position for retry
            self._closing.discard(pid)
            self._pending_close_ms = None
            ctx.log("%s: time stop close failed: %s", self.name, exc)

    def state(self) -> dict[str, Any]:
        metrics = self._last_metrics
        return {
            "name": self.name,
            "bars": len(self._bars),
            "signals": self._signals,
            "armed": self._armed,
            "last_reason": self._last_reason,
            "pos30": metrics.get("pos30"),
            "rsi14": metrics.get("rsi14"),
            "move_5m": metrics.get("move_5m"),
            "mid_vs_ema50": metrics.get("mid_vs_ema50"),
            "in_session": metrics.get("in_session"),
            "signal_ready": metrics.get("signal_ready"),
            "lots": self.lots,
            "tp_usd": self.tp_usd,
            "sl_usd": self.sl_usd,
        }

    # ------------------------------------------------------------------
    # Feature / condition evaluation
    # ------------------------------------------------------------------

    def _snapshot(self) -> dict[str, Any] | None:
        """Compute causal bar-close features or None while still warming up."""
        required = max(
            self.min_bars,
            self.ema_period,
            self.range_bars,
            self.move_bars + 1,
            self.rsi_period + 1,
        )
        if len(self._bars) < required:
            return None

        bars = list(self._bars)
        closes = [float(b.close) for b in bars]
        close = closes[-1]
        rsi_value = rsi(closes, self.rsi_period)
        ema50 = ema_last(closes, self.ema_period)
        if rsi_value is None or ema50 is None:
            return None

        window = bars[-self.range_bars :]
        hi30 = max(float(b.high) for b in window)
        lo30 = min(float(b.low) for b in window)
        range30 = hi30 - lo30
        pos30 = (close - lo30) / range30 if range30 > 0.0 else 0.5
        move_5m = close - closes[-1 - self.move_bars]
        vs_ema50 = close - float(ema50)

        open_times = [int(b.open_time) for b in bars]
        close_ms = self._close_ms(bars[-1])
        last_high = float(bars[-1].high)
        last_low = float(bars[-1].low)

        # Base mask adapted from the research's 1m-bar model: valid geometry,
        # contiguous previous bar and a gap-free 30-bar range window, then
        # the Beijing session evaluated at the bar close.
        geometry_ok = last_high > last_low
        contig_prev = (
            len(open_times) >= 2
            and open_times[-1] - open_times[-2] == BAR_MS
        )
        contig30 = (
            open_times[-1] - open_times[-self.range_bars]
            == (self.range_bars - 1) * BAR_MS
        )
        in_session = self._in_session(close_ms)

        invalid_reason = ""
        if not geometry_ok:
            invalid_reason = "bad_bar"
        elif not contig_prev or not contig30:
            invalid_reason = "gap"
        elif not in_session:
            invalid_reason = "out_of_session"

        signal_ready = (
            not invalid_reason
            and pos30 >= self.pos_min
            and rsi_value >= self.rsi_min
            and move_5m >= self.move_5m_min
            and vs_ema50 <= self.ema50_max
        )

        return {
            "close": close,
            "close_ms": close_ms,
            "pos30": float(pos30),
            "range30": float(range30),
            "hi30": float(hi30),
            "lo30": float(lo30),
            "rsi14": float(rsi_value),
            "ema50": float(ema50),
            "move_5m": float(move_5m),
            "mid_vs_ema50": float(vs_ema50),
            "in_session": bool(in_session),
            "contig_prev": bool(contig_prev),
            "contig30": bool(contig30),
            "invalid_reason": invalid_reason,
            "signal_ready": bool(signal_ready),
        }

    @staticmethod
    def _close_ms(bar: Any) -> int:
        open_ms = int(getattr(bar, "open_time", 0) or 0)
        return int(getattr(bar, "close_time", 0) or (open_ms + BAR_MS))

    @staticmethod
    def _in_session(ts_ms: int) -> bool:
        """True when the Beijing (UTC+8) time falls in a research session."""
        local_ms = int(ts_ms) + BEIJING_OFFSET_MS
        minute = (local_ms // BAR_MS) % 1440
        return any(start <= minute < end for start, end in SESSION_WINDOWS_MIN)
