"""RunContext.account_equity reads the right ledger per market type.

The vendored ETH futures branch used to reference ``self.strategy`` on
RunContext (which only stores ``_runner``): the AttributeError was swallowed
by the fallback handler, so the team's account-equity brake never saw any
equity. These tests pin both the CFD and futures reads and the failure path.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from app.runner import RunContext  # noqa: E402


class FakeClientRunner:
    """Minimal Runner stand-in exposing the uses account_equity makes."""

    def __init__(
        self,
        market_type: str,
        *,
        account: dict | None = None,
        status: dict | None = None,
    ) -> None:
        self.strategy = SimpleNamespace(market_type=market_type)
        self._account = account
        self._status = status
        self.calls: list[str] = []

    def _require_client(self) -> "FakeClientRunner":
        return self

    def call(self, method: str) -> dict:
        self.calls.append(method)
        if method == "get_account":
            return self._account if self._account is not None else {}
        if method == "get_status":
            return self._status if self._status is not None else {}
        raise AssertionError(f"unexpected call: {method}")


class AccountEquityTests(unittest.TestCase):
    def test_cfd_reads_get_account_cfd_total(self) -> None:
        runner = FakeClientRunner(
            "cfd", account={"cfd": {"total": 67.46}}
        )
        ctx = RunContext(runner)  # type: ignore[arg-type]

        self.assertEqual(67.46, ctx.account_equity())
        self.assertEqual(["get_account"], runner.calls)

    def test_futures_reads_get_status_paper_equity(self) -> None:
        runner = FakeClientRunner(
            "futures",
            account={"cfd": {"total": 999.0}},  # wrong book: must not be used
            status={"paper": {"equity_usdt": 123.45}},
        )
        ctx = RunContext(runner)  # type: ignore[arg-type]

        self.assertEqual(123.45, ctx.account_equity())
        self.assertEqual(["get_status"], runner.calls)

    def test_live_futures_falls_back_to_account_total(self) -> None:
        runner = FakeClientRunner(
            "futures", account={"total": 55.5}, status={}
        )
        ctx = RunContext(runner)  # type: ignore[arg-type]

        self.assertEqual(55.5, ctx.account_equity())
        self.assertEqual(["get_status", "get_account"], runner.calls)

    def test_missing_values_return_none(self) -> None:
        cfd = RunContext(FakeClientRunner("cfd"))  # type: ignore[arg-type]
        self.assertIsNone(cfd.account_equity())

        futures = RunContext(
            FakeClientRunner("futures", status={"paper": {}})
        )  # type: ignore[arg-type]
        self.assertIsNone(futures.account_equity())

        futures_zero = RunContext(
            FakeClientRunner(
                "futures", status={"paper": {"equity_usdt": 0.0}}
            )
        )  # type: ignore[arg-type]
        self.assertEqual(0.0, futures_zero.account_equity())

    def test_broken_runner_or_transport_returns_none(self) -> None:
        self.assertIsNone(RunContext(object()).account_equity())  # type: ignore[arg-type]

        class Broken(FakeClientRunner):
            def call(self, method: str) -> dict:
                raise RuntimeError("transport down")

        ctx = RunContext(Broken("cfd"))  # type: ignore[arg-type]
        self.assertIsNone(ctx.account_equity())


if __name__ == "__main__":  # pragma: no cover
    unittest.main(verbosity=2)
