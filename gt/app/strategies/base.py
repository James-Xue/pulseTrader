"""Strategy hook interface for the headless runner.

The runner calls these hooks on its single main thread:

1. :meth:`StrategyBase.on_start` once, after the control socket is ready.
2. :meth:`StrategyBase.on_bar` for every CLOSED 1-minute bar, in order per
   symbol. A forming bar is never delivered.
3. :meth:`StrategyBase.on_timer` at the runner's tick cadence (default every
   2 s) — the hook maker execution uses to re-price a resting order between
   bars. It is not called while the strategy has no work to do faster than a
   bar; set ``--tick-sec 0`` to disable it.
4. :meth:`StrategyBase.on_position` after each position poll, for positions
   this strategy opened (the runner matches on the ``client_order_id``
   prefix).
5. :meth:`StrategyBase.on_stop` once on shutdown.

Hooks must not block: they run on the runner thread, so a slow control-socket
call inside ``on_timer`` delays the next bar. Keep each tick to one or two
cheap RPCs (a book snapshot, a cancel) and return.
"""

from __future__ import annotations

from typing import Any, TYPE_CHECKING

from ..pt_control import Kline

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext


class StrategyBase:
    """Base class for a headless strategy.

    Attributes:
        name: attribution key. The runner prefixes every ``client_order_id``
            with it, so the engine records it as the position's strategy id.
            Keep it stable: history in the ledger is keyed by it.
        symbols: instruments this strategy wants bars for.
        market_type: ``spot`` / ``futures`` / ``cfd``.
        quanto_multiplier: contract multiplier for PnL math. BTC_USDT USDT-M
            is 0.0001; XAUUSD CFD is 100 (ounces per 1.0 lot); spot is 1.0.
    """

    name: str = "base"
    symbols: list[str] = []
    market_type: str = "futures"
    quanto_multiplier: float = 1.0

    def on_start(self, ctx: RunContext) -> None:
        """Called once before the first bar."""

    def on_reconnect(self, ctx: RunContext) -> None:
        """Called after a connection is re-established (not on the first one).

        Bars delivered while the socket was down are lost, so any state built
        from a continuous stream (indicators, candle aggregation, peak
        tracking) is stale. Strategies that keep such state should rebuild it
        here, typically by re-reading the engine's history via ``ctx``.
        """

    def on_bar(self, bar: Kline, ctx: RunContext) -> None:
        """Handle one closed bar. The only place decisions should be made."""

    def on_timer(self, ctx: RunContext) -> None:
        """Periodic tick between bars (maker re-pricing, order housekeeping).

        Called on the runner thread at the configured cadence (default 2 s).
        A strategy that does not need sub-bar timing can ignore it.
        """

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        """Called for each open position this strategy owns, after a poll."""

    def on_stop(self, ctx: RunContext) -> None:
        """Called once on shutdown. Do not place orders here unless flat."""


class NullStrategy(StrategyBase):
    """Does nothing; used to smoke-test the runner and the transport."""

    name = "null"
    symbols = ["BTC_USDT"]
    market_type = "futures"
    quanto_multiplier = 0.0001
