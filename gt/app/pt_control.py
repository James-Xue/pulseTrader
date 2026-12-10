"""Headless client for the pulseTrader control socket (PT).

The existing :mod:`app.ipc_client` receives market data from the *Qt client's*
data server on port 8090. That server only exists while the GUI is open, and
it is a monitor-grade feed: a strategy cannot depend on it.

This module talks to the engine itself on port 8081 (newline-delimited
JSON-RPC 2.0, see pulseTrader ``docs/control-push.md``):

* request/response calls (``get_market``, ``get_positions``, ``open_order``);
* subscription push: ``subscribe_market`` then one ``market.kline``
  notification per CLOSED bar, plus ``subscribe_orders`` then one
  ``order.update`` notification per order lifecycle event. Both channels can
  share this one connection.

Order push is an at-most-once latency hint: notifications are not replayed
after a reconnect, so callers must keep reconciliation (``get_orders`` /
``get_positions``) as the source of truth.

The client is deliberately independent of Qt so a strategy can run headless.
One reader thread owns every socket read; callers block on a per-request
event, which keeps request/response correlation correct even while
notifications are flowing.

Reconnection is the caller's job: on disconnect every pending call fails with
:class:`PtConnectionError`. The runner is expected to reconnect, re-subscribe,
and backfill the gap with :meth:`PtControlClient.get_market`.
"""

from __future__ import annotations

import itertools
import json
import socket
import threading
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
from typing import Any


class PtError(RuntimeError):
    """Base class for every failure raised by this module."""


class PtConnectionError(PtError):
    """The socket is closed, refused, or dropped mid-request."""


class PtRpcError(PtError):
    """The engine answered with a JSON-RPC error object."""

    def __init__(self, code: int, message: str, data: Any = None) -> None:
        super().__init__(f"{code}: {message}")
        self.code = code
        self.message = message
        self.data = data


@dataclass(frozen=True)
class Kline:
    """One closed 1-minute bar pushed by ``market.kline``."""

    symbol: str
    market_type: str
    open_time: int
    close_time: int
    open: float
    high: float
    low: float
    close: float
    volume: float
    closed: bool

    @classmethod
    def from_params(cls, params: Mapping[str, Any]) -> Kline:
        return cls(
            symbol=str(params["symbol"]),
            market_type=str(params["market_type"]),
            open_time=int(params["open_time"]),
            close_time=int(params["close_time"]),
            open=float(params["open"]),
            high=float(params["high"]),
            low=float(params["low"]),
            close=float(params["close"]),
            volume=float(params["volume"]),
            closed=bool(params.get("closed", True)),
        )


KlineCallback = Callable[[Kline], None]
OrderUpdateCallback = Callable[[Mapping[str, Any]], None]


class _Pending:
    """One in-flight request waiting for its reply."""

    __slots__ = ("event", "result", "error")

    def __init__(self) -> None:
        self.event = threading.Event()
        self.result: dict[str, Any] | None = None
        self.error: PtRpcError | None = None


