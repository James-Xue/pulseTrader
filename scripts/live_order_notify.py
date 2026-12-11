#!/usr/bin/env python3
"""Desktop notifications for real (live) account fills.

WHY POLLING: the control socket's ``order.update`` channel does not publish the
dedicated CFD close endpoint or externally detected closes (manual app close,
exchange-side stop). ``get_trade_history`` is the engine's persisted fill
journal and covers every real fill — opens and closes alike — so polling it
every couple of seconds is both smaller and more complete than a push client.

Read-only: this daemon calls only ``get_trade_history`` on the live MCP
endpoint (127.0.0.1:8095). It never places, closes or modifies an order, and it
never talks to the simulated stack.

Usage:
    python3 scripts/live_order_notify.py            # run the poll loop
    python3 scripts/live_order_notify.py --test     # one desktop notification
    python3 scripts/live_order_notify.py --dry-run  # print the latest rows
    python3 scripts/live_order_notify.py --once     # prime and exit

The systemd user unit is deploy/pulse-live-notify.service.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

MCP_URL = os.environ.get("PULSE_NOTIFY_MCP_URL", "http://127.0.0.1:8095/mcp")
POLL_SEC = float(os.environ.get("PULSE_NOTIFY_POLL_SEC", "2.0"))
LIMIT = int(os.environ.get("PULSE_NOTIFY_LIMIT", "200"))
CLOSE_PREFIXES = ("close_", "ext_close_", "paper_exit_")


def log(message: str) -> None:
    """Timestamped diagnostics; journald captures stderr for the service."""
    print(time.strftime("%H:%M:%S"), message, file=sys.stderr, flush=True)


def mcp_call(name: str, arguments: dict, timeout: float = 5.0) -> dict:
    """One JSON-RPC tools/call against the embedded MCP server."""
    body = json.dumps({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "tools/call",
        "params": {"name": name, "arguments": arguments},
    }).encode("utf-8")
    request = urllib.request.Request(
        MCP_URL,
        data=body,
        headers={
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
        },
    )
    with urllib.request.urlopen(request, timeout=timeout) as response:
        payload = json.load(response)
    result = payload.get("result") or {}
    content = (result.get("content") or [{}])[0]
    text = str(content.get("text") or "")
    if result.get("isError"):
        raise RuntimeError(text or "MCP tool error")
    return json.loads(text) if text else {}


def fetch_rows() -> list[dict]:
    """Newest-first persisted fills from the LIVE engine."""
    data = mcp_call("get_trade_history", {"limit": LIMIT})
    rows = data.get("rows") or data.get("trades") or []
    return [row for row in rows if isinstance(row, dict)]


def is_close(row: dict) -> bool:
    """True for a close/exit fill; the engine names closes by an id prefix."""
    for key in ("client_order_id", "strategy", "order_id"):
        value = str(row.get(key) or "")
        if value.startswith(CLOSE_PREFIXES):
            return True
    return False


def notify(title: str, body: str, urgency: str = "normal") -> None:
    """Show one Ubuntu/GNOME desktop notification via DBus."""
    if shutil.which("notify-send") is None:
        log("notify-send not found; notification dropped")
        return
    try:
        subprocess.run(
            ["notify-send", "-a", "pulseTrader", "-u", urgency,
             "-t", "8000", title, body],
            check=False,
            timeout=5,
        )
    except Exception as exc:  # noqa: BLE001 - notifications are best effort
        log(f"notify-send failed: {exc}")


def format_row(row: dict) -> tuple[str, str]:
    """Title + body for one filled row."""
    symbol = str(row.get("symbol") or "?")
    side = str(row.get("side") or "").upper()
    quantity = float(row.get("quantity") or 0.0)
    price = float(row.get("price") or 0.0)
    pnl = float(row.get("pnl") or 0.0)
    fees = float(row.get("fees") or 0.0)
    strategy = str(row.get("strategy") or "")

    if is_close(row):
        body = f"{symbol} {side} {quantity:g} @ {price:.2f}\nPnL {pnl:+.2f} USDT"
        if fees:
            body += f" · fee {abs(fees):.2f}"
        if strategy and not strategy.startswith(CLOSE_PREFIXES):
            body += f"\n{strategy}"
        return "pulseTrader Live Close", body

    body = f"{symbol} {side} {quantity:g} @ {price:.2f}"
    if strategy:
        body += f"\n{strategy}"
    return "pulseTrader Live Open", body


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test", action="store_true",
                        help="send one test notification and exit")
    parser.add_argument("--dry-run", action="store_true",
                        help="print the latest rows instead of notifying")
    parser.add_argument("--once", action="store_true",
                        help="prime the seen set once and exit")
    parser.add_argument("--poll", type=float, default=POLL_SEC,
                        help=f"seconds between polls (default {POLL_SEC:g})")
    args = parser.parse_args()

    if args.test:
        notify("pulseTrader Notification Test",
               "Live fill notifications are ready.")
        return 0

    seen_filled: set[str] = set()
    primed = False
    failures = 0

    while True:
        try:
            rows = fetch_rows()
            failures = 0
        except (urllib.error.URLError, TimeoutError, OSError,
                RuntimeError, json.JSONDecodeError) as exc:
            failures += 1
            delay = min(30.0, max(args.poll, 1.0) * (2 ** min(failures, 4)))
            log(f"poll failed ({exc}); retry in {delay:.0f}s")
            if args.once:
                return 1
            time.sleep(delay)
            continue

        rows = sorted(rows, key=lambda row: int(row.get("time_ms") or 0))

        # First successful poll: remember the existing history so a restart of
        # this daemon does not replay every old fill as a notification.
        if not primed:
            for row in rows:
                order_id = str(row.get("order_id") or "")
                if not order_id:
                    continue
                if str(row.get("status") or "") == "filled":
                    seen_filled.add(order_id)
            primed = True
            log(f"primed {len(seen_filled)} filled row(s)")
            if args.dry_run:
                for row in rows[-10:]:
                    kind = "close" if is_close(row) else "open"
                    log(f"[dry] {kind} {row.get('order_id')} "
                        f"{row.get('symbol')} {row.get('side')} "
                        f"{row.get('quantity')} @ {row.get('price')} "
                        f"pnl={row.get('pnl')} status={row.get('status')}")
            if args.once or args.dry_run:
                return 0
            time.sleep(args.poll)
            continue

        for row in rows:
            order_id = str(row.get("order_id") or "")
            if not order_id or order_id in seen_filled:
                continue
            # Only terminal fills notify: a cancelled order placed nothing and
            # an open row may still fill on a later poll (same order id).
            if str(row.get("status") or "") != "filled":
                continue
            if float(row.get("quantity") or 0.0) <= 0.0:
                seen_filled.add(order_id)
                continue
            title, body = format_row(row)
            urgency = ("critical"
                       if is_close(row) and float(row.get("pnl") or 0.0) < 0
                       else "normal")
            notify(title, body, urgency)
            log(f"notified {order_id}: {title} | "
                f"{body.replace(chr(10), ' / ')}")
            seen_filled.add(order_id)

        if args.once or args.dry_run:
            return 0
        time.sleep(args.poll)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        sys.exit(0)
