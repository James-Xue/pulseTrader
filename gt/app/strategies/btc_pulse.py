"""BTC Pulse — a deliberately high-frequency observation strategy.

Why this file exists
--------------------
It is NOT a profit strategy. It exists so the live path (order -> fill ->
position -> exit -> ledger) can be watched end to end within minutes instead
of hours. Read the cost math before leaving it running:

* Gate USDT-M taker fee is 5 bp per side, so a round trip costs 10 bp.
* The measured median 1-minute move on BTC is ~2.2 bp (2026-11-14, Gate 1m
  data — see ``donchian_1h.py``). A 1-minute in/out therefore starts every
  trade roughly 8 bp under water.

On 1 contract (0.0001 BTC ~= 6.45 USDT notional) one round trip is about
0.0065 USDT of fees. The loss is small in absolute terms, which is exactly why
this is safe to observe — but it is a *cost*, not an edge.

Decision rule
-------------
Momentum ignition on the last CLOSED 1-minute bar: enter in the direction of
the bar's body when the body clears ``min_move_bp``; exit on the next closed
bar (``hold_bars``), or earlier on a stop / take-profit breach.

Safety rails (all deliberately conservative)
--------------------------------------------
1. One position at a time, attribute-tagged ``btc_pulse:<seq>``.
2. ``max_trades_per_hour`` caps the bleed; the counter rolls on the UTC hour.
3. ``max_session_loss_usdt`` stops NEW entries once the ledger's net PnL for
   this strategy is at or below the cap. Exits are never blocked.
4. ``stop_bp`` / ``take_profit_bp`` are software exits checked on every closed
   bar. The engine additionally keeps its exchange-native 5%
   catastrophe trigger as the floor (``[risk] exchange_stop_enabled``).
5. A position the engine closed on its own (protective exit) is detected and
   the local state is reset instead of staying stuck "in position".
6. Only a row the engine attributed to this strategy — ``btc_pulse:`` prefix,
   ``BTC_USDT``, ``futures`` — can become the exit target. The runner also
   forwards untagged rows (manual app orders, exchange-synced imports); closing
   one of those would hit the operator's own book.
7. Entries are explicit market orders. The engine's ``OrderRequest`` defaults
   to a GTC limit at price 0, which Gate rejects, and the control socket does
   not apply the "default market" the MCP schema advertises.
8. An ambiguous order outcome (timeout, dropped socket, engine code 9107
   ``ControlOrderOutcomeUnknown``) keeps the entry armed instead of being
   treated as "not placed", so a fill that did reach the exchange is adopted
   rather than duplicated.
9. The engine snapshot is consulted before every entry: a round trip left open
   across a runner restart is re-adopted instead of stacking a second contract,
   and a foreign position on the same symbol blocks new entries.

Load it with::

    .venv/bin/python -m app.runner --strategy app.strategies.btc_pulse:BtcPulse

Smoke-test the wiring without touching the account first::

    .venv/bin/python -m app.runner --strategy app.strategies.btc_pulse:BtcPulse --dry-run

Note: while this runs, keep pulseTrader's own BTC strategies with
``auto_trade=false`` so every fill can be attributed to this object.
"""

from __future__ import annotations

from typing import Any, TYPE_CHECKING

from .base import StrategyBase
from ..pt_control import Kline, PtConnectionError, PtRpcError

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext

HOUR_MS = 3_600_000

#: Engine error code for "the order may or may not have reached the exchange"
#: (``ControlOrderOutcomeUnknown``, see docs/external-strategy-api.md §1).
OUTCOME_UNKNOWN_CODE = 9107


def _is_ambiguous_outcome(exc: BaseException) -> bool:
    """True when a failed order call may still have reached the exchange.

    The engine answers 9107 for a transport failure that may have been
    delivered, and a client-side timeout or dropped socket means the same
    thing. Callers must reconcile rather than assume "not placed".
    """
    if isinstance(exc, (PtConnectionError, TimeoutError)):
        return True
    if isinstance(exc, PtRpcError):
        code = exc.data.get("code") if isinstance(exc.data, dict) else None
        try:
            return OUTCOME_UNKNOWN_CODE == int(code)
        except (TypeError, ValueError):
            return False
    return False


