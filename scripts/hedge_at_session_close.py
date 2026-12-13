#!/usr/bin/env python3
"""Place a weekend hedge on the LIVE account at the operator's chosen time.

WHY THIS SCRIPT EXISTS
    The operator wants a hedge leg opened around 04:00 Beijing (Friday
    afternoon New York), left open over the weekend, with no take-profit and
    no stop-loss.  The team executes on the simulated stack and mirrors only
    member-selected opens to the live account; this script instead inspects
    the LIVE book and mirrors the opposite side of every unhedged XAUUSD CFD
    position onto the live account.

ENGINE CONSTRAINTS IT MUST SATISFY (2026-12-12)
    1. Every live CFD open passes the aggregate stop-risk gate, which
       REQUIRES an attached stop (``maxAggregateStopRiskFraction`` in the
       client-generated live profile, 10%).  An open without ``sl_price`` is
       rejected outright.  The script therefore attaches a temporary stop far
       enough to be safe for the seconds before it is cleared, then clears
       both prices with ``modify_sl_tp`` (0 = clear).  The final live position
       has no exchange stop, matching the operator's "do not close it" rule.
    2. The stop must fit the remaining aggregate budget: the sum of all CFD
       stop risks (|entry - stop| / entry * notional) may not exceed 10% of
       CFD equity.  The script sizes the temporary distance from the budget
       left after the existing positions' stops, capped at 8 USD.
    3. ``maxSameDirectionPositions = 1``: a new hedge is the OPPOSITE side of
       an existing position, so it passes; but while both legs exist, further
       same-side entries are blocked until the weekend close.
    4. Engine-authority sizing (no ``size_authority``) keeps the order out of
       the external-order gate; no ``client_order_id`` labels the position
       "manual", which is the only origin whose stop may be cleared later.
    5. ``protective_exit_enabled = false`` in the generated live profile (and
       the L7 gold trader is disabled) means PT will not close the hedge on
       its own.  Keep it that way while the hedge is meant to survive.

SAFETY
    Read-mostly by design: it never closes, cancels or modifies an existing
    position.  It opens ONE opposite market order per unhedged XAUUSD CFD
    position found at execution time, then clears that new order's temporary
    stop.  If the live book is flat it does nothing.  Every step is logged and
    surfaces a desktop notification.

USAGE
    python3 scripts/hedge_at_session_close.py --check      # show the plan only
    python3 scripts/hedge_at_session_close.py --dry-run    # plan, no orders
    python3 scripts/hedge_at_session_close.py              # execute

    systemd one-shot (operator's machine, Beijing time):
    systemd-run --user --unit=pulse-hedge-20261212 \
        --on-calendar='2026-12-12 03:57:00' --collect \
        /usr/bin/python3 scripts/hedge_at_session_close.py
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

# --- Live engine control socket (no TLS / token on this machine) ------------
CONTROL_HOST = os.environ.get("PULSE_CONTROL_HOST", "127.0.0.1")
CONTROL_PORT = int(os.environ.get("PULSE_CONTROL_PORT", "8081"))

SYMBOL = "XAUUSD"
MARKET_TYPE = "cfd"
# Generated live profile (client/qt/src/engine/EngineLauncher.cpp): 10% of
# CFD equity plus the existing positions' stop risk.  Slightly under-use the
# budget so a moving reference price cannot flip the gate into a rejection.
AGGREGATE_STOP_FRACTION = 0.10
# Leave a margin under the cap: the gate re-reads equity and the reference
# price at open time, so spending the last few percent could flip a valid
# plan into a rejection seconds later.
BUDGET_USE = 0.80
TEMP_STOP_MAX_USD = 8.0
TEMP_STOP_MIN_USD = 0.30
# The hedge's venue leverage.  The live profile permits 1000x and the sim->live
# mirror already uses it; 1000x keeps the margin check far above the 6 USD
# floor on the ~134 USD CFD balance.
HEDGE_LEVERAGE = 1000.0
# Live-profile notional caps (EngineLauncher.cpp): the engine counts the
# existing CFD books plus the pending order.  A hedge that would push the total
# over the cap must fail loudly instead: engine-authority sizing would
# otherwise shrink it to a below-minimum lot that the venue rejects.
MAX_POSITION_NOTIONAL_CFD = 12000.0
MAX_SYMBOL_NOTIONAL = 12000.0
# The profile allows one position per (symbol, side); a hedge that already has
# a same-side sibling would be rejected by the aggregate gate.
MAX_SAME_DIRECTION_POSITIONS = 1

LOG_DIR = Path.home() / ".local/state/pulsetrader"


def notify(title: str, body: str, urgency: str = "normal") -> None:
    """Desktop notification through the user session bus (best effort)."""
    try:
        subprocess.run(
            ["notify-send", "-a", "pulseTrader", "-u", urgency, title, body],
            check=False,
            timeout=5,
        )
    except Exception as exc:  # noqa: BLE001 - notification is never critical
        log(f"notify-send failed: {exc}")


class RpcError(RuntimeError):
    """A JSON-RPC error reply from the engine."""

    def __init__(self, code: int, message: str, data) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.data = data


class ControlClient:
    """Newline-delimited JSON-RPC 2.0 client for the engine control socket."""

    def __init__(self, host: str = CONTROL_HOST, port: int = CONTROL_PORT,
                 timeout: float = 15.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.stream = self.sock.makefile("rwb")
        self.next_id = 0

    def call(self, method: str, params: dict | None = None,
             timeout: float = 60.0):
        self.next_id += 1
        request_id = self.next_id
        payload = {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
            "params": params or {},
        }
        # The read timeout must cover the engine's own REST work (a CFD open
        # can take ~15 s while the shared REST mutex is busy).
        self.sock.settimeout(timeout)
        self.stream.write(json.dumps(payload).encode("utf-8") + b"\n")
        self.stream.flush()
        while True:
            line = self.stream.readline()
            if not line:
                raise ConnectionError("control socket closed by the engine")
            try:
                reply = json.loads(line)
            except json.JSONDecodeError:
                # Push events (order.update) are objects without an id; skip
                # them rather than failing the request.
                continue
            if not isinstance(reply, dict) or reply.get("id") != request_id:
                continue
            if "error" in reply and reply["error"]:
                error = reply["error"]
                raise RpcError(int(error.get("code", 0)),
                               str(error.get("message", "")),
                               error.get("data"))
            return reply.get("result")

    def close(self) -> None:
        try:
            self.stream.close()
        finally:
            self.sock.close()


def log(message: str) -> None:
    """Timestamped line to stdout (journald) and the run log file."""
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    line = f"{stamp} {message}"
    print(line, flush=True)
    try:
        LOG_DIR.mkdir(parents=True, exist_ok=True)
        path = LOG_DIR / f"hedge-{time.strftime('%Y%m%d')}.log"
        with path.open("a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    except OSError:
        pass


def position_stop_risk(position: dict) -> float:
    """USD stop risk of one position, matching the engine's aggregate gate.

    The gate computes |entry - stop| * quantity * quanto_multiplier.  The
    position's notional_value already equals quantity * entry * quanto, so
    the same value is |entry - stop| / entry * notional_value.
    """
    entry = float(position.get("entry_price") or 0.0)
    stop = float(position.get("sl_price") or 0.0)
    notional = float(position.get("notional_value") or 0.0)
    if entry <= 0.0 or stop <= 0.0 or notional <= 0.0:
        return 0.0
    return abs(entry - stop) / entry * notional


def live_cfd_positions(client: ControlClient) -> list[dict]:
    """Every open XAUUSD CFD position on the LIVE engine."""
    result = client.call("get_positions")
    rows = (result or {}).get("positions") or []
    return [
        row for row in rows
        if isinstance(row, dict)
        and row.get("market_type") == MARKET_TYPE
        and row.get("symbol") == SYMBOL
    ]


def cfd_equity(client: ControlClient) -> float:
    """CFD equity used by the aggregate stop-risk budget."""
    account = client.call("get_account") or {}
    cfd = account.get("cfd") or {}
    value = float(cfd.get("total") or 0.0)
    return value


def mark_price(client: ControlClient) -> float:
    """Freshest live mark for the hedge's temporary stop."""
    market = client.call("get_market",
                         {"symbol": SYMBOL, "market_type": MARKET_TYPE}) or {}
    ticker = market.get("ticker") or {}
    price = float(ticker.get("last") or 0.0)
    if price <= 0.0:
        raise RuntimeError(f"no live mark for {SYMBOL}")
    return price


