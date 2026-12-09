"""In-process transport for :class:`app.pt_control.PtControlClient`.

The single-process client hosts the GT runtime inside the pulseTrader
process, so requests no longer need a TCP socket. This module implements the
transport contract that ``PtControlClient`` accepts:

* ``start(dispatch)`` starts the push pump and hands every decoded
  notification to the client's normal ``_dispatch`` method;
* ``call(method, params)`` forwards one request to the ``_ptbridge`` builtin
  module, which invokes the engine's ``MethodRegistry`` and converts errors
  back into JSON-RPC error envelopes;
* ``close()`` stops the pump.

The four subscription methods are connection-scoped in the socket server and
are absent from the MethodRegistry, so the transport answers them locally and
applies the same market/symbol filters to the pushed events.

This file is local to the pulseTrader repository and is not copied by
``sync-gt-runtime.sh``.
"""

from __future__ import annotations

import json
import threading
import time
from collections.abc import Callable, Mapping
from typing import Any

#: Methods the socket server intercepts before the MethodRegistry. The bridge
#: must never forward them: the registry has no handler for them.
_SUBSCRIPTION_METHODS = frozenset(
    {
        "subscribe_market",
        "unsubscribe_market",
        "subscribe_orders",
        "unsubscribe_orders",
    }
)


def _load_bridge() -> Any:
    """Import the C++ builtin module that only exists in embedded builds."""
    import _ptbridge  # type: ignore[import-not-found]

    return _ptbridge


class EmbeddedTransport:
    """``PtControlClient`` transport backed by the in-process engine.

    Parameters:
        stack: ``"sim"`` (default) or ``"live"``. Selects which engine book
            the bridge dispatches against.
        bridge: optional module-like object exposing ``call``, ``wait_push``
            and ``should_stop``. Tests inject a fake; production code leaves
            it as ``None`` so ``_ptbridge`` is imported on start.
    """

    def __init__(self, stack: str = "sim", *, bridge: Any | None = None) -> None:
        self.stack = stack
        self._bridge = bridge
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._dispatch: Callable[[Mapping[str, Any]], None] | None = None
        self._connected = False
        self._market_filter: dict[str, Any] | None = None
        self._order_filter: dict[str, Any] | None = None

    # -- lifecycle ---------------------------------------------------------

    @property
    def connected(self) -> bool:
        return self._connected

    def start(self, dispatch: Callable[[Mapping[str, Any]], None]) -> None:
        """Start the push pump. Idempotent for one connect/disconnect cycle."""
        if self._connected:
            raise RuntimeError(f"transport already started for stack {self.stack}")

        if self._bridge is None:
            self._bridge = _load_bridge()

        self._dispatch = dispatch
        self._stop.clear()
        self._thread = threading.Thread(
            target=self._pump, name=f"gt-push-{self.stack}", daemon=True
        )
        self._thread.start()
        self._connected = True

    def close(self) -> None:
        """Stop the pump and wait briefly for it to leave ``wait_push``."""
        self._connected = False
        self._stop.set()
        thread, self._thread = self._thread, None
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=2.0)

    # -- requests ----------------------------------------------------------

    def call(
        self, method: str, params: Mapping[str, Any] | None = None
    ) -> dict[str, Any]:
        """Forward one control method; raise ``PtRpcError`` on an error reply."""
        params = dict(params or {})

        # Subscription methods are connection-scoped in the socket server, so
        # the transport tracks them locally instead of asking the registry.
        if method in _SUBSCRIPTION_METHODS:
            return self._subscription(method, params)

        # The engine registry has no authentication: an embedded caller is
        # already inside the trust boundary. Accept the client's legacy auth
        # frame so the socket and embedded paths stay interchangeable.
        if method == "auth":
            return {"ok": True}

        bridge = self._bridge
        if bridge is None:
            from app.pt_control import PtConnectionError

            raise PtConnectionError("embedded bridge is not started")

        reply = bridge.call(method, json.dumps(params), self.stack)
        message = json.loads(reply or "{}")

        error = message.get("error")
        if isinstance(error, Mapping):
            from app.pt_control import PtRpcError

            raise PtRpcError(
                int(error.get("code", -32603)),
                str(error.get("message", "embedded call failed")),
                error.get("data"),
            )

        result = message.get("result")
        return result if isinstance(result, dict) else {"value": result}

    def _subscription(
        self, method: str, params: Mapping[str, Any]
    ) -> dict[str, Any]:
        channel = "order" if "orders" in method else "kline"
        subscribing = method.startswith("subscribe")

        if channel == "kline":
            self._market_filter = (
                {
                    "market_type": str(params.get("market_type") or ""),
                    "symbols": set(params.get("symbols") or []),
                }
                if subscribing
                else None
            )
        else:
            self._order_filter = (
                {
                    "market_type": str(params.get("market_type") or ""),
                    "symbols": set(params.get("symbols") or []),
                }
                if subscribing
                else None
            )

        return {"subscribed": subscribing, "channel": channel}

    # -- push pump ---------------------------------------------------------

    def _pump(self) -> None:
        bridge = self._bridge
        while not self._stop.is_set():
            try:
                line = bridge.wait_push(self.stack, 250)
            except Exception:  # noqa: BLE001 - bridge closed during shutdown
                if self._stop.is_set():
                    break
                time.sleep(0.05)
                continue

            if not line:
                continue

            try:
                message = json.loads(line)
            except json.JSONDecodeError:
                continue

            if not self._accepts(message):
                continue

            dispatch = self._dispatch
            if dispatch is not None:
                dispatch(message)

    def _accepts(self, message: Mapping[str, Any]) -> bool:
        """Apply the same channel/market/symbol filters the socket server does."""
        method = message.get("method")
        params = message.get("params") or {}

        if method == "market.kline":
            return _matches(self._market_filter, params)
        if method == "order.update":
            return _matches(self._order_filter, params)
        return False


def _matches(filters: Mapping[str, Any] | None, params: Mapping[str, Any]) -> bool:
    if filters is None:
        return False

    market_type = str(params.get("market_type") or "")
    if filters["market_type"] and filters["market_type"] != market_type:
        return False

    symbols = filters["symbols"]
    if symbols and str(params.get("symbol") or "") not in symbols:
        return False

    return True
