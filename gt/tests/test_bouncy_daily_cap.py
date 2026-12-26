"""Daily entry caps are charged only after the leader accepts the intent.

Covers the 2026-12-22 incident: while the team was paused on max_drawdown,
xau_bouncy_v2_1m built six intents that the leader rejected, yet the member
had already counted them and then blocked itself for the rest of the UTC day.
"""

from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from app.strategies.ema_macd_rsi import Snapshot  # noqa: E402
from app.strategies.xau_bouncy_v2 import XauBouncyV2  # noqa: E402
from app.team.leader import TeamLeader  # noqa: E402
from app.team.model import Intent  # noqa: E402

BASE_MS = 1_699_920_000_000
BAR_MS = 60_000


def snapshot() -> Snapshot:
    bar = SimpleNamespace(close=100.4, open_time=BASE_MS)
    return Snapshot(
        bar=bar,
        bars=[bar],
        close=100.4,
        ema_fast=102.1,
        ema_slow=101.9,
        macd_hist=-0.5,
        macd_hist_prev=-0.8,
        rsi_value=30.0,
        prior_high=104.0,
        prior_low=100.0,
        range_width=4.0,
    )


def bar(open_time: int, close: float = 100.4) -> SimpleNamespace:
    return SimpleNamespace(
        open_time=open_time,
        close_time=open_time + BAR_MS,
        open=close,
        high=close + 0.5,
        low=close - 0.5,
        close=close,
        volume=0.0,
        closed=True,
    )


def fake_member_ctx():
    class Ctx:
        positions: list = []

        def log(self, *_args, **_kwargs) -> None:
            return None

        def modify_sl_tp(self, pid, sl_price=None, tp_price=None) -> None:
            return None

        def close_position(self, pid) -> None:
            return None

    return Ctx()


class FakeLeaderContext:
    def __init__(self) -> None:
        self.opened: list[tuple] = []
        self.logs: list[str] = []

    def positions(self) -> list[dict]:
        return []

    def open_order(self, symbol, side, quantity, **kwargs) -> dict:
        self.opened.append((symbol, side, quantity, kwargs))
        return {"client_order_id": kwargs.get("client_order_id")}

    def log(self, fmt: str, *args: object) -> None:
        self.logs.append(fmt % args if args else fmt)


def entry_intent() -> Intent:
    return Intent(
        symbol="XAUUSD",
        side="buy",
        quantity=0.01,
        sl_price=99.0,
        tp_price=102.0,
        reason="test",
    )


def fresh_bar() -> SimpleNamespace:
    return SimpleNamespace(
        close=100.0, close_time=int(time.time() * 1000)
    )


def make_leader(tmp: Path) -> TeamLeader:
    # Pass a non-existent risk state so the test never reads live state.
    return TeamLeader(
        ROOT / "config/team.paper.json",
        risk_state_path=tmp / "team-risk.json",
    )


class DailyCapTests(unittest.TestCase):
    @staticmethod
    def _armed_member() -> XauBouncyV2:
        member = XauBouncyV2()
        fixed = snapshot()
        member._snapshot = lambda: fixed
        member._entry_plan = lambda snap, ctx: {
            "side": "buy",
            "structural_sl": 99.0,
            "reason": "test_entry",
        }
        member._build_intent = lambda plan, snap, ctx: SimpleNamespace(
            side="buy"
        )
        return member

    def test_accepted_intents_consume_the_cap(self) -> None:
        member = self._armed_member()
        ctx = fake_member_ctx()

        for i in range(6):
            self.assertIsNotNone(
                member.on_bar(bar(BASE_MS + i * BAR_MS), ctx)
            )
            self.assertEqual(i, member.state()["entries_today"])
            member.on_entry_accepted()

        self.assertIsNone(member.on_bar(bar(BASE_MS + 6 * BAR_MS), ctx))
        state = member.state()
        self.assertEqual(6, state["entries_today"])
        self.assertEqual("daily_cap", state["last_reason"])

    def test_unaccepted_intents_do_not_consume_the_cap(self) -> None:
        member = self._armed_member()
        ctx = fake_member_ctx()

        # Six returned intents that the leader rejects (no acceptance hook).
        for i in range(6):
            self.assertIsNotNone(
                member.on_bar(bar(BASE_MS + i * BAR_MS), ctx)
            )
        self.assertEqual(0, member.state()["entries_today"])

        # The seventh bar is still evaluated; no daily_cap reason appears.
        seventh = member.on_bar(bar(BASE_MS + 6 * BAR_MS), ctx)
        self.assertIsNotNone(seventh)
        self.assertNotEqual("daily_cap", member.state()["last_reason"])

    def test_rejected_plans_do_not_consume_the_cap(self) -> None:
        member = self._armed_member()
        ctx = fake_member_ctx()
        member._build_intent = lambda plan, snap, ctx: None
        for i in range(6):
            self.assertIsNone(member.on_bar(bar(BASE_MS + i * BAR_MS), ctx))
        self.assertEqual(0, member.state()["entries_today"])


class LeaderHookTests(unittest.TestCase):
    class _HookMember:
        def __init__(self) -> None:
            self.accepted = 0
            self.rejected: list[str] = []

        def on_entry_accepted(self) -> None:
            self.accepted += 1

        def on_entry_rejected(self, reason: str) -> None:
            self.rejected.append(reason)

    def test_leader_notifies_member_of_rejection_and_acceptance(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pulse_gt_hook_") as temp:
            leader = make_leader(Path(temp))
            member = self._HookMember()
            leader._members["xau_bouncy_1m_v2"] = member
            ctx = FakeLeaderContext()

            leader._paused = True
            leader._pause_reason = "max_drawdown:40.14"
            leader._approve(
                entry_intent(), "xau_bouncy_1m_v2", fresh_bar(), ctx
            )
            self.assertEqual(
                ["team_paused:max_drawdown:40.14"], member.rejected
            )
            self.assertEqual(0, member.accepted)
            self.assertEqual([], ctx.opened)

            leader._paused = False
            leader._approve(
                entry_intent(), "xau_bouncy_1m_v2", fresh_bar(), ctx
            )
            self.assertEqual(1, member.accepted)
            self.assertEqual(1, len(ctx.opened))

    def test_rejected_intent_does_not_charge_bouncy_daily_cap(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pulse_gt_bouncy_") as temp:
            leader = make_leader(Path(temp))
            member = leader._members["xau_bouncy_1m_v2"]
            self.assertIsInstance(member, XauBouncyV2)
            ctx = FakeLeaderContext()

            leader._paused = True
            leader._pause_reason = "max_drawdown:40.14"
            leader._approve(
                entry_intent(), "xau_bouncy_1m_v2", fresh_bar(), ctx
            )
            self.assertEqual(0, member.state()["entries_today"])
            self.assertEqual([], ctx.opened)

            leader._paused = False
            leader._approve(
                entry_intent(), "xau_bouncy_1m_v2", fresh_bar(), ctx
            )
            self.assertEqual(1, member.state()["entries_today"])
            self.assertEqual(1, len(ctx.opened))


if __name__ == "__main__":  # pragma: no cover
    unittest.main(verbosity=2)
