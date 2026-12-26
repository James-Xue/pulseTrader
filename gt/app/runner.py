"""Headless strategy runner for pulseTrader.

Owns everything a strategy should not: the control socket, the closed-bar
queue, reconnect and gap-fill, execution-report ingestion, excursion tracking,
and shutdown. A strategy only implements the hooks in
:class:`app.strategies.base.StrategyBase`.

Lifecycle::

    connect -> subscribe -> (anchor on the newest closed bar)
    loop:  drain pushed bars -> strategy.on_bar
           poll get_orders        -> ledger.record_report
           poll get_positions     -> ledger.update_excursion / on_position
    on disconnect: reconnect -> resubscribe -> replay bars newer than the last
                   one seen (get_market) -> resume

Notifications arrive on the client's reader thread. Closed bars are queued
for the runner thread; order events only set a flag that pulls the next
``get_orders`` poll forward. All strategy hooks run on this runner's single
thread, so strategy code needs no locking.

Run::

    .venv/bin/python -m app.runner --strategy app.strategies.base:NullStrategy
"""

from __future__ import annotations

import argparse
import importlib
import logging
import os
import queue
import signal
import threading
import time
from collections.abc import Callable, Mapping
from dataclasses import asdict, dataclass
from typing import Any

from .ledger import Ledger
from .pt_control import Kline, PtControlClient, PtError, PtRpcError
from .strategies.base import StrategyBase

log = logging.getLogger("gt.runner")


@dataclass
class RunnerConfig:
    """Transport and polling knobs. Nothing here is strategy-specific."""

    host: str = "127.0.0.1"
    port: int = 8081
    token: str | None = None
    ledger_path: str = "data/pt_ledger.db"
    #: Per-side fee used when the engine reports none (it does for every
    #: futures order). Default is the rate measured from the live account on
    #: 2026-11-16; 0.0 disables the estimate.
    fee_bp: float = 3.85
    request_timeout: float = 5.0
    #: Cadence of :meth:`StrategyBase.on_timer` in seconds. 0 disables it.
    #: Maker execution re-prices a resting order on this tick.
    tick_interval_sec: float = 2.0
    poll_fills_sec: float = 2.0
    poll_positions_sec: float = 5.0
    reconnect_sec: float = 2.0
    dry_run: bool = False


