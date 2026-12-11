"""Net accounting for strategies that trade through pulseTrader.

Why this exists: pulseTrader never nets fees into its PnL. Its realized and
unrealized figures are gross price differences, and the drawdown guard and the
trade recorder receive those gross numbers (see the PT audit of 2026-11-14).
A strategy that trusted the engine's PnL would systematically overstate its
edge by the round-trip cost -- which, at the measured 10 bp taker rate, is
larger than most per-trade signals.

This ledger is therefore the only trustworthy performance record:

* every execution report the engine exposes is stored once (idempotent by
  ``order_id``), with its fee and slippage;
* fills are folded into positions, and an offsetting fill writes a round trip
  with gross PnL, attributed fees, and **net** PnL;
* per-position MAE/MFE are tracked separately, because a win that first drew
  down 0.9R is not the same trade as one that never went against you.

Storage is SQLite (stdlib) so the record survives restarts and can be queried
after the fact.
"""

from __future__ import annotations

import sqlite3
import time
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any

_SCHEMA = """
CREATE TABLE IF NOT EXISTS fills (
    order_id        TEXT PRIMARY KEY,
    client_order_id TEXT,
    symbol          TEXT NOT NULL,
    side            TEXT NOT NULL,
    market_type     TEXT,
    requested_qty   REAL,
    filled_qty      REAL,
    avg_fill_price  REAL,
    slippage_bps    REAL,
    fees            REAL,
    submit_time_ns  INTEGER,
    fill_time_ns    INTEGER,
    final_status    TEXT,
    recorded_at     INTEGER NOT NULL,
    fees_estimated  INTEGER NOT NULL DEFAULT 0,
    -- 2026-11-27 audit P3: the venue's position id links an exit to the entry
    -- that opened it, even after the runner forgets its in-memory map. The
    -- epoch disambiguates ids that restart with the engine (pp-1 on every run).
    exchange_position_id TEXT DEFAULT '',
    epoch           INTEGER NOT NULL DEFAULT 0,
    -- A backfilled/repaired fill must not feed the live peak/kill brake.
    repaired        INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS open_positions (
    epoch           INTEGER NOT NULL DEFAULT 0,
    exchange_position_id TEXT NOT NULL,
    strategy_id     TEXT NOT NULL,
    symbol          TEXT NOT NULL,
    market_type     TEXT NOT NULL,
    side            TEXT NOT NULL,
    quantity        REAL NOT NULL,
    avg_price       REAL NOT NULL,
    entry_fees      REAL NOT NULL,
    opened_at_ns    INTEGER,
    PRIMARY KEY (epoch, exchange_position_id)
);

CREATE TABLE IF NOT EXISTS round_trips (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    strategy_id     TEXT NOT NULL,
    symbol          TEXT NOT NULL,
    market_type     TEXT NOT NULL,
    side            TEXT NOT NULL,
    quantity        REAL NOT NULL,
    entry_price     REAL NOT NULL,
    exit_price      REAL NOT NULL,
    gross_pnl       REAL NOT NULL,
    fees            REAL NOT NULL,
    net_pnl         REAL NOT NULL,
    opened_at_ns    INTEGER,
    closed_at_ns    INTEGER,
    exit_order_id   TEXT,
    -- A trip derived from repaired/backfilled history does not feed the
    -- live drawdown brake (2026-11-27 audit P3, test #23).
    repaired        INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS excursions (
    strategy_id     TEXT NOT NULL,
    symbol          TEXT NOT NULL,
    mae             REAL NOT NULL,
    mfe             REAL NOT NULL,
    updated_at      INTEGER NOT NULL,
    PRIMARY KEY (strategy_id, symbol)
);

-- Exit fills that arrived without a matching open row. Before 2026-11-16
-- these were silently booked as NEW positions, which poisoned the rolling
-- average entry price (17x understated gross PnL on the btc_pulse session).
CREATE TABLE IF NOT EXISTS orphan_exits (
    order_id        TEXT PRIMARY KEY,
    strategy_id     TEXT NOT NULL,
    symbol          TEXT NOT NULL,
    market_type     TEXT NOT NULL,
    side            TEXT NOT NULL,
    quantity        REAL NOT NULL,
    price           REAL NOT NULL,
    fill_time_ns    INTEGER,
    recorded_at     INTEGER NOT NULL,
    -- 2026-11-27 audit P3: an orphan still paid a commission; summary() must
    -- expose it as an unallocated cost instead of silently dropping it.
    fees            REAL NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_round_trips_strategy
    ON round_trips (strategy_id, closed_at_ns);

CREATE INDEX IF NOT EXISTS idx_orphan_exits_strategy
    ON orphan_exits (strategy_id, fill_time_ns);
"""