class PtControlClient:
    """Blocking JSON-RPC client for the pulseTrader engine control socket.

    Parameters:
        host: engine control bind address (loopback by default).
        port: engine control port (``[control] port`` in trading.toml).
        token: optional ``[control] token``; sent as the first line, as
            ``{"method":"auth","params":{"token":...}}``.
        timeout: seconds to wait for each request reply.
        transport: optional in-process transport. When given, no socket is
            opened: :meth:`connect` starts the transport's push pump and
            :meth:`call` delegates every request to it. The object must expose
            ``start(dispatch)``, ``call(method, params)``, ``close()`` and a
            ``connected`` property; the embedded GT runtime supplies
            ``gt.embedded_transport.EmbeddedTransport``.

    The constructor does not connect; call :meth:`connect`.
    """

    def __init__(
        self,
        host: str = "127.0.0.1",
        port: int = 8081,
        token: str | None = None,
        timeout: float = 5.0,
        *,
        transport: Any | None = None,
    ) -> None:
        self._host = host
        self._port = port
        self._token = token
        self._timeout = timeout
        self._transport = transport
        self._transport_started = False

        self._sock: socket.socket | None = None
        self._reader: threading.Thread | None = None
        self._ids = itertools.count(1)
        self._pending: dict[int, _Pending] = {}
        self._lock = threading.Lock()
        self._write_lock = threading.Lock()
        self._closed = threading.Event()

        self._kline_callback: KlineCallback | None = None
        self._order_callback: OrderUpdateCallback | None = None
        self._market_subscription: dict[str, Any] | None = None
        self._order_subscription: dict[str, Any] | None = None

    # -- lifecycle ---------------------------------------------------------

    @property
    def connected(self) -> bool:
        if self._transport is not None:
            return self._transport_started and not self._closed.is_set()
        return self._sock is not None and not self._closed.is_set()

    def connect(self) -> None:
        """Open the transport (socket or embedded) and authenticate."""
        if self._sock is not None or self._transport_started:
            raise PtError("already connected")

        # Embedded path: the transport owns request dispatch and the push
        # pump. The client's own reader thread and framing are bypassed; the
        # transport feeds decoded JSON-RPC messages back through _dispatch so
        # callbacks behave exactly like the socket path.
        if self._transport is not None:
            self._closed.clear()
            self._transport.start(self._dispatch)
            self._transport_started = True
            if self._token:
                self.call("auth", {"token": self._token})
            return

        sock = socket.create_connection((self._host, self._port), timeout=10.0)
        sock.settimeout(None)  # the reader blocks; deadlines live in call()
        self._sock = sock
        self._closed.clear()
        self._reader = threading.Thread(
            target=self._read_loop, name="pt-control-reader", daemon=True
        )
        self._reader.start()
        if self._token:
            self.call("auth", {"token": self._token})

    def close(self) -> None:
        """Shut the transport down; the reader/push threads exit on their own."""
        self._closed.set()

        if self._transport is not None:
            self._transport.close()
            self._transport_started = False
            self._fail_pending(PtConnectionError("client closed"))
            return

        sock, self._sock = self._sock, None
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()
        self._fail_pending(PtConnectionError("client closed"))

    def __enter__(self) -> PtControlClient:
        self.connect()
        return self

    def __exit__(self, *exc_info: object) -> None:
        self.close()

    # -- request / response ------------------------------------------------

    def call(
        self,
        method: str,
        params: Mapping[str, Any] | None = None,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        """Send one request and return its ``result`` object.

        Raises:
            PtRpcError: the engine returned a JSON-RPC error.
            PtConnectionError: the socket dropped before the reply arrived.
            TimeoutError: no reply within the timeout.
        """
        # Embedded path: the transport performs the in-process registry call.
        # Subscription methods are answered by the transport itself (the
        # socket server intercepts them before the MethodRegistry), and the
        # GIL is released inside the C++ bridge, so this call never blocks
        # the interpreter's other threads for the duration of a REST round
        # trip.
        if self._transport is not None:
            if self._closed.is_set() or not self._transport_started:
                raise PtConnectionError("not connected")
            return self._transport.call(
                method, dict(params) if params is not None else {}
            )

        sock = self._sock
        if sock is None or self._closed.is_set():
            raise PtConnectionError("not connected")

        request_id = next(self._ids)
        pending = _Pending()
        with self._lock:
            self._pending[request_id] = pending

        message: dict[str, Any] = {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
        }
        if params is not None:
            message["params"] = dict(params)
        frame = (json.dumps(message) + "\n").encode("utf-8")

        try:
            with self._write_lock:
                sock.sendall(frame)
        except OSError as exc:
            with self._lock:
                self._pending.pop(request_id, None)
            raise PtConnectionError(f"send failed: {exc}") from exc

        if not pending.event.wait(self._timeout if timeout is None else timeout):
            with self._lock:
                self._pending.pop(request_id, None)
            raise TimeoutError(f"{method}: no reply within the timeout")
        if pending.error is not None:
            raise pending.error
        return pending.result or {}

    # -- market data push --------------------------------------------------

    def on_kline(self, callback: KlineCallback | None) -> None:
        """Register the callback invoked for every pushed closed bar.

        Runs on the reader thread: keep it short and hand off heavy work.
        """
        self._kline_callback = callback

    def subscribe_market(
        self,
        symbols: Sequence[str] | None = None,
        market_type: str = "futures",
        channel: str = "kline",
    ) -> dict[str, Any]:
        """Subscribe to closed-bar push on this connection.

        An empty/omitted ``symbols`` subscribes to every symbol of the market.
        The subscription is remembered so :meth:`resubscribe` can restore it
        after a reconnect.
        """
        params: dict[str, Any] = {"channel": channel, "market_type": market_type}
        if symbols:
            params["symbols"] = list(symbols)
        result = self.call("subscribe_market", params)
        self._market_subscription = params
        return result

    def unsubscribe_market(self) -> dict[str, Any]:
        result = self.call("unsubscribe_market")
        self._market_subscription = None
        return result

    # -- order push --------------------------------------------------------

    def on_order(self, callback: OrderUpdateCallback | None) -> None:
        """Register the callback invoked for every ``order.update`` event.

        The callback receives the raw notification ``params`` mapping, whose
        field names differ from a ``get_orders`` execution report. Runs on the
        reader thread: keep it short and hand off heavy work.
        """
        self._order_callback = callback

    def subscribe_orders(
        self,
        symbols: Sequence[str] | None = None,
        market_type: str = "futures",
    ) -> dict[str, Any]:
        """Subscribe to order lifecycle push on this connection.

        Events are ``submitted`` and ``completed``. An empty/omitted
        ``symbols`` subscribes to every symbol of the market. The subscription
        is remembered so :meth:`resubscribe` can restore it after a reconnect;
        it is independent of the market/kline subscription on the same socket.
        """
        params: dict[str, Any] = {"channel": "order", "market_type": market_type}
        if symbols:
            params["symbols"] = list(symbols)
        result = self.call("subscribe_orders", params)
        self._order_subscription = params
        return result

    def unsubscribe_orders(self) -> dict[str, Any]:
        """Clear only the order channel (the kline subscription survives)."""
        result = self.call("unsubscribe_orders")
        self._order_subscription = None
        return result

    def resubscribe(self) -> dict[str, Any] | None:
        """Re-issue every remembered subscription after a reconnect.

        The market and order channels are independent, so both are replayed.
        Returns the market reply when that channel was subscribed, otherwise
        the order reply, or ``None`` when nothing was remembered.
        """
        result: dict[str, Any] | None = None
        if self._market_subscription is not None:
            result = self.call("subscribe_market", self._market_subscription)
        if self._order_subscription is not None:
            order_result = self.call("subscribe_orders", self._order_subscription)
            if result is None:
                result = order_result
        return result

    # -- trading helpers ---------------------------------------------------

    def open_order(
        self,
        symbol: str,
        side: str,
        quantity: float,
        *,
        market_type: str = "futures",
        order_type: str | None = None,
        price: float | None = None,
        leverage: float | None = None,
        reduce_only: bool | None = None,
        client_order_id: str | None = None,
        size_authority: str = "caller",
        sl_price: float | None = None,
        tp_price: float | None = None,
        attribution: str | None = None,
    ) -> dict[str, Any]:
        """Place an order with an AUTHORITATIVE size.

        ``size_authority="caller"`` tells the engine to reject an over-budget
        order rather than shrink it: a strategy's stop distance and R-multiple
        assume exactly ``quantity``. Pass ``"engine"`` to restore the legacy
        reduce-to-fit behaviour.

        ``client_order_id`` becomes the position's ``strategy_id`` in the
        engine, so encode the strategy name there for attribution. When the
        order RE-ISSUES another strategy's position under a different
        correlation id (the sim→live account mirror), pass the source strategy
        in ``attribution`` instead: the engine keeps ``strategy_id`` as the
        correlation key and exposes ``attribution`` for display.

        ``sl_price`` / ``tp_price`` are exchange-native protective prices.
        A caller-authoritative CFD open MUST carry ``sl_price``: the engine
        runs no software exit on an external position, so the exchange-side
        stop is the protection floor and the order is rejected without it.
        For futures the floor comes from the engine's
        ``[risk] exchange_stop_enabled`` setting instead.
        """
        params: dict[str, Any] = {
            "symbol": symbol,
            "side": side,
            "quantity": quantity,
            "market_type": market_type,
            "size_authority": size_authority,
        }
        if order_type is not None:
            params["type"] = order_type
        if price is not None:
            params["price"] = price
        if leverage is not None:
            params["leverage"] = leverage
        if reduce_only is not None:
            params["reduce_only"] = reduce_only
        if client_order_id is not None:
            params["client_order_id"] = client_order_id
        if sl_price is not None:
            params["sl_price"] = sl_price
        if tp_price is not None:
            params["tp_price"] = tp_price
        if attribution is not None:
            params["attribution"] = attribution
        return self.call("open_order", params)

    def close_position(
        self, position_id: str, quantity: float | None = None
    ) -> dict[str, Any]:
        params: dict[str, Any] = {"position_id": position_id}
        if quantity is not None:
            params["quantity"] = quantity
        return self.call("close_position", params)

    def modify_sl_tp(
        self,
        position_id: str,
        *,
        sl_price: float | None = None,
        tp_price: float | None = None,
    ) -> dict[str, Any]:
        """Adjust an open CFD position's exchange-native stop/target.

        Sends only the prices that are not None: omitting one leaves the
        engine's (and therefore the exchange's) current value untouched, which
        is what a tighten-only guard needs. The engine refuses a request with
        neither price, so the same rule is enforced locally before any frame
        is written.
        """
        if sl_price is None and tp_price is None:
            raise ValueError(
                "modify_sl_tp requires at least one of sl_price/tp_price"
            )
        params: dict[str, Any] = {"position_id": position_id}
        if sl_price is not None:
            params["sl_price"] = sl_price
        if tp_price is not None:
            params["tp_price"] = tp_price
        return self.call("modify_sl_tp", params)

    def get_positions(self) -> dict[str, Any]:
        return self.call("get_positions")

    def get_market(
        self,
        symbol: str,
        market_type: str = "futures",
        klines: int = 0,
        book_levels: int | None = None,
    ) -> dict[str, Any]:
        """Snapshot one symbol; ``klines > 0`` also returns up to 500 bars.

        ``book_levels`` is sent only when given; the engine's own default is
        5 levels per side.
        """
        params: dict[str, Any] = {"symbol": symbol, "market_type": market_type}
        if klines:
            params["klines"] = klines
        if book_levels is not None:
            params["book_levels"] = int(book_levels)
        return self.call("get_market", params)

    # -- reader thread -----------------------------------------------------

    def _read_loop(self) -> None:
        sock = self._sock
        if sock is None:
            return
        reader = sock.makefile("rb")
        try:
            for raw in reader:
                if self._closed.is_set():
                    break
                line = raw.strip()
                if not line:
                    continue
                try:
                    message = json.loads(line)
                except json.JSONDecodeError:
                    continue
                self._dispatch(message)
        except OSError:
            pass
        finally:
            try:
                reader.close()
            except OSError:
                pass
            self._closed.set()
            self._fail_pending(PtConnectionError("connection dropped"))

    def _dispatch(self, message: Mapping[str, Any]) -> None:
        if "id" in message and message["id"] is not None:
            self._resolve(int(message["id"]), message)
            return
        method = message.get("method")
        if method == "market.kline" and self._kline_callback is not None:
            params = message.get("params") or {}
            try:
                bar = Kline.from_params(params)
            except (KeyError, TypeError, ValueError):
                return
            self._kline_callback(bar)
        elif method == "order.update" and self._order_callback is not None:
            params = message.get("params")
            if isinstance(params, Mapping):
                self._order_callback(params)

    def _resolve(self, request_id: int, message: Mapping[str, Any]) -> None:
        with self._lock:
            pending = self._pending.pop(request_id, None)
        if pending is None:
            return
        error = message.get("error")
        if isinstance(error, Mapping):
            pending.error = PtRpcError(
                int(error.get("code", -32603)),
                str(error.get("message", "unknown error")),
                error.get("data"),
            )
        else:
            result = message.get("result")
            pending.result = result if isinstance(result, dict) else {"value": result}
        pending.event.set()

    def _fail_pending(self, exc: PtError) -> None:
        with self._lock:
            pending = list(self._pending.values())
            self._pending.clear()
        for item in pending:
            item.error = exc
            item.event.set()