class RunContext:
    """What a strategy may do: read state, place orders, read the ledger."""

    def __init__(self, runner: Runner) -> None:
        self._runner = runner

    @property
    def ledger(self) -> Ledger:
        return self._runner.ledger

    @property
    def dry_run(self) -> bool:
        return self._runner.config.dry_run

    def positions(self) -> list[dict[str, Any]]:
        """Last position snapshot the runner polled (may be a few seconds old)."""
        return self._runner.positions

    def open_order(
        self,
        symbol: str,
        side: str,
        quantity: float,
        **kwargs: Any,
    ) -> dict[str, Any]:
        """Place an order attributed to this strategy.

        The runner supplies ``client_order_id`` (``<strategy>:<seq>``) and
        ``market_type`` (the strategy's own market) unless the caller passes
        them, and keeps ``size_authority="caller"`` so the engine vetoes an
        over-budget order instead of shrinking it. A CFD strategy therefore
        needs no ``market_type`` argument for its ``sl_price`` entry, and its
        order events arrive on the CFD subscription.
        """
        return self._runner.place_order(symbol, side, quantity, **kwargs)

    def close_position(
        self, position_id: str, quantity: float | None = None
    ) -> dict[str, Any]:
        return self._runner.close_position(position_id, quantity)

    def modify_sl_tp(
        self,
        position_id: str,
        *,
        sl_price: float | None = None,
        tp_price: float | None = None,
    ) -> dict[str, Any]:
        """Move an open CFD position's exchange-native stop/target.

        Used by the team's dynamic stop guard: the stop lives on the exchange
        (``price_sl`` / ``price_tp``), so it fires even if this process dies.
        Only the prices given are sent; at least one is required.
        """
        return self._runner.modify_sl_tp(
            position_id, sl_price=sl_price, tp_price=tp_price
        )

    def get_market(
        self,
        symbol: str,
        market_type: str = "futures",
        klines: int = 0,
        book_levels: int | None = None,
    ) -> dict[str, Any]:
        """Read-only market snapshot from the engine control socket.

        Strategies use it for warmup seeding (a freshly started strategy has no
        bar history of its own) and for diagnostics. It never places an order.
        """
        client = self._runner._require_client()
        if book_levels is None:
            return client.get_market(symbol, market_type, klines=klines)
        return client.get_market(
            symbol, market_type, klines=klines, book_levels=book_levels
        )

    def account_equity(self) -> float | None:
        """Simulated account equity in USD, or None when unavailable.

        The team brakes must see the venue's money, not only the ledger's
        round trips: a venue SL/TP exit whose fill the poll missed becomes an
        orphan, and the ledger then reports a profit while the account is
        losing (2026-12-11: ledger +18.75 vs account -9.53). This is a local
        read-only control call; it never places an order.
        """
        try:
            client = self._runner._require_client()
            strategy = getattr(self._runner, "strategy", None)
            if getattr(strategy, "market_type", "") == "futures":
                # The paper engine reports the futures ledger through
                # get_status.paper (equity_usdt); get_account's CFD leg is a
                # separate book and would make the brakes read the wrong money.
                status = client.call("get_status") or {}
                paper = status.get("paper") or {}
                equity = paper.get("equity_usdt")
                if equity is not None:
                    return float(equity)
                # A live futures engine has no `paper` block; fall back to its
                # account total instead of reporting equity unavailable.
                account = client.call("get_account") or {}
                total = account.get("total")
                return float(total) if total is not None else None
            account = client.call("get_account") or {}
            cfd = account.get("cfd") or {}
            total = cfd.get("total")
            return float(total) if total is not None else None
        except Exception:  # noqa: BLE001 - the ledger path is the fallback
            return None

    def cancel_order(self, order_id: str) -> dict[str, Any]:
        """Cancel one resting order.

        Maker execution needs this: a post-only order that has not filled is
        cancelled and re-priced instead of being left stale. The engine answers
        ``{"cancelled": true, "order_id": ...}`` or an ``InvalidOrder`` error
        when the order is unknown or already gone.
        """
        return self._runner.cancel_order(order_id)

    def get_orders(self) -> dict[str, Any]:
        """Resting orders plus recent execution reports.

        Shape: ``{"activeOrders": [...], "recentReports": [...]}``. Polling this
        is the authoritative source of truth; order push is only a latency hint.
        """
        return self._runner.get_orders()

    def order_status(self, order_id: str) -> dict[str, Any] | None:
        """Find one order by id in the resting list or the recent reports."""
        snapshot = self.get_orders()
        for section in ("activeOrders", "recentReports"):
            for row in snapshot.get(section) or []:
                if str(row.get("order_id") or "") == order_id:
                    return row
        return None

    def log(self, message: str, *args: Any, **kwargs: Any) -> None:
        """Strategy-facing logger.

        ``kwargs`` is forwarded so error paths can pass ``exc_info=True``;
        without it the leader's member-isolation handler raised ``TypeError``
        and aborted the rest of the bar's member loop (2026-11-27).
        """
        log.info(message, *args, **kwargs)

    def now_ms(self) -> int:
        """Wall clock in ms; replay/backtest contexts override with bar time."""
        return int(time.time() * 1000)


