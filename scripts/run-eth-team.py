#!/usr/bin/env python3
"""Run the GT gold-team rules on ETH_USDT futures against the paper engine.

The gold GT runtime is embedded in the live engine and pinned to the CFD sim
stack, so it cannot host futures members (see docs/eth-strategy-separation.md
and the GT map). This standalone runner uses the same Python member classes
through the normal JSON-RPC control socket instead:

    engine:  the ETH paper engine on 127.0.0.1:8082 (client ETH mode)
    config:  gt/config/team.eth.paper.json (eth_team, futures)
    ledger:  data/eth-team-ledger.db (separate from the gold ledger)

Paper only. A live ETH team additionally needs a maker execution model and a
separate review; this script refuses no live port by itself, so point it only
at the paper profile.

Usage:  python3 scripts/run-eth-team.py [--port 8082] [--config PATH]
"""

from __future__ import annotations

import argparse
import logging
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "gt"))
os.chdir(ROOT)

from app.pt_control import PtControlClient  # noqa: E402
from app.runner import Runner, RunnerConfig  # noqa: E402
from app.team.leader import TeamLeader  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8082,
                        help="control port of the ETH paper engine (default 8082)")
    parser.add_argument("--config", default=str(ROOT / "gt/config/team.eth.paper.json"),
                        help="ETH team config path")
    parser.add_argument("--ledger", default=str(ROOT / "data/eth-team-ledger.db"),
                        help="ledger database path")
    parser.add_argument("--fee-bp", type=float, default=5.0,
                        help="per-side fee estimate in basis points (futures taker 5 bp)")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )

    leader = TeamLeader(args.config)
    if leader.market_type != "futures":
        raise SystemExit(
            f"refusing to run {args.config}: market_type={leader.market_type!r}, "
            "expected 'futures'"
        )

    config = RunnerConfig(
        host="127.0.0.1",
        port=args.port,
        token=None,
        ledger_path=args.ledger,
        fee_bp=args.fee_bp,
        request_timeout=5.0,
        tick_interval_sec=2.0,
    )

    def client_factory(cfg: RunnerConfig) -> PtControlClient:
        return PtControlClient(
            host=cfg.host,
            port=cfg.port,
            token=cfg.token,
            timeout=cfg.request_timeout,
        )

    runner = Runner(config, leader, client_factory=client_factory)
    logging.getLogger("eth_team").info(
        "starting ETH team %s on port %d (members=%d)",
        leader.name, args.port, len(leader.symbols),
    )
    runner.run()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
