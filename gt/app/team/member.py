"""Member trader interface.

A member is a plain object with bar/position hooks. It does the strategy work
and returns an :class:`~app.team.model.Intent`; it must never talk to the
control socket, touch the budget, or read another member's state.

The leader adapts the runner's ``StrategyBase`` hooks onto these hooks.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Callable

from .model import Intent


@dataclass
class MemberContext:
    """Everything a member is allowed to see for one decision.

    Attributes:
        now_ms         — decision timestamp (bar close time)
        positions      — this member's open positions only
        log            — leader logger (``log(message, *args)``)
        net_pnl_usdt   — realized net PnL attributed to this member
        close_position — bound engine close (``close_position(id, qty)``);
                         None in dry-run/unit contexts
    """

    now_ms: int
    positions: list[dict[str, Any]]
    log: Callable[..., None]
    net_pnl_usdt: float = 0.0
    close_position: Callable[..., Any] | None = None
    #: Bound engine stop rewrite (``modify_sl_tp(position_id, sl_price=...,
    #: tp_price=...)``); None in dry-run/unit contexts. Needed by members whose
    #: exit logic moves the exchange-native stop (v10's six-stage ladder).
    modify_sl_tp: Callable[..., Any] | None = None

    @property
    def position(self) -> dict[str, Any] | None:
        """The single position dict for this member, if any."""
        return self.positions[0] if self.positions else None


class MemberTrader:
    """Base class for a team member.

    Subclasses override :meth:`on_bar` (required) and optionally
    :meth:`on_start` / :meth:`on_position` / :meth:`on_stop`. Members that
    keep an entry quota can also override :meth:`on_entry_accepted` /
    :meth:`on_entry_rejected` to learn the leader's verdict on the intent
    returned by :meth:`on_bar`.
    """

    name: str = "member"
    symbol: str = "XAUUSD"
    market_type: str = "cfd"
    priority: int = 100

    def __init__(self, params: dict[str, Any] | None = None) -> None:
        self.params = dict(params or {})

    # ------------------------------------------------------------------
    # Hooks
    # ------------------------------------------------------------------

    def on_start(self, ctx: MemberContext) -> None:
        """Called once before the first bar (seed state here)."""

    def warmup(self, bars: list[Any]) -> None:
        """Seed indicator state from historical CLOSED bars.

        The leader pulls the engine's kline buffer at startup and hands the
        bars here. Warm-up must update indicator state only — it must never
        emit an intent, otherwise a fresh process would "trade" the history it
        just downloaded.
        """
        return None

    def on_bar(self, bar: Any, ctx: MemberContext) -> Intent | None:
        """Handle one CLOSED 1m bar. Return an entry intent or None."""
        return None

    def on_entry_accepted(self) -> None:
        """Called after the leader accepts and submits the bar's entry intent.

        Members with a daily entry quota charge it here instead of inside
        ``on_bar``: the leader can reject a returned intent (team pause,
        stale data, risk/budget caps, engine veto), and such a rejection must
        not consume the day's quota.
        """

    def on_entry_rejected(self, reason: str) -> None:
        """Called when the leader rejects an intent returned by ``on_bar``.

        The default is a no-op for members that only charge on acceptance.
        ``reason`` is the leader's rejection tag (for example
        ``team_paused:max_drawdown:40.14``).
        """

    def on_position(self, position: dict[str, Any], ctx: MemberContext) -> None:
        """Called for each open position attributed to this member."""

    def on_stop(self, ctx: MemberContext) -> None:
        """Called once on shutdown."""

    # ------------------------------------------------------------------
    # Introspection
    # ------------------------------------------------------------------

    def state(self) -> dict[str, Any]:
        """Small dict for logs/diagnostics; never contains secrets."""
        return {"name": self.name, "symbol": self.symbol}
