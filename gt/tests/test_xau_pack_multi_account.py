"""Multi-account real-mirror tests for the XAU pack executor.

The control file schema 5 adds an ``accounts`` map:
``{account_id: {"enabled": bool, "lot_multiplier": float}}``. Each real
account runs its own executor instance with its own state file; the primary
("live") instance also consumes pack signals, while follower instances mirror
every simulated position (including pack-owned ones) through the account path.

Run:
    python3 gt/tests/test_xau_pack_multi_account.py -v
"""

from __future__ import annotations

import datetime as dt
import json
import os
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from app.xau_pack.executor import (  # noqa: E402
    CONTROL_SCHEMA,
    PackConfig,
    XauPackExecutor,
    _parse_accounts,
)
from app.xau_pack.mapping import now_tz  # noqa: E402


class FakeClient:
    """Duck-typed PtControlClient for both the sim and real books."""

    def __init__(self, prefix: str) -> None:
        self.prefix = prefix
        self.positions: list[dict] = []
        self.calls: list[tuple] = []
        self.open_kwargs: list[dict] = []
        self._seq = 0

    def connect(self) -> None:
        return None

    def close(self) -> None:
        return None

    def get_market(self, symbol: str, market_type: str) -> dict:
        return {
            "ticker": {
                "last": 4000.0,
                "timestamp": int(time.time() * 1000),
            }
        }

    def get_positions(self) -> dict:
        return {"positions": [dict(row) for row in self.positions]}

    def open_order(self, symbol: str, side: str, quantity: float,
                   **kwargs) -> dict:
        self._seq += 1
        self.open_kwargs.append(dict(kwargs))
        position_id = f"{self.prefix}-{self._seq}"
        self.calls.append((
            "open", side, quantity, kwargs.get("sl_price"),
            kwargs.get("tp_price"), kwargs.get("client_order_id"),
        ))
        self.positions.append({
            "position_id": position_id,
            "exchange_position_id": f"{self.prefix}-ex-{self._seq}",
            "strategy_id": kwargs.get("client_order_id") or "",
            "symbol": symbol,
            "side": side,
            "quantity": quantity,
            "entry_price": 4000.0,
            "sl_price": kwargs.get("sl_price"),
            "tp_price": kwargs.get("tp_price"),
        })
        return {"position_id": position_id}

    def _require(self, position_id: str) -> dict:
        for row in self.positions:
            if row["position_id"] == position_id:
                return row
        raise RuntimeError(f"position not found: {position_id}")

    def modify_sl_tp(self, position_id: str, sl_price: float | None = None,
                     tp_price: float | None = None) -> dict:
        self.calls.append(("modify", position_id, sl_price, tp_price))
        row = self._require(position_id)
        row["sl_price"] = sl_price
        row["tp_price"] = tp_price
        return {}

    def close_position(self, position_id: str) -> dict:
        self.calls.append(("close", position_id))
        self._require(position_id)
        self.positions = [row for row in self.positions
                          if row["position_id"] != position_id]
        return {}


def sim_row(position_id: str = "pp-900", *, lots: float = 0.01,
            strategy_id: str | None = None) -> dict:
    return {
        "position_id": position_id,
        "strategy_id": strategy_id or f"xau_team:member1:1",
        "symbol": "XAUUSD",
        "side": "buy",
        "quantity": lots,
        "entry_price": 4000.0,
        "sl_price": 3995.0,
        "tp_price": 4012.0,
    }


def pack_signal(action: str = "open", *, signal_id: str = "s1") -> dict:
    return {
        "schema": "gold.exec/1",
        "signal_id": signal_id,
        "strategy_id": "v10_1m",
        "round": "r1",
        "action": action,
        "stance": "long",
        "reference_price": 4000.0,
        "stop": 3990.0,
        "targets": [4020.0],
        "trigger": {"confirmed": True, "max_drift_usd": 5.0},
        "sizing": {"lots": 0.01},
        "leverage": 1000,
        "valid_until": (now_tz() + dt.timedelta(minutes=5))
        .isoformat(timespec="seconds"),
    }


class MultiAccountMirrorTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def write_control(self, payload: dict) -> Path:
        path = self.root / "control.json"
        path.write_text(json.dumps(payload), encoding="utf-8")
        # Force a distinct mtime so refresh_control() sees the change even on
        # a coarse filesystem clock.
        stamp = time.time() + 10
        os.utime(path, (stamp, stamp))
        return path

    def control(self, *, sync_real: bool = True,
                accounts: dict | None = None) -> dict:
        payload = {
            "schema": CONTROL_SCHEMA,
            "reverse": False,
            "sync_real": sync_real,
            "members": {},
            "members_enabled": {},
        }
        if accounts is not None:
            payload["accounts"] = accounts
        return payload

    def make_executor(self, *, account_id: str = "acct-1",
                      is_primary: bool = False,
                      handle_signals: bool = False,
                      write_external_state: bool = False,
                      sim_client: FakeClient | None = None,
                      real_client: FakeClient | None = None
                      ) -> XauPackExecutor:
        config = PackConfig(
            control_file=self.root / "control.json",
            state_file=self.root / f"state-{account_id}.json",
            sim_data_dir=self.root / "sim_data",
            poll_interval_ms=50,
            account_id=account_id,
            is_primary=is_primary,
            handle_signals=handle_signals,
            write_external_state=write_external_state,
        )
        config.sim_data_dir.mkdir(exist_ok=True)
        if sim_client is None:
            sim_client = FakeClient("sim")
        if real_client is None:
            real_client = FakeClient(f"real-{account_id}")
        return XauPackExecutor(config, sim_client=sim_client,
                               real_client=real_client)

    @staticmethod
    def opens(client: FakeClient) -> list[tuple]:
        return [call for call in client.calls if call[0] == "open"]

    def test_parse_accounts_drops_invalid_entries(self) -> None:
        parsed = _parse_accounts({
            "accounts": {
                "live": {"enabled": True, "lot_multiplier": 1.5},
                "acct-2": {"enabled": False},
                "bad-enabled": {"enabled": "yes", "lot_multiplier": 1.0},
                "bad-mult": {"enabled": True, "lot_multiplier": 0},
                "bool-mult": {"enabled": True, "lot_multiplier": True},
                "nan-mult": {"enabled": True, "lot_multiplier": float("nan")},
                "": {"enabled": True},
            }
        })
        self.assertEqual({"live", "acct-2"}, set(parsed))
        self.assertEqual(1.5, parsed["live"]["lot_multiplier"])
        self.assertEqual(1.0, parsed["acct-2"]["lot_multiplier"])

    def test_follower_stays_off_without_an_accounts_map(self) -> None:
        # Legacy /4 file: the primary keeps following; a follower stays off.
        self.write_control(self.control(sync_real=True))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)
        sim.positions.append(sim_row())

        executor.run_once()

        self.assertEqual([], self.opens(real))
        self.assertEqual({}, executor.state["account_mirror"])

        primary = self.make_executor(account_id="live", is_primary=True,
                                     sim_client=sim, real_client=real)
        primary.refresh_control()
        self.assertTrue(primary._account_enabled())
        self.assertFalse(executor._account_enabled())

    def test_enabled_follower_mirrors_with_its_own_client_id(self) -> None:
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 2.0}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)

        executor.run_once()  # arm on the empty book
        sim.positions.append(sim_row())
        executor.run_once()

        opens = self.opens(real)
        self.assertEqual(1, len(opens))
        self.assertEqual(("open", "buy", 0.02, 3995.0, 4012.0,
                          "sim_mirror:acct-1:pp-900"), opens[0])
        record = executor.state["account_mirror"]["pp-900"]
        self.assertEqual(0.02, record["real_lots"])
        self.assertEqual(0.01, record["lots"])
        self.assertEqual("xau_team:member1:1",
                         real.open_kwargs[-1].get("attribution"))

    def test_lot_multiplier_rounds_half_up_to_the_lot_step(self) -> None:
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 2.5}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)
        executor.run_once()
        # 0.01 * 2.5 = 0.025 -> 0.03 (half-up to the 0.01 lot step)
        sim.positions.append(sim_row("pp-1", lots=0.01))
        executor.run_once()

        self.assertEqual(0.03, self.opens(real)[0][2])

    def test_lot_multiplier_below_min_lot_is_ignored_not_upsized(self) -> None:
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 0.5}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)
        executor.run_once()
        sim.positions.append(sim_row())
        executor.run_once()

        self.assertEqual([], self.opens(real))
        record = executor.state["account_mirror"]["pp-900"]
        self.assertTrue(record["ignored"])
        self.assertIn("below the 0.01", record["ignore_reason"])

    def test_disabled_account_keeps_managing_existing_mirrors_and_never_retro_opens(self) -> None:
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 1.0}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)
        executor.run_once()
        sim.positions.append(sim_row("pp-900"))
        executor.run_once()
        self.assertEqual(1, len(self.opens(real)))

        # Disable the account while the mirror is open.
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": False, "lot_multiplier": 1.0}}))
        # A new sim position must not open on the disabled account...
        sim.positions.append(sim_row("pp-901", strategy_id="xau_team:member1:2"))
        executor.run_once()
        opens = self.opens(real)
        self.assertEqual(1, len(opens))
        self.assertNotIn("pp-901", executor.state["account_mirror"])

        # ...but the existing mirror still follows its sim leg's SL/TP.
        sim.positions[0]["sl_price"] = 3994.0
        executor.run_once()
        self.assertEqual(1, len([c for c in real.calls if c[0] == "modify"]))

        # And it still closes when the sim leg disappears.
        sim.positions.pop(0)
        executor.run_once()
        self.assertEqual(1, len([c for c in real.calls if c[0] == "close"]))
        self.assertNotIn("pp-900", executor.state["account_mirror"])

        # Re-enabling does not back-fill positions that opened while off.
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 1.0}}))
        executor.run_once()
        self.assertEqual(1, len(self.opens(real)))
        self.assertTrue(executor.state["account_mirror"]["pp-901"]["ignored"])

        # A fresh position after re-arming mirrors normally.
        sim.positions.append(sim_row("pp-902", strategy_id="xau_team:member1:3"))
        executor.run_once()
        self.assertEqual(2, len(self.opens(real)))
        self.assertEqual("sim_mirror:acct-1:pp-902",
                         self.opens(real)[-1][5])

    def test_follower_mirrors_pack_owned_positions_via_account_path(self) -> None:
        # A follower has an empty `positions` state, so pack-owned sim rows
        # are normal account-mirror candidates for it. Its own instance never
        # consumes signal files (handle_signals=False).
        self.write_control(self.control(
            accounts={"acct-1": {"enabled": True, "lot_multiplier": 1.0}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(sim_client=sim, real_client=real)
        (self.root / "sim_data" / "external_signal_v10_1m.json").write_text(
            json.dumps(pack_signal()), encoding="utf-8")
        executor.run_once()
        sim.positions.append(sim_row(
            "xau-pack-1", strategy_id="xau_pack:v10_1m:1"))
        executor.run_once()

        self.assertEqual([], self.opens(sim))  # no signal processed
        self.assertEqual(1, len(self.opens(real)))
        self.assertEqual("sim_mirror:acct-1:xau-pack-1",
                         self.opens(real)[0][5])
        self.assertFalse((self.root / "sim_data"
                          / "external_state.json").exists())

    def test_primary_pack_mirror_applies_lot_multiplier(self) -> None:
        self.write_control(self.control(
            accounts={"live": {"enabled": True, "lot_multiplier": 2.0}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(account_id="live", is_primary=True,
                                      handle_signals=True,
                                      write_external_state=False,
                                      sim_client=sim, real_client=real)

        executor.refresh_control()
        ack = executor.process_signal(pack_signal())

        self.assertEqual("OK", ack["code"])
        self.assertEqual(0.01, self.opens(sim)[0][2])
        self.assertEqual(0.02, self.opens(real)[0][2])
        self.assertEqual(0.02,
                         executor.state["positions"]["v10_1m"]["extra"]
                         ["real_lots"])

    def test_primary_pack_mirror_requires_its_account_switch(self) -> None:
        self.write_control(self.control(
            accounts={"live": {"enabled": False, "lot_multiplier": 1.0}}))
        sim = FakeClient("sim")
        real = FakeClient("real")
        executor = self.make_executor(account_id="live", is_primary=True,
                                      handle_signals=True,
                                      write_external_state=False,
                                      sim_client=sim, real_client=real)

        executor.refresh_control()
        ack = executor.process_signal(pack_signal())

        self.assertEqual("OK", ack["code"])
        self.assertEqual(1, len(self.opens(sim)))
        self.assertEqual([], self.opens(real))

    def test_set_control_preserves_the_accounts_map(self) -> None:
        accounts = {"live": {"enabled": True, "lot_multiplier": 1.5},
                    "acct-1": {"enabled": False, "lot_multiplier": 2.0}}
        self.write_control(self.control(accounts=accounts))
        executor = self.make_executor(account_id="live", is_primary=True)
        executor.refresh_control()

        payload = executor.set_control(reverse=True)

        self.assertEqual(accounts, payload["accounts"])
        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertEqual(accounts, written["accounts"])
        self.assertEqual(CONTROL_SCHEMA, written["schema"])

    def test_legacy_control_file_rewrite_adds_empty_accounts_map(self) -> None:
        legacy = {
            "schema": "gt.xau_pack.control/4",
            "reverse": False,
            "sync_real": True,
            "members": {},
            "members_enabled": {},
        }
        self.write_control(legacy)
        executor = self.make_executor(account_id="live", is_primary=True)

        executor.refresh_control()

        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertEqual(CONTROL_SCHEMA, written["schema"])
        self.assertEqual({}, written["accounts"])
        self.assertTrue(executor._account_enabled())


if __name__ == "__main__":
    unittest.main()