@dataclass(frozen=True)
class RoundTrip:
    """One closed position, net of every fee paid to open and close it."""

    strategy_id: str
    symbol: str
    market_type: str
    side: str
    quantity: float
    entry_price: float
    exit_price: float
    gross_pnl: float
    fees: float
    net_pnl: float
    opened_at_ns: int | None
    closed_at_ns: int | None
    exit_order_id: str | None
    repaired: bool = False


class Ledger:
    """SQLite-backed fill ledger and net-PnL calculator.

    Parameters:
        path: database file. ``":memory:"`` is accepted for tests.

    Quantities are whatever the engine reports (contracts on futures), so the
    caller must pass the contract multiplier when recording a fill; a BTC_USDT
    USDT-M contract is 0.0001 BTC.
    """

    def __init__(self, path: str | Path = "data/pt_ledger.db",
                 fee_bp_per_side: float = 0.0,
                 cfd_commission_usdt_per_lot: float = 6.0) -> None:
        """Open the ledger.

        ``fee_bp_per_side`` is applied ONLY when an execution report carries
        no fee of its own. pulseTrader reports ``fees = 0`` for futures orders
        (Gate returns none in the order object the engine reads), so a zero
        fee there is a missing measurement, not a free trade — the runner
        passes the 3.85 bp per side measured from the live account on
        2026-11-16. The library default is 0.0 (no estimate) so a caller that
        means "genuinely zero fees" is not silently charged.
        """
        self._fee_bp = max(0.0, float(fee_bp_per_side))
        #: CFD commission is charged per 100-oz lot on the BUY leg only.
        #: The engine's synthesized close report reports fees=0, so a short's
        #: closing buy leg needs this fallback.
        self._cfd_commission = max(0.0, float(cfd_commission_usdt_per_lot))
        if path != ":memory:":
            Path(path).parent.mkdir(parents=True, exist_ok=True)
        #: File path for repair backups; None for an in-memory ledger.
        self._path = None if path == ":memory:" else str(path)
        #: True while rebuild_from_fills holds one explicit transaction; the
        #: per-fill commits must not end it (2026-11-27 audit P3, test #18).
        self._defer_commit = False
        self._db = sqlite3.connect(str(path), check_same_thread=False)
        self._db.row_factory = sqlite3.Row
        self._db.executescript(_SCHEMA)
        self._migrate()
        self._commit()
        #: Stamped on every fill recorded from now on. ``begin_epoch()`` bumps
        #: it per engine session so pp-N ids that restart cannot collide.
        self._epoch = 0
        #: True while rebuild_from_fills holds one explicit transaction; the
        #: per-fill commits must not end it (2026-11-27 audit P3, test #18).
        self._defer_commit = False

    def _commit(self) -> None:
        """Commit unless a repair transaction owns the connection."""
        if not self._defer_commit:
            self._db.commit()

    def _migrate(self) -> None:
        """Additive migrations for databases created before a column existed."""
        fill_columns = {
            row[1] for row in self._db.execute("PRAGMA table_info(fills)")
        }
        if "fees_estimated" not in fill_columns:
            self._db.execute(
                "ALTER TABLE fills ADD COLUMN fees_estimated INTEGER NOT NULL DEFAULT 0"
            )
        if "exchange_position_id" not in fill_columns:
            self._db.execute(
                "ALTER TABLE fills ADD COLUMN exchange_position_id TEXT DEFAULT ''"
            )
        if "epoch" not in fill_columns:
            self._db.execute(
                "ALTER TABLE fills ADD COLUMN epoch INTEGER NOT NULL DEFAULT 0"
            )
        if "repaired" not in fill_columns:
            self._db.execute(
                "ALTER TABLE fills ADD COLUMN repaired INTEGER NOT NULL DEFAULT 0"
            )

        position_columns = {
            row[1] for row in self._db.execute("PRAGMA table_info(open_positions)")
        }
        if "exchange_position_id" not in position_columns:
            # v1 could hold one row per (strategy, symbol, market_type) and
            # closed it on ANY opposite fill — including an entry (audit
            # 2026-11-27 §4.4). v2 gives every venue position its own row.
            # Legacy rows get a synthetic id so an id-less exit can still
            # match them by strategy/symbol/market.
            self._db.execute(
                "ALTER TABLE open_positions RENAME TO open_positions_v1"
            )
            self._db.execute(
                """
                CREATE TABLE open_positions (
                    epoch           INTEGER NOT NULL DEFAULT 0,
                    exchange_position_id TEXT NOT NULL,
                    strategy_id     TEXT NOT NULL,
                    symbol          TEXT NOT NULL,
                    market_type     TEXT NOT NULL,
                    side            TEXT NOT NULL,
                    quantity        REAL NOT NULL,
                    avg_price       REAL NOT NULL,
                    entry_fees      REAL NOT NULL,
                    opened_at_ns    INTEGER,
                    PRIMARY KEY (epoch, exchange_position_id)
                )
                """
            )
            self._db.execute(
                """
                INSERT INTO open_positions (
                    epoch, exchange_position_id, strategy_id, symbol,
                    market_type, side, quantity, avg_price, entry_fees,
                    opened_at_ns
                )
                SELECT 0,
                       'legacy:' || strategy_id || ':' || symbol || ':' || market_type,
                       strategy_id, symbol, market_type, side, quantity,
                       avg_price, entry_fees, opened_at_ns
                FROM open_positions_v1
                """
            )
            self._db.execute("DROP TABLE open_positions_v1")

        orphan_columns = {
            row[1] for row in self._db.execute("PRAGMA table_info(orphan_exits)")
        }
        if "fees" not in orphan_columns:
            self._db.execute(
                "ALTER TABLE orphan_exits ADD COLUMN fees REAL NOT NULL DEFAULT 0"
            )

        trip_columns = {
            row[1] for row in self._db.execute("PRAGMA table_info(round_trips)")
        }
        if "repaired" not in trip_columns:
            self._db.execute(
                "ALTER TABLE round_trips ADD COLUMN repaired INTEGER NOT NULL DEFAULT 0"
            )

    def begin_epoch(self) -> int:
        """Start a new session epoch and return it.

        The engine restarts its venue ids at pp-1 on every run, so fills need
        an epoch to tell "pp-262 of today" from "pp-262 of yesterday". The
        value is derived from the stored fills, so it survives a ledger
        restart without a separate counter.
        """
        row = self._db.execute("SELECT COALESCE(MAX(epoch), 0) FROM fills").fetchone()
        self._epoch = int(row[0]) + 1
        return self._epoch

    @property
    def current_epoch(self) -> int:
        return self._epoch

    def close(self) -> None:
        self._db.close()

    # -- ingestion ---------------------------------------------------------

    def record_report(
        self,
        report: Mapping[str, Any],
        *,
        strategy_id: str,
        quanto_multiplier: float = 1.0,
        is_exit: bool = False,
        epoch: int | None = None,
        repaired: bool = False,
    ) -> RoundTrip | None:
        """Store one execution report and fold it into the position.

        Returns the closed :class:`RoundTrip` when this fill closed (or
        partially closed) a position, else ``None``.

        ``is_exit`` marks a fill the engine booked as a CLOSE (its
        ``client_order_id`` is ``close_<position_id>`` / ``ext_close_<ref>``).
        Such a fill may only offset an open row; when none exists it is an
        orphan and is recorded as one, never as a new position. Booking it as
        an entry was the 2026-11-16 bug: two startup ghost closes created a
        phantom long that every later entry averaged into.

        Idempotent: a report whose ``order_id`` was already stored is ignored,
        so polling ``get_orders`` can overlap safely.
        """
        order_id = str(report.get("order_id") or "")
        if not order_id:
            return None

        filled = float(report.get("filled_qty") or 0.0)
        if filled <= 0.0:
            return None

        side = str(report.get("side") or "")
        if side not in ("buy", "sell"):
            return None

        price = float(report.get("avg_fill_price") or 0.0)
        if price <= 0.0:
            return None

        # A zero fee is a missing measurement, not a free trade: the engine
        # reports 0 for every futures order. CFD is per-lot on the BUY leg:
        # the venue charges 6 USDT per 100-oz lot, but the engine's
        # synthesized close_ report hard-codes fees=0 even when the closing
        # BUY leg paid commission. A zero on the sell leg is a real zero.
        market_type = str(report.get("market_type") or "")
        fees = _as_float(report.get("fees"))
        fees_estimated = 0
        if fees <= 0.0:
            if market_type == "cfd":
                if side == "buy" and self._cfd_commission > 0.0:
                    fees = self._cfd_commission * filled
                    fees_estimated = 1
            elif market_type in ("futures", "spot") and self._fee_bp > 0.0:
                # Only the markets the bp rate was measured on. An empty or
                # unknown market_type must not be charged a made-up estimate
                # (audit 2026-11-27 §4.4: 3.85 bp hit 50/108 CFD sells).
                notional = price * filled * quanto_multiplier
                fees = notional * self._fee_bp / 10_000.0
                fees_estimated = 1

        record_epoch = self._epoch if epoch is None else int(epoch)
        venue_id = str(report.get("exchange_position_id") or "")

        cursor = self._db.execute(
            """
            INSERT OR IGNORE INTO fills (
                order_id, client_order_id, symbol, side, market_type,
                requested_qty, filled_qty, avg_fill_price, slippage_bps, fees,
                submit_time_ns, fill_time_ns, final_status, recorded_at,
                fees_estimated, exchange_position_id, epoch, repaired
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                order_id,
                report.get("client_order_id"),
                str(report.get("symbol") or ""),
                side,
                report.get("market_type"),
                _as_float(report.get("requested_qty")),
                filled,
                price,
                _as_float(report.get("slippage_bps")),
                fees,
                _as_int(report.get("submit_time")),
                _as_int(report.get("fill_time")),
                report.get("final_status"),
                int(time.time()),
                fees_estimated,
                venue_id,
                record_epoch,
                1 if repaired else 0,
            ),
        )
        if cursor.rowcount == 0:
            # Already recorded; do not double-count the position.
            return None
        self._commit()

        return self._apply_fill(
            strategy_id=strategy_id,
            symbol=str(report.get("symbol") or ""),
            market_type=str(report.get("market_type") or ""),
            side=side,
            quantity=filled,
            price=price,
            fees=fees,
            quanto_multiplier=quanto_multiplier,
            fill_time_ns=_as_int(report.get("fill_time")),
            order_id=order_id,
            is_exit=is_exit,
            exchange_position_id=venue_id,
            epoch=record_epoch,
            repaired=repaired,
        )

    def _apply_fill(
        self,
        *,
        strategy_id: str,
        symbol: str,
        market_type: str,
        side: str,
        quantity: float,
        price: float,
        fees: float,
        quanto_multiplier: float,
        fill_time_ns: int | None,
        order_id: str,
        is_exit: bool,
        exchange_position_id: str = "",
        epoch: int = 0,
        repaired: bool = False,
    ) -> RoundTrip | None:
        venue_id = exchange_position_id.strip()

        if not is_exit:
            # An ENTRY always opens its own position. It never closes an open
            # row, even in the opposite direction: the venue is 1:1 and an
            # entry that offset a peer's position was the root of the +7.58
            # cross-member PnL (audit 2026-11-27 §4.2/§4.4).
            #
            # The key is the venue id; a fill without one (live exchange close
            # or a legacy report) gets a synthetic per-order key, so two
            # entries can never share a row by accident.
            key = venue_id or f"order:{order_id}"
            self._open_position(
                epoch=epoch,
                exchange_position_id=key,
                strategy_id=strategy_id,
                symbol=symbol,
                market_type=market_type,
                side=side,
                quantity=quantity,
                price=price,
                fees=fees,
                opened_at_ns=fill_time_ns,
            )
            return None

        row = self._find_open_row(
            epoch=epoch,
            exchange_position_id=venue_id,
            strategy_id=strategy_id,
            symbol=symbol,
            market_type=market_type,
        )
        if row is None:
            # An exit with no known entry is a reconciliation gap (engine
            # restart, an app-side close, or a ghost close). Record it as an
            # orphan with its fee — never as a new position (2026-11-16 bug).
            self._record_orphan_exit(
                order_id, strategy_id, symbol, market_type, side,
                quantity, price, fill_time_ns, fees,
            )
            return None

        # The persisted row owns the attribution (audit test #20): an exit
        # that arrives after the runner forgot its in-memory map still closes
        # the right member's position.
        trip_strategy = str(row["strategy_id"])
        held_side = str(row["side"])
        held_qty = float(row["quantity"])
        entry_price = float(row["avg_price"])
        entry_fees = float(row["entry_fees"])
        opened_at = _as_int(row["opened_at_ns"])

        if held_side == side:
            # An exit in the same direction cannot offset the position; the
            # local view is wrong somewhere. Never average it in.
            self._record_orphan_exit(
                order_id, trip_strategy, symbol, market_type, side,
                quantity, price, fill_time_ns, fees,
            )
            return None

        closed_qty = min(held_qty, quantity)
        closed_entry_fees = (
            entry_fees * (closed_qty / held_qty) if held_qty > 0.0 else 0.0
        )
        closed_exit_fees = fees * (closed_qty / quantity) if quantity > 0.0 else 0.0

        direction = 1.0 if "buy" == held_side else -1.0
        gross = (price - entry_price) * closed_qty * direction * quanto_multiplier
        total_fees = closed_entry_fees + closed_exit_fees
        net = gross - total_fees

        self._db.execute(
            """
            INSERT INTO round_trips (
                strategy_id, symbol, market_type, side, quantity,
                entry_price, exit_price, gross_pnl, fees, net_pnl,
                opened_at_ns, closed_at_ns, exit_order_id, repaired
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                trip_strategy, symbol, market_type, held_side, closed_qty,
                entry_price, price, gross, total_fees, net,
                opened_at, fill_time_ns, order_id, 1 if repaired else 0,
            ),
        )

        remaining = held_qty - closed_qty
        if remaining <= 1e-12:
            self._db.execute(
                "DELETE FROM open_positions WHERE epoch = ? AND exchange_position_id = ?",
                (int(row["epoch"]), str(row["exchange_position_id"])),
            )
            self._db.execute(
                "DELETE FROM excursions WHERE strategy_id = ? AND symbol = ?",
                (trip_strategy, symbol),
            )
        else:
            self._db.execute(
                """
                UPDATE open_positions
                SET quantity = ?, entry_fees = ?
                WHERE epoch = ? AND exchange_position_id = ?
                """,
                (
                    remaining, entry_fees - closed_entry_fees,
                    int(row["epoch"]), str(row["exchange_position_id"]),
                ),
            )
        # An EXIT never opens a new position. A fill that covers more than the
        # held quantity is an over-close; the excess is recorded as an orphan
        # so the discrepancy stays visible instead of minting exposure.
        leftover = quantity - closed_qty
        if leftover > 1e-12:
            self._record_orphan_exit(
                f"{order_id}:excess", trip_strategy, symbol, market_type, side,
                leftover, price, fill_time_ns, fees - closed_exit_fees,
            )

        self._commit()

        return RoundTrip(
            strategy_id=trip_strategy,
            symbol=symbol,
            market_type=market_type,
            side=held_side,
            quantity=closed_qty,
            entry_price=entry_price,
            exit_price=price,
            gross_pnl=gross,
            fees=total_fees,
            net_pnl=net,
            opened_at_ns=opened_at,
            closed_at_ns=fill_time_ns,
            exit_order_id=order_id,
            repaired=repaired,
        )

    def _find_open_row(
        self,
        *,
        epoch: int,
        exchange_position_id: str,
        strategy_id: str,
        symbol: str,
        market_type: str,
    ) -> sqlite3.Row | None:
        """Locate the position an exit closes.

        Priority:
        1. exact (epoch, venue id) — the normal 1:1 path;
        2. the newest row with that venue id in ANY epoch — an exit that
           arrives after a restart must still find its entry (audit #20);
        3. only when the fill carries NO venue id: the oldest row for
           (strategy, symbol, market), the pre-link behaviour.

        A fill WITH a venue id never falls back to another position: an
        unknown id is an orphan, not someone else's close (member scope).
        """
        if exchange_position_id:
            row = self._db.execute(
                "SELECT * FROM open_positions "
                "WHERE epoch = ? AND exchange_position_id = ?",
                (epoch, exchange_position_id),
            ).fetchone()
            if row is not None:
                return row
            return self._db.execute(
                "SELECT * FROM open_positions WHERE exchange_position_id = ? "
                "ORDER BY epoch DESC, opened_at_ns DESC LIMIT 1",
                (exchange_position_id,),
            ).fetchone()
        return self._db.execute(
            "SELECT * FROM open_positions "
            "WHERE strategy_id = ? AND symbol = ? AND market_type = ? "
            "ORDER BY opened_at_ns ASC, epoch ASC LIMIT 1",
            (strategy_id, symbol, market_type),
        ).fetchone()

    def _open_position(
        self,
        *,
        epoch: int,
        exchange_position_id: str,
        strategy_id: str,
        symbol: str,
        market_type: str,
        side: str,
        quantity: float,
        price: float,
        fees: float,
        opened_at_ns: int | None,
    ) -> None:
        """Insert one position, one row per venue id (audit P3, 1:1)."""
        self._db.execute(
            """
            INSERT INTO open_positions (
                epoch, exchange_position_id, strategy_id, symbol, market_type,
                side, quantity, avg_price, entry_fees, opened_at_ns
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT (epoch, exchange_position_id) DO UPDATE SET
                quantity = open_positions.quantity + excluded.quantity,
                avg_price = (
                    open_positions.avg_price * open_positions.quantity
                    + excluded.avg_price * excluded.quantity
                ) / (open_positions.quantity + excluded.quantity),
                entry_fees = open_positions.entry_fees + excluded.entry_fees
            """,
            (
                epoch,
                exchange_position_id,
                strategy_id,
                symbol,
                market_type,
                side,
                quantity,
                price,
                fees,
                opened_at_ns,
            ),
        )
        self._commit()

    def _record_orphan_exit(
        self,
        order_id: str,
        strategy_id: str,
        symbol: str,
        market_type: str,
        side: str,
        quantity: float,
        price: float,
        fill_time_ns: int | None,
        fees: float = 0.0,
    ) -> None:
        """Store an exit fill that had no matching open position.

        Keeping these separate (instead of dropping them) means a
        reconciliation gap stays visible: the count, notional and the fee it
        still paid tell an operator that the local view missed something.
        """
        self._db.execute(
            """
            INSERT OR IGNORE INTO orphan_exits (
                order_id, strategy_id, symbol, market_type, side, quantity,
                price, fill_time_ns, recorded_at, fees
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                order_id, strategy_id, symbol, market_type, side, quantity,
                price, fill_time_ns, int(time.time()), fees,
            ),
        )
        self._commit()

    def open_strategy_ids(self) -> list[str]:
        """Distinct strategy keys that still have an open row."""
        rows = self._db.execute(
            "SELECT DISTINCT strategy_id FROM open_positions"
        )
        return [str(row["strategy_id"]) for row in rows]

    def open_positions_index(self) -> set[tuple[str, str, str]]:
        """(strategy_id, symbol, market_type) for every open row.

        Used by the team risk loop to skip cached positions that the ledger
        has already netted out.
        """
        rows = self._db.execute(
            "SELECT strategy_id, symbol, market_type FROM open_positions"
        )
        return {
            (
                str(row["strategy_id"]),
                str(row["symbol"]),
                str(row["market_type"]),
            )
            for row in rows
        }

    def reconcile_open_positions(
        self, strategy_id: str, active: set[tuple[str, str]]
    ) -> int:
        """Drop open rows the engine no longer reports.

        ``active`` is the set of ``(symbol, market_type)`` pairs the engine
        lists for this strategy. A row outside it is a phantom left by a
        missed close or the pre-fix orphan bug; keeping it would poison the
        next entry's average price.

        Call once, after the runner's first authoritative position poll —
        not on every poll, because a freshly filled position can lag the
        snapshot by a few seconds.
        """
        rows = self._db.execute(
            "SELECT symbol, market_type FROM open_positions WHERE strategy_id = ?",
            (strategy_id,),
        ).fetchall()
        removed = 0
        for row in rows:
            symbol = str(row["symbol"])
            market_type = str(row["market_type"])
            if (symbol, market_type) in active:
                continue
            self._db.execute(
                "DELETE FROM open_positions "
                "WHERE strategy_id = ? AND symbol = ? AND market_type = ?",
                (strategy_id, symbol, market_type),
            )
            removed += 1
        if removed:
            self._commit()
        return removed

    def rebuild_from_fills(
        self, strategy_id: str, quanto_multiplier: float = 1.0
    ) -> int:
        """Recompute positions and round trips for ONE member from the fills.

        Why member-scoped: a rebuild used to replay every close_/paper_exit_
        fill in the database, so rebuilding bouncy consumed supertrend's exits
        and manufactured a handful of spurious bouncy orphans (audit 2026-11-27
        P3, live copy: 9). A close belongs to this member only when its venue
        position id matches one of this member's entries.

        Transactional: the delete + replay happens in one transaction, and the
        database file is backed up first. A failure rolls back to the exact
        pre-rebuild state (test #18).

        Returns the number of round trips rebuilt.
        """
        self._backup_before_repair(strategy_id)

        # Strict member scoping needs at least one venue-linked fill for this
        # member. A legacy member that has none predates the position links,
        # and its closes cannot be attributed reliably — fall back to the old
        # (symbol-agnostic) shape rather than rebuilding an empty history.
        linked = self._db.execute(
            "SELECT COUNT(*) FROM fills "
            "WHERE client_order_id LIKE ? AND exchange_position_id != ''",
            (f"{strategy_id}:%",),
        ).fetchone()[0]
        if linked:
            fill_rows = self._db.execute(
                """
                SELECT order_id, client_order_id, symbol, market_type, side,
                       filled_qty, avg_fill_price, fees, fill_time_ns,
                       exchange_position_id, epoch, repaired
                FROM fills
                WHERE client_order_id LIKE ?
                   OR (
                        exchange_position_id != ''
                    AND exchange_position_id IN (
                            SELECT exchange_position_id FROM fills
                            WHERE client_order_id LIKE ?
                              AND exchange_position_id != ''
                        )
                   )
                ORDER BY COALESCE(fill_time_ns, 0), recorded_at, order_id
                """,
                (f"{strategy_id}:%", f"{strategy_id}:%"),
            ).fetchall()
        else:
            fill_rows = self._db.execute(
                """
                SELECT order_id, client_order_id, symbol, market_type, side,
                       filled_qty, avg_fill_price, fees, fill_time_ns,
                       exchange_position_id, epoch, repaired
                FROM fills
                WHERE client_order_id LIKE ?
                   OR (
                        exchange_position_id = ''
                    AND (
                           substr(client_order_id, 1, 6) = 'close_'
                        OR substr(client_order_id, 1, 10) = 'ext_close_'
                        OR substr(client_order_id, 1, 11) = 'paper_exit_'
                    )
                   )
                ORDER BY COALESCE(fill_time_ns, 0), recorded_at, order_id
                """,
                (f"{strategy_id}:%",),
            ).fetchall()

        rebuilt = 0
        self._defer_commit = True
        try:
            self._db.execute("BEGIN IMMEDIATE")
            self._db.execute(
                "DELETE FROM round_trips WHERE strategy_id = ?", (strategy_id,)
            )
            self._db.execute(
                "DELETE FROM open_positions WHERE strategy_id = ?", (strategy_id,)
            )
            self._db.execute(
                "DELETE FROM orphan_exits WHERE strategy_id = ?", (strategy_id,)
            )

            for row in fill_rows:
                client_order_id = str(row["client_order_id"] or "")
                quantity = float(row["filled_qty"])
                price = float(row["avg_fill_price"])
                fees = float(row["fees"] or 0.0)
                # Repair path: fills recorded before fee estimation existed
                # carry 0. Estimate them only on the markets the rate was
                # measured on, and persist the value so the raw record and the
                # derived round trips agree.
                if fees <= 0.0:
                    market_type = str(row["market_type"] or "")
                    if market_type == "cfd":
                        if str(row["side"]) == "buy" and self._cfd_commission > 0.0:
                            fees = self._cfd_commission * quantity
                    elif market_type in ("futures", "spot") and self._fee_bp > 0.0:
                        fees = (
                            price * quantity * quanto_multiplier
                            * self._fee_bp / 10_000.0
                        )
                    if fees > 0.0:
                        self._db.execute(
                            "UPDATE fills SET fees = ?, fees_estimated = 1 "
                            "WHERE order_id = ?",
                            (fees, str(row["order_id"])),
                        )
                closed = self._apply_fill(
                    strategy_id=strategy_id,
                    symbol=str(row["symbol"]),
                    market_type=str(row["market_type"] or ""),
                    side=str(row["side"]),
                    quantity=quantity,
                    price=price,
                    fees=fees,
                    quanto_multiplier=quanto_multiplier,
                    fill_time_ns=_as_int(row["fill_time_ns"]),
                    order_id=str(row["order_id"]),
                    # The engine can carry the ENTRY id in client_order_id
                    # while the exit id lives in order_id (paper_exit_pp-N_M).
                    # Both shapes must classify as exits, or a rebuild turns
                    # the exit into a second entry (0.02 position, no trip).
                    is_exit=(
                        str(row["order_id"]).startswith(
                            ("close_", "ext_close_", "paper_exit_")
                        )
                        or client_order_id.startswith(
                            ("close_", "ext_close_", "paper_exit_")
                        )
                    ),
                    exchange_position_id=str(row["exchange_position_id"] or ""),
                    epoch=int(row["epoch"] or 0),
                    repaired=bool(row["repaired"]),
                )
                if closed is not None:
                    rebuilt += 1
            self._db.execute("COMMIT")
        except Exception:
            self._db.execute("ROLLBACK")
            raise
        finally:
            self._defer_commit = False
        return rebuilt

    def _backup_before_repair(self, strategy_id: str) -> None:
        """Copy the database file before a destructive rebuild.

        ``:memory:`` has no file to copy; the transaction alone protects it.
        """
        path = self._path
        if path is None:
            return
        source = self._db
        target_path = Path(path).with_suffix(
            Path(path).suffix + f".bak-rebuild-{strategy_id.replace(':', '_')}-{int(time.time())}"
        )
        target = sqlite3.connect(str(target_path))
        try:
            source.backup(target)
        finally:
            target.close()

    # -- excursions --------------------------------------------------------

    def update_excursion(
        self, strategy_id: str, symbol: str, unrealized_pnl: float
    ) -> None:
        """Track the worst and best unrealized PnL seen for an open position.

        MAE (max adverse excursion) is the most negative value; MFE the most
        positive. Both are in quote currency and include no fees.
        """
        self._db.execute(
            """
            INSERT INTO excursions (strategy_id, symbol, mae, mfe, updated_at)
            VALUES (?, ?, ?, ?, ?)
            ON CONFLICT (strategy_id, symbol) DO UPDATE SET
                mae = MIN(mae, excluded.mae),
                mfe = MAX(mfe, excluded.mfe),
                updated_at = excluded.updated_at
            """,
            (
                strategy_id,
                symbol,
                min(0.0, unrealized_pnl),
                max(0.0, unrealized_pnl),
                int(time.time()),
            ),
        )
        self._commit()

    def excursion(self, strategy_id: str, symbol: str) -> tuple[float, float] | None:
        row = self._db.execute(
            "SELECT mae, mfe FROM excursions WHERE strategy_id = ? AND symbol = ?",
            (strategy_id, symbol),
        ).fetchone()
        if row is None:
            return None
        return float(row["mae"]), float(row["mfe"])

    # -- reporting ---------------------------------------------------------

    @staticmethod
    def _trip_from_row(row: sqlite3.Row) -> RoundTrip:
        """Map one round_trips row to the dataclass (single place)."""
        return RoundTrip(
            strategy_id=row["strategy_id"],
            symbol=row["symbol"],
            market_type=row["market_type"],
            side=row["side"],
            quantity=row["quantity"],
            entry_price=row["entry_price"],
            exit_price=row["exit_price"],
            gross_pnl=row["gross_pnl"],
            fees=row["fees"],
            net_pnl=row["net_pnl"],
            opened_at_ns=row["opened_at_ns"],
            closed_at_ns=row["closed_at_ns"],
            exit_order_id=row["exit_order_id"],
            repaired=bool(row["repaired"]),
        )

    def round_trips(
        self, strategy_id: str | None = None, *, include_repaired: bool = True
    ) -> list[RoundTrip]:
        """Closed trips, oldest first.

        ``include_repaired=False`` excludes trips derived from backfilled
        history — the live drawdown brake reads that view (audit P3, test #23).
        """
        sql = "SELECT * FROM round_trips"
        clauses: list[str] = []
        params: list[Any] = []
        if strategy_id is not None:
            clauses.append("strategy_id = ?")
            params.append(strategy_id)
        if not include_repaired:
            clauses.append("repaired = 0")
        if clauses:
            sql += " WHERE " + " AND ".join(clauses)
        sql += " ORDER BY id ASC"
        return [
            self._trip_from_row(row)
            for row in self._db.execute(sql, tuple(params))
        ]

    def recent_round_trips(self, limit: int = 20) -> list[RoundTrip]:
        """Newest-first closed trips, capped for 1 Hz status publication.

        The UI should not pull the whole history through JSON every second;
        the SQL LIMIT keeps this O(limit) regardless of ledger size.
        """
        capped = max(0, int(limit))
        if capped == 0:
            return []
        rows = self._db.execute(
            "SELECT * FROM round_trips ORDER BY id DESC LIMIT ?", (capped,)
        )
        return [self._trip_from_row(row) for row in rows]

    def summary_for(self, strategy_id: str) -> dict[str, float]:
        """Aggregate trips for one strategy OR its ``<id>:<member>`` members.

        SQL aggregation (not ``round_trips()``) so the runner can publish a
        state snapshot at 1 Hz without loading a long history on every tick.
        The returned keys match ``Runner._session_summary``.
        """
        row = self._db.execute(
            "SELECT COUNT(*) AS trades, "
            "COALESCE(SUM(gross_pnl), 0) AS gross, "
            "COALESCE(SUM(fees), 0) AS fees, "
            "COALESCE(SUM(net_pnl), 0) AS net, "
            "COALESCE(SUM(CASE WHEN net_pnl > 0 THEN 1 ELSE 0 END), 0) AS wins "
            "FROM round_trips WHERE strategy_id = ? OR strategy_id LIKE ?",
            (strategy_id, f"{strategy_id}:%"),
        ).fetchone()

        trades = int(row["trades"] or 0)
        gross = float(row["gross"] or 0.0)
        fees = float(row["fees"] or 0.0)
        net = float(row["net"] or 0.0)
        wins = int(row["wins"] or 0)
        return {
            "trades": float(trades),
            "gross_pnl": gross,
            "fees": fees,
            "net_pnl": net,
            "win_rate": (wins / trades) if trades else 0.0,
            "fee_ratio": (fees / abs(gross)) if gross else 0.0,
        }

    def summary(
        self, strategy_id: str | None = None, *, include_repaired: bool = True
    ) -> dict[str, float]:
        """Aggregate net performance over closed round trips.

        ``fee_ratio`` is fees as a share of |gross|: above 1.0 means the
        strategy's gross edge does not even cover its costs.

        Orphan exits are reported separately, never silently dropped
        (audit §6 P3): ``orphan_fees`` is a real cost the trips do not carry,
        so ``unallocated_fees`` mirrors it for the reconciliation bridge.
        """
        trips = self.round_trips(strategy_id, include_repaired=include_repaired)
        gross = sum(t.gross_pnl for t in trips)
        fees = sum(t.fees for t in trips)
        net = sum(t.net_pnl for t in trips)
        wins = sum(1 for t in trips if t.net_pnl > 0.0)

        orphan_sql = "SELECT COUNT(*), COALESCE(SUM(fees), 0) FROM orphan_exits"
        orphan_params: tuple[Any, ...] = ()
        if strategy_id is not None:
            orphan_sql += " WHERE strategy_id = ?"
            orphan_params = (strategy_id,)
        orphan_count, orphan_fees = self._db.execute(
            orphan_sql, orphan_params
        ).fetchone()

        return {
            "trades": float(len(trips)),
            "gross_pnl": gross,
            "fees": fees,
            "net_pnl": net,
            "win_rate": (wins / len(trips)) if trips else 0.0,
            "fee_ratio": (fees / abs(gross)) if gross else 0.0,
            "orphan_exits": float(orphan_count),
            "orphan_fees": float(orphan_fees),
            "unallocated_fees": float(orphan_fees),
        }


def _as_float(value: Any) -> float:
    try:
        return float(value)
    except (TypeError, ValueError):
        return 0.0


def _as_int(value: Any) -> int | None:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None