class Runner:
    """Single-threaded strategy host over one control-socket connection."""

    def __init__(
        self,
        config: RunnerConfig,
        strategy: StrategyBase,
        *,
        ledger: Ledger | None = None,
        client_factory: Callable[[RunnerConfig], PtControlClient] | None = None,
    ) -> None:
        self.config = config
        self.strategy = strategy
        self.ledger = ledger or Ledger(
            config.ledger_path, fee_bp_per_side=config.fee_bp
        )
        self._owns_ledger = ledger is None
        self._client_factory = client_factory or _default_client
        #: One-shot: drop phantom open rows after the first authoritative
        #: position snapshot (see Ledger.reconcile_open_positions).
        self._ledger_reconciled = False

        self._client: PtControlClient | None = None
        self._bars: queue.Queue[Kline] = queue.Queue(maxsize=10_000)
        self._last_open_time: dict[str, int] = {}
        #: Closed-bar polling fallback (see _poll_closed_bars): REST-polled
        #: markets never push market.kline from the engine.
        self._last_bar_poll = 0.0
        self._push_missing_logged: set[str] = set()
        self._positions: list[dict[str, Any]] = []
        #: position_id / exchange_position_id -> ledger key. An exit tag
        #: (paper_exit_/close_/ext_close_) names only the engine position id;
        #: once the position leaves the poll snapshot that id is the ONLY way
        #: to recover its member. Entry reports carry exchange_position_id,
        #: so the mapping exists before the close arrives.
        self._position_ledger_keys: dict[str, str] = {}
        self._seq = 0
        self._dropped_bars = 0
        self._stop = threading.Event()
        self._fills_due = threading.Event()
        self._next_fill_poll = 0.0
        self._next_position_poll = 0.0
        self._next_tick = 0.0
        #: Optional state publisher (the embedded GT runtime). Called on THIS
        #: runner thread at most once per second; it must only copy/assign,
        #: never block or call back into the runner.
        self._state_cb: Callable[[dict[str, Any]], None] | None = None
        self._last_state_publish = 0.0
        self._last_error = ""
        self.ctx = RunContext(self)

    @property
    def positions(self) -> list[dict[str, Any]]:
        return self._positions

    # -- public ------------------------------------------------------------

    def run(self) -> None:
        """Block until :meth:`stop` (or SIGINT/SIGTERM)."""
        self._install_signal_handlers()
        first = True
        try:
            while not self._stop.is_set():
                try:
                    if self._client is None or not self._client.connected:
                        self._connect(first)
                        first = False
                    self._drain_bars()
                    self._poll_closed_bars()
                    self._poll()
                    self._maybe_tick()
                except (PtError, TimeoutError, OSError) as exc:
                    log.warning("connection problem: %s", exc)
                    self._last_error = str(exc)
                    self._drop_client()
                    self._stop.wait(self.config.reconnect_sec)
                else:
                    self._last_error = ""
                    self._publish_state()
                    self._stop.wait(0.2)
        finally:
            self._shutdown()

    def stop(self) -> None:
        self._stop.set()

    def set_state_callback(
        self, callback: Callable[[dict[str, Any]], None] | None
    ) -> None:
        """Attach the 1 Hz status publisher (embedded GT runtime).

        The callback runs on the runner thread, so it sees a consistent
        snapshot of positions and the SQLite ledger without extra locking.
        """
        self._state_cb = callback

    # -- connection --------------------------------------------------------

    def _connect(self, first: bool) -> None:
        client = self._client_factory(self.config)
        client.connect()
        client.on_kline(self._on_kline)
        client.on_order(self._on_order)
        client.subscribe_market(
            self.strategy.symbols, market_type=self.strategy.market_type
        )
        # Order push is optional: an engine built before subscribe_orders
        # answers with a JSON-RPC error. Polling get_orders stays authoritative,
        # so a refusal must never drop the connection.
        try:
            client.subscribe_orders(
                self.strategy.symbols, market_type=self.strategy.market_type
            )
        except PtRpcError as exc:
            log.warning(
                "order push unavailable (%s); continuing with get_orders polling",
                exc,
            )
        self._client = client
        log.info(
            "connected to %s:%s, subscribed %s %s",
            self.config.host,
            self.config.port,
            self.strategy.market_type,
            self.strategy.symbols,
        )
        if first:
            self.strategy.on_start(self.ctx)
        else:
            # Bars received while the socket was down are gone; let the
            # strategy rebuild any stream-derived state from engine history.
            self.strategy.on_reconnect(self.ctx)
        self._sync_from_market(first=first)

    def _drop_client(self) -> None:
        client, self._client = self._client, None
        if client is not None:
            client.close()

    def _on_kline(self, bar: Kline) -> None:
        """Reader-thread callback: enqueue and return immediately."""
        try:
            self._bars.put_nowait(bar)
        except queue.Full:
            self._dropped_bars += 1
            if 0 == self._dropped_bars % 100:
                log.error(
                    "bar queue full, %d bars dropped — strategy is too slow",
                    self._dropped_bars,
                )

    def _on_order(self, _update: Mapping[str, Any]) -> None:
        """Reader-thread callback: flag an early fill poll, nothing else.

        The push payload's field names differ from a ``get_orders`` execution
        report, and push delivery is at-most-once. Recording a fill here would
        create a second, differently-shaped writer to the ledger, so the event
        only wakes :meth:`_ingest_fills`; that poll remains the source of
        truth and is idempotent on ``order_id``.
        """
        self._fills_due.set()

    # -- market data -------------------------------------------------------

    def _sync_from_market(self, *, first: bool) -> None:
        """Anchor on history, or replay the gap after a reconnect.

        On the first connection the strategy must NOT see the last 500 bars as
        if they had just closed: that would fire a burst of stale signals.
        (The leader's warm-up asks for 1000; this anchor sync only needs the
        newest bar, so 500 is enough here.)
        We only record the newest closed bar as the anchor. After a reconnect
        the same call replays exactly the bars newer than the anchor.
        """
        client = self._require_client()
        for symbol in self.strategy.symbols:
            snapshot = client.get_market(
                symbol, self.strategy.market_type, klines=500
            )
            bars = [b for b in snapshot.get("klines") or [] if b.get("closed")]
            if not bars:
                continue
            if first:
                newest = max(int(b["open_time"]) for b in bars)
                self._last_open_time[symbol] = newest
                log.info("%s anchored at open_time=%d", symbol, newest)
                continue
            anchor = self._last_open_time.get(symbol)
            replayed = 0
            for bar in sorted(bars, key=lambda b: int(b["open_time"])):
                open_time = int(bar["open_time"])
                if anchor is not None and open_time <= anchor:
                    continue
                self._dispatch(_bar_from_snapshot(bar, symbol, self.strategy.market_type))
                replayed += 1
            if replayed:
                log.info("%s gap-filled %d closed bars", symbol, replayed)

    #: How often the closed-bar fallback polls the market snapshot.
    BAR_POLL_SEC = 5.0

    def _poll_closed_bars(self) -> None:
        """Deliver closed bars when the engine has no push for this market.

        ``market.kline`` is emitted from the WebSocket kline handler only, so
        a REST-polled market (TradFi CFD) never pushes — a bar-driven strategy
        would sit idle forever. Poll the snapshot as a fallback; ``_dispatch``
        already drops bars at or below the last delivered open_time, so the
        push path and this one never double-fire.
        """
        client = self._client
        if client is None or not client.connected:
            return
        now = time.monotonic()
        if now - self._last_bar_poll < self.BAR_POLL_SEC:
            return
        self._last_bar_poll = now

        for symbol in self.strategy.symbols:
            try:
                snapshot = client.get_market(
                    symbol, self.strategy.market_type, klines=5
                )
            except (PtError, OSError, TimeoutError) as exc:
                log.warning("bar poll failed for %s: %s", symbol, exc)
                continue

            for row in snapshot.get("klines") or []:
                try:
                    bar = Kline.from_params(
                        {
                            **row,
                            "symbol": symbol,
                            "market_type": self.strategy.market_type,
                        }
                    )
                except (KeyError, TypeError, ValueError):
                    continue
                if not bar.closed:
                    continue
                last = self._last_open_time.get(symbol)
                if (last is None or bar.open_time > last) and symbol not in self._push_missing_logged:
                    self._push_missing_logged.add(symbol)
                    log.info(
                        "bar stream: %s %s delivers closed bars by polling "
                        "(no push on this market)",
                        symbol,
                        self.strategy.market_type,
                    )
                try:
                    self._bars.put_nowait(bar)
                except queue.Full:
                    self._dropped_bars += 1
                    break

    def _drain_bars(self) -> None:
        while True:
            try:
                bar = self._bars.get_nowait()
            except queue.Empty:
                return
            self._dispatch(bar)

    def _dispatch(self, bar: Kline) -> None:
        last = self._last_open_time.get(bar.symbol)
        if last is not None and bar.open_time <= last:
            return  # Duplicate or out of order: never re-fire a bar.
        self._last_open_time[bar.symbol] = bar.open_time
        try:
            self.strategy.on_bar(bar, self.ctx)
        except Exception:  # noqa: BLE001 - a strategy bug must not kill the feed
            log.exception("strategy.on_bar failed for %s", bar.symbol)

    # -- polling -----------------------------------------------------------

    def _maybe_tick(self) -> None:
        """Fire :meth:`StrategyBase.on_timer` at the configured cadence.

        Runs on the runner thread, between the fill/position polls. A strategy
        that raises must not take the loop down, so the exception is logged and
        the tick is simply skipped.
        """
        if self.config.tick_interval_sec <= 0.0:
            return
        now = time.monotonic()
        if now < self._next_tick:
            return
        self._next_tick = now + self.config.tick_interval_sec
        try:
            self.strategy.on_timer(self.ctx)
        except Exception:  # noqa: BLE001 - a strategy bug must not kill the loop
            log.exception("strategy.on_timer failed")

    def _poll(self) -> None:
        # An order.update push only lowers latency: clear the flag and pull
        # the next get_orders poll forward. The periodic poll still runs when
        # no push arrives, and the ledger dedupes overlapping reports.
        if self._fills_due.is_set():
            self._fills_due.clear()
            self._next_fill_poll = 0.0
        now = time.monotonic()
        if now >= self._next_fill_poll:
            self._next_fill_poll = now + self.config.poll_fills_sec
            self._ingest_fills()
        if now >= self._next_position_poll:
            self._next_position_poll = now + self.config.poll_positions_sec
            self._poll_positions()

    def _ingest_fills(self) -> None:
        """Fold the engine's execution reports into the ledger (idempotent).

        Three id shapes belong to this strategy:

        1. ``<strategy>:<seq>`` — an order this runner placed. Team orders are
           ``<team>:<member>:<seq>``; their ledger key collapses to
           ``<team>:<member>`` so the leader can attribute PnL per member.
        2. ``close_<position_id>`` / ``ext_close_<ref>`` — a close the ENGINE
           executed (protective exit, protective stop, ghost trace).
        3. ``paper_exit_<exchange_position_id>_<seq>`` — a paper-venue SL/TP
           exit. This is the DOMINANT exit path in paper mode (84 of 88 exits
           on 2026-11-27) and used to be dropped: the entry never netted out,
           the brake saw no loss, and the open row rotted.

        Engine closes carry no member suffix, so the position snapshot is used
        to recover the entry's full ``strategy_id``; an id the snapshot does
        not know falls back to the single-strategy default.
        """
        client = self._require_client()
        orders = client.call("get_orders")
        reports = orders.get("recentReports") or []
        # Same-batch order matters: PaperVenue reports ascending while
        # OrderTracker reports descending, and processing an exit before its
        # entry turns the entry into a false close (audit 2026-11-27 P3).
        reports = sorted(
            reports,
            key=lambda report: int(report.get("fill_time") or 0),
        )
        prefix = f"{self.strategy.name}:"
        for report in reports:
            client_order_id = str(report.get("client_order_id") or "")
            order_id = str(report.get("order_id") or "")
            # The engine may put the exit order id in `order_id` while
            # `client_order_id` keeps the ENTRY id: a paper venue exit can
            # report order_id=paper_exit_pp-744_2 with
            # client_order_id=xau_team:...:000002. Checking only the client id
            # booked the exit as a second entry, merged the position to 0.02
            # and lost the round trip (2026-12-11). An exit-shaped order id
            # therefore wins over the inherited client id.
            exit_id = order_id if order_id.startswith(
                ("close_", "ext_close_", "paper_exit_")
            ) else client_order_id
            if exit_id.startswith(("close_", "ext_close_", "paper_exit_")):
                key = self._exit_ledger_key(exit_id)
                if key is None:
                    continue  # Another strategy's close.
                strategy_id = key
                is_exit = True
            elif client_order_id.startswith(prefix):
                strategy_id = self._ledger_key(client_order_id)
                is_exit = False
                # Remember which member owns this engine position so the
                # later paper_exit_/close_ tag can be attributed even after
                # the position has left the poll snapshot.
                reference = str(
                    report.get("exchange_position_id") or ""
                )
                if reference:
                    self._position_ledger_keys[reference] = strategy_id
            else:
                continue  # Someone else's fill (another strategy or manual).
            closed = self.ledger.record_report(
                report,
                strategy_id=strategy_id,
                quanto_multiplier=self.strategy.quanto_multiplier,
                is_exit=is_exit,
            )
            if closed is not None:
                log.info(
                    "closed %s %s qty=%.6f gross=%.4f fees=%.4f net=%.4f",
                    closed.symbol,
                    closed.side,
                    closed.quantity,
                    closed.gross_pnl,
                    closed.fees,
                    closed.net_pnl,
                )

    def _ledger_key(self, strategy_id: str) -> str:
        """Collapse a full attribution id to its ledger key.

        Team orders are ``<team>:<member>:<seq>``; keying them per member
        (``<team>:<member>``) lets the leader attribute round trips and feed
        ``MemberContext.net_pnl_usdt``. Every other strategy keeps its
        top-level name, which is also what ``close_``/``paper_exit_`` tags
        resolve to when the position is unknown.
        """
        parts = strategy_id.split(":")
        if (
            len(parts) >= 3
            and parts[0] == self.strategy.name
            and parts[1]
        ):
            return f"{parts[0]}:{parts[1]}"
        return parts[0] if parts else self.strategy.name

    def _exit_reference(self, client_order_id: str) -> str:
        """Extract the engine position id from an exit tag."""
        reference = client_order_id
        if reference.startswith("paper_exit_"):
            reference = reference.removeprefix("paper_exit_")
            reference = reference.rsplit("_", 1)[0]
        else:
            for marker in ("ext_close_", "close_"):
                if reference.startswith(marker):
                    reference = reference.removeprefix(marker)
                    break
        return reference

    def _position_for_exit_tag(
        self, client_order_id: str
    ) -> dict[str, Any] | None:
        """Return the snapshot position an engine exit tag refers to."""
        reference = self._exit_reference(client_order_id)
        for position in self._positions:
            if str(position.get("position_id") or "") == reference:
                return position
            if str(position.get("exchange_position_id") or "") == reference:
                return position
        return None

    def _remember_position(self, position: dict[str, Any]) -> None:
        """Cache a polled position's ids -> ledger key for exit attribution."""
        strategy_id = str(position.get("strategy_id") or "")
        if not strategy_id:
            return
        if strategy_id != self.strategy.name and not strategy_id.startswith(
            f"{self.strategy.name}:"
        ):
            return
        key = self._ledger_key(strategy_id)
        for field in ("position_id", "exchange_position_id"):
            reference = str(position.get(field) or "")
            if reference:
                self._position_ledger_keys[reference] = key

    def _exit_ledger_key(self, client_order_id: str) -> str | None:
        """Ledger key for an engine close, or None when it is foreign.

        The cached position-id map is consulted first: the position may have
        left the poll snapshot by the time its exit fill arrives (the
        2026-11-27 mis-pairing: an entry was netted against the previous
        still-open leg). The snapshot, then the single-strategy default, are
        the fallbacks.
        """
        reference = self._exit_reference(client_order_id)
        cached = self._position_ledger_keys.pop(reference, None)
        if cached is not None:
            return cached
        position = self._position_for_exit_tag(client_order_id)
        if position is None:
            return self.strategy.name
        strategy_id = str(position.get("strategy_id") or "")
        if not strategy_id:
            return self.strategy.name
        if strategy_id != self.strategy.name and not strategy_id.startswith(
            f"{self.strategy.name}:"
        ):
            return None
        return self._ledger_key(strategy_id)

    def _poll_positions(self) -> None:
        client = self._require_client()
        snapshot = client.get_positions()
        positions = snapshot.get("positions") or []
        self._positions = positions
        prefix = f"{self.strategy.name}:"

        # One-shot reconcile: the engine is authoritative about what is open.
        # A ledger row it does not list is a phantom (a missed close, or the
        # pre-2026-11-16 orphan-exit bug) and would poison the next entry.
        if not self._ledger_reconciled:
            active_by_key: dict[str, set[tuple[str, str]]] = {}
            for position in positions:
                strategy_id = str(position.get("strategy_id") or "")
                if strategy_id != self.strategy.name and not strategy_id.startswith(prefix):
                    continue
                key = self._ledger_key(strategy_id)
                active_by_key.setdefault(key, set()).add(
                    (
                        str(position.get("symbol") or ""),
                        str(position.get("market_type") or ""),
                    )
                )
            keys = set(active_by_key) | {self.strategy.name}
            for key in self.ledger.open_strategy_ids():
                if key == self.strategy.name or key.startswith(prefix):
                    keys.add(key)
            removed = 0
            for key in keys:
                removed += self.ledger.reconcile_open_positions(
                    key, active_by_key.get(key, set())
                )
            self._ledger_reconciled = True
            if removed:
                log.warning(
                    "ledger: dropped %d phantom open row(s) not present in the "
                    "engine snapshot",
                    removed,
                )

        for position in positions:
            strategy_id = str(position.get("strategy_id") or "")
            # Manual orders land with an empty strategy id; only touch ours.
            if strategy_id and not strategy_id.startswith(prefix):
                continue
            self._remember_position(position)
            symbol = str(position.get("symbol") or "")
            self.ledger.update_excursion(
                strategy_id or self.strategy.name,
                symbol,
                float(position.get("unrealized_pnl") or 0.0),
            )
            try:
                self.strategy.on_position(position, self.ctx)
            except Exception:  # noqa: BLE001
                log.exception("strategy.on_position failed for %s", symbol)

    # -- orders ------------------------------------------------------------

    def place_order(
        self,
        symbol: str,
        side: str,
        quantity: float,
        **kwargs: Any,
    ) -> dict[str, Any]:
        self._seq += 1
        kwargs.setdefault("client_order_id", f"{self.strategy.name}:{self._seq:06d}")
        # The strategy's own market type, not the client's "futures" default:
        # a CFD strategy's sl_price entry is rejected as "CFD-only" when it
        # arrives tagged futures, and the order.update subscription is
        # filtered by market type, so a mismatch would hide its events.
        kwargs.setdefault("market_type", self.strategy.market_type)
        if self.config.dry_run:
            log.info(
                "DRY-RUN %s %s %.6f %s (%s)",
                side,
                symbol,
                quantity,
                kwargs["client_order_id"],
                kwargs,
            )
            return {"dry_run": True, "client_order_id": kwargs["client_order_id"]}
        return self._require_client().open_order(symbol, side, quantity, **kwargs)

    def close_position(
        self, position_id: str, quantity: float | None = None
    ) -> dict[str, Any]:
        if self.config.dry_run:
            log.info("DRY-RUN close %s qty=%s", position_id, quantity)
            return {"dry_run": True, "position_id": position_id}
        return self._require_client().close_position(position_id, quantity)

    def modify_sl_tp(
        self,
        position_id: str,
        *,
        sl_price: float | None = None,
        tp_price: float | None = None,
    ) -> dict[str, Any]:
        """Rewrite one CFD position's exchange-native stop/target."""
        if sl_price is None and tp_price is None:
            raise ValueError(
                "modify_sl_tp requires at least one of sl_price/tp_price"
            )
        if self.config.dry_run:
            log.info(
                "DRY-RUN modify %s sl=%s tp=%s",
                position_id,
                sl_price,
                tp_price,
            )
            return {"dry_run": True, "position_id": position_id}
        return self._require_client().modify_sl_tp(
            position_id, sl_price=sl_price, tp_price=tp_price
        )

    def cancel_order(self, order_id: str) -> dict[str, Any]:
        """Cancel one resting order on the engine."""
        if self.config.dry_run:
            log.info("DRY-RUN cancel %s", order_id)
            return {"dry_run": True, "cancelled": True, "order_id": order_id}
        return self._require_client().call(
            "cancel_order", {"order_id": order_id}
        )

    def get_orders(self) -> dict[str, Any]:
        """Resting orders plus recent execution reports."""
        if self.config.dry_run:
            return {"activeOrders": [], "recentReports": []}
        return self._require_client().call("get_orders")

    # -- shutdown ----------------------------------------------------------

    def _require_client(self) -> PtControlClient:
        if self._client is None:
            raise PtError("not connected")
        return self._client

    def _install_signal_handlers(self) -> None:
        if threading.current_thread() is not threading.main_thread():
            return

        def _handler(signum: int, _frame: Any) -> None:
            log.info("signal %s received, shutting down", signum)
            self.stop()

        for sig in (signal.SIGINT, signal.SIGTERM):
            try:
                signal.signal(sig, _handler)
            except (ValueError, OSError):  # pragma: no cover - platform edge
                pass

    # -- status publication -------------------------------------------------

    def _publish_state(self) -> None:
        """Copy the UI-facing state to the host at most once per second."""
        callback = self._state_cb
        if callback is None:
            return
        now = time.monotonic()
        if now - self._last_state_publish < 1.0:
            return
        self._last_state_publish = now
        try:
            callback(self._state_snapshot())
        except Exception:  # noqa: BLE001 - status must never stop trading
            log.exception("state publisher failed")

    def _state_snapshot(self) -> dict[str, Any]:
        """A plain dict the host can cache; bounded to the newest 20 trips."""
        return {
            "connected": bool(
                self._client is not None and self._client.connected
            ),
            "last_error": self._last_error,
            "positions": list(self._positions),
            "ledger": {
                "summary": self._session_summary(),
                "trips": [
                    asdict(trip)
                    for trip in self.ledger.recent_round_trips(20)
                ],
            },
        }

    def _session_summary(self) -> dict[str, float]:
        """Aggregate this strategy's trips, including per-member team keys.

        SQL aggregation, so the 1 Hz status publisher does not load the whole
        ledger on every tick.
        """
        return self.ledger.summary_for(self.strategy.name)

    def _shutdown(self) -> None:
        try:
            self.strategy.on_stop(self.ctx)
        except Exception:  # noqa: BLE001
            log.exception("strategy.on_stop failed")
        self._drop_client()
        summary = self._session_summary()
        if summary["trades"]:
            log.info(
                "session summary: trades=%.0f gross=%.4f fees=%.4f net=%.4f "
                "win_rate=%.2f fee_ratio=%.2f",
                summary["trades"],
                summary["gross_pnl"],
                summary["fees"],
                summary["net_pnl"],
                summary["win_rate"],
                summary["fee_ratio"],
            )
        if self._dropped_bars:
            log.warning("%d bars were dropped by the queue", self._dropped_bars)
        if self._owns_ledger:
            self.ledger.close()


