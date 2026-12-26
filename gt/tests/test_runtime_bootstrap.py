"""Bootstrap test for the vendored GT runtime (P4).

Runs ``gt_runtime.start`` in a plain Python process with a fake ``_ptbridge``
module. This does not exercise the embedded interpreter (that is the C++
``GtRuntime`` test), but it DOES exercise the real vendored team leader,
member strategies, runner and XAU pack executor: imports, config paths,
thread startup and the shutdown order.

Run:
    python3 gt/tests/test_runtime_bootstrap.py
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


class FakeBridge:
    """Minimal engine stand-in with a wall-clock stop deadline."""

    def __init__(self, run_seconds: float) -> None:
        self.deadline = time.monotonic() + run_seconds
        self.calls: list[str] = []
        #: Every gt.runtime/1 document the bootstrap published.
        self.published: list[dict] = []

    def call(self, method: str, params_json: str, stack: str) -> str:
        self.calls.append(method)
        params = json.loads(params_json)

        if method == "get_market":
            now_ms = int(time.time() * 1000)
            return json.dumps(
                {
                    "result": {
                        "ticker": {"last": 4000.0, "timestamp": now_ms},
                        "klines": [],
                    }
                }
            )

        if method in {"get_positions", "get_orders"}:
            key = "positions" if method == "get_positions" else "activeOrders"
            payload: dict = {key: []}
            if method == "get_orders":
                payload["recentReports"] = []
            return json.dumps({"result": payload})

        # Ledger/status calls only need a well-formed object.
        return json.dumps({"result": {}})

    def wait_push(self, stack: str, timeout_ms: int) -> str | None:
        time.sleep(timeout_ms / 1000.0)
        return None

    def publish_status(self, payload: str) -> bool:
        self.published.append(json.loads(payload))
        return True

    def should_stop(self) -> bool:
        return time.monotonic() >= self.deadline


class RuntimeBootstrapTests(unittest.TestCase):
    def test_team_and_pack_start_and_stop(self) -> None:
        # The bootstrap imports _ptbridge directly; install the fake before
        # gt_runtime.start() reaches that import.
        fake = FakeBridge(run_seconds=3.0)
        sys.modules["_ptbridge"] = fake  # type: ignore[assignment]

        with tempfile.TemporaryDirectory(prefix="pulse_gt_boot_") as temp:
            tmp = Path(temp)
            (tmp / "sim_data").mkdir()

            config = {
                "stack": "sim",
                "log_dir": str(tmp / "logs"),
                "team": {
                    "enabled": True,
                    "config_path": str(ROOT / "config/team.paper.json"),
                    "ledger_path": str(tmp / "ledger.db"),
                    "risk_state_path": str(tmp / "team-risk.json"),
                    "fee_bp": 0.0,
                    "tick_interval_sec": 0.5,
                },
                "xau_pack": {
                    "enabled": True,
                    "config_path": str(ROOT / "config/xau_pack.json"),
                    "control_file": str(tmp / "control.json"),
                    "state_file": str(tmp / "state.json"),
                    "sim_data_dir": str(tmp / "sim_data"),
                    # One primary target plus one follower: the bootstrap must
                    # arm one executor thread per real account.
                    "real_accounts": [
                        {"id": "live", "host": "127.0.0.1", "port": 8081,
                         "primary": True},
                        {"id": "acct-test1", "host": "127.0.0.1", "port": 8083,
                         "primary": False},
                    ],
                },
            }

            # A latched pause persisted by the previous process must be
            # restored on startup: gt_runtime passes the host's absolute
            # risk_state_path into TeamLeader's constructor.
            (tmp / "team-risk.json").write_text(
                json.dumps(
                    {
                        "paused": True,
                        "pause_reason": "max_drawdown:40.14",
                        "pause_day": -1,
                        "kill_done": False,
                        "peak_pnl": 0.0,
                        "initial_equity_usdt": None,
                        "daily_start_equity_usdt": None,
                        "daily_equity_day": -1,
                    }
                ),
                encoding="utf-8",
            )

            import gt_runtime

            started = time.monotonic()
            gt_runtime.start(json.dumps(config))
            elapsed = time.monotonic() - started

            # The bootstrap blocks until the fake stop deadline, then joins
            # both component threads.
            self.assertGreaterEqual(elapsed, 2.0)
            self.assertLess(elapsed, 30.0)

            # Both components touched their state files before shutdown.
            self.assertTrue((tmp / "ledger.db").exists())
            self.assertTrue((tmp / "control.json").exists())
            self.assertTrue((tmp / "sim_data/external_state.json").exists())

            self.assertIn("get_market", fake.calls)
            self.assertIn("get_positions", fake.calls)

            # Every configured real target got its own executor component;
            # the follower component is non-fatal so one account's failure
            # cannot stop the primary mirror / team.
            last_components = {
                c["name"]: c for c in fake.published[-1]["components"]
            }
            self.assertIn("gt-xau-pack", last_components)
            self.assertTrue(last_components["gt-xau-pack"]["fatal"])
            self.assertIn("gt-xau-pack-acct-test1", last_components)
            self.assertFalse(last_components["gt-xau-pack-acct-test1"]["fatal"])

            # The runner publishes a bounded ledger snapshot into the same
            # gt.runtime/1 document the C++ host caches for get_gt_status.
            with_team = [
                payload for payload in fake.published if "team" in payload
            ]
            self.assertTrue(with_team)
            ledger = with_team[-1]["team"]["ledger"]
            self.assertEqual(0.0, ledger["summary"]["trades"])
            self.assertEqual([], ledger["trips"])
            self.assertIn("net_pnl", ledger["summary"])
            self.assertIn("win_rate", ledger["summary"])

            # The seeded state file was actually loaded, not silently skipped
            # because of the CWD-relative config path.
            gt_log = (tmp / "logs/gt.log").read_text(encoding="utf-8")
            self.assertIn(
                "team risk state restored: paused=True", gt_log
            )

        sys.modules.pop("_ptbridge", None)


class TeamRiskStateLoadTests(unittest.TestCase):
    def test_absolute_risk_state_path_is_loaded_by_the_constructor(self) -> None:
        from app.team.leader import TeamLeader

        with tempfile.TemporaryDirectory(prefix="pulse_gt_risk_") as temp:
            tmp = Path(temp)
            state = tmp / "team-risk.json"
            state.write_text(
                json.dumps(
                    {
                        "paused": True,
                        "pause_reason": "max_drawdown:40.14",
                        "pause_day": -1,
                        "kill_done": False,
                        "peak_pnl": 12.5,
                        "initial_equity_usdt": 99.0,
                        "daily_start_equity_usdt": 99.0,
                        "daily_equity_day": 20809,
                    }
                ),
                encoding="utf-8",
            )

            leader = TeamLeader(
                ROOT / "config/team.paper.json", risk_state_path=state
            )

        self.assertTrue(leader._paused)
        self.assertEqual("max_drawdown:40.14", leader._pause_reason)
        self.assertEqual(12.5, leader._peak_pnl)
        self.assertEqual(99.0, leader._initial_equity)
        self.assertEqual(state, leader._risk_state_path)

    def test_relative_config_risk_state_resolves_against_config_root(
        self,
    ) -> None:
        from app.team.leader import TeamLeader

        payload = json.loads(
            (ROOT / "config/team.paper.json").read_text(encoding="utf-8")
        )
        with tempfile.TemporaryDirectory(prefix="pulse_gt_risk_rel_") as temp:
            root = Path(temp)
            (root / "config").mkdir()
            (root / "data").mkdir()
            payload["team"]["risk_state_file"] = "data/team-risk-state.json"
            cfg = root / "config" / "team.json"
            cfg.write_text(json.dumps(payload), encoding="utf-8")
            state = root / "data" / "team-risk-state.json"
            state.write_text(
                json.dumps(
                    {
                        "paused": True,
                        "pause_reason": "max_drawdown:40.14",
                        "pause_day": -1,
                        "kill_done": False,
                        "peak_pnl": 0.0,
                        "initial_equity_usdt": None,
                        "daily_start_equity_usdt": None,
                        "daily_equity_day": -1,
                    }
                ),
                encoding="utf-8",
            )

            leader = TeamLeader(cfg)

        self.assertTrue(leader._paused)
        self.assertEqual("max_drawdown:40.14", leader._pause_reason)
        self.assertEqual(state, leader._risk_state_path)

    def test_malformed_state_file_keeps_defaults(self) -> None:
        from app.team.leader import TeamLeader

        with tempfile.TemporaryDirectory(prefix="pulse_gt_risk_bad_") as temp:
            tmp = Path(temp)
            state = tmp / "team-risk.json"
            state.write_text("[]", encoding="utf-8")
            with self.assertLogs("gt.runner", level="WARNING"):
                leader = TeamLeader(
                    ROOT / "config/team.paper.json", risk_state_path=state
                )

        self.assertFalse(leader._paused)
        self.assertEqual("", leader._pause_reason)


class ScopedStateFileTests(unittest.TestCase):
    def test_primary_legacy_is_adopted_by_the_first_key_only(self) -> None:
        import gt_runtime

        with tempfile.TemporaryDirectory(prefix="pulse_gt_state_") as temp:
            tmp = Path(temp)
            base = tmp / "state.json"
            base.write_text("{}", encoding="utf-8")

            first = gt_runtime._scoped_state_file(
                base, "live", "key-aaa", primary=True)
            self.assertEqual(base, first)
            self.assertEqual(
                "key-aaa",
                (tmp / "state.json.legacy-owner").read_text().strip())

            second = gt_runtime._scoped_state_file(
                base, "live", "key-bbb", primary=True)
            self.assertEqual(tmp / "state.key-bbb.json", second)

            follower = gt_runtime._scoped_state_file(
                base, "acct-1", "key-bbb", primary=False)
            self.assertEqual(tmp / "state.acct-1.key-bbb.json", follower)

    def test_fresh_install_never_adopts_a_later_state_file(self) -> None:
        import gt_runtime

        with tempfile.TemporaryDirectory(prefix="pulse_gt_state_") as temp:
            tmp = Path(temp)
            base = tmp / "state.json"

            first = gt_runtime._scoped_state_file(
                base, "live", "key-aaa", primary=True)
            self.assertEqual(tmp / "state.key-aaa.json", first)
            self.assertEqual(
                "none",
                (tmp / "state.json.legacy-owner").read_text().strip())

            base.write_text("{}", encoding="utf-8")
            second = gt_runtime._scoped_state_file(
                base, "live", "key-aaa", primary=True)
            self.assertEqual(first, second)

    def test_no_scope_keeps_historical_naming(self) -> None:
        import gt_runtime

        with tempfile.TemporaryDirectory(prefix="pulse_gt_state_") as temp:
            tmp = Path(temp)
            base = tmp / "state.json"
            self.assertEqual(base, gt_runtime._scoped_state_file(
                base, "live", "", primary=True))
            self.assertEqual(
                tmp / "state.acct-1.json",
                gt_runtime._scoped_state_file(
                    base, "acct-1", "", primary=False))


if __name__ == "__main__":
    unittest.main(verbosity=2)
