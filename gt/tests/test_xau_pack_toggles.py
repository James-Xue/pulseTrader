"""Executor tests for the XAU pack's real-account toggles.

The simulated account must always follow the strategy unchanged.  The
mutually exclusive ``sync_real`` / ``reverse`` switches only choose the
optional real-account mirror:

* ``sync_real`` — same side, same stop/target;
* ``reverse``   — opposite side, stop/target reflected around the entry.

Run:
    python3 gt/tests/test_xau_pack_toggles.py
"""

from __future__ import annotations

import datetime as dt
import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from app.xau_pack.executor import (  # noqa: E402
    PackConfig,
    XauPackExecutor,
    _exclusive_toggles,
)
from app.xau_pack.mapping import PositionView, now_tz  # noqa: E402


class FakeClient:
    """Records order calls and answers the executor's market/position queries.

    ``fail_next[method]`` injects that many consecutive failures, so the
    retry/pending paths can be exercised deterministically.
    """

    def __init__(self, prefix: str) -> None:
        self.prefix = prefix
        self.calls: list[tuple] = []
        self.positions: list[dict] = []
        self.fail_next: dict[str, int] = {}

    def _maybe_fail(self, method: str) -> None:
        remaining = self.fail_next.get(method, 0)
        if remaining:
            self.fail_next[method] = remaining - 1
            raise RuntimeError(f"{method} injected failure")

    def get_market(self, symbol: str, market_type: str) -> dict:
        return {
            "ticker": {
                "last": 4000.0,
                "timestamp": int(time.time() * 1000),
            }
        }

    def open_order(self, symbol: str, side: str, quantity: float,
                   **kwargs) -> dict:
        self._maybe_fail("open_order")
        self.calls.append((
            "open", side, quantity, kwargs.get("sl_price"),
            kwargs.get("tp_price"), kwargs.get("client_order_id"),
        ))
        row = {
            "position_id": f"{self.prefix}-{len(self.positions) + 1}",
            "strategy_id": kwargs.get("client_order_id") or "",
            "symbol": symbol,
            "side": side,
            "entry_price": 4000.0,
            "unrealized_pnl": 12.5,
        }
        self.positions.append(row)
        return {"position_id": row["position_id"]}

    def get_positions(self) -> dict:
        self._maybe_fail("get_positions")
        return {"positions": list(self.positions)}

    def modify_sl_tp(self, position_id: str, sl_price: float,
                     tp_price: float) -> dict:
        self._maybe_fail("modify_sl_tp")
        self.calls.append(("modify", position_id, sl_price, tp_price))
        return {"ok": True}

    def close_position(self, position_id: str) -> dict:
        self._maybe_fail("close_position")
        self.calls.append(("close", position_id))
        self.positions = [row for row in self.positions
                          if row["position_id"] != position_id]
        return {"ok": True}


def make_signal(action: str, *, signal_id: str, stance: str = "long",
                stop: float = 3990.0, target: float = 4020.0,
                reference: float = 4000.0,
                strategy: str = "v10_1m") -> dict:
    return {
        "schema": "gold.exec/1",
        "signal_id": signal_id,
        "strategy_id": strategy,
        "round": "r1",
        "action": action,
        "stance": stance,
        "reference_price": reference,
        "stop": stop,
        "targets": [target],
        "trigger": {"confirmed": True, "max_drift_usd": 5.0},
        "sizing": {"lots": 0.01},
        "leverage": 1000,
        "valid_until": (now_tz() + dt.timedelta(minutes=5))
        .isoformat(timespec="seconds"),
    }


class ExecutorToggleTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def make_executor(self, *, reverse: bool = False,
                      sync_real: bool = False,
                      control: dict | None = None) -> XauPackExecutor:
        config = PackConfig(
            control_file=self.root / "control.json",
            state_file=self.root / "state.json",
            sim_data_dir=self.root / "sim_data",
            reverse_default=reverse,
            sync_real_default=sync_real,
            poll_interval_ms=50,
        )
        config.sim_data_dir.mkdir(exist_ok=True)

        if control is not None:
            config.control_file.write_text(json.dumps(control),
                                           encoding="utf-8")

        self.sim = FakeClient("sim")
        self.real = FakeClient("real")
        return XauPackExecutor(config, sim_client=self.sim,
                               real_client=self.real)

    @staticmethod
    def calls(client: FakeClient, kind: str) -> list[tuple]:
        return [call for call in client.calls if call[0] == kind]

    def test_neither_switch_trades_the_simulated_account_only(self) -> None:
        executor = self.make_executor()
        ack = executor.process_signal(make_signal("open", signal_id="s1"))

        self.assertEqual("OK", ack["code"])
        sim_opens = self.calls(self.sim, "open")
        self.assertEqual(1, len(sim_opens))
        self.assertEqual(("open", "buy", 0.01, 3990.0, 4020.0),
                         sim_opens[0][:5])
        self.assertEqual([], self.real.calls)

    def test_sync_real_mirrors_the_strategy_direction(self) -> None:
        executor = self.make_executor(sync_real=True)
        executor.process_signal(make_signal("open", signal_id="s1"))

        sim_opens = self.calls(self.sim, "open")
        real_opens = self.calls(self.real, "open")
        self.assertEqual(("open", "buy", 0.01, 3990.0, 4020.0),
                         sim_opens[0][:5])
        self.assertEqual(("open", "buy", 0.01, 3990.0, 4020.0),
                         real_opens[0][:5])

    def test_reverse_keeps_the_sim_untouched_and_flips_the_real_mirror(self) -> None:
        executor = self.make_executor(reverse=True)
        executor.process_signal(make_signal("open", signal_id="s1"))

        sim_opens = self.calls(self.sim, "open")
        real_opens = self.calls(self.real, "open")
        # Simulated order: the strategy's own long 3990/4020.
        self.assertEqual(("open", "buy", 0.01, 3990.0, 4020.0),
                         sim_opens[0][:5])
        # Real mirror: short, stop and target reflected around 4000.
        self.assertEqual(("open", "sell", 0.01, 4010.0, 3980.0),
                         real_opens[0][:5])
        self.assertEqual(
            "real-1",
            executor.state["positions"]["v10_1m"]["real_position_id"])

    def test_modify_follows_the_view_on_sim_and_reflects_on_real(self) -> None:
        executor = self.make_executor(reverse=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        executor.process_signal(
            make_signal("modify", signal_id="s2", stop=3995.0, target=4025.0))

        self.assertEqual(
            [("modify", "sim-1", 3995.0, 4025.0)],
            self.calls(self.sim, "modify"))
        # Reflection around the simulated entry 4000.
        self.assertEqual(
            [("modify", "real-1", 4005.0, 3975.0)],
            self.calls(self.real, "modify"))

    def test_close_closes_the_real_mirror_even_after_the_switch_is_off(self) -> None:
        executor = self.make_executor(reverse=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        # The operator turns the switch off while the mirror is still open.
        executor.reverse = False

        executor.process_signal(make_signal("close", signal_id="s2"))

        self.assertEqual([("close", "sim-1")], self.calls(self.sim, "close"))
        self.assertEqual([("close", "real-1")], self.calls(self.real, "close"))

    def test_reconcile_closes_the_real_mirror_after_a_venue_exit(self) -> None:
        executor = self.make_executor(sync_real=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        # The simulated position was stopped out on the venue.
        self.sim.positions.clear()

        executor.reconcile()

        self.assertEqual([("close", "real-1")], self.calls(self.real, "close"))
        self.assertEqual({}, executor.state["positions"])

    def test_both_flags_in_the_control_file_normalize_to_reverse(self) -> None:
        executor = self.make_executor(
            control={"reverse": True, "sync_real": True})

        executor.refresh_control()

        self.assertTrue(executor.reverse)
        self.assertFalse(executor.sync_real)
        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertTrue(written["reverse"])
        self.assertFalse(written["sync_real"])

    def test_set_control_never_leaves_both_flags_on(self) -> None:
        executor = self.make_executor()

        payload = executor.set_control(reverse=True, sync_real=True)

        self.assertTrue(payload["reverse"])
        self.assertFalse(payload["sync_real"])
        self.assertEqual((True, False, True), _exclusive_toggles(True, True))
        self.assertEqual((False, False, False),
                         _exclusive_toggles(False, False))

    def test_config_defaults_with_both_flags_normalize_to_reverse(self) -> None:
        executor = self.make_executor(reverse=True, sync_real=True)

        self.assertTrue(executor.reverse)
        self.assertFalse(executor.sync_real)

    def test_legacy_reverse_only_control_file_disarms_real_orders(self) -> None:
        # Pre-split, reverse=true was a SIMULATED reversal that placed no
        # real orders. Carrying it into the new mode would silently arm real
        # trading, so the migration clears both flags.
        executor = self.make_executor(control={
            "schema": "gt.xau_pack.control/1",
            "reverse": True,
            "sync_real": False,
        })

        executor.refresh_control()

        self.assertFalse(executor.reverse)
        self.assertFalse(executor.sync_real)
        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertEqual("gt.xau_pack.control/3", written["schema"])
        self.assertFalse(written["reverse"])
        self.assertFalse(written["sync_real"])

    def test_current_schema_with_both_flags_normalizes_to_reverse(self) -> None:
        # Version 3 adds the per-member map; a rewrite must carry it through.
        executor = self.make_executor(control={
            "schema": "gt.xau_pack.control/3",
            "reverse": True,
            "sync_real": True,
            "members": {"xau_bouncy_1m": "off"},
        })

        executor.refresh_control()

        self.assertTrue(executor.reverse)
        self.assertFalse(executor.sync_real)
        self.assertEqual({"xau_bouncy_1m": "off"}, executor.member_modes)
        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertEqual("gt.xau_pack.control/3", written["schema"])
        self.assertEqual({"xau_bouncy_1m": "off"}, written["members"])

    def test_version2_schema_is_upgraded_without_disarming(self) -> None:
        # v2 already has the current semantics; the upgrade to v3 only adds
        # the empty member map and must preserve the reverse orientation.
        executor = self.make_executor(control={
            "schema": "gt.xau_pack.control/2",
            "reverse": True,
            "sync_real": False,
        })

        executor.refresh_control()

        self.assertTrue(executor.reverse)
        self.assertFalse(executor.sync_real)
        written = json.loads(
            (self.root / "control.json").read_text(encoding="utf-8"))
        self.assertEqual("gt.xau_pack.control/3", written["schema"])
        self.assertEqual({}, written["members"])

    def test_failed_real_close_is_retained_and_retried(self) -> None:
        executor = self.make_executor(reverse=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        self.real.fail_next["close_position"] = 99

        ack = executor.process_signal(make_signal("close", signal_id="s2"))

        self.assertIn("pending", ack["message"])
        self.assertNotIn("v10_1m", executor.state["positions"])
        self.assertEqual(1, len(executor.state["pending_closes"]))

        # Once the real socket answers again, reconcile retries the close.
        self.real.fail_next["close_position"] = 0
        pending = next(iter(executor.state["pending_closes"].values()))
        pending["extra"]["real_retry_next_ms"] = 0  # bypass the backoff
        executor.reconcile()

        self.assertEqual({}, executor.state["pending_closes"])
        self.assertIn("close", [call[0] for call in self.real.calls])

    def test_failed_sim_snapshot_does_not_close_or_drop(self) -> None:
        executor = self.make_executor(sync_real=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        self.sim.fail_next["get_positions"] = 1

        executor.reconcile()

        self.assertIn("v10_1m", executor.state["positions"])
        self.assertNotIn("close", [call[0] for call in self.real.calls])
        # external_state must keep the last good file on a snapshot failure.
        self.sim.fail_next["get_positions"] = 1
        self.assertEqual({}, executor.write_external_state())

    def test_lost_mirror_open_lookup_is_recovered_by_reconcile(self) -> None:
        executor = self.make_executor(reverse=True)
        # The real order is placed, but the immediate position lookup fails.
        self.real.fail_next["get_positions"] = 1

        ack = executor.process_signal(make_signal("open", signal_id="s1"))

        self.assertIn("unconfirmed", ack["message"])
        record = executor.state["positions"]["v10_1m"]
        self.assertEqual("", record["real_position_id"])
        self.assertEqual("xau_pack:v10_1m:real:1",
                         record["extra"]["real_client_order_id"])

        # The resolver is throttled; re-arm it and let reconcile recover.
        record["extra"]["real_resolve_next_ms"] = 0
        executor.reconcile()

        self.assertEqual(
            "real-1",
            executor.state["positions"]["v10_1m"]["real_position_id"])

    def test_failed_real_modify_is_retried_by_reconcile(self) -> None:
        executor = self.make_executor(reverse=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        self.real.fail_next["modify_sl_tp"] = 99

        executor.process_signal(
            make_signal("modify", signal_id="s2", stop=3995.0, target=4025.0))
        self.assertTrue(
            executor.state["positions"]["v10_1m"]["extra"]["real_dirty"])

        self.real.fail_next["modify_sl_tp"] = 0
        record = executor.state["positions"]["v10_1m"]
        record["extra"]["real_retry_next_ms"] = 0  # bypass the backoff
        executor.reconcile()
        record = executor.state["positions"]["v10_1m"]
        self.assertNotIn("real_dirty", record["extra"])
        self.assertEqual(
            [("modify", "real-1", 4005.0, 3975.0)],
            self.calls(self.real, "modify"))

    def test_real_client_order_id_is_unique_across_reentries(self) -> None:
        executor = self.make_executor(sync_real=True)
        executor.process_signal(make_signal("open", signal_id="s1"))
        executor.process_signal(make_signal("close", signal_id="s2"))
        executor.process_signal(make_signal("open", signal_id="s3"))

        ids = [call[5] for call in self.calls(self.real, "open")]
        self.assertEqual(["xau_pack:v10_1m:real:1",
                          "xau_pack:v10_1m:real:2"], ids)

    def test_explicitly_enabling_one_switch_clears_the_other(self) -> None:
        executor = self.make_executor(reverse=True)

        payload = executor.set_control(sync_real=True)

        self.assertTrue(payload["sync_real"])
        self.assertFalse(payload["reverse"])
        self.assertTrue(executor.sync_real)
        self.assertFalse(executor.reverse)


class LegacyStateTest(unittest.TestCase):
    """State written before the toggle split keeps its old sim/both mapping."""

    def test_legacy_reversed_record_migrates_both_flags(self) -> None:
        view = PositionView.from_dict({
            "strategy_id": "v10_1m",
            "position_id": "sim-1",
            "entry": 4000.0,
            "lots": 0.01,
            "reversed": True,
            "view_stance": "long",
            "view_stop": 3990.0,
            "view_target": 4020.0,
            "actual_side": "sell",
            "actual_stop": 4010.0,
            "actual_target": 3980.0,
            "real_position_id": "real-1",
        })

        self.assertTrue(view.sim_reversed)
        self.assertTrue(view.real_reversed)
        self.assertEqual(("sell", 4010.0, 3980.0), view.sim_levels())
        self.assertEqual(("sell", 4010.0, 3980.0), view.real_levels())
        self.assertEqual(-10.0, view.floating_view_pnl(10.0))

        # The new state shape records both flags explicitly.
        stored = view.to_dict()
        self.assertIn("sim_reversed", stored)
        self.assertIn("real_reversed", stored)
        self.assertEqual(True, stored["sim_reversed"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
