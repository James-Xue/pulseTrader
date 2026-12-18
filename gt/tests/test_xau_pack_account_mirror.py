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
import time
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

        # One pass: close(stale) fails with a definitive not-found verdict
        # (no reconnect retry), the book supplies the rebuilt id, and the
        # close is retried immediately instead of deferring 5 s.
        executor.run_once()
        self.assertNotIn("pp-900", executor.state["account_mirror"])
        self.assertEqual(
            [("close", "real-1"), ("close", "real-sync-1")],
            self.calls(self.real, "close"))
        self.assertEqual([], self.real.positions)

    def test_close_adopts_the_only_match_when_both_ids_go_blind(self) -> None:
        """A restart can drop the local id *and* the captured exchange id.

        2026-12-11: the engine restored the CFD leg as ``XAUUSD_Sell_sync``
        with an empty attribution, and the record had no exchange id. The
        close looked for the stale id, saw no match, declared the mirror flat
        and dropped the record while the real leg was still open. The unique
        same-symbol/side/lots fallback must close it instead.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row())
        executor.run_once()
        record = executor.state["account_mirror"]["pp-900"]

        row = self.real.positions[0]
        row["position_id"] = "XAUUSD_Sell_sync"
        row["strategy_id"] = ""
        row["exchange_position_id"] = ""
        record["real_exchange_position_id"] = ""
        self.sim.positions.clear()
        record["retry_next_ms"] = 0

        # Same pass: stale id fails -> adopts the only matching position ->
        # retries close immediately against the adopted id.
        executor.run_once()
        self.assertNotIn("pp-900", executor.state["account_mirror"])
        self.assertEqual(
            [("close", "real-1"), ("close", "XAUUSD_Sell_sync")],
            self.calls(self.real, "close"))
        self.assertEqual([], self.real.positions)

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

    def test_master_switch_off_suppresses_an_explicit_sync_member(self) -> None:
        # members_enabled=false wins over an explicit members "sync".
        executor = self.make_executor()
        executor.set_control(
            members={"xau_bouncy_1m": "sync", "xau_v10_5m_1m": "sync"},
            members_enabled={"xau_bouncy_1m": False})
        executor.run_once()                     # arm the enabled member

        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        self.sim.positions.append(team_row("pp-902", member="xau_v10_5m_1m"))
        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(["sim_mirror:pp-902"], [open_[5] for open_ in opens])

    def test_disabling_a_member_keeps_its_existing_mirror_until_close(self) -> None:
        # A mirror that already exists keeps following its simulated leg to
        # the close, exactly like the explicit "off" mode.
        executor = self.make_executor(sync_real=True)
        executor.set_control(members_enabled={"xau_bouncy_1m": True})
        self.arm(executor)
        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()
        self.assertEqual(1, len(self.calls(self.real, "open")))

        executor.set_control(members_enabled={"xau_bouncy_1m": False})
        self.sim.positions.clear()
        executor.run_once()

        self.assertEqual(1, len(self.calls(self.real, "close")))
        self.assertNotIn("pp-901", executor.state["account_mirror"])

    def test_reenabling_a_member_does_not_backfill_a_disabled_position(self) -> None:
        # The member inherits the global switch; the master map alone owns
        # its arming edge. Disabling disarms it, and re-enabling merely seeds
        # the position that opened while it was off.
        executor = self.make_executor(sync_real=True)
        executor.set_control(members_enabled={"xau_bouncy_1m": False})
        self.arm(executor)                      # global switch armed, empty book

        self.sim.positions.append(team_row("pp-901", member="xau_bouncy_1m"))
        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))

        executor.set_control(members_enabled={"xau_bouncy_1m": True})
        executor.run_once()

        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-901"]["ignored"])
        self.assertEqual(["xau_bouncy_1m"],
                         executor.state["member_armed"])

    def test_control_file_round_trips_member_enabled(self) -> None:
        executor = self.make_executor()
        executor.set_control(
            members={"xau_bouncy_1m": "sync"},
            members_enabled={"xau_bouncy_1m": False,
                             "xau_v10_5m_1m": True})

        payload = json.loads((self.root / "control.json").read_text())
        self.assertEqual(CONTROL_SCHEMA, payload["schema"])
        self.assertEqual({"xau_bouncy_1m": False,
                          "xau_v10_5m_1m": True},
                         payload["members_enabled"])

        fresh = XauPackExecutor(
            PackConfig(control_file=self.root / "control.json",
                       state_file=self.root / "state2.json",
                       sim_data_dir=self.root / "sim_data",
                       poll_interval_ms=50),
            sim_client=self.sim, real_client=self.real)
        fresh.refresh_control()
        self.assertEqual({"xau_bouncy_1m": False,
                          "xau_v10_5m_1m": True}, fresh.member_enabled)
        self.assertEqual({"xau_bouncy_1m": "sync"}, fresh.member_modes)

    def test_malformed_master_switch_is_dropped(self) -> None:
        executor = self.make_executor()
        (self.root / "control.json").write_text(json.dumps({
            "schema": CONTROL_SCHEMA,
            "reverse": False,
            "sync_real": False,
            "members_enabled": {"xau_bouncy_1m": "false",
                                "xau_v10_5m_1m": False},
        }))
        executor.refresh_control()

        self.assertEqual({"xau_v10_5m_1m": False}, executor.member_enabled)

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

    def test_lost_open_reply_adopts_the_venue_levels_without_a_modify(self) -> None:
        """A timed-out open reply must not turn into a modify retry loop.

        2026-12-11: the control timeout made the mirror treat a landed order
        as failed; the first reconcile pushed a redundant SL/TP modify, got
        HTTP 400 and cleared the id, repeating every 5 s. The resolve path
        now adopts the venue's attached levels instead.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class TimeoutAfterOpen(FakeBook):
            def open_order(self, *args, **kwargs):
                super().open_order(*args, **kwargs)
                raise TimeoutError("open_order: no reply within the timeout")

        self.real = TimeoutAfterOpen("real")
        executor.real = self.real

        self.sim.positions.append(team_row())
        executor.run_once()  # the order lands, the reply is lost
        # The exception path discards the (fake) real client; re-inject the
        # same book so the next pass can resolve the landed position.
        executor.real = self.real
        executor.run_once()  # resolve adopts the venue levels

        self.assertEqual([], self.calls(self.real, "modify"))
        record = executor.state["account_mirror"]["pp-900"]
        self.assertTrue(record.get("real_position_id"))
        self.assertEqual(3795.0, record.get("applied_sl"))
        self.assertEqual(3812.0, record.get("applied_tp"))

    def test_engine_rejection_marks_the_mirror_ignored(self) -> None:
        """A definitive engine rejection must not be resolved/retried forever.

        2026-12-11: the aggregate risk gate rejected a 5.52 USD stop with
        -32603 after the client_order_id had been persisted, so the reconcile
        loop never took the retry branch and the sim position stayed silently
        unmirrored. A coded error means the order was not placed: ignore it.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class RejectedByEngine(FakeBook):
            def open_order(self, *args, **kwargs):
                error = RuntimeError(
                    "-32603: aggregate stop risk exceeds the cap")
                error.code = -32603
                raise error

        self.real = RejectedByEngine("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-902", member="xau_supertrend_1m_v2"))
        executor.run_once()

        record = executor.state["account_mirror"]["pp-902"]
        self.assertTrue(record.get("ignored"))
        self.assertIn("rejected by engine", record.get("ignore_reason", ""))
        self.assertEqual([], self.calls(self.real, "open"))

        # A later pass must not reopen, resolve or clear the verdict.
        executor.run_once()
        self.assertEqual([], self.calls(self.real, "open"))
        self.assertTrue(
            executor.state["account_mirror"]["pp-902"].get("ignored"))

    def _run_outcome_unknown(self, error: Exception) -> None:
        """Shared check: an ambiguous engine verdict must not ignore the record."""
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class OutcomeUnknown(FakeBook):
            def open_order(self, *args, **kwargs):
                raise error

        self.real = OutcomeUnknown("real")
        executor.real = self.real
        self.sim.positions.append(team_row("pp-905", member="xau_bouncy_1m"))

        executor.run_once()  # the reply fails; the empty book stays pending
        record = executor.state["account_mirror"]["pp-905"]
        self.assertFalse(record.get("ignored"))
        self.assertTrue(record.get("resolve_deadline_ms"))
        self.assertEqual("sim_mirror:pp-905", record.get("client_order_id"))

        # The venue fills the order after the failed reply; adoption works
        # and no second real order is sent.
        record["resolve_next_ms"] = 0
        self.real.positions.append({
            "position_id": "real-95",
            "exchange_position_id": "real-ex-95",
            "strategy_id": "sim_mirror:pp-905",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.01,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
        })
        executor.run_once()
        record = executor.state["account_mirror"]["pp-905"]
        self.assertEqual("real-95", record.get("real_position_id"))
        self.assertFalse(record.get("ignored"))
        # The fake records a call only when it does not raise, so an empty
        # list here proves no second real order was ever attempted.
        self.assertEqual([], self.calls(self.real, "open"))

    def test_engine_outcome_unknown_socket_shape_stays_pending(self) -> None:
        """9107 behind the JSON-RPC envelope is not a rejection.

        The socket transport answers every logical failure with -32603 and
        carries the engine code in ``error.data.code``. A timeout after the
        engine's own REST POST may still be filled by the venue.
        """
        from app.pt_control import PtRpcError
        self._run_outcome_unknown(PtRpcError(
            -32603, "open_order: outcome unknown",
            {"code": 9107, "message": "open_order: outcome unknown"}))

    def test_engine_outcome_unknown_embedded_shape_stays_pending(self) -> None:
        """The embedded bridge raises 9107 as the raw error code."""
        from app.pt_control import PtRpcError
        self._run_outcome_unknown(PtRpcError(
            9107, "open_order: the order may have reached the exchange"))

    def test_engine_rejection_socket_shape_still_ignores(self) -> None:
        """A definitive engine code behind the envelope still ignores."""
        from app.pt_control import PtRpcError
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class RejectedByEngine(FakeBook):
            def open_order(self, *args, **kwargs):
                message = "aggregate stop risk exceeds the cap"
                raise PtRpcError(-32603, message,
                                 {"code": 3000, "message": message})

        self.real = RejectedByEngine("real")
        executor.real = self.real
        self.sim.positions.append(team_row("pp-906", member="xau_bouncy_1m"))
        executor.run_once()
        record = executor.state["account_mirror"]["pp-906"]
        self.assertTrue(record.get("ignored"))
        self.assertIn("rejected by engine", record.get("ignore_reason", ""))
        self.assertEqual([], self.calls(self.real, "open"))

    def test_lost_reply_with_no_real_position_is_ignored(self) -> None:
        """A timeout whose order never landed is ignored, not retried.

        The first pass defers (the reply may have been lost after a fill).
        The next pass reads a successful real book with no matching position;
        that proves the open never landed. Reopening it later would mirror a
        stale simulation leg, so the record becomes an explicit ignore.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class LostBeforeLanding(FakeBook):
            def open_order(self, *args, **kwargs):
                raise TimeoutError("open_order: no reply within the timeout")

        self.real = LostBeforeLanding("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-903", member="xau_bouncy_1m_v2"))
        # The open times out; the first pass reads an empty real book but a
        # lost reply may still be in flight, so the record stays pending
        # inside the grace window instead of being marked absent.
        executor.run_once()
        record = executor.state["account_mirror"]["pp-903"]
        self.assertFalse(record.get("ignored"))
        self.assertTrue(record.get("resolve_deadline_ms"))

        # Once the grace window expires, the empty book is proof enough: the
        # order never landed and the record becomes an explicit ignore.
        # Clear the sub-second resolve throttle so this pass queries again.
        record["resolve_deadline_ms"] = 0
        record["resolve_next_ms"] = 0
        executor.run_once()
        self.assertTrue(record.get("ignored"))
        self.assertIn("absent", record.get("ignore_reason", ""))
        self.assertEqual([], self.calls(self.real, "open"))

        # No later pass may reopen the stale simulation leg.
        executor.run_once()
        self.assertTrue(
            executor.state["account_mirror"]["pp-903"].get("ignored"))
        self.assertEqual([], self.calls(self.real, "open"))

    def test_late_landing_inside_the_grace_is_adopted(self) -> None:
        """A fill that lands after the reply timeout must still be adopted.

        2026-12-11 pp-756: the client timed out, the next pass saw an empty
        real book and marked the record absent; Gate filled the order 12 s
        later, leaving the real position unmanaged (6.96 USD lost against
        0.96 USD of simulated risk). Inside the grace window the record must
        stay pending and adopt the late fill.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class LostBeforeLanding(FakeBook):
            def open_order(self, *args, **kwargs):
                raise TimeoutError("open_order: no reply within the timeout")

        self.real = LostBeforeLanding("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-904", member="xau_bouncy_1m"))

        executor.run_once()  # timeout, empty real book, still pending
        record = executor.state["account_mirror"]["pp-904"]
        self.assertFalse(record.get("ignored"))
        self.assertEqual(180000,
                         int(record["resolve_deadline_ms"])
                         - int(record["open_sent_ms"]))

        # The venue fills the order late; the next pass must adopt it. Clear
        # the sub-second resolve throttle so this pass queries again.
        record["resolve_next_ms"] = 0
        self.real.positions.append({
            "position_id": "real-99",
            "exchange_position_id": "real-ex-99",
            "strategy_id": "sim_mirror:pp-904",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.01,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
        })
        executor.run_once()
        record = executor.state["account_mirror"]["pp-904"]
        self.assertFalse(record.get("ignored"))
        self.assertEqual("real-99", record.get("real_position_id"))
        self.assertEqual(3795.0, record.get("applied_sl"))
        self.assertEqual(3812.0, record.get("applied_tp"))

    def test_pending_open_does_not_adopt_another_mirrors_position(self) -> None:
        """A timed-out open must not adopt a position another mirror owns.

        Two members can hold the same side and lot size. The unique-fingerprint
        fallback would otherwise repoint the pending record at the first
        member's real position, overwrite its SL/TP and close it with the
        wrong leg (2026-12-11 review).
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)

        class TimeoutForSecond(FakeBook):
            def open_order(self, *args, **kwargs):
                if "pp-911" in str(kwargs.get("client_order_id")):
                    raise TimeoutError(
                        "open_order: no reply within the timeout")
                return super().open_order(*args, **kwargs)

        self.real = TimeoutForSecond("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-910", member="xau_supertrend_1m"))
        self.sim.positions.append(
            team_row("pp-911", member="xau_bouncy_1m"))

        executor.run_once()
        first = executor.state["account_mirror"]["pp-910"]
        second = executor.state["account_mirror"]["pp-911"]
        self.assertTrue(first.get("real_position_id"))
        self.assertFalse(second.get("real_position_id"))
        self.assertFalse(second.get("ignored"))

        # Give the pending record a clean resolve slot; the only real
        # position belongs to pp-910 and must be rejected by the claim guard.
        second["resolve_next_ms"] = 0
        executor.run_once()
        self.assertFalse(second.get("real_position_id"))
        self.assertFalse(second.get("ignored"))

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


    def test_manual_hedge_is_never_adopted_by_fingerprint(self) -> None:
        """A position the engine marks origin=hedge is not a mirror leg."""
        executor = self.make_executor(sync_real=True)
        self.real.positions.append({
            "position_id": "real-hedge-1",
            "exchange_position_id": "real-hedge-ex-1",
            "strategy_id": "",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.01,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
            "origin": "hedge",
            "manual_hedge": True,
        })
        rec = {
            "client_order_id": "sim_mirror:pp-hedge",
            "strategy_id": "xau_team:hedge:1",
            "side": "buy",
            "lots": 0.01,
            "reversed": False,
            "open_sent_ms": 0,
        }
        # No strategy-id/exchange-id match exists; the fingerprint fallback
        # would otherwise adopt the hedge (same symbol/side/lots).
        self.assertEqual("absent", executor._account_resolve(rec))
        self.assertFalse(rec.get("real_position_id"))

    def test_manual_hedge_is_never_closed(self) -> None:
        executor = self.make_executor(sync_real=True)
        self.real.positions.append({
            "position_id": "real-hedge-1",
            "exchange_position_id": "real-hedge-ex-1",
            "strategy_id": "",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.02,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
            "origin": "hedge",
            "manual_hedge": True,
        })
        rec = {
            "client_order_id": "sim_mirror:pp-hedge",
            "real_position_id": "real-hedge-1",
            "real_exchange_position_id": "real-hedge-ex-1",
            "side": "buy",
            "lots": 0.02,
        }
        self.assertTrue(executor._account_close(rec))
        self.assertEqual([], self.calls(self.real, "close"))

    def test_manual_hedge_stops_being_modified(self) -> None:
        """A stale record pointing at a hedge releases custody, no modify."""
        executor = self.make_executor(sync_real=True)
        self.real.positions.append({
            "position_id": "real-hedge-1",
            "exchange_position_id": "real-hedge-ex-1",
            "strategy_id": "",
            "symbol": "XAUUSD",
            "side": "buy",
            "quantity": 0.02,
            "entry_price": 3800.0,
            "sl_price": 3795.0,
            "tp_price": 3812.0,
            "origin": "hedge",
            "manual_hedge": True,
        })
        sim_row = team_row("pp-hedge", lots=0.02)
        rec = {
            "client_order_id": "sim_mirror:pp-hedge",
            "real_position_id": "real-hedge-1",
            "real_exchange_position_id": "real-hedge-ex-1",
            "side": "buy",
            "lots": 0.02,
            "real_sl": 3794.0,
            "real_tp": 3813.0,
        }
        self.assertTrue(executor._account_sync(rec, sim_row))
        self.assertTrue(rec.get("ignored"))
        self.assertEqual([], self.calls(self.real, "modify"))

    # -- tick precision ------------------------------------------------------

    def test_real_levels_are_rounded_to_price_tick(self) -> None:
        """Raw strategy levels must be quantized before the real order.

        Gate's position-modify endpoint rejects an off-tick price_sl or
        price_tp with HTTP 400 INVALID_ARGUMENT; the open endpoint rounds
        silently, leaving the recorded and venue levels out of sync.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.sim.positions.append(team_row(
            "pp-920",
            sl=3795.4452142857144,
            tp=3812.757178571428))

        executor.run_once()

        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual(("open", "buy", 0.01, 3795.45, 3812.76,
                          "sim_mirror:pp-920"), opens[0])
        record = executor.state["account_mirror"]["pp-920"]
        self.assertEqual(3795.45, record["real_sl"])
        self.assertEqual(3812.76, record["real_tp"])

    def test_modify_sends_rounded_levels(self) -> None:
        """A stop move must carry a tick-aligned take-profit as well.

        2026-12-18 04:56/15:16: the runner tightened the stop to 3705.82
        while the unchanged TP 3702.8475 was off-tick, so EVERY modify failed
        and the real stop never followed. The modify now sends both levels
        quantized to 0.01.
        """
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        row = team_row("pp-921", sl=3795.4452142857144,
                       tp=3812.757178571428)
        self.sim.positions.append(row)
        executor.run_once()

        row["sl_price"] = 3800.95
        executor.run_once()

        self.assertEqual([("modify", "real-1", 3800.95, 3812.76)],
                         self.calls(self.real, "modify"))
        record = executor.state["account_mirror"]["pp-921"]
        self.assertEqual(3800.95, record["applied_sl"])
        self.assertEqual(3812.76, record["applied_tp"])

    def test_pack_mirror_levels_are_rounded_to_price_tick(self) -> None:
        """The pack-owned mirror path uses the same venue-valid levels."""
        self.assertEqual(0.01, PackConfig().price_tick)
        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        view = PositionView.from_open(
            "pack-strategy", "sim-pos-1", 3800.0, 0.01,
            stance="long", stop=3795.4452142857144,
            target=3812.757178571428)
        self.assertEqual("ok", executor._mirror_open(view, seq=1))
        opens = self.calls(self.real, "open")
        self.assertEqual(1, len(opens))
        self.assertEqual(3795.45, opens[0][3])
        self.assertEqual(3812.76, opens[0][4])

    def test_price_tick_loads_from_pack_config(self) -> None:
        path = self.root / "xau_pack.json"
        path.write_text(json.dumps({
            "schema": "gt.xau_pack/1",
            "symbol": "XAUUSD",
            "price_tick": 0.05,
        }))
        config = PackConfig.load(path)
        self.assertEqual(0.05, config.price_tick)

        path.write_text(json.dumps({"symbol": "XAUUSD",
                                    "price_tick": -1}))
        self.assertEqual(0.01, PackConfig.load(path).price_tick)

    # -- transient / retryable failures -------------------------------------

    def test_transient_open_error_classifier(self) -> None:
        from app.pt_control import PtRpcError
        from app.xau_pack.executor import _is_transient_open_error

        def rpc(code: int, message: str, data: object = None):
            return PtRpcError(-32603, message, data)

        self.assertTrue(_is_transient_open_error(
            rpc(-32603, "rate limited", {"code": 2000})))
        self.assertTrue(_is_transient_open_error(
            rpc(-32603, "token bucket empty", {"code": 3003})))
        self.assertTrue(_is_transient_open_error(
            rpc(-32603, "busy", {"code": 9108})))
        self.assertTrue(_is_transient_open_error(
            rpc(-32603, 'HTTP 400: {"label":"REPEAT_REQUEST",'
                        '"message":"Too many requests"}',
                {"code": 2003})))
        # Definitive risk-gate / validation verdicts are NOT transient.
        self.assertFalse(_is_transient_open_error(
            rpc(-32603, "open_order: aggregate stop risk exceeds the cap",
                {"code": 3002})))
        self.assertFalse(_is_transient_open_error(
            rpc(-32603, "open_order: order notional exceeds limit",
                {"code": 3002})))
        # Outcome-unknown stays with the ambiguous path instead.
        self.assertFalse(_is_transient_open_error(
            rpc(-32603, "outcome unknown", {"code": 9107})))

    def test_rate_limited_open_is_retried_with_a_fresh_client_id(self) -> None:
        """A transient rate limit must not permanently ignore the leg.

        2026-12-18 15:31: Gate answered REPEAT_REQUEST for the primary's
        pp-1362. The mirror had already written client_order_id before the
        call and marked the record ignored, so that SIM trade was never
        mirrored. Now the record stays retryable and each retry uses a new
        correlation id (the engine idempotency cache pins the rejected id).
        """
        from app.pt_control import PtRpcError

        class RateLimitedOnce(FakeBook):
            def __init__(self, prefix: str) -> None:
                super().__init__(prefix)
                self.attempts: list[str | None] = []

            def open_order(self, symbol: str, side: str, quantity: float,
                           **kwargs) -> dict:
                self.attempts.append(kwargs.get("client_order_id"))
                if 1 == len(self.attempts):
                    raise PtRpcError(
                        -32603,
                        'HTTP 400: {"data":null,"label":"REPEAT_REQUEST",'
                        '"message":"Too many requests"}',
                        {"code": 2003,
                         "message": "HTTP 400: Too many requests"})
                return super().open_order(symbol, side, quantity, **kwargs)

        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.real = RateLimitedOnce("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-910", member="xau_supertrend_1m"))

        executor.run_once()
        record = executor.state["account_mirror"]["pp-910"]
        self.assertFalse(record.get("ignored"))
        self.assertIsNone(record.get("client_order_id"))
        self.assertIsNone(record.get("resolve_deadline_ms"))
        self.assertEqual(1, record.get("open_retry_count"))
        self.assertGreater(record.get("retry_next_ms"), 0)
        self.assertEqual(["sim_mirror:pp-910"], self.real.attempts)

        # Backoff is respected: an immediate pass does not retry.
        executor.run_once()
        self.assertEqual(1, len(self.real.attempts))

        # Once due, the retry uses a fresh id and the mirror opens.
        record["retry_next_ms"] = 0
        executor.run_once()
        self.assertEqual(
            ["sim_mirror:pp-910", "sim_mirror:pp-910:r1"],
            self.real.attempts)
        record = executor.state["account_mirror"]["pp-910"]
        self.assertFalse(record.get("ignored"))
        self.assertEqual("real-1", record.get("real_position_id"))
        self.assertEqual("sim_mirror:pp-910:r1",
                         record.get("client_order_id"))
        self.assertNotIn("open_retry_count", record)

    def test_repeated_transient_failures_back_off_and_stop_with_the_leg(
            self) -> None:
        from app.pt_control import PtRpcError

        class AlwaysRateLimited(FakeBook):
            def __init__(self, prefix: str) -> None:
                super().__init__(prefix)
                self.attempts: list[str | None] = []

            def open_order(self, symbol: str, side: str, quantity: float,
                           **kwargs) -> dict:
                self.attempts.append(kwargs.get("client_order_id"))
                raise PtRpcError(
                    -32603, "engine busy",
                    {"code": 9108, "message": "control busy"})

        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.real = AlwaysRateLimited("real")
        executor.real = self.real
        self.sim.positions.append(
            team_row("pp-911", member="xau_v10_5m_1m_be"))

        executor.run_once()
        self.assertEqual(1, len(self.real.attempts))
        record = executor.state["account_mirror"]["pp-911"]
        first_delay = record["retry_next_ms"] - int(time.time() * 1000)
        self.assertGreaterEqual(first_delay, 3000)

        record["retry_next_ms"] = 0
        executor.run_once()
        self.assertEqual(2, len(self.real.attempts))
        record = executor.state["account_mirror"]["pp-911"]
        second_delay = record["retry_next_ms"] - int(time.time() * 1000)
        self.assertGreater(second_delay, first_delay)
        self.assertEqual(2, record.get("open_retry_count"))
        self.assertFalse(record.get("ignored"))

        # If the simulated leg closes while a retry is pending, the record
        # is dropped and no later pass places a stale order.
        self.sim.positions.clear()
        record["retry_next_ms"] = 0
        executor.run_once()
        self.assertNotIn("pp-911", executor.state["account_mirror"])
        self.assertEqual(2, len(self.real.attempts))

    def test_rearm_does_not_retro_open_a_deferred_open(self) -> None:
        """Global off -> on must not turn a deferred open into a real order.

        The per-member arming path already replaced deferred records with an
        ignored seed; the global path only used setdefault, so a deferred
        record (client unreachable / transient rejection) from the earlier
        on-window survived an off/on cycle and later opened on the stale leg.
        """
        from app.pt_control import PtRpcError

        class RateLimited(FakeBook):
            def __init__(self, prefix: str) -> None:
                super().__init__(prefix)
                self.attempts: list[str | None] = []

            def open_order(self, symbol: str, side: str, quantity: float,
                           **kwargs) -> dict:
                self.attempts.append(kwargs.get("client_order_id"))
                raise PtRpcError(
                    -32603, "rate limited",
                    {"code": 2000, "message": "HTTP 429"})

        executor = self.make_executor(sync_real=True)
        self.arm(executor)
        self.real = RateLimited("real")
        executor.real = self.real
        # No member segment: this row inherits the global switches.
        self.sim.positions.append(team_row("pp-930"))

        executor.run_once()
        record = executor.state["account_mirror"]["pp-930"]
        self.assertFalse(record.get("client_order_id"))
        self.assertFalse(record.get("ignored"))
        self.assertEqual(1, len(self.real.attempts))

        executor.set_control(sync_real=False)
        executor.run_once()
        executor.set_control(sync_real=True)
        executor.run_once()

        record = executor.state["account_mirror"]["pp-930"]
        self.assertTrue(record.get("ignored"))
        record["retry_next_ms"] = 0
        executor.run_once()
        self.assertEqual(1, len(self.real.attempts))


if __name__ == "__main__":
    unittest.main()
