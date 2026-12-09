"""BTC 5m trend breakout — implementation of docs/strategies/btc_5m_trend.md.

The runner pushes CLOSED 1-minute bars, so this object aggregates five of them
into one 5-minute bar (aligned to the 5-minute boundary) and decides on that.
The specification, parameters and acceptance gate live in the Markdown document;
this file must stay a literal translation of it, not a place to experiment.

Design constraints it inherits from the 2026-11-16/17 review:

* no per-bar trading: a volatility gate only lets it act when ATR covers the
  round-trip cost several times over;
* holds are hours long (up to 48 five-minute bars), so the fixed cost is a
  small share of the move;
* a higher-timeframe trend filter (EMA12/EMA48) before a breakout entry;
* every order is an explicit market order, attributed ``btc_5m_trend:<seq>``;
* the engine's position snapshot is the last word before any entry, and only
  rows the engine attributed to this strategy may become the exit target.
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any, TYPE_CHECKING

from .base import StrategyBase
from ..pt_control import Kline, PtConnectionError, PtRpcError

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext

FIVE_MIN_MS = 300_000
DAY_MS = 86_400_000
OUTCOME_UNKNOWN_CODE = 9107


def _is_ambiguous_outcome(exc: BaseException) -> bool:
    """True when an order call may still have reached the exchange."""
    if isinstance(exc, (PtConnectionError, TimeoutError)):
        return True
    if isinstance(exc, PtRpcError):
        code = exc.data.get("code") if isinstance(exc.data, dict) else None
        try:
            return OUTCOME_UNKNOWN_CODE == int(code)
        except (TypeError, ValueError):
            return False
    return False


def _ema(previous: float | None, price: float, period: int) -> float:
    """Exponential moving average seeded with the first value."""
    if previous is None:
        return price
    alpha = 2.0 / (period + 1.0)
    return price * alpha + previous * (1.0 - alpha)


class Btc5mTrend(StrategyBase):
    """5m trend-filtered breakout with ATR stops; see the Markdown spec."""

    name = "btc_5m_trend"
    symbols = ["BTC_USDT"]
    market_type = "futures"
    quanto_multiplier = 0.0001

    # --- parameters (pre-declared in docs/strategies/btc_5m_trend.md) -----
    ema_fast = 12
    ema_slow = 48
    atr_period = 14
    breakout_bars = 12
    warmup_bars = 60
    min_atr_bp = 25.0
    stop_atr = 2.0
    take_profit_atr = 4.0
    max_hold_bars = 48
    max_trades_per_day = 12
    max_session_loss_usdt = 1.0
    max_fill_wait_bars = 3
    contracts = 1

    def __init__(self) -> None:
        # 1-minute aggregation state.
        self._bucket: int | None = None
        self._agg: dict[str, float] | None = None

        # Closed 5-minute history and indicators.
        self._highs: list[float] = []
        self._lows: list[float] = []
        self._closes: list[float] = []
        self._trs: list[float] = []
        self._prev_close: float | None = None
        self._ema_fast_value: float | None = None
        self._ema_slow_value: float | None = None
        self._bars_seen = 0

        # Position state.
        self._side: str | None = None
        self._entry: float | None = None
        self._stop: float | None = None
        self._take_profit: float | None = None
        self._entry_atr: float | None = None
        self._position_id: str | None = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0
        self._retired_ids: set[str] = set()

        # Brakes.
        self._day_key: int | None = None
        self._trades_today = 0
        self._session_stopped = False
        self.last_exit_reason: str | None = None

    # -- hooks -------------------------------------------------------------

    def on_start(self, ctx: RunContext) -> None:
        ctx.log(
            "%s: 5m trend breakout ema=%d/%d atr=%d breakout=%d "
            "gate=%.0fbp stop=%.0fATR tp=%.0fATR hold<=%d",
            self.name, self.ema_fast, self.ema_slow, self.atr_period,
            self.breakout_bars, self.min_atr_bp, self.stop_atr,
            self.take_profit_atr, self.max_hold_bars,
        )
        # Seed the indicators from history so the object can trade at once
        # instead of waiting five hours for 60 live 5-minute bars.
        self._preload_history(ctx)

    def _preload_history(self, ctx: RunContext) -> None:
        """Fill the 5m history from the engine's kline snapshot.

        Read-only: the bars only feed the indicators, no entry is evaluated on
        them (that would fire stale signals for a move that already happened).
        Only COMPLETE 5-minute buckets (five 1m bars) are used, so the partial
        current bucket cannot seed a half-formed bar.
        """
        get_market = getattr(ctx, "get_market", None)
        if get_market is None:
            return
        try:
            snapshot = get_market(self.symbols[0], self.market_type, klines=500)
        except Exception as exc:  # noqa: BLE001 - warmup must never abort start
            ctx.log("%s: warmup preload failed (%s) — using live warmup",
                    self.name, exc)
            return

        bars = snapshot.get("klines") if isinstance(snapshot, Mapping) else None
        if not isinstance(bars, list):
            ctx.log("%s: warmup preload returned no klines", self.name)
            return

        buckets: dict[int, dict[str, float]] = {}
        counts: dict[int, int] = {}
        for raw in bars:
            if not isinstance(raw, Mapping) or not raw.get("closed", True):
                continue
            try:
                open_time = int(raw["open_time"])
                open_price = float(raw["open"])
                high = float(raw["high"])
                low = float(raw["low"])
                close = float(raw["close"])
            except (TypeError, ValueError, KeyError):
                continue
            bucket = open_time - (open_time % FIVE_MIN_MS)
            agg = buckets.get(bucket)
            if agg is None:
                buckets[bucket] = {
                    "open": open_price, "high": high, "low": low, "close": close,
                }
                counts[bucket] = 1
            else:
                agg["high"] = max(agg["high"], high)
                agg["low"] = min(agg["low"], low)
                agg["close"] = close
                counts[bucket] += 1

        complete = [b for b in sorted(buckets) if counts[b] == 5]
        keep = complete[-(self.warmup_bars + self.atr_period + self.breakout_bars):]
        for bucket in keep:
            agg = buckets[bucket]
            self._update_indicators(agg["high"], agg["low"], agg["close"])

        ctx.log("%s: preloaded %d closed 5m bars from %d 1m bars "
                "(bars_seen=%d, warmup=%d)",
                self.name, len(keep), len(bars), self._bars_seen, self.warmup_bars)

    def on_bar(self, bar: Kline, ctx: RunContext) -> None:
        # 0. Roll the daily trade counter on the bar's UTC day.
        day_key = bar.open_time // DAY_MS
        if day_key != self._day_key:
            self._day_key = day_key
            self._trades_today = 0

        # 1. Aggregate the 1m bar into its 5-minute bucket.
        bucket = bar.open_time - (bar.open_time % FIVE_MIN_MS)
        if self._bucket is None:
            self._bucket = bucket
            self._agg = {
                "open": bar.open, "high": bar.high, "low": bar.low,
                "close": bar.close, "volume": bar.volume,
            }
            return

        if bucket == self._bucket:
            agg = self._agg
            agg["high"] = max(agg["high"], bar.high)
            agg["low"] = min(agg["low"], bar.low)
            agg["close"] = bar.close
            agg["volume"] += bar.volume
            return

        # 2. A new bucket started: the previous 5m bar is final.
        finished = self._agg
        self._bucket = bucket
        self._agg = {
            "open": bar.open, "high": bar.high, "low": bar.low,
            "close": bar.close, "volume": bar.volume,
        }
        self._on_five_minute(finished, ctx)

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        """Adopt the engine's fill and lock the ATR levels."""
        if str(position.get("symbol") or "") not in self.symbols:
            return
        if str(position.get("market_type") or "") != self.market_type:
            return
        if not str(position.get("strategy_id") or "").startswith(f"{self.name}:"):
            return

        row_side = str(position.get("side") or "")
        if self._side is None:
            if row_side not in ("buy", "sell"):
                return
            self._side = row_side
            ctx.log("%s: re-adopted %s side=%s", self.name,
                    position.get("position_id"), row_side)
        elif row_side and row_side != self._side:
            return

        position_id = str(position.get("position_id") or "")
        if not position_id or position_id in self._retired_ids:
            return
        if self._position_id is not None and position_id != self._position_id:
            return
        self._position_id = position_id
        self._seen_position = True

        entry = float(position.get("entry_price") or 0.0)
        if self._levels_locked or entry <= 0.0 or self._entry_atr is None:
            return
        direction = 1.0 if "buy" == self._side else -1.0
        self._entry = entry
        self._stop = entry - direction * self.stop_atr * self._entry_atr
        self._take_profit = entry + direction * self.take_profit_atr * self._entry_atr
        self._levels_locked = True
        ctx.log("%s: fill adopted entry=%.2f stop=%.2f tp=%.2f id=%s",
                self.name, entry, self._stop, self._take_profit, position_id)

    def on_stop(self, ctx: RunContext) -> None:
        ctx.log("%s: stopping — last_exit=%s bars_seen=%d trades_today=%d",
                self.name, self.last_exit_reason, self._bars_seen, self._trades_today)

    # -- 5-minute decision -------------------------------------------------

    def _on_five_minute(self, agg: dict[str, float], ctx: RunContext) -> None:
        # 1. Update indicators on the closed 5m bar.
        self._update_indicators(agg["high"], agg["low"], agg["close"])

        # 2. Manage an open position first.
        if self._side is not None:
            self._manage(agg["high"], agg["low"], agg["close"], ctx)
            return

        # 3. Flat: evaluate an entry.
        self._maybe_enter(agg["close"], ctx)

    def _update_indicators(self, high: float, low: float, close: float) -> None:
        """Fold one closed 5m bar into ATR, EMAs and the breakout window."""
        true_range = (
            high - low if self._prev_close is None
            else max(high - low, abs(high - self._prev_close), abs(low - self._prev_close))
        )
        self._trs.append(true_range)
        if len(self._trs) > self.atr_period:
            self._trs.pop(0)
        self._prev_close = close
        self._ema_fast_value = _ema(self._ema_fast_value, close, self.ema_fast)
        self._ema_slow_value = _ema(self._ema_slow_value, close, self.ema_slow)
        self._highs.append(high)
        self._lows.append(low)
        self._closes.append(close)
        for series in (self._highs, self._lows, self._closes):
            if len(series) > 400:
                del series[:-400]
        self._bars_seen += 1

    def _atr(self) -> float | None:
        if len(self._trs) < self.atr_period:
            return None
        return sum(self._trs) / len(self._trs)

    def _maybe_enter(self, close: float, ctx: RunContext) -> None:
        if self._bars_seen < self.warmup_bars:
            return
        if self._session_stopped:
            return

        # Engine truth: never stack a second order on a live row.
        for position in ctx.positions():
            if str(position.get("symbol") or "") not in self.symbols:
                continue
            if str(position.get("position_id") or "") in self._retired_ids:
                continue
            if str(position.get("strategy_id") or "").startswith(f"{self.name}:"):
                self.on_position(position, ctx)
            else:
                ctx.log("%s: engine still lists %s — not entering",
                        self.name, position.get("position_id"))
            return

        # Session loss cap.
        net = self._session_net(ctx)
        if net <= -abs(self.max_session_loss_usdt):
            self._session_stopped = True
            ctx.log("%s: session loss cap (net=%.4f), no new entries", self.name, net)
            return

        # Daily trade cap.
        if self._trades_today >= self.max_trades_per_day:
            return

        # Volatility gate: the typical 5m range must dwarf the round trip.
        atr = self._atr()
        if atr is None or close <= 0.0:
            return
        if atr / close * 10_000.0 < self.min_atr_bp:
            return

        # Trend filter + breakout confirmation.
        if self._ema_fast_value is None or self._ema_slow_value is None:
            return
        window_high = max(self._highs[-self.breakout_bars - 1:-1])
        window_low = min(self._lows[-self.breakout_bars - 1:-1])

        side: str | None = None
        if self._ema_fast_value > self._ema_slow_value and close > window_high:
            side = "buy"
        elif self._ema_fast_value < self._ema_slow_value and close < window_low:
            side = "sell"
        if side is None:
            return

        self._enter(side, close, atr, ctx)

    def _enter(self, side: str, close: float, atr: float, ctx: RunContext) -> None:
        try:
            ctx.open_order(self.symbols[0], side, float(self.contracts),
                           order_type="market")
        except Exception as exc:  # noqa: BLE001 - a veto must not corrupt state
            if not _is_ambiguous_outcome(exc):
                ctx.log("%s: entry vetoed/failed: %s", self.name, exc)
                return
            ctx.log("%s: entry outcome unknown (%s) — assuming it may be live",
                    self.name, exc)

        self._side = side
        self._entry = None
        self._stop = None
        self._take_profit = None
        self._entry_atr = atr
        self._position_id = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0
        self._trades_today += 1
        ctx.log("%s: entering %s breakout close=%.2f atr=%.2f gate=%.1fbp",
                self.name, side, close, atr, atr / close * 10_000.0)

    def _manage(self, high: float, low: float, close: float, ctx: RunContext) -> None:
        self._bars_held += 1

        # 1. Stop / take-profit on the closed bar's extremes.
        if "buy" == self._side:
            if self._stop is not None and low <= self._stop:
                self._exit(ctx, "stop")
                return
            if self._take_profit is not None and high >= self._take_profit:
                self._exit(ctx, "take_profit")
                return
        else:
            if self._stop is not None and high >= self._stop:
                self._exit(ctx, "stop")
                return
            if self._take_profit is not None and low <= self._take_profit:
                self._exit(ctx, "take_profit")
                return

        # 2. Engine-side exit detection.
        if self._seen_position and not self._position_visible(ctx):
            ctx.log("%s: position gone from the engine snapshot — resetting", self.name)
            self.last_exit_reason = "engine"
            if self._position_id is not None:
                self._retired_ids.add(self._position_id)
            self._reset_position()
            return

        # 3. Fill timeout.
        if not self._seen_position and self._bars_held >= self.max_fill_wait_bars:
            ctx.log("%s: entry never filled within %d bars — resetting",
                    self.name, self.max_fill_wait_bars)
            self._reset_position()
            return

        # 4. Trend flip against the position.
        if self._ema_fast_value is not None and self._ema_slow_value is not None:
            against = (
                ("buy" == self._side and self._ema_fast_value < self._ema_slow_value)
                or ("sell" == self._side and self._ema_fast_value > self._ema_slow_value)
            )
            if against:
                self._exit(ctx, "trend_flip")
                return

        # 5. Max hold.
        if self._bars_held >= self.max_hold_bars:
            self._exit(ctx, "time")

    def _exit(self, ctx: RunContext, reason: str) -> None:
        position_id = self._position_id or self._find_position_id(ctx)
        if position_id is None:
            return
        try:
            ctx.close_position(position_id)
        except Exception as exc:  # noqa: BLE001
            ctx.log("%s: close failed: %s", self.name, exc)
            return
        ctx.log("%s: exit (%s) id=%s bars=%d", self.name, reason, position_id,
                self._bars_held)
        self.last_exit_reason = reason
        self._retired_ids.add(position_id)
        self._reset_position()

    def _reset_position(self) -> None:
        self._side = None
        self._entry = None
        self._stop = None
        self._take_profit = None
        self._entry_atr = None
        self._position_id = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0

    # -- helpers -----------------------------------------------------------

    def _position_visible(self, ctx: RunContext) -> bool:
        position_id = self._position_id
        if not position_id:
            return False
        for position in ctx.positions():
            if str(position.get("position_id") or "") == position_id:
                return True
        return False

    def _find_position_id(self, ctx: RunContext) -> str | None:
        prefix = f"{self.name}:"
        for position in ctx.positions():
            if str(position.get("symbol") or "") not in self.symbols:
                continue
            if str(position.get("market_type") or "") != self.market_type:
                continue
            if str(position.get("position_id") or "") in self._retired_ids:
                continue
            if str(position.get("strategy_id") or "").startswith(prefix):
                return str(position.get("position_id") or "") or None
        return None

    def _session_net(self, ctx: RunContext) -> float:
        try:
            return float(ctx.ledger.summary(self.name).get("net_pnl") or 0.0)
        except Exception:  # noqa: BLE001 - bookkeeping must never block trading
            return 0.0


#: Module-level default so ``--strategy app.strategies.btc_5m_trend`` works.
STRATEGY = Btc5mTrend
