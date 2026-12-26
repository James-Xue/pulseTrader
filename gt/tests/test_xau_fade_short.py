"""Unit tests for the YSB ``fade_short`` team member (xau_fade_short)."""

from __future__ import annotations

import datetime as dt
import json
import unittest
from pathlib import Path
from types import SimpleNamespace

from app.strategies.xau_fade_short import XauFadeShort
from app.team.leader import load_member_class

BAR_MS = 60_000
#: 2026-12-21 10:00:00 Beijing (02:00 UTC): inside the first session.
BASE_MS = int(
    dt.datetime(2026, 12, 21, 2, 0, tzinfo=dt.timezone.utc).timestamp() * 1000
)


def make_bars(
    closes: list[float],
    *,
    base_ms: int = BASE_MS,
    highs: dict[int, float] | None = None,
    lows: dict[int, float] | None = None,
) -> list[SimpleNamespace]:
    """Continuous 1m bars with close-derived OHLC unless overridden."""
    highs = highs or {}
    lows = lows or {}
    bars = []
    for i, close in enumerate(closes):
        prev = closes[i - 1] if i > 0 else close
        open_time = base_ms + i * BAR_MS
        high = highs.get(i, close + 0.05)
        low = lows.get(i, close - 0.10)
        bars.append(
            SimpleNamespace(
                open_time=open_time,
                close_time=open_time + BAR_MS,
                open=prev,
                high=high,
                low=low,
                close=close,
                volume=0.0,
                closed=True,
            )
        )
    return bars


def trigger_bars() -> list[SimpleNamespace]:
    """59 flat bars then one +0.30 USD close: the first fade_short setup."""
    return make_bars([2000.0] * 59 + [2000.30])


class FakeCtx:
    def __init__(self, *, now_ms: int = 0, positions: list | None = None,
                 close_raises: bool = False) -> None:
        self.now_ms = now_ms
        self.positions = positions or []
        self.closed: list[str] = []
        self._close_raises = close_raises
        self.logs: list[str] = []
        self.modified: list[tuple] = []

    def log(self, message: str, *args) -> None:
        self.logs.append(message % args if args else message)

    def close_position(self, pid: str):
        if self._close_raises:
            raise RuntimeError("close failed")
        self.closed.append(pid)
        return {"ok": True}

    def modify_sl_tp(self, pid, sl_price=None, tp_price=None):
        self.modified.append((pid, sl_price, tp_price))


