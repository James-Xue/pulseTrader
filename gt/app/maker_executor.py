"""Maker entry executor: quote post-only, re-price with hard limits, give up.

Implements section 2 of docs/strategies/maker-execution-strategy.md. The
strategy owns the signal; this object owns the order lifecycle:

    IDLE --signal--> QUOTING --fill--> FILLED
                        |  ^
                 re-price |  | cancel + re-quote (bounded)
                        v  |
                     ABANDONED

Exits are market in v1 (see the document): saving 2 bp on an exit is not worth
the risk of not being able to leave.

Every method takes the runner's ``ctx`` so the same object works live and in a
backtest whose context implements open_order/cancel_order/order_status/
get_market.
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field
from enum import Enum
from typing import Any


class MakerState(str, Enum):
    IDLE = "idle"
    QUOTING = "quoting"
    FILLED = "filled"
    ABANDONED = "abandoned"


@dataclass
class QuotedOrder:
    order_id: str
    side: str
    quantity: float
    price: float
    ref_price: float
    placed_at: float
    reprices: int = 0


def _level_price(row: Any) -> float | None:
    """Price of one book level (engine shape or [price, size] pair)."""
    try:
        if isinstance(row, dict):
            return float(row["price"])
        return float(row[0])
    except (TypeError, ValueError, KeyError, IndexError):
        return None


class MakerExecutor:
    """Quote a post-only entry and keep it near the touch, within limits."""

    def __init__(
        self,
        *,
        tick_size: float = 0.1,
        entry_zone_ticks: int = 0,
        reprice_ticks: int = 2,
        reprice_sec: float = 10.0,
        min_reprice_interval_sec: float = 2.0,
        max_reprices: int = 6,
        max_order_age_sec: float = 60.0,
    ) -> None:
        self.tick_size = max(1e-9, float(tick_size))
        self.entry_zone_ticks = int(entry_zone_ticks)
        self.reprice_ticks = int(reprice_ticks)
        self.reprice_sec = float(reprice_sec)
        self.min_reprice_interval_sec = float(min_reprice_interval_sec)
        self.max_reprices = int(max_reprices)
        self.max_order_age_sec = float(max_order_age_sec)

        self.state = MakerState.IDLE
        self.order: QuotedOrder | None = None
        self._last_action = 0.0

    # -- lifecycle ---------------------------------------------------------

    def reset(self) -> None:
        self.state = MakerState.IDLE
        self.order = None
        self._last_action = 0.0

    def mark_filled(self) -> None:
        """Called by the strategy when the engine reports the position."""
        self.state = MakerState.FILLED
        self.order = None

    def abandon(self, ctx: Any) -> None:
        """Cancel any resting quote and stop trying."""
        if self.order is not None and self.order.order_id:
            try:
                ctx.cancel_order(self.order.order_id)
            except Exception:  # noqa: BLE001 - abandonment must not raise
                pass
        self.state = MakerState.ABANDONED
        self.order = None

    # -- quoting -----------------------------------------------------------

    def quote_entry(
        self,
        symbol: str,
        market_type: str,
        side: str,
        ref_price: float,
        quantity: float,
        ctx: Any,
    ) -> bool:
        """Place the first post-only order; False when the book is unusable."""
        book = self._book(ctx, symbol, market_type)
        if book is None or ref_price <= 0.0:
            return False
        price = self._quote_price(side, ref_price, book)
        try:
            result = ctx.open_order(
                symbol, side, quantity, order_type="post_only", price=price
            )
        except Exception:  # noqa: BLE001 - a rejected quote abandons the signal
            self.state = MakerState.ABANDONED
            self.order = None
            return False
        order_id = str((result or {}).get("order_id") or "")
        self.order = QuotedOrder(
            order_id=order_id,
            side=side,
            quantity=quantity,
            price=price,
            ref_price=ref_price,
            placed_at=time.monotonic(),
        )
        self.state = MakerState.QUOTING
        self._last_action = self.order.placed_at
        return True

    def on_timer(self, ctx: Any, symbol: str, market_type: str) -> MakerState:
        """Advance the quote: confirm the fill, re-price, or give up."""
        if self.state != MakerState.QUOTING or self.order is None:
            return self.state

        now = time.monotonic()
        order = self.order
        status = None
        if order.order_id:
            try:
                status = ctx.order_status(order.order_id)
            except Exception:  # noqa: BLE001 - transient RPC failure: try later
                return self.state

        if status is not None:
            final = str(status.get("final_status") or "").lower()
            if final in ("filled", "closed"):
                self.state = MakerState.FILLED
                self.order = None
                return self.state
            if final in ("cancelled", "canceled", "rejected"):
                self.state = MakerState.ABANDONED
                self.order = None
                return self.state

        # Hard limits first: age or re-price budget exhausted -> give up.
        age = now - order.placed_at
        if age >= self.max_order_age_sec or order.reprices >= self.max_reprices:
            self.abandon(ctx)
            return self.state

        book = self._book(ctx, symbol, market_type)
        if book is None:
            return self.state
        # A buy quote joins the bid, so the bid is what makes it stale (and a
        # sell quote joins the ask).
        best = book["best_bid"] if "buy" == order.side else book["best_ask"]
        moved = abs(order.price - best) >= self.reprice_ticks * self.tick_size
        aged = age >= self.reprice_sec
        if not (moved or aged):
            return self.state
        if now - self._last_action < self.min_reprice_interval_sec:
            return self.state

        # Re-price: cancel the old quote, place a fresh one at the touch.
        try:
            ctx.cancel_order(order.order_id)
        except Exception:  # noqa: BLE001 - if the cancel fails, try next tick
            return self.state
        price = self._quote_price(order.side, order.ref_price, book)
        try:
            result = ctx.open_order(
                symbol, order.side, order.quantity,
                order_type="post_only", price=price,
            )
        except Exception:  # noqa: BLE001
            self.state = MakerState.ABANDONED
            self.order = None
            return self.state
        order.order_id = str((result or {}).get("order_id") or "")
        order.price = price
        order.reprices += 1
        order.placed_at = now
        self._last_action = now
        return self.state

    # -- helpers -----------------------------------------------------------

    def _book(self, ctx: Any, symbol: str, market_type: str) -> dict[str, float] | None:
        try:
            snapshot = ctx.get_market(symbol, market_type, book_levels=5)
        except Exception:  # noqa: BLE001 - no book means no quote
            return None
        book = snapshot.get("order_book") if isinstance(snapshot, dict) else None
        if not isinstance(book, dict):
            return None
        bid_prices = [p for p in (_level_price(r) for r in book.get("bids") or []) if p]
        ask_prices = [p for p in (_level_price(r) for r in book.get("asks") or []) if p]
        if not bid_prices or not ask_prices:
            return None
        best_bid = max(bid_prices)
        best_ask = min(ask_prices)
        if best_ask <= best_bid:
            # Stale/crossed book: quoting into it would be rejected anyway.
            return None
        return {"best_bid": best_bid, "best_ask": best_ask}

    def _quote_price(self, side: str, ref_price: float, book: dict[str, float]) -> float:
        zone = self.entry_zone_ticks * self.tick_size
        if "buy" == side:
            target = min(book["best_bid"], ref_price - zone)
        else:
            target = max(book["best_ask"], ref_price + zone)
        # Snap to the tick grid without floating-point drift.
        return round(target / self.tick_size) * self.tick_size
