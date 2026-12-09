"""Headless strategy package.

A strategy is a plain object with a few hooks; :mod:`app.runner` owns the
transport, the ledger, and the reconnect logic. Keep strategy code free of
sockets so it stays testable without an engine.
"""

from .base import NullStrategy, StrategyBase

__all__ = ["NullStrategy", "StrategyBase"]
