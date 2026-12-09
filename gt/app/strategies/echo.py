"""Echo strategy: logs every closed bar and places no orders.

Use it to verify the whole path end to end — control socket, subscription,
push delivery, runner queue, ledger polling — without risking an order::

    .venv/bin/python -m app.runner \
        --strategy app.strategies.echo:EchoStrategy --dry-run
"""

from __future__ import annotations

from typing import Any, TYPE_CHECKING

from .base import StrategyBase
from ..pt_control import Kline

if TYPE_CHECKING:  # pragma: no cover - typing only
    from ..runner import RunContext


class EchoStrategy(StrategyBase):
    """Counts and prints each closed bar, then reports the total on stop."""

    name = "echo"
    symbols = ["BTC_USDT"]
    market_type = "futures"
    quanto_multiplier = 0.0001

    def __init__(self) -> None:
        self.count = 0
        self.last: Kline | None = None

    def on_start(self, ctx: RunContext) -> None:
        ctx.log("echo: connected, waiting for closed bars")

    def on_bar(self, bar: Kline, ctx: RunContext) -> None:
        self.count += 1
        self.last = bar
        ctx.log(
            "echo bar #%d %s open_time=%d O=%.2f H=%.2f L=%.2f C=%.2f V=%.4f",
            self.count,
            bar.symbol,
            bar.open_time,
            bar.open,
            bar.high,
            bar.low,
            bar.close,
            bar.volume,
        )

    def on_position(self, position: dict[str, Any], ctx: RunContext) -> None:
        ctx.log("echo position: %s", position.get("symbol"))

    def on_stop(self, ctx: RunContext) -> None:
        ctx.log("echo: received %d closed bars", self.count)
