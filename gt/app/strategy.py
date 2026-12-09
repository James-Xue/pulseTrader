"""Strategy hook interface.

Phase 1 only receives and displays market data. The interface exists so
later phases can attach model and decision logic without changing the
transport or UI layers. Nothing here may place orders, and no exchange
credentials belong in this package.
"""

from __future__ import annotations

from typing import Any


class Strategy:
    """Base strategy with no-op data hooks.

    Implementations override :meth:`on_snapshot` and :meth:`on_update` to
    consume decoded protocol payloads. Both hooks run on the Qt event loop
    thread, so they must not block.
    """

    name: str = "base"

    def on_snapshot(self, snapshot: dict[str, Any]) -> None:
        """Handle the full market snapshot pushed after the handshake."""

    def on_update(self, update: dict[str, Any]) -> None:
        """Handle one throttled ``market.update`` broadcast."""


class NullStrategy(Strategy):
    """Receive-only strategy used until model and decision layers exist."""

    name = "null"