class EntryTests(unittest.TestCase):
    def test_default_parameters_match_the_research_fade_short_rule(self) -> None:
        m = XauFadeShort()
        self.assertEqual(0.60, m.pos_min)
        self.assertEqual(52.0, m.rsi_min)
        self.assertEqual(0.20, m.move_5m_min)
        self.assertEqual(4.0, m.ema50_max)
        self.assertEqual(1.0, m.tp_usd)
        self.assertEqual(1.5, m.sl_usd)
        self.assertEqual(300_000, m.max_hold_ms)
        self.assertEqual(120_000, m.cooldown_ms)
        self.assertEqual(0.01, m.lots)

    def test_signal_bar_emits_a_short_intent_with_fixed_usd_levels(self) -> None:
        m = XauFadeShort()
        ctx = FakeCtx()
        bars = trigger_bars()
        result = None
        for bar in bars:
            result = m.on_bar(bar, ctx)
            if result is not None:
                break
        self.assertIsNotNone(result)
        # The setup first appears on the final bar.
        self.assertEqual(59, m.state()["bars"] - 1)
        self.assertEqual("sell", result.side)
        self.assertEqual("XAUUSD", result.symbol)
        self.assertEqual(0.01, result.quantity)
        self.assertAlmostEqual(2000.30 + 1.5, result.sl_price, places=8)
        self.assertAlmostEqual(2000.30 - 1.0, result.tp_price, places=8)
        self.assertEqual("fade_short_edge_short", result.reason)
        state = m.state()
        self.assertEqual(1, state["signals"])
        self.assertGreaterEqual(state["pos30"], 0.60)
        self.assertGreaterEqual(state["rsi14"], 52.0)
        self.assertGreaterEqual(state["move_5m"], 0.20)
        self.assertLessEqual(state["mid_vs_ema50"], 4.0)
        self.assertTrue(state["in_session"])

    def test_warmup_never_emits_and_seeds_indicator_state(self) -> None:
        m = XauFadeShort()
        bars = trigger_bars()
        m.warmup(bars[:-1])
        state = m.state()
        self.assertEqual(0, state["signals"])
        self.assertEqual(59, state["bars"])
        self.assertIsNotNone(state["pos30"])
        ctx = FakeCtx()
        intent = m.on_bar(bars[-1], ctx)
        self.assertIsNotNone(intent)
        self.assertEqual(1, m.state()["signals"])

    def test_warmup_skips_duplicate_and_unclosed_bars(self) -> None:
        m = XauFadeShort()
        bars = trigger_bars()
        unclosed = SimpleNamespace(**vars(bars[-1]))
        unclosed.closed = False
        m.warmup(bars[:10] + [bars[9], unclosed])
        self.assertEqual(10, m.state()["bars"])

    def test_each_threshold_is_required(self) -> None:
        bars = trigger_bars()
        cases = [
            {"pos_min": 0.95},
            {"rsi_min": 100.5},
            {"move_5m_min": 0.31},
            {"ema50_max": -1.0},
        ]
        for params in cases:
            with self.subTest(params=params):
                m = XauFadeShort(params)
                ctx = FakeCtx()
                intent = None
                for bar in bars:
                    intent = m.on_bar(bar, ctx) or intent
                self.assertIsNone(intent)

    def test_out_of_session_bars_are_rejected(self) -> None:
        # 12:00-13:00 Beijing: outside the 13:30 afternoon session.
        base = int(
            dt.datetime(2026, 12, 21, 4, 0, tzinfo=dt.timezone.utc).timestamp()
            * 1000
        )
        bars = make_bars([2000.0] * 59 + [2000.30], base_ms=base)
        m = XauFadeShort()
        ctx = FakeCtx()
        intents = [m.on_bar(bar, ctx) for bar in bars]
        self.assertEqual([None] * len(bars), intents)
        self.assertEqual("out_of_session", m.state()["last_reason"])

    def test_gap_in_last_30_bars_blocks_the_signal(self) -> None:
        bars = trigger_bars()
        # Drop a bar inside the rolling 30-bar range window.
        gapped = bars[:40] + bars[41:]
        m = XauFadeShort()
        ctx = FakeCtx()
        intents = [m.on_bar(bar, ctx) for bar in gapped]
        self.assertTrue(all(i is None for i in intents))
        self.assertEqual("gap", m.state()["last_reason"])

    def test_non_contiguous_previous_bar_blocks_the_signal(self) -> None:
        bars = trigger_bars()
        bars[-1].open_time += BAR_MS
        bars[-1].close_time += BAR_MS
        m = XauFadeShort()
        ctx = FakeCtx()
        intents = [m.on_bar(bar, ctx) for bar in bars]
        self.assertTrue(all(i is None for i in intents))
        self.assertEqual("gap", m.state()["last_reason"])

    def test_no_entry_while_a_position_is_open(self) -> None:
        bars = trigger_bars()
        m = XauFadeShort()
        pos = {"position_id": "XAUUSD_Sell_1"}
        ctx = FakeCtx(positions=[pos])
        intents = [m.on_bar(bar, ctx) for bar in bars]
        self.assertEqual([None] * len(bars), intents)
        self.assertEqual("in_position", m.state()["last_reason"])


