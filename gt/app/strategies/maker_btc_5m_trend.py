"""Maker-entry version of the 5m trend strategy.

Identical signal to ``btc_5m_trend`` (aggregation, ATR gate, EMA filter,
12-bar breakout); the only difference is execution: the entry is quoted as a
post-only order and re-priced within hard limits, while every exit stays a
market order. Specification: docs/strategies/maker-execution-strategy.md.

Why subclass instead of copy: the signal must not drift between the taker and
maker variants, so the inherited decision code is reused unchanged and only
`_enter` is replaced.
"""

from __future__ import annotations

from typing import Any, TYPE_CHECKING

from .btc_5m_trend import Btc5mTrend
from ..maker_executor import MakerExecutor, MakerState

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext


class MakerBtc5mTrend(Btc5mTrend):
    """5m trend signal, post-only entry with bounded re-pricing."""

    name = "maker_btc_5m_trend"
    #: BTC_USDT futures最小变动单位（价格精度 0.1）。
    tick_size = 0.1

    def __init__(self) -> None:
        super().__init__()
        self._maker = MakerExecutor(
            tick_size=self.tick_size,
            entry_zone_ticks=0,
            reprice_ticks=2,
            reprice_sec=10.0,
            min_reprice_interval_sec=2.0,
            max_reprices=6,
            max_order_age_sec=60.0,
        )

    # -- hooks -------------------------------------------------------------

    def on_start(self, ctx: RunContext) -> None:
        super().on_start(ctx)
        self._maker.reset()

    def on_timer(self, ctx: RunContext) -> None:
        """Re-price the resting entry; give up when the executor abandons it."""
        state = self._maker.on_timer(ctx, self.symbols[0], self.market_type)
        if MakerState.ABANDONED == state and self._position_id is None:
            if self._side is not None:
                ctx.log("%s: maker quote abandoned — dropping the signal", self.name)
            self._reset_position()

    def _enter(self, side: str, close: float, atr: float, ctx: RunContext) -> None:
        """Quote the entry instead of taking liquidity."""
        self._entry_atr = atr  # levels are locked from the actual fill
        if not self._maker.quote_entry(
            self.symbols[0], self.market_type, side, close,
            float(self.contracts), ctx,
        ):
            ctx.log("%s: no usable book for a post-only quote — signal dropped",
                    self.name)
            return

        self._side = side
        self._entry = None
        self._stop = None
        self._take_profit = None
        self._position_id = None
        self._levels_locked = False
        self._seen_position = False
        self._bars_held = 0
        self._trades_today += 1
        order = self._maker.order
        ctx.log("%s: quoting %s %.0f @ %.2f (post-only entry)",
                self.name, side, float(self.contracts),
                order.price if order is not None else 0.0)

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        self._maker.mark_filled()
        super().on_position(position, ctx)


#: Module-level default so ``--strategy app.strategies.maker_btc_5m_trend`` works.
STRATEGY = MakerBtc5mTrend