def _default_client(config: RunnerConfig) -> PtControlClient:
    return PtControlClient(
        host=config.host,
        port=config.port,
        token=config.token,
        timeout=config.request_timeout,
    )


def _bar_from_snapshot(
    bar: Mapping[str, Any], symbol: str, market_type: str
) -> Kline:
    """Build a Kline from one ``get_market`` bar (which carries no symbol)."""
    return Kline(
        symbol=symbol,
        market_type=market_type,
        open_time=int(bar["open_time"]),
        close_time=int(bar["close_time"]),
        open=float(bar["open"]),
        high=float(bar["high"]),
        low=float(bar["low"]),
        close=float(bar["close"]),
        volume=float(bar.get("volume") or 0.0),
        closed=bool(bar.get("closed", True)),
    )


def load_strategy(spec: str) -> StrategyBase:
    """Load ``module:attr`` (attr defaults to ``STRATEGY``)."""
    module_name, _, attr = spec.partition(":")
    module = importlib.import_module(module_name)
    target = getattr(module, attr or "STRATEGY")
    return target() if isinstance(target, type) else target


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Headless strategy runner for pulseTrader"
    )
    parser.add_argument(
        "--strategy",
        default="app.strategies.base:NullStrategy",
        help="module:attr, attr defaults to STRATEGY",
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8081)
    parser.add_argument(
        "--token", default=os.environ.get("PULSE_CONTROL_TOKEN") or None
    )
    parser.add_argument("--ledger", default="data/pt_ledger.db")
    parser.add_argument(
        "--fee-bp",
        type=float,
        default=3.85,
        help=(
            "per-side fee applied when the engine reports no fee "
            "(default: measured live rate; 0 disables)"
        ),
    )
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "--tick-sec",
        type=float,
        default=2.0,
        help="on_timer cadence in seconds (0 disables; default 2.0)",
    )
    parser.add_argument(
        "--log-level", default="INFO", choices=["DEBUG", "INFO", "WARNING"]
    )
    args = parser.parse_args(argv)

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )

    config = RunnerConfig(
        host=args.host,
        port=args.port,
        token=args.token,
        ledger_path=args.ledger,
        fee_bp=args.fee_bp,
        dry_run=args.dry_run,
        tick_interval_sec=args.tick_sec,
    )
    runner = Runner(config, load_strategy(args.strategy))
    runner.run()
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
