"""Tests for the in-process PtControlClient transport (P4).

These run without the embedded interpreter: a fake ``_ptbridge`` module stands
in for the C++ builtin. The point is the transport contract — request
delegation, local subscription handling, push filtering and dispatch into the
client's normal callbacks.

Run:
    python3 gt/tests/test_embedded_transport.py
"""

from __future__ import annotations

import json
import queue
import sys
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from embedded_transport import EmbeddedTransport  # noqa: E402
from app.pt_control import (  # noqa: E402
    Kline,
    PtControlClient,
    PtRpcError,
)


class FakeBridge:
    """Module-like stand-in for the C++ ``_ptbridge`` builtin."""

    def __init__(self) -> None:
        self.calls: list[tuple[str, str, dict]] = []
        self.lines: queue.Queue[str] = queue.Queue()
        self.stop_requested = False

    def call(self, method: str, params_json: str, stack: str) -> str:
        params = json.loads(params_json)
        self.calls.append((stack, method, params))
        if method == "fail":
            return json.dumps(
                {"error": {"code": 9102, "message": "method not found"}}
            )
        return json.dumps({"result": {"echo": params}})

    def wait_push(self, stack: str, timeout_ms: int) -> str | None:
        try:
            return self.lines.get(timeout=timeout_ms / 1000.0)
        except queue.Empty:
            return None

    def should_stop(self) -> bool:
        return self.stop_requested


def bar(symbol: str = "XAUUSD") -> dict:
    return {
        "symbol": symbol,
        "market_type": "cfd",
        "open_time": 1_700_000_000_000,
        "close_time": 1_700_000_059_999,
        "open": 4000.0,
        "high": 4001.0,
        "low": 3999.0,
        "close": 4000.5,
        "volume": 12.0,
        "closed": True,
    }


def push(bridge: FakeBridge, method: str, params: dict) -> None:
    bridge.lines.put(
        json.dumps({"jsonrpc": "2.0", "method": method, "params": params})
    )


class EmbeddedTransportTests(unittest.TestCase):
    def make_client(self, bridge: FakeBridge) -> PtControlClient:
        client = PtControlClient(transport=EmbeddedTransport(bridge=bridge))
        client.connect()
        self.addCleanup(client.close)
        return client

    def test_call_is_forwarded_to_the_bridge(self) -> None:
        bridge = FakeBridge()
        client = self.make_client(bridge)

        result = client.call("get_status", {"market": "cfd"})

        self.assertEqual({"echo": {"market": "cfd"}}, result)
        self.assertEqual(
            [("sim", "get_status", {"market": "cfd"})], bridge.calls
        )

    def test_error_reply_becomes_pt_rpc_error(self) -> None:
        bridge = FakeBridge()
        client = self.make_client(bridge)

        with self.assertRaises(PtRpcError) as raised:
            client.call("fail")

        self.assertEqual(9102, raised.exception.code)

    def test_subscriptions_are_answered_locally(self) -> None:
        bridge = FakeBridge()
        client = self.make_client(bridge)

        result = client.subscribe_market(["XAUUSD"], market_type="cfd")

        self.assertTrue(result["subscribed"])
        self.assertEqual("kline", result["channel"])
        # The registry has no subscribe_market handler; the transport must
        # never forward it.
        self.assertEqual([], bridge.calls)

        client.unsubscribe_market()
        self.assertEqual([], bridge.calls)

    def test_market_push_is_dispatched_and_filtered(self) -> None:
        bridge = FakeBridge()
        client = self.make_client(bridge)

        received: list[Kline] = []
        arrived = threading.Event()

        def on_kline(kline: Kline) -> None:
            received.append(kline)
            arrived.set()

        client.on_kline(on_kline)
        client.subscribe_market(["XAUUSD"], market_type="cfd")

        push(bridge, "market.kline", bar("XAUUSD"))
        self.assertTrue(arrived.wait(2.0))
        self.assertEqual("XAUUSD", received[0].symbol)

        # A different symbol must be filtered out by the transport before it
        # reaches the client's callback.
        push(bridge, "market.kline", bar("XAGUSD"))
        time.sleep(0.3)
        self.assertEqual(1, len(received))

    def test_order_push_is_dispatched(self) -> None:
        bridge = FakeBridge()
        client = self.make_client(bridge)

        updates: list[dict] = []
        arrived = threading.Event()

        def on_order(update: dict) -> None:
            updates.append(update)
            arrived.set()

        client.on_order(on_order)
        client.subscribe_orders(["XAUUSD"], market_type="cfd")

        push(
            bridge,
            "order.update",
            {"event": "completed", "symbol": "XAUUSD", "market_type": "cfd"},
        )

        self.assertTrue(arrived.wait(2.0))
        self.assertEqual("completed", updates[0]["event"])

    def test_live_stack_selection_is_passed_to_the_bridge(self) -> None:
        bridge = FakeBridge()
        client = PtControlClient(
            transport=EmbeddedTransport(stack="live", bridge=bridge)
        )
        client.connect()
        self.addCleanup(client.close)

        client.call("get_status")

        self.assertEqual("live", bridge.calls[0][0])

    def test_close_stops_the_pump(self) -> None:
        bridge = FakeBridge()
        client = PtControlClient(transport=EmbeddedTransport(bridge=bridge))
        client.connect()
        client.close()

        self.assertFalse(client.connected)
        # The transport thread is daemon and must exit promptly; give it a
        # moment and assert the client can be reopened? PtControlClient is
        # single-use per connect() by design, so only the closed state is
        # checked here.


if __name__ == "__main__":
    unittest.main(verbosity=2)
