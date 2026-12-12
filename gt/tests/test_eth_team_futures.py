"""The ETH GT team: futures sizing and the order shape.

The ETH roster reuses the gold member classes with symbol=ETH_USDT and
market_type=futures. These tests pin the two differences that matter at the
execution boundary: whole contracts (no 0.01-lot grid) and no CFD-only
exchange-native sl/tp fields on the engine's open_order payload.
"""

from __future__ import annotations

import sys
import time
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "gt"))

from app.team.leader import TeamLeader  # noqa: E402
from app.team.model import Intent  # noqa: E402

CONFIG = ROOT / "gt/config/team.eth.paper.json"


class FakeContext:
    def __init__(self) -> None:
        self.orders: list[tuple[str, str, float, dict]] = []
        self.logs: list[str] = []

    def positions(self) -> list[dict]:
        return []

    def log(self, fmt: str, *args: object) -> None:
        self.logs.append(fmt % args)

    def open_order(self, symbol: str, side: str, quantity: float,
                   **kwargs: dict) -> dict:
        self.orders.append((symbol, side, quantity, kwargs))
        return {"order_id": "fake-1", "status": "open"}

    def now_ms(self) -> int:
        return int(time.time() * 1000)


def make_bar(price: float = 1460.0) -> SimpleNamespace:
    return SimpleNamespace(
        close=price,
        close_time=int(time.time() * 1000),
    )


class EthTeamFuturesTest(unittest.TestCase):
    def test_config_is_futures_on_eth(self) -> None:
        leader = TeamLeader(CONFIG)
        self.assertEqual("futures", leader.market_type)
        self.assertEqual(["ETH_USDT"], leader.symbols)
        self.assertAlmostEqual(0.01, leader.quanto_multiplier)
        self.assertIn("eth_supertrend_1m", leader._members)

    def test_entry_sends_whole_contracts_without_cfd_stops(self) -> None:
        leader = TeamLeader(CONFIG)
        ctx = FakeContext()
        intent = Intent(
            symbol="ETH_USDT",
            side="buy",
            quantity=10.0,
            sl_price=1458.0,
            tp_price=1462.0,
            reason="test",
        )

        leader._approve(intent, "eth_supertrend_1m", make_bar(), ctx)

        self.assertEqual(1, len(ctx.orders))
        symbol, side, quantity, kwargs = ctx.orders[0]
        self.assertEqual("ETH_USDT", symbol)
        self.assertEqual("buy", side)
        self.assertEqual(10.0, quantity)
        self.assertNotIn("sl_price", kwargs)
        self.assertNotIn("tp_price", kwargs)
        self.assertEqual("market", kwargs["order_type"])
        self.assertEqual(200.0, kwargs["leverage"])
        self.assertTrue(
            kwargs["client_order_id"].startswith(
                "eth_team:eth_supertrend_1m:"
            )
        )

    def test_fractional_contracts_are_rejected(self) -> None:
        leader = TeamLeader(CONFIG)
        ctx = FakeContext()
        intent = Intent(
            symbol="ETH_USDT",
            side="buy",
            quantity=1.5,
            sl_price=1458.0,
            tp_price=1462.0,
            reason="test",
        )

        leader._approve(intent, "eth_supertrend_1m", make_bar(), ctx)

        self.assertEqual([], ctx.orders)


if __name__ == "__main__":
    unittest.main()