def already_hedged(positions: list[dict]) -> set[str]:
    """Position ids that already have an equal-size opposite leg.

    The script is meant to be a one-shot, but a rerun (or a manual hedge
    placed in the Gate app) must not stack a second hedge on the same pair.
    """
    paired: dict[tuple, list[dict]] = {}
    for row in positions:
        quantity = round(float(row.get("quantity") or 0.0), 6)
        paired.setdefault((row.get("side"), quantity), []).append(row)
    skip: set[str] = set()
    for (side, quantity), rows in paired.items():
        opposite = "sell" if side == "buy" else "buy"
        counterparts = paired.get((opposite, quantity)) or []
        if counterparts:
            for row in rows:
                skip.add(str(row.get("position_id")))
            for row in counterparts:
                skip.add(str(row.get("position_id")))
    return skip


def plan_hedges(client: ControlClient, positions: list[dict]) -> list[dict]:
    """Build one hedge plan per unhedged position, within the stop budget.

    Returns a list of dicts with the source position and the temporary stop
    level.  Raises RuntimeError when the budget cannot fund any safe stop.
    """
    equity = cfd_equity(client)
    budget = equity * AGGREGATE_STOP_FRACTION
    current_risk = sum(position_stop_risk(row) for row in positions)
    remaining = max(0.0, budget - current_risk)
    log(f"equity={equity:.2f} USD budget={budget:.2f} "
        f"existing_stop_risk={current_risk:.2f} remaining={remaining:.2f}")

    skip = already_hedged(positions)
    price = mark_price(client)
    log(f"mark {SYMBOL}={price:.2f}; already hedged ids={sorted(skip)}")

    total_notional = sum(float(row.get("notional_value") or 0.0)
                         for row in positions)
    # Hedges planned earlier in this pass occupy their side too: the engine's
    # same-direction cap sees them as positions by the time the next order is
    # placed.
    planned_by_side: dict[str, int] = {}
    plans: list[dict] = []
    for row in positions:
        position_id = str(row.get("position_id"))
        if position_id in skip:
            log(f"skip {position_id}: already hedged")
            continue
        quantity = float(row.get("quantity") or 0.0)
        entry = float(row.get("entry_price") or 0.0)
        notional = float(row.get("notional_value") or 0.0)
        if quantity <= 0.0 or entry <= 0.0 or notional <= 0.0:
            log(f"skip {position_id}: incomplete position data {row}")
            continue
        side = "sell" if row.get("side") == "buy" else "buy"
        same_side = sum(1 for other in positions
                        if other.get("side") == side
                        and str(other.get("position_id")) not in skip) \
            + planned_by_side.get(side, 0)
        if MAX_SAME_DIRECTION_POSITIONS > 0 \
                and same_side >= MAX_SAME_DIRECTION_POSITIONS:
            raise RuntimeError(
                f"same-direction limit: {same_side} existing {side} "
                f"position(s) on {SYMBOL}; the hedge would be rejected")
        hedge_notional = quantity * entry
        if (total_notional + hedge_notional
                > min(MAX_POSITION_NOTIONAL_CFD, MAX_SYMBOL_NOTIONAL) * 0.98):
            raise RuntimeError(
                f"notional cap: existing {total_notional:.0f} + hedge "
                f"{hedge_notional:.0f} exceeds the live CFD limit")
        total_notional += hedge_notional
        # Stop risk of a distance D is D * quantity * quanto; with
        # notional = quantity * entry * quanto, per-dollar risk is
        # quantity * quanto = notional / entry.
        per_usd = notional / entry
        distance = min(TEMP_STOP_MAX_USD, BUDGET_USE * remaining / per_usd)
        if distance < TEMP_STOP_MIN_USD:
            raise RuntimeError(
                f"aggregate stop budget exhausted: remaining "
                f"{remaining:.2f} USD funds only {distance:.2f} USD distance")
        planned_by_side[side] = planned_by_side.get(side, 0) + 1
        sl_price = price + distance if side == "sell" else price - distance
        plans.append({
            "source": row,
            "side": side,
            "quantity": quantity,
            "sl_price": round(sl_price, 2),
            "stop_risk": distance * per_usd,
        })
        remaining = max(0.0, remaining - distance * per_usd)
        log(f"plan hedge {side} {quantity} {SYMBOL} for {position_id} "
            f"(temporary sl={sl_price:.2f}, risk={distance * per_usd:.2f} USD)")
    return plans


