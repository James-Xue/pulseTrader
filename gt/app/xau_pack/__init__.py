"""XAU strategy pack integration: gold.exec/1 executor (sim + optional real)."""

from .executor import PackConfig, XauPackExecutor
from .mapping import PositionView, SignalError, validate_signal

__all__ = ["PackConfig", "XauPackExecutor", "PositionView", "SignalError",
           "validate_signal"]
