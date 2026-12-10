"""Account-level real-mirror tests for the XAU pack executor.

The pack's own signal positions keep their dedicated mirror.  This module
covers the second path: every OTHER simulated position (the GT team, manual
flow) follows the operator's sync_real / reverse switch onto the real
account.

Run:
    python3 -m unittest tests.test_xau_pack_account_mirror -v
"""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from app.xau_pack import PackConfig, XauPackExecutor
from app.xau_pack.executor import CONTROL_SCHEMA
from app.xau_pack.mapping import PositionView


class FakeBook:
    """Duck-typed PtControlClient with an in-memory position book."""

    def __init__(self, prefix: str) -> None:
        self.prefix = prefix
        self.positions: list[dict] = []
        self.calls: list[tuple] = []
        # Full keyword payload of every open_order call, for assertions that
        # do not fit the compact `calls` tuple (e.g. display attribution).
        self.open_kwargs: list[dict] = []
        self._seq = 0

    def connect(self) -> None:
        return None

    def close(self) -> None:
        return None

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
            "entry_price": 3800.0,
            "sl_price": kwargs.get("sl_price"),
            "tp_price": kwargs.get("tp_price"),
        })
        return {"position_id": position_id}

    def _require(self, position_id: str) -> dict:
        """Raise like the engine does when a local position id is unknown."""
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


def team_row(position_id: str = "pp-900", *, member: str | None = None,
             side: str = "buy", entry: float = 3800.0, sl: float = 3795.0,
             tp: float = 3812.0, lots: float = 0.01) -> dict:
    strategy_id = (f"xau_team:{member}:1" if member
                   else f"xau_team:{position_id}")
    return {
        "position_id": position_id,
        "strategy_id": strategy_id,
        "symbol": "XAUUSD",
        "side": side,
        "quantity": lots,
        "entry_price": entry,
        "sl_price": sl,
        "tp_price": tp,
    }


class AccountMirrorTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def make_executor(self, *, reverse: bool = False,
                      sync_real: bool = False) -> XauPackExecutor:
        config = PackConfig(
            control_file=self.root / "control.json",
            state_file=self.root / "state.json",
            sim_data_dir=self.root / "sim_data",
            reverse_default=reverse,
            sync_real_default=sync_real,
            poll_interval_ms=50,
        )
        config.sim_data_dir.mkdir(exist_ok=True)
        self.sim = FakeBook("sim")
        self.real = FakeBook("real")
        return XauPackExecutor(config, sim_client=self.sim,
                               real_client=self.real)

    @staticmethod
    def calls(client: FakeBook, kind: str) -> list[tuple]:
        return [call for call in client.calls if call[0] == kind]

    def arm(self, executor: XauPackExecutor) -> None:
        """First pass over an empty book: arms the switch without opens."""
        executor.run_once()

    def test_position_opened_after_arming_is_mirrored(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())

        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual(("open", "buy", 0.01, 3795.0, 3812.0,
                          "sim_mirror:pp-900"), opens[0])
        # The real order's correlation id names the mirror; the source
        # strategy travels separately so the live engine can show it.
        self.assertEqual("xau_team:pp-900",
                         self.real.open_kwargs[-1].get("attribution"))
        record = executor.state["account_mirror"]["pp-900"]
        self.assertEqual("real-1", record["real_position_id"])

    def test_arming_never_retro_opens_existing_positions(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.sim.positions.append(team_row())

        executor.run_once()

        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-900"]["ignored"])

    def test_mirror_is_keyed_by_the_stable_venue_id(self) -> None:
        # The engine's in-memory position id is regenerated by a restart, so
        # the record and the real correlation id use the venue's id instead.
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        row = team_row("engine-6")
        row["exchange_position_id"] = "venue-77"
        self.sim.positions.append(row)

        executor.run_once()

        self.assertIn("venue-77", executor.state["account_mirror"])
        self.assertEqual("sim_mirror:venue-77",
                         self.real.open_kwargs[-1].get("client_order_id"))

    def test_restart_id_reset_keeps_the_real_mirror(self) -> None:
        # 2026-12-10: the engine restored the simulated leg under a fresh id,
        # the record keyed by the old id found no row and closed the real
        # mirror while the sim leg kept running. The venue id must carry the
        # record across the restart.
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        row = team_row("engine-6")
        row["exchange_position_id"] = "venue-77"
        self.sim.positions.append(row)
        executor.run_once()
        self.assertEqual(1, len(self.calls(self.real, "open")))

        self.sim.positions = [dict(row, position_id="engine-1")]
        executor.run_once()

        self.assertEqual([], self.calls(self.real, "close"))
        self.assertIn("venue-77", executor.state["account_mirror"])

    def test_legacy_mirror_record_is_rekeyed_not_closed(self) -> None:
        # State written before the venue id was tracked is keyed by the
        # engine id of the previous process and carries the source strategy
        # in its record. On restart it must be re-bound to the restored row
        # by that fingerprint instead of closing the real mirror.
        executor = self.make_executor(sync_real=True)
        executor.state["account_mirror"] = {
            "engine-6": {
                "strategy_id": "xau_team:member:000006",
                "side": "buy",
                "lots": 0.01,
                "reversed": False,
                "real_sl": 3795.0,
                "real_tp": 3812.0,
                "applied_sl": 3795.0,
                "applied_tp": 3812.0,
                "client_order_id": "sim_mirror:engine-6",
                "real_position_id": "real-1",
            }
        }
        executor.state["account_mirror_armed"] = True
        self.real.positions.append({
            "position_id": "real-1",
            "exchange_position_id": "real-ex-1",
            "strategy_id": "sim_mirror:engine-6",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.01,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
        })
        self.sim.positions.append({
            "position_id": "engine-1",
            "exchange_position_id": "venue-77",
            "strategy_id": "xau_team:member:000006",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.01,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
        })

        executor.run_once()

        self.assertEqual([], self.calls(self.real, "close"))
        self.assertNotIn("engine-6", executor.state["account_mirror"])
        self.assertIn("venue-77", executor.state["account_mirror"])

    def test_sl_change_is_pushed_to_the_real_mirror(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()

        self.sim.positions[0]["sl_price"] = 3793.0
        executor.run_once()

        modifies = self.calls(self.real, "modify")
        self.assertEqual(1, len(modifies))
        self.assertEqual(("modify", "real-1", 3793.0, 3812.0), modifies[0])

    def test_sim_close_closes_the_real_mirror(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()

        self.sim.positions.clear()
        executor.run_once()

        closes = self.calls(self.real, "close")
        self.assertEqual(1, len(closes))
        self.assertNotIn("pp-900", executor.state["account_mirror"])

    def test_modify_recovers_a_rebuilt_real_id(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()
        record = executor.state["account_mirror"]["pp-900"]

        # Engine restart: the local id is rebuilt and an imported position
        # loses its strategy tag; the exchange id survives.
        row = self.real.positions[0]
        row["position_id"] = "real-sync-1"
        row["strategy_id"] = ""
        self.sim.positions[0]["sl_price"] = 3790.0
        record["retry_next_ms"] = 0

        executor.run_once()  # stale id: modify fails and drops the local id
        record["retry_next_ms"] = 0
        executor.run_once()  # resolves by exchange id, then modifies

        modifies = self.calls(self.real, "modify")
        self.assertEqual(("modify", "real-sync-1", 3790.0, 3812.0),
                         modifies[-1])
        self.assertEqual("real-sync-1", record["real_position_id"])

    def test_close_recovers_a_rebuilt_real_id(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()
        record = executor.state["account_mirror"]["pp-900"]

        row = self.real.positions[0]
        row["position_id"] = "real-sync-1"
        row["strategy_id"] = ""
        self.sim.positions.clear()
        record["retry_next_ms"] = 0

        executor.run_once()  # close(stale) fails -> adopts the book's id
        self.assertIn("pp-900", executor.state["account_mirror"])
        self.assertEqual("real-sync-1", record["real_position_id"])

        record["retry_next_ms"] = 0
        executor.run_once()  # closes the rebuilt id and drops the record
        self.assertEqual(("close", "real-sync-1"),
                         self.calls(self.real, "close")[-1])
        self.assertNotIn("pp-900", executor.state["account_mirror"])

    def test_resolve_adopts_the_only_matching_position(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()
        record = executor.state["account_mirror"]["pp-900"]

        # Simulate a restart where both id links are gone but exactly one
        # real position matches symbol/side/lots (CFD fills store the order
        # ticket, the venue book the position-record id).
        row = self.real.positions[0]
        row["position_id"] = "real-sync-1"
        row["strategy_id"] = ""
        row["exchange_position_id"] = "ex-rebuilt"
        record["real_position_id"] = ""
        record["real_exchange_position_id"] = "ex-stale"
        self.sim.positions[0]["sl_price"] = 3790.0
        record["retry_next_ms"] = 0

        executor.run_once()

        self.assertEqual("real-sync-1", record["real_position_id"])
        self.assertEqual(("modify", "real-sync-1", 3790.0, 3812.0),
                         self.calls(self.real, "modify")[-1])

    def test_reverse_flips_the_account_mirror(self) -> None:
        executor = self.make_executor(reverse=True)
        self.arm(executor)
        self.sim.positions.append(team_row())

        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        # Long sim -> short real; stop/target reflected around the entry.
        self.assertEqual(("open", "sell", 0.01, 3805.0, 3788.0,
                          "sim_mirror:pp-900"), opens[0])

    def test_pack_owned_position_is_not_account_mirrored(self) -> None:
        executor = self.make_executor(sync_real=True)
        view = PositionView.from_open(
            "v10_1m", "pp-pack", 3800.0, 0.01, stance="long",
            stop=3790.0, target=3820.0)
        executor._store_position(view)
        # The pack position must exist in the venue book before the first
        # pass, otherwise reconcile() correctly drops the stale record.
        self.sim.positions.append(team_row("pp-pack"))
        self.arm(executor)
        self.sim.positions.append(team_row("pp-901"))

        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual("sim_mirror:pp-901", opens[0][5])

    def test_position_without_a_stop_is_skipped(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row(sl=0.0))

        executor.run_once()

        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-900"]["ignored"])

    def test_switch_off_still_closes_an_open_mirror(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()

        executor.set_control(sync_real=False)
        self.sim.positions.clear()
        executor.run_once()

        self.assertEqual(1, len(self.calls(self.real, "close")))
        self.assertNotIn("pp-900", executor.state["account_mirror"])

    def test_switch_off_does_not_open_new_positions(self) -> None:
        executor = self.make_executor()
        self.sim.positions.append(team_row())

        executor.run_once()

        self.assertEqual([], self.calls(self.real, "open"))
        self.assertEqual({}, executor.state["account_mirror"])

    def test_member_mode_enables_only_that_member(self) -> None:
        # Globals stay off; one member is explicitly mirrored. The row open
        # when the mode is first seen is seeded (never retro-opened), and a
        # later open of that member mirrors while another member does not.
        executor = self.make_executor()
        executor.set_control(members={"xau_v10_5m_1m": "sync"})
        self.sim.positions.append(team_row("pp-901", member="xau_v10_5m_1m"))

        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-901"]["ignored"])

        self.sim.positions.append(team_row("pp-902", member="xau_v10_5m_1m"))
        self.sim.positions.append(team_row("pp-903", member="xau_bouncy_1m"))
        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual("sim_mirror:pp-902", opens[0][5])

    def test_member_reverse_flips_only_that_member(self) -> None:
        # The member is armed on an empty book, so its first trade mirrors
        # (same arming rule the global switch has at startup).
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "reverse"})
        executor.run_once()

        self.sim.positions.append(
            team_row("pp-901", member="xau_bouncy_1m", side="buy"))
        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual(("open", "sell", 0.01, 3805.0, 3788.0,
                          "sim_mirror:pp-901"), opens[0])

    def test_member_off_overrides_an_on_global(self) -> None:
        executor = self.make_executor(sync_real=True)
        executor.set_control(members={"xau_bouncy_1m": "off"})
        executor.run_once()

        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        self.sim.positions.append(team_row("pp-902", member="xau_v10_5m_1m"))
        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual("sim_mirror:pp-902", opens[0][5])

    def test_reenabling_a_member_does_not_retro_open(self) -> None:
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "off"})
        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()

        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-901"]["ignored"])

        # Off and on again: the row is still seeded, never back-filled.
        executor.set_control(members={"xau_bouncy_1m": "off"})
        executor.run_once()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))

    def test_control_file_round_trips_member_modes(self) -> None:
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "reverse",
                                      "xau_v10_5m_1m": "off"})

        payload = json.loads((self.root / "control.json").read_text())
        self.assertEqual(CONTROL_SCHEMA, payload["schema"])
        self.assertEqual({"xau_bouncy_1m": "reverse",
                          "xau_v10_5m_1m": "off"}, payload["members"])

        fresh = XauPackExecutor(
            PackConfig(control_file=self.root / "control.json",
                       state_file=self.root / "state2.json",
                       sim_data_dir=self.root / "sim_data",
                       poll_interval_ms=50),
            sim_client=self.sim, real_client=self.real)
        fresh.refresh_control()
        self.assertEqual({"xau_bouncy_1m": "reverse",
                          "xau_v10_5m_1m": "off"}, fresh.member_modes)

    def test_re_enabling_after_off_with_no_mirrors_does_not_retro_open(self) -> None:
        # Regression (2026-12-10 review): the inactive early return used to
        # leave member_armed behind, so a member re-enabled after an off
        # period back-filled a position that opened while it was disabled.
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()                     # arm on an empty book
        executor.set_control(members={"xau_bouncy_1m": "off"})
        executor.run_once()                     # inactive: clear the arming

        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()                     # opened while off: not mirrored

        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()                     # re-arm: seed, never back-fill

        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-901"]["ignored"])

    def test_removed_member_entry_rearms(self) -> None:
        # Regression (2026-12-10 review): a member dropped from the map kept
        # its arming flag, so re-adding it skipped the no-retro seeding.
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()                     # arm on an empty book
        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()
        self.assertEqual(1, len(self.calls(self.real, "open")))

        executor.set_control(members={})        # inherits the off globals
        self.sim.positions.append(team_row("pp-902", member="xau_bouncy_1m"))
        executor.run_once()

        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()

        self.assertEqual(1, len(self.calls(self.real, "open")))
        self.assertTrue(
            executor.state["account_mirror"]["pp-902"]["ignored"])

    def test_global_edge_does_not_skip_an_armed_members_new_open(self) -> None:
        # Regression (2026-12-10 review): the global off->on seeding used to
        # ignore every row, including a fresh open of a member whose explicit
        # mode was already armed.
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()                     # arm the member
        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.set_control(sync_real=True)    # global edge in the same pass

        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual("sim_mirror:pp-901", opens[0][5])

    def test_deferred_open_is_not_retried_after_an_off_on_cycle(self) -> None:
        # Regression (2026-12-10 review): a deferred open (no client_order_id
        # because the real client was unreachable) used to survive an off/on
        # cycle and then place a real order for a position that was live
        # while the member was disabled.
        executor = self.make_executor()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.run_once()                     # arm on an empty book

        saved_connect = executor.connect_real
        executor.connect_real = lambda *, force=False: None
        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))
        self.assertNotIn("client_order_id",
                         executor.state["account_mirror"]["pp-901"])

        executor.set_control(members={"xau_bouncy_1m": "off"})
        executor.run_once()
        executor.set_control(members={"xau_bouncy_1m": "sync"})
        executor.connect_real = saved_connect
        executor.run_once()

        self.assertEqual([], self.calls(self.real, "open"))

    def test_invalid_member_mode_is_dropped(self) -> None:
        executor = self.make_executor(sync_real=True)
        (self.root / "control.json").write_text(json.dumps({
            "schema": CONTROL_SCHEMA,
            "reverse": False,
            "sync_real": True,
            "members": {"xau_bouncy_1m": "sideways",
                        "xau_v10_5m_1m": "reverse"},
        }))
        executor.refresh_control()

        self.assertEqual({"xau_v10_5m_1m": "reverse"},
                         executor.member_modes)


if __name__ == "__main__":
    unittest.main()