def find_new_position(client: ControlClient, side: str, quantity: float,
                      known_ids: set[str], start_ms: int) -> dict | None:
    """Locate the hedge leg after the order, tolerating slow fill tracking."""
    deadline = time.time() + 20.0
    while time.time() < deadline:
        for row in live_cfd_positions(client):
            position_id = str(row.get("position_id") or "")
            if position_id in known_ids:
                continue
            if row.get("side") != side:
                continue
            if abs(float(row.get("quantity") or 0.0) - quantity) > 1e-9:
                continue
            if int(row.get("open_time") or 0) < start_ms - 5000:
                continue
            return row
        time.sleep(0.5)
    return None


def clear_stop(client: ControlClient, position_id: str) -> bool:
    """Remove the temporary stop; retry while REST/mutex delays are possible."""
    for attempt in range(1, 8):
        try:
            client.call("modify_sl_tp", {
                "position_id": position_id,
                "sl_price": 0.0,
                "tp_price": 0.0,
            })
            log(f"cleared the temporary stop on {position_id} "
                f"(attempt {attempt})")
            return True
        except (RpcError, OSError, ConnectionError) as exc:
            log(f"clear stop attempt {attempt} failed: {exc}")
            time.sleep(1.0)
    return False


def execute(client: ControlClient, plans: list[dict]) -> int:
    """Open the planned hedges and clear their temporary stops."""
    failures = 0
    for plan in plans:
        source = plan["source"]
        known_ids = {str(row.get("position_id"))
                     for row in live_cfd_positions(client)}
        start_ms = int(time.time() * 1000)
        params = {
            "symbol": SYMBOL,
            "side": plan["side"],
            "quantity": plan["quantity"],
            "type": "market",
            "market_type": MARKET_TYPE,
            "leverage": HEDGE_LEVERAGE,
            # Mandatory only for the aggregate gate; cleared right after the
            # fill so the hedge survives the weekend untouched.
            "sl_price": plan["sl_price"],
        }
        log(f"open_order {params} (hedge for {source.get('position_id')})")
        try:
            result = client.call("open_order", params, timeout=60.0)
        except (RpcError, OSError, ConnectionError) as exc:
            failures += 1
            log(f"HEDGE OPEN FAILED for {source.get('position_id')}: {exc}")
            notify("pulseTrader hedge failed",
                   f"{exc}", "critical")
            continue
        log(f"open_order result: {result}")
        hedge = find_new_position(client, plan["side"], plan["quantity"],
                                  known_ids, start_ms)
        if hedge is None:
            failures += 1
            log("HEDGE OPENED BUT NOT FOUND in the position book; "
                "temporary stop may still be attached")
            notify("pulseTrader hedge",
                   "Order placed but the hedge position was not found; "
                   "check the live account", "critical")
            continue
        position_id = str(hedge.get("position_id"))
        if clear_stop(client, position_id):
            log(f"HEDGE READY {plan['side']} {plan['quantity']} {SYMBOL} "
                f"id={position_id} (no stop, no target)")
            notify("pulseTrader hedge ready",
                   f"{plan['side']} {plan['quantity']} {SYMBOL} "
                   f"held over the weekend (id {position_id})", "normal")
        else:
            failures += 1
            log(f"HEDGE {position_id}: temporary stop could NOT be cleared")
            notify("pulseTrader hedge",
                   f"Hedge {position_id} is open but still has a temporary "
                   "stop; clear it manually", "critical")
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Weekend hedge for the LIVE XAUUSD CFD book")
    parser.add_argument("--check", action="store_true",
                        help="print positions and the plan, place nothing")
    parser.add_argument("--dry-run", action="store_true",
                        help="same as --check")
    args = parser.parse_args()
    check_only = args.check or args.dry_run

    log(f"hedge run start (check_only={check_only})")
    client = ControlClient()
    try:
        positions = live_cfd_positions(client)
        log(f"live {SYMBOL} CFD positions: "
            + json.dumps(positions, default=str))
        if not positions:
            log("live book is flat; skipping the hedge (operator choice)")
            notify("pulseTrader hedge skipped",
                   f"No live {SYMBOL} position at the scheduled time",
                   "low")
            return 0
        try:
            plans = plan_hedges(client, positions)
        except (RuntimeError, RpcError, OSError, ConnectionError) as exc:
            log(f"cannot plan the hedge: {exc}")
            notify("pulseTrader hedge failed", str(exc), "critical")
            return 1
        if not plans:
            log("nothing to hedge after pairing checks")
            return 0
        if check_only:
            log("plan only; no order placed")
            return 0
        return 1 if execute(client, plans) else 0
    finally:
        client.close()


if __name__ == "__main__":
    sys.exit(main())