class BtcPulse(StrategyBase):
    """1-minute momentum ignition with a one-bar hold; observation first."""

    name = "btc_pulse"
    symbols = ["BTC_USDT"]
    market_type = "futures"
    #: BTC_USDT USDT-M contract size in BTC.
    quanto_multiplier = 0.0001

    # --- tunables ---------------------------------------------------------
    contracts = 1            # 1 contract = 0.0001 BTC (exchange minimum)
    min_move_bp = 1.0        # ignore bars whose body is smaller than this
    hold_bars = 1            # exit after this many closed bars
    stop_bp = 10.0           # software stop distance, basis points
    take_profit_bp = 10.0    # software take-profit distance, basis points
    max_trades_per_hour = 30 # hard cap on entries per UTC hour
    max_session_loss_usdt = 1.0  # stop new entries at this net loss
    max_fill_wait_bars = 3   # give up if the entry never surfaces as a position

    def __init__(self) -> None:
        # Position state. ``position_id`` comes from the engine's snapshot;
        # never guessed from the order response.
        self._side: str | None = None
        self._entry: float | None = None
        self._stop: float | None = None
        self._take_profit: float | None = None
        self._position_id: str | None = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0

        # Rate and loss bookkeeping.
        self._hour_key: int | None = None
        self._trades_this_hour = 0
        self._session_stopped = False
        self.last_exit_reason: str | None = None

        # Position ids this run already closed (or lost to the engine). A
        # stale ``get_positions`` snapshot can still list one for a few
        # seconds; re-adopting it would resurrect a finished round trip.
        self._retired_ids: set[str] = set()

    # --- hooks ------------------------------------------------------------

    def on_start(self, ctx: RunContext) -> None:
        ctx.log(
            "%s: contracts=%d move>=%.1fbp hold=%dbar stop=%.1fbp tp=%.1fbp "
            "max_trades/h=%d max_session_loss=%.2fUSDT",
            self.name,
            self.contracts,
            self.min_move_bp,
            self.hold_bars,
            self.stop_bp,
            self.take_profit_bp,
            self.max_trades_per_hour,
            self.max_session_loss_usdt,
        )
        ctx.log(
            "%s: observation strategy — 10bp round trip vs ~2.2bp median 1m "
            "move, expect fee bleed",
            self.name,
        )

    def on_bar(self, bar: Kline, ctx: RunContext) -> None:
        # 1. Roll the hourly trade counter on the bar's UTC hour.
        self._roll_hour(bar.open_time)

        # 2. Manage an open position first: exits always take priority.
        if self._side is not None:
            self._manage_position(bar, ctx)
            return

        # 3. Flat: decide whether this bar justifies an entry.
        self._maybe_enter(bar, ctx)

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        """Adopt the engine's fill: position id, entry price, stop/tp levels.

        The runner forwards every polled position whose strategy id is empty
        (manual app orders, exchange-synced imports after an engine restart)
        as well as this strategy's own rows. Adopting a foreign row would make
        the next exit close someone else's position, so the row must match
        this instrument, this market and this strategy's attribution tag
        before it can become the basis for levels or the exit target.
        """
        if str(position.get("symbol") or "") not in self.symbols:
            return
        if str(position.get("market_type") or "") != self.market_type:
            return
        if not str(position.get("strategy_id") or "").startswith(f"{self.name}:"):
            return

        row_side = str(position.get("side") or "")
        if self._side is None:
            # A position that outlived this process (runner restart with a
            # round trip open). It is provably ours — same instrument, market
            # and prefix — so resume managing it instead of stacking a second
            # contract on top of it.
            if row_side not in ("buy", "sell"):
                return
            self._side = row_side
            ctx.log(
                "%s: re-adopted open position %s side=%s",
                self.name,
                position.get("position_id"),
                row_side,
            )
        elif row_side and row_side != self._side:
            return

        position_id = str(position.get("position_id") or "")
        if not position_id:
            return
        if position_id in self._retired_ids:
            return
        if self._position_id is not None and position_id != self._position_id:
            # The id is stable for the life of a position; a second row must
            # never steal the id already adopted for this attempt.
            return
        self._position_id = position_id
        self._seen_position = True

        entry = float(position.get("entry_price") or 0.0)
        if self._levels_locked or entry <= 0.0:
            return

        # Levels are derived from the actual fill, not from the signal bar:
        # slippage between the decision price and the fill would otherwise
        # shift both the stop and the take-profit.
        direction = 1.0 if "buy" == self._side else -1.0
        self._entry = entry
        self._stop = entry * (1.0 - direction * self.stop_bp / 10_000.0)
        self._take_profit = entry * (1.0 + direction * self.take_profit_bp / 10_000.0)
        self._levels_locked = True
        ctx.log(
            "%s: fill adopted entry=%.2f stop=%.2f tp=%.2f id=%s",
            self.name,
            entry,
            self._stop,
            self._take_profit,
            position_id,
        )

    def on_stop(self, ctx: RunContext) -> None:
        net = self._session_net(ctx)
        ctx.log(
            "%s: stopping — last_exit=%s net=%.4fUSDT trades_this_hour=%d",
            self.name,
            self.last_exit_reason,
            net,
            self._trades_this_hour,
        )

    # --- decision ---------------------------------------------------------

    def _roll_hour(self, open_time_ms: int) -> None:
        hour_key = open_time_ms // HOUR_MS
        if hour_key != self._hour_key:
            self._hour_key = hour_key
            self._trades_this_hour = 0

    def _maybe_enter(self, bar: Kline, ctx: RunContext) -> None:
        # 0. Engine truth first: local state can say "flat" while the engine
        #    still holds a position (runner restart, a reset after a stale
        #    poll, an ambiguous entry that actually filled). One position at a
        #    time is this object's contract, so never stack a second order on
        #    a live row; re-adopt it when the attribution is provably ours.
        for position in ctx.positions():
            if str(position.get("symbol") or "") not in self.symbols:
                continue
            if str(position.get("position_id") or "") in self._retired_ids:
                continue
            if str(position.get("strategy_id") or "").startswith(f"{self.name}:"):
                self.on_position(position, ctx)
            else:
                ctx.log(
                    "%s: engine still lists %s (id=%s) — not entering",
                    self.name,
                    position.get("symbol", ""),
                    position.get("position_id"),
                )
            return

        # 1. Session loss cap: once tripped, stay flat for the rest of the run.
        if self._session_stopped:
            return
        net = self._session_net(ctx)
        if net <= -abs(self.max_session_loss_usdt):
            self._session_stopped = True
            ctx.log(
                "%s: session loss cap reached (net=%.4f <= -%.2f), no new entries",
                self.name,
                net,
                self.max_session_loss_usdt,
            )
            return

        # 2. Hourly trade cap: the brake on fee bleed.
        if self._trades_this_hour >= self.max_trades_per_hour:
            return

        # 3. Bar body filter: skip dead bars where the move cannot pay cost.
        if bar.close <= 0.0:
            return
        body_bp = abs(bar.close - bar.open) / bar.close * 10_000.0
        if body_bp < self.min_move_bp:
            return

        # 4. Direction: follow the bar's body (momentum ignition).
        side = "buy" if bar.close > bar.open else "sell"
        self._enter(side, bar, ctx, reason=f"body {body_bp:.1f}bp")

    def _enter(self, side: str, bar: Kline, ctx: RunContext, *, reason: str) -> None:
        try:
            # ``order_type`` is NOT optional: the engine's OrderRequest
            # defaults to a GTC limit at price 0, which Gate rejects outright.
            # The runner forwards this kwarg into the wire ``type`` field.
            ctx.open_order(
                self.symbols[0],
                side,
                float(self.contracts),
                order_type="market",
            )
        except Exception as exc:  # noqa: BLE001 - a veto must not corrupt state
            if not _is_ambiguous_outcome(exc):
                ctx.log("%s: entry vetoed/failed: %s", self.name, exc)
                return
            # The request went out but no definitive verdict came back: per the
            # engine contract the order may be live. Arm the state so no second
            # order is stacked; on_position adopts the fill if it surfaces, and
            # the max_fill_wait_bars branch resets us if it never does.
            ctx.log(
                "%s: entry outcome unknown (%s) — assuming it may be live",
                self.name,
                exc,
            )

        self._side = side
        self._entry = None
        self._stop = None
        self._take_profit = None
        self._position_id = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0
        self._trades_this_hour += 1
        ctx.log(
            "%s: entering %s (%s) bar_close=%.2f",
            self.name,
            side,
            reason,
            bar.close,
        )

    def _manage_position(self, bar: Kline, ctx: RunContext) -> None:
        self._bars_held += 1

        # 1. Stop / take-profit first: both are evaluated against the closed
        #    bar's extremes, which is the tightest resolution this hook has.
        if "buy" == self._side:
            if self._stop is not None and bar.low <= self._stop:
                self._exit(ctx, "stop")
                return
            if self._take_profit is not None and bar.high >= self._take_profit:
                self._exit(ctx, "take_profit")
                return
        else:
            if self._stop is not None and bar.high >= self._stop:
                self._exit(ctx, "stop")
                return
            if self._take_profit is not None and bar.low <= self._take_profit:
                self._exit(ctx, "take_profit")
                return

        # 2. Engine-side exit detection: the position vanished from the
        #    engine snapshot after we had seen it (protective stop, manual
        #    close, liquidation). Reset local state instead of staying stuck.
        if self._seen_position and not self._position_visible(ctx):
            ctx.log("%s: position no longer in the engine snapshot — resetting", self.name)
            self.last_exit_reason = "engine"
            if self._position_id is not None:
                self._retired_ids.add(self._position_id)
            self._reset_position()
            return

        # 3. Fill timeout: the order never surfaced as a position.
        if not self._seen_position and self._bars_held >= self.max_fill_wait_bars:
            ctx.log("%s: entry never filled within %d bars — resetting", self.name,
                    self.max_fill_wait_bars)
            self._reset_position()
            return

        # 4. Time exit: the observation cadence — close on the Nth bar.
        if self._bars_held >= self.hold_bars:
            self._exit(ctx, "time")

    def _exit(self, ctx: RunContext, reason: str) -> None:
        position_id = self._position_id or self._find_position_id(ctx)
        if position_id is None:
            # The fill has not surfaced yet; retry on the next bar.
            return
        try:
            ctx.close_position(position_id)
        except Exception as exc:  # noqa: BLE001
            ctx.log("%s: close failed: %s", self.name, exc)
            return
        ctx.log("%s: exit (%s) id=%s", self.name, reason, position_id)
        self.last_exit_reason = reason
        # Retire the id: a stale snapshot may still list it for a few seconds
        # and a re-adoption would resurrect a finished round trip.
        self._retired_ids.add(position_id)
        self._reset_position()

    def _reset_position(self) -> None:
        self._side = None
        self._entry = None
        self._stop = None
        self._take_profit = None
        self._position_id = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0

    # --- helpers ----------------------------------------------------------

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
        """Net PnL of this strategy's closed round trips, 0.0 when unknown."""
        try:
            return float(ctx.ledger.summary(self.name).get("net_pnl") or 0.0)
        except Exception:  # noqa: BLE001 - bookkeeping must never block trading
            return 0.0


#: Module-level default so ``--strategy app.strategies.btc_pulse`` works.
STRATEGY = BtcPulse