class CooldownResetTests(unittest.TestCase):
    #: Bars 0..61: 57 flat bars then a small rise 57..61.  The first fade
    #: setup is bar 59 (move_5m 0.21); bar 60 is the position bar and bar 61
    #: is the first bar that observes the position gone (exit detection).
    @staticmethod
    def _base_bars() -> list[SimpleNamespace]:
        closes = [2000.0] * 57 + [
            2000.07, 2000.14, 2000.21, 2000.28, 2000.35,
        ]
        assert len(closes) == 62
        return make_bars(closes)

    def test_reset_needs_a_false_bar_after_the_exit(self) -> None:
        m = XauFadeShort()
        bars = self._base_bars()
        # 62: true (move 0.25); 63: true (move 0.25); 64: false (move 0.17);
        # 65: true again (move 0.22).
        bars += make_bars(
            [2000.32, 2000.39, 2000.38, 2000.50],
            base_ms=bars[-1].open_time + BAR_MS,
            highs={0: 2000.37, 1: 2000.44, 2: 2000.40, 3: 2000.55},
            lows={0: 2000.20, 1: 2000.25, 2: 2000.25, 3: 2000.40},
        )
        pos = {"position_id": "XAUUSD_Sell_1"}
        ctx = FakeCtx()
        for bar in bars[:59]:
            self.assertIsNone(m.on_bar(bar, ctx))
        first = m.on_bar(bars[59], ctx)
        self.assertIsNotNone(first)

        ctx.positions = [pos]
        self.assertIsNone(m.on_bar(bars[60], ctx))  # open
        ctx.positions = []
        self.assertIsNone(m.on_bar(bars[61], ctx))  # exit detection
        self.assertEqual("cooldown", m.state()["last_reason"])
        # Bars 62 and 63 are true but no false bar has re-armed the member.
        self.assertIsNone(m.on_bar(bars[62], ctx))
        self.assertEqual("reset_wait", m.state()["last_reason"])
        self.assertIsNone(m.on_bar(bars[63], ctx))
        self.assertEqual("reset_wait", m.state()["last_reason"])
        # Bar 64 is false -> re-arm; bar 65 is true and cooldown elapsed.
        self.assertIsNone(m.on_bar(bars[64], ctx))
        self.assertFalse(m.state()["signal_ready"])
        self.assertTrue(m.state()["armed"])
        second = m.on_bar(bars[65], ctx)
        self.assertIsNotNone(second)
        self.assertEqual("sell", second.side)

    def test_cooldown_blocks_a_signal_until_elapsed(self) -> None:
        m = XauFadeShort({"cooldown_s": 180})
        bars = self._base_bars()
        # 62: false (move 0.17) -> re-arm; 63: true (move 0.26) 120 s after
        # the exit (cooldown still blocks); 64: true 180 s after the exit.
        bars += make_bars(
            [2000.24, 2000.40, 2000.48],
            base_ms=bars[-1].open_time + BAR_MS,
            highs={0: 2000.29, 1: 2000.45, 2: 2000.53},
            lows={0: 2000.10, 1: 2000.25, 2: 2000.35},
        )
        pos = {"position_id": "XAUUSD_Sell_1"}
        ctx = FakeCtx()
        for bar in bars[:59]:
            self.assertIsNone(m.on_bar(bar, ctx))
        self.assertIsNotNone(m.on_bar(bars[59], ctx))

        ctx.positions = [pos]
        self.assertIsNone(m.on_bar(bars[60], ctx))
        ctx.positions = []
        self.assertIsNone(m.on_bar(bars[61], ctx))  # exit at bar 61 close

        self.assertIsNone(m.on_bar(bars[62], ctx))  # false bar -> re-arm
        self.assertTrue(m.state()["armed"])
        # 120 s after the exit: armed and setup true, but 180 s cooldown.
        self.assertIsNone(m.on_bar(bars[63], ctx))
        self.assertTrue(m.state()["signal_ready"])
        self.assertEqual("cooldown", m.state()["last_reason"])
        # 180 s after the exit: the cooldown has elapsed.
        final = m.on_bar(bars[64], ctx)
        self.assertIsNotNone(final)
        self.assertEqual("sell", final.side)


class TimeStopTests(unittest.TestCase):
    def test_time_stop_closes_once_after_300s(self) -> None:
        m = XauFadeShort()
        open_ms = 1_000_000
        closed_at = open_ms + 300_000
        ctx = FakeCtx(now_ms=closed_at + 1_000)
        pos = {"position_id": "XAUUSD_Sell_1", "open_time": open_ms}
        m.on_position(pos, ctx)
        self.assertEqual(["XAUUSD_Sell_1"], ctx.closed)
        self.assertEqual(0, len(ctx.modified))
        # A second poll must not send another close while the first lands.
        m.on_position(pos, ctx)
        self.assertEqual(["XAUUSD_Sell_1"], ctx.closed)
        self.assertEqual("max_hold", m.state()["last_reason"])

    def test_time_stop_waits_until_300s(self) -> None:
        m = XauFadeShort()
        open_ms = 1_000_000
        ctx = FakeCtx(now_ms=open_ms + 299_000)
        m.on_position({"position_id": "XAUUSD_Sell_1", "open_time": open_ms}, ctx)
        self.assertEqual([], ctx.closed)

    def test_failed_close_is_retried_on_the_next_poll(self) -> None:
        m = XauFadeShort()
        open_ms = 1_000_000
        ctx = FakeCtx(now_ms=open_ms + 301_000, close_raises=True)
        pos = {"position_id": "XAUUSD_Sell_1", "open_time": open_ms}
        m.on_position(pos, ctx)
        self.assertEqual([], ctx.closed)
        ctx._close_raises = False
        m.on_position(pos, ctx)
        self.assertEqual(["XAUUSD_Sell_1"], ctx.closed)


class ConfigWiringTests(unittest.TestCase):
    def test_team_config_registers_fade_short_member_as_disabled(self) -> None:
        root = Path(__file__).resolve().parent.parent
        payload = json.loads((root / "config/team.paper.json").read_text())
        members = {m["name"]: m for m in payload["members"]}
        self.assertIn("xau_fade_short", members)
        member = members["xau_fade_short"]
        # Operator roster decision 2026-12-23: only supertrend + bouncy_v2
        # stay enabled; fade_short remains registered but switched off.
        self.assertFalse(member["enabled"])
        self.assertEqual(
            "app.strategies.xau_fade_short:XauFadeShort", member["strategy"]
        )
        cls = load_member_class(member["strategy"])
        self.assertTrue(issubclass(cls, XauFadeShort))
        instance = cls(member.get("params"))
        self.assertEqual(0.01, instance.lots)
        self.assertEqual(1.0, instance.tp_usd)
        self.assertEqual(1.5, instance.sl_usd)


if __name__ == "__main__":
    unittest.main()
