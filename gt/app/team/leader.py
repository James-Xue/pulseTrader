"""TeamLeader — the orchestrator that owns capital, arbitration and risk.

The runner loads this object as its single :class:`StrategyBase`; the leader
then hosts every member. See ``docs/trader-team.md``.

Hard rules encoded here:

1. Members never place orders — they return :class:`Intent`.
2. The leader approves in a fixed order (geometry → risk → concurrency →
   budget → net exposure) so a rejection reason is always unambiguous.
3. The engine's account-level gates remain authoritative: an engine veto is
   recorded and the budget reservation is released, never retried blindly.
4. Fills and positions are reconciled from the engine snapshot, not from
   assumptions about the order response.
"""

from __future__ import annotations

import importlib
import json
import logging
import math
import os
from collections import Counter, deque
from pathlib import Path
from typing import Any

from ..events import EventCalendar
from ..indicators import SuperTrend
from ..pt_control import Kline
from ..strategies.base import StrategyBase
from .budget import RESERVATION_TTL_MS, BudgetLedger
from .guard import TeamPositionGuard
from .member import MemberContext, MemberTrader
from .model import Intent, MemberConfig, TeamConfig, TeamConfigError

log = logging.getLogger("gt.runner")

DEFAULT_CONFIG_PATH = "config/team.paper.json"

#: XAUUSD CFD: 0.01 lot minimum, 100 oz per lot.
LOT_STEP = 0.01

#: Bars kept per symbol for the guard's 1m SuperTrend — the same window the
#: engine itself retains (500 closed 1m bars).
GUARD_HISTORY_BARS = 500

#: Tolerance for the pre-trade daily-loss headroom comparison. A trade whose
#: estimated risk sits within this of the remaining budget counts as a breach
#: (fail-closed against float noise in PnL/risk arithmetic).
DAILY_HEADROOM_EPS = 1e-9

#: State-file keys that mark a risk state as carrying the per-member outcome
#: snapshot. Older state files lack them and restore with empty outcome state.
_MEMBER_STATE_KEYS = (
    "member_daily_day",
    "member_daily_realized",
    "member_consecutive_losses",
    "member_last_exit_ms",
    "member_trip_counts",
)


def load_member_class(spec: str) -> type[MemberTrader]:
    """Load ``module:Class`` (same convention as the runner's ``--strategy``)."""
    module_name, _, attr = spec.partition(":")
    module = importlib.import_module(module_name)
    target = getattr(module, attr or "MEMBER")
    if not isinstance(target, type):
        raise TeamConfigError(f"{spec} does not resolve to a class")
    return target


class TeamLeader(StrategyBase):
    """A StrategyBase that hosts independent member traders."""

    def __init__(
        self,
        config_path: str | Path | None = None,
        *,
        risk_state_path: str | Path | None = None,
    ) -> None:
        path = config_path or os.environ.get(
            "GT_TEAM_CONFIG", DEFAULT_CONFIG_PATH
        )
        self.config = TeamConfig.from_file(path)
        # The config's risk_state_file is resolved against the config's repo
        # root by TeamConfig.from_file. Embedded hosts pass an explicit
        # absolute path so the initial _load_risk_state() below restores the
        # same pause/kill state the external runner wrote. Overriding the
        # path after __init__ would be too late: the load already happened.
        state_file = (
            str(risk_state_path)
            if risk_state_path
            else self.config.risk_state_file
        )
        self._risk_state_path = Path(state_file) if state_file else None

        self._members: dict[str, MemberTrader] = {}
        self._configs: dict[str, MemberConfig] = {}
        for member_cfg in self.config.enabled_members():
            cls = load_member_class(member_cfg.strategy)
            instance = cls(member_cfg.params)
            if not isinstance(instance, MemberTrader):
                raise TeamConfigError(
                    f"{member_cfg.strategy} must subclass MemberTrader"
                )
            self._members[member_cfg.name] = instance
            self._configs[member_cfg.name] = member_cfg

        # StrategyBase contract with the runner.
        self.name = self.config.name
        self.symbols = sorted({m.symbol for m in self._members.values()})
        markets = {m.market_type for m in self._members.values()}
        if len(markets) != 1:
            raise TeamConfigError(
                f"members must share one market type, got {sorted(markets)}"
            )
        self.market_type = markets.pop()
        # Futures members (the ETH pack) size in whole contracts and have no
        # exchange-native sl/tp on the engine's open_order path; CFD members
        # (the gold team) keep the 0.01-lot grid and the mandatory stops.
        self.is_futures = self.market_type == "futures"

        # Contract multiplier for the runner's ledger math. XAUUSD CFD is 100
        # ounces per 0.01 lot -> 100 per 1.0 lot; leaving this at the
        # StrategyBase default (1.0) under-reported every round trip by 100x
        # (engine -2.40 USD, ledger -0.024 USD; 2026-11-27). Fail loudly when
        # the config has no volume for a member's symbol instead of silently
        # falling back to 1.0.
        for symbol in self.symbols:
            if float(self.config.contract_volume.get(symbol, 0.0)) <= 0.0:
                raise TeamConfigError(
                    f"contract_volume[{symbol}] must be > 0"
                )
        self.quanto_multiplier = (
            float(self.config.contract_volume[self.symbols[0]])
            if self.symbols
            else 1.0
        )

        self._budget = BudgetLedger(self.config)
        self._seq = 0
        self._paused = False
        self._pause_reason = ""
        self._member_pnl: dict[str, float] = {}
        #: Last daily PnL snapshot computed by _refresh_risk (diagnostics).
        self._daily_pnl: float | None = None
        # Per-member protection state (all opt-in via MemberConfig; defaults
        # are inert so existing configs behave exactly as before).
        #: UTC day index the per-member realized map belongs to.
        self._member_daily_day: int = -1
        self._member_daily_realized: dict[str, float] = {}
        self._member_consecutive_losses: dict[str, int] = {}
        self._member_last_exit_ms: dict[str, int] = {}
        #: Non-repaired team trips observed per member; persisted so a
        #: restart can tell whether a trip at/before the watermark (or with
        #: no close timestamp) is already reflected in the restored state.
        self._member_trip_counts: dict[str, int] = {}
        self._member_trip_counts_restored: bool = False
        #: True when the state file carried a member outcome snapshot; the
        #: first observation then skips trips at/before the persisted
        #: watermark so a restart never double-counts the same loss.
        self._member_state_restored: bool = False
        self._member_outcomes_baselined: bool = False
        #: Trip fingerprints already folded into the protection counters.
        self._applied_trip_counts: Counter[tuple[Any, ...]] = Counter()
        #: Position ids seen per member on the previous observation, used to
        #: start the exit cooldown when a position disappears from the
        #: snapshot before its ledger trip is available.
        self._member_seen_positions: dict[str, set[str]] = {}
        self._member_positions_initialized: bool = False
        self._kill_done = False
        self._pause_day: int = -1
        #: Peak cumulative team PnL for the peak-drawdown brake.
        self._peak_pnl: float = 0.0
        #: Cumulative team ledger PnL at the moment the equity baseline was
        #: seeded. Drawdown is measured relative to this offset so a restart
        #: (or first equity adoption) does not inherit the prior book's loss.
        self._ledger_offset: float = 0.0
        #: Process start timestamp (epoch ms) for carried-position detection.
        self._started_ms: int | None = None
        self._startup_positions_checked: bool = False
        #: Account-equity brake baseline (2026-12-11). The ledger's round
        #: trips miss venue exits whenever the fills poll drops them, so the
        #: brake also tracks the simulated account's equity: a venue loss is
        #: real money even when the ledger cannot attribute it.
        self._initial_equity: float | None = None
        self._daily_start_equity: float | None = None
        self._daily_equity_day: int = -1
        self._last_bar_ms: dict[tuple[str, int], bool] = {}
        #: Last close per symbol for the K-line spike gate.
        self._last_close: dict[str, float] = {}
        #: Operator-approved event calendar (P1). None = gate disabled.
        self._events = (
            EventCalendar(self.config.events_file)
            if self.config.events_file else None
        )
        # Orders submitted on this bar whose position the runner's cached
        # snapshot cannot show yet (it is polled every ~5 s). Each marker is
        # (created_ms, notional, is_buy, symbol) so both the position caps and
        # the net-exposure cap can count same-bar entries.
        self._pending_opens: dict[str, tuple[int, float, bool, str]] = {}

        # Leader-level dynamic stop (M2). Built only when the config enables
        # it, so config/team.paper.json keeps the guard dormant by default.
        # The leader owns the 1m bar history and the SuperTrend instance; the
        # guard only ever sees the derived marks/readings and returns actions.
        self._guard: TeamPositionGuard | None = None
        self._guard_supertrend: SuperTrend | None = None
        self._guard_bars: dict[str, deque[Any]] = {}
        if self.config.guard.enabled:
            self._guard_supertrend = SuperTrend(10, 3.0)
            self._guard = TeamPositionGuard(
                self.config.guard,
                self.config.contract_volume,
                supertrend=self._guard_supertrend,
            )
            self._guard_bars = {
                symbol: deque(maxlen=GUARD_HISTORY_BARS)
                for symbol in self.symbols
            }

        # Restore the persisted brake state last, after every default exists.
        self._load_risk_state()

    # ------------------------------------------------------------------
    # StrategyBase hooks
    # ------------------------------------------------------------------

    def on_start(self, ctx: Any) -> None:
        self._started_ms = self._now_ms()
        self._startup_positions_checked = False
        ctx.log(
            "team %s started: %d member(s), capital %.2f USDT, mode=%s, "
            "leverage=%.0fx",
            self.name,
            len(self._members),
            self.config.capital_usdt,
            self.config.net_exposure_mode,
            self.config.leverage,
        )
        for name, member in self._members.items():
            cfg = self._configs[name]
            ctx.log(
                "  member %-16s %s/%s budget=%.2f risk/trade=%.2f max_pos=%d "
                "priority=%d",
                name,
                member.symbol,
                member.market_type,
                self._budget.budget(name),
                cfg.risk_per_trade_usdt,
                cfg.max_open_positions,
                cfg.priority,
            )
        if self._guard is not None:
            ctx.log(
                "  guard: enabled hard_stop=%.2f breakeven=%.2f "
                "st_buffer=%.2f peak_drawdown=%.2f (USD)",
                self.config.guard.hard_stop_usd,
                self.config.guard.breakeven_trigger_usd,
                self.config.guard.supertrend_buffer_usd,
                self.config.guard.peak_drawdown_usd,
            )
        empty = MemberContext(now_ms=0, positions=[], log=ctx.log)
        for member in self._members.values():
            try:
                member.on_start(empty)
            except Exception:  # pragma: no cover - defensive
                ctx.log("member %s on_start failed", member.name, exc_info=True)

        self._warmup(ctx)

    def on_reconnect(self, ctx: Any) -> None:
        """Rebuild stream-derived state after the socket was down.

        Bars delivered while disconnected are lost, so member indicators and
        candle aggregation are stale. Recreate every member from its config
        and replay the engine buffer. The budget ledger deliberately survives:
        it tracks money, and the venue — not this process — was authoritative
        for the account while the link was down.
        """
        ctx.log(
            "team %s reconnected: rebuilding %d member state(s) from the "
            "engine buffer",
            self.name,
            len(self._members),
        )
        self._rebuild_members()
        if self.config.guard.enabled:
            self._guard_supertrend = SuperTrend(10, 3.0)
            self._guard = TeamPositionGuard(
                self.config.guard,
                self.config.contract_volume,
                supertrend=self._guard_supertrend,
            )
            self._guard_bars = {
                symbol: deque(maxlen=GUARD_HISTORY_BARS)
                for symbol in self.symbols
            }
        self._warmup(ctx)

    def _rebuild_members(self) -> None:
        """Replace every member instance with a freshly constructed one."""
        rebuilt: dict[str, MemberTrader] = {}
        for member_cfg in self.config.enabled_members():
            cls = load_member_class(member_cfg.strategy)
            instance = cls(member_cfg.params)
            if not isinstance(instance, MemberTrader):
                raise TeamConfigError(
                    f"{member_cfg.strategy} must subclass MemberTrader"
                )
            rebuilt[member_cfg.name] = instance
        self._members = rebuilt

    def _warmup(self, ctx: Any) -> None:
        """Seed every member from the engine's kline buffer.

        The engine keeps up to 1000 closed 1m bars per symbol, so a fresh
        process does not have to wait ~11 minutes (M1) or ~15 hours (M3,
        which needs 60 15m buckets = 900 1m bars) before it can evaluate.
        Warm-up only updates indicators — members must not trade the history.
        """
        for symbol in self.symbols:
            try:
                # 1000 x 1m: enough for M3's 60 x 15m warm-up. The engine
                # seeds this from its kline DB at startup; the REST poll alone
                # would cap it at 500 (2026-12-11).
                snapshot = ctx.get_market(symbol, self.market_type, klines=1000)
            except Exception as exc:
                ctx.log("warmup: get_market(%s) failed: %s", symbol, exc)
                continue

            rows = snapshot.get("klines") or []
            bars: list[Kline] = []
            for row in rows:
                try:
                    bars.append(
                        Kline.from_params(
                            {
                                **row,
                                "symbol": symbol,
                                "market_type": self.market_type,
                            }
                        )
                    )
                except (KeyError, TypeError, ValueError):
                    continue
            if not bars:
                ctx.log("warmup: %s returned no klines", symbol)
                continue

            closed = sum(1 for b in bars if b.closed)
            ctx.log(
                "warmup: %s %d bar(s), %d closed (engine buffer)",
                symbol,
                len(bars),
                closed,
            )
            # The guard's SuperTrend needs the same 1m history the members
            # get; replay it here so the first live bar can already tighten.
            self._seed_guard(symbol, bars)
            for name, member in self._members.items():
                if member.symbol != symbol:
                    continue
                try:
                    member.warmup(bars)
                except Exception:  # pragma: no cover - member isolation
                    ctx.log("member %s warmup failed", name, exc_info=True)
                    continue
                ctx.log("  %s state: %s", name, member.state())

    def on_bar(self, bar: Any, ctx: Any) -> None:
        if not getattr(bar, "closed", False):
            return
        self._check_carried_positions(ctx)

        key = (bar.symbol, int(bar.open_time))
        if self._last_bar_ms.get(key):
            return  # the runner can redeliver; act once per bar
        self._last_bar_ms[key] = True
        if len(self._last_bar_ms) > 4096:
            self._last_bar_ms.clear()
            self._last_bar_ms[key] = True

        # Feed and run the leader-level guard first: its marks and SuperTrend
        # reading must reflect this closed bar before any exit decision. A
        # close here is a position-level stop, not a new entry, so it is safe
        # to act before the members see the bar.
        self._feed_guard(bar)
        self._run_guard(ctx, int(bar.close_time))

        self._refresh_risk(ctx, int(bar.close_time))

        positions = list(ctx.positions())
        by_member = self._group_positions(positions)
        self._reconcile(positions, ctx, now_ms=int(bar.close_time))

        # A one-minute jump beyond the configured threshold is treated as bad
        # data for ENTRY purposes only: the guard already ran, positions keep
        # their exchange stops, and reconciliation above still happened.
        if self._is_spike(bar):
            ctx.log(
                "SPIKE %s close=%.2f: member entries skipped this bar",
                bar.symbol,
                float(bar.close),
            )
            return

        for name, member in self._members.items():
            if member.symbol != bar.symbol:
                continue
            member_positions = by_member.get(name, [])
            mctx = MemberContext(
                now_ms=int(bar.close_time),
                positions=member_positions,
                log=ctx.log,
                net_pnl_usdt=self._member_pnl.get(name, 0.0),
                close_position=ctx.close_position,
                modify_sl_tp=getattr(ctx, "modify_sl_tp", None),
            )
            try:
                intent = member.on_bar(bar, mctx)
            except Exception:  # pragma: no cover - member isolation
                ctx.log("member %s on_bar failed", name, exc_info=True)
                continue
            if intent is not None:
                self._approve(intent, name, bar, ctx)

    def on_timer(self, ctx: Any) -> None:
        self._check_carried_positions(ctx)
        positions = list(ctx.positions())
        self._reconcile(positions, ctx, now_ms=self._now_ms())
        # Between bars the guard still evaluates: the last mark (or the
        # engine's own position mark) is enough to catch a hard stop / peak
        # retrace without waiting for the next 1m close.
        self._run_guard(ctx, self._now_ms())
        self._refresh_risk(ctx)

    def on_position(self, position: dict[str, Any], ctx: Any) -> None:
        name = self._member_of(str(position.get("strategy_id") or ""))
        member = self._members.get(name)
        if member is None:
            return
        mctx = MemberContext(
            now_ms=self._now_ms(),
            positions=[position],
            log=ctx.log,
            net_pnl_usdt=self._member_pnl.get(name, 0.0),
            close_position=ctx.close_position,
            modify_sl_tp=getattr(ctx, "modify_sl_tp", None),
        )
        try:
            member.on_position(position, mctx)
        except Exception:  # pragma: no cover - member isolation
            ctx.log("member %s on_position failed", name, exc_info=True)

    def on_stop(self, ctx: Any) -> None:
        if self.config.flatten_on_stop:
            team_positions = [
                position
                for position in self._team_positions(ctx)
                if position.get("position_id")
            ]
            if team_positions:
                ctx.log(
                    "TEAM STOP: flattening %d team position(s) before shutdown",
                    len(team_positions),
                )
                for position in team_positions:
                    pid = str(position.get("position_id") or "")
                    try:
                        ctx.close_position(pid)
                        ctx.log(
                            "TEAM STOP: closed %s (%s)",
                            pid,
                            position.get("strategy_id", ""),
                        )
                    except Exception as exc:  # pragma: no cover - defensive
                        ctx.log("TEAM STOP close failed for %s: %s", pid, exc)
        for name, member in self._members.items():
            try:
                member.on_stop(
                    MemberContext(now_ms=self._now_ms(), positions=[], log=ctx.log)
                )
            except Exception:  # pragma: no cover - defensive
                ctx.log("member %s on_stop failed", name, exc_info=True)
        ctx.log("team %s stopped", self.name)

    def _check_carried_positions(self, ctx: Any) -> None:
        """Flatten team positions that predate this process (crash recovery).

        A graceful stop already flattens in :meth:`on_stop`; this covers a
        kill/SIGKILL that left a position on the paper venue. The check runs
        once after the first position poll and only when ``flatten_on_stop``
        is enabled, so backtest replays (which clear the flag) never treat
        positions they opened this session as carried.
        """
        if self._startup_positions_checked or not self.config.flatten_on_stop:
            self._startup_positions_checked = True
            return
        team_positions = self._team_positions(ctx)
        if not team_positions:
            return  # positions not polled yet; retry on the next hook
        self._startup_positions_checked = True
        started_ms = self._started_ms
        if started_ms is None:
            return
        carried = []
        for position in team_positions:
            try:
                opened_ms = int(position.get("open_time") or 0)
            except (TypeError, ValueError):
                opened_ms = 0
            if opened_ms > 0 and opened_ms < started_ms:
                carried.append(position)
        if not carried:
            return
        ctx.log(
            "TEAM STARTUP: %d team position(s) carried across restart",
            len(carried),
        )
        for position in carried:
            pid = str(position.get("position_id") or "")
            if not pid:
                continue
            try:
                ctx.close_position(pid)
                ctx.log(
                    "TEAM STARTUP: closed carried %s (%s)",
                    pid,
                    position.get("strategy_id", ""),
                )
            except Exception as exc:  # pragma: no cover - defensive
                ctx.log("TEAM STARTUP close failed for %s: %s", pid, exc)

    # ------------------------------------------------------------------
    # Approval chain
    # ------------------------------------------------------------------

    def _approve(self, intent: Intent, member: str, bar: Any, ctx: Any) -> None:
        cfg = self._configs[member]

        if self._paused:
            self._reject(member, ctx, f"team_paused:{self._pause_reason}")
            return

        bar_ms = int(getattr(bar, "close_time", 0) or 0)
        if self.config.max_mark_age_ms > 0 and bar_ms > 0:
            # Replay/backtest contexts expose bar time as now_ms(); the live
            # runner returns the wall clock. One clock source keeps the gate
            # meaningful in both.
            clock = getattr(ctx, "now_ms", None)
            stale_now_ms = int(clock()) if callable(clock) else self._now_ms()
            age_ms = stale_now_ms - bar_ms
            if age_ms > self.config.max_mark_age_ms:
                self._reject(member, ctx, f"stale_data:{age_ms}ms")
                return

        # Operator-approved event blackout (P1). Only NEW entries are
        # blocked; open positions and their exits are untouched. The
        # calendar is reloaded at most once a minute and is fail-open on a
        # missing/invalid file.
        # getattr: partial test construction (and older pickles) may lack the
        # attribute; a missing calendar must mean "gate disabled", never an
        # exception on the approval path.
        events = getattr(self, "_events", None)
        if events is not None:
            window = events.active(self._now_ms())
            if window is not None:
                self._reject(member, ctx, f"event_blackout:{window.name}")
                return

        # Entry-price basis: the leader prices risk, notional and the SL/TP
        # bracket from the closed bar's close (the same `price` used below).
        price = float(bar.close)
        problem = intent.geometry_error(entry_price=price)
        if problem:
            self._reject(member, ctx, f"geometry:{problem}")
            return

        if self.is_futures:
            # Futures trade in whole contracts: 1 ETH_USDT contract = 0.01
            # ETH. The member params carry the contract count (e.g. 10); a
            # fractional intent cannot be represented and is rejected rather
            # than silently rounded into a different position size.
            quantity = float(round(intent.quantity))
            if quantity < 1.0 or abs(quantity - intent.quantity) > 1e-9:
                self._reject(member, ctx, f"contracts:{intent.quantity}")
                return
        else:
            quantity = round(intent.quantity / LOT_STEP) * LOT_STEP
            if abs(quantity - intent.quantity) > 1e-12 or quantity < LOT_STEP:
                self._reject(member, ctx, f"lot_step:{intent.quantity}")
                return

        quanto = float(self.config.contract_volume.get(intent.symbol, 1.0))
        notional = quantity * quanto * price
        risk = quantity * quanto * abs(price - intent.sl_price)

        if risk > cfg.risk_per_trade_usdt + 1e-9:
            self._reject(
                member,
                ctx,
                f"risk_per_trade:{risk:.2f}>{cfg.risk_per_trade_usdt:.2f}",
            )
            return

        # Pre-trade daily-loss headroom (2026-12-24 finding): the daily brake
        # in _refresh_risk is only evaluated AFTER a loss is booked, so a new
        # trade taken while the day is already in loss could push the team
        # past daily_loss_usdt before the next refresh. Use the same
        # estimated risk as risk_per_trade and reject when taking it would
        # breach the brake: daily_pnl - risk <= -daily_loss_usdt.
        #
        # The check is unconditional (including a flat day): a single trade
        # whose estimated risk alone exceeds the whole daily loss budget must
        # not be placed. Research configs carry huge brakes, so replays are
        # unaffected.
        pnl_now_ms = bar_ms if bar_ms > 0 else self._now_ms()
        daily_pnl = self._current_daily_pnl(ctx, pnl_now_ms)
        daily_limit = float(self.config.daily_loss_usdt)
        if daily_pnl - risk <= -daily_limit + DAILY_HEADROOM_EPS:
            self._reject(
                member,
                ctx,
                f"daily_loss_headroom:daily_pnl={daily_pnl:.2f} "
                f"risk={risk:.2f} limit={daily_limit:.2f}",
            )
            return

        # Wall clock for the pending markers and their expiry; the bar's
        # close_time can be minutes old after a reconnect and would expire a
        # fresh marker immediately.
        now_ms = self._now_ms()

        # Per-member protections (daily realized cap, consecutive-loss
        # breaker, exit cooldown). _observe_member_outcomes folds any newly
        # closed trips into the protection state before the checks below.
        member_problem = self._member_protection_problem(
            member, cfg, ctx, now_ms
        )
        if member_problem:
            self._reject(member, ctx, member_problem)
            return

        positions = list(ctx.positions())
        by_member = self._group_positions(positions)
        member_open = len(by_member.get(member, [])) + self._pending_open_count(
            now_ms, member
        )
        if member_open >= cfg.max_open_positions:
            self._reject(member, ctx, "member_max_positions")
            return
        team_open = len(positions) + self._pending_open_count(now_ms)
        if team_open >= self.config.max_open_positions:
            self._reject(member, ctx, "team_max_positions")
            return
        portfolio_problem = self._portfolio_cap_problem(
            intent, cfg, positions, now_ms
        )
        if portfolio_problem:
            self._reject(member, ctx, portfolio_problem)
            return

        if not self._budget.can_reserve(member, notional):
            self._reject(
                member,
                ctx,
                f"budget_exhausted:need={notional:.2f}free={self._budget.free(member):.2f}",
            )
            return

        if self.config.net_exposure_mode == "net":
            net = self._net_notional(positions, intent.symbol) + self._pending_net(
                intent.symbol, now_ms
            )
            net_after = net + (notional if intent.is_buy else -notional)
            if abs(net_after) > self.config.max_net_notional_per_symbol + 1e-9:
                self._reject(
                    member,
                    ctx,
                    f"net_exposure:{net_after:.2f}"
                    f">{self.config.max_net_notional_per_symbol:.2f}",
                )
                return

        self._seq += 1
        client_order_id = f"{self.name}:{member}:{self._seq:06d}"
        # Persist the sequence BEFORE submitting the order (write-ahead): if
        # the process dies right after the engine accepted this id, the
        # restarted leader must not reuse it inside the engine's 600 s
        # client_order_id idempotency window. No-op without a state file, so
        # research replays keep restarting from 000001 deterministically.
        self._save_risk_state()

        order_kwargs: dict[str, Any] = {
            # CFD has no order book: every entry is a market order. The
            # engine's OrderRequest defaults to a LIMIT at price 0, which the
            # venue (and Gate) rejects. The ETH paper team runs market orders
            # too; a maker-first live model is still an open item.
            "order_type": "market",
            # Paper locks margin = notional / leverage; the team config
            # carries the operator-chosen value.
            "leverage": float(self.config.leverage),
            "client_order_id": client_order_id,
        }
        if not self.is_futures:
            # Exchange-native stops are a CFD mechanism. Futures entries rely
            # on the strategy's software exits plus the venue's protection.
            order_kwargs["sl_price"] = float(intent.sl_price)
            order_kwargs["tp_price"] = float(intent.tp_price)

        try:
            response = ctx.open_order(
                intent.symbol,
                intent.side,
                quantity,
                **order_kwargs,
            )
        except Exception as exc:  # engine veto or transport failure
            self._reject(member, ctx, f"engine_veto:{exc}")
            return

        if isinstance(response, dict) and response.get("error"):
            self._reject(member, ctx, f"engine_veto:{response['error']}")
            return

        self._budget.reserve(member, notional, client_order_id, now_ms)
        self._pending_opens[client_order_id] = (
            now_ms,
            notional,
            intent.is_buy,
            intent.symbol,
        )
        ctx.log(
            "OPEN %s %s %s qty=%.2f entry~%.2f sl=%.2f tp=%.2f "
            "notional=%.2f risk=%.2f cid=%s reason=%s",
            self.name,
            member,
            intent.side,
            quantity,
            price,
            intent.sl_price,
            intent.tp_price,
            notional,
            risk,
            client_order_id,
            intent.reason,
        )
        # Tell the member only after the order is accepted and booked; a
        # member's daily quota must not be charged for rejected intents.
        self._notify_entry_result(member, accepted=True)

    def _reject(self, member: str, ctx: Any, reason: str) -> None:
        self._budget.note_rejection(member, reason)
        ctx.log("REJECT %s %s: %s", self.name, member, reason)
        self._notify_entry_result(member, accepted=False, reason=reason)

    def _notify_entry_result(
        self, member: str, *, accepted: bool, reason: str = ""
    ) -> None:
        """Notify a member whether the leader accepted its intent.

        A member hook is advisory: it must never abort the approval path or
        hide the original rejection. Partial test construction may leave
        ``_members`` empty or hold stub members without the hook, so both
        lookups are defensive.
        """
        target = getattr(self, "_members", {}).get(member)
        if target is None:
            return
        hook_name = "on_entry_accepted" if accepted else "on_entry_rejected"
        hook = getattr(target, hook_name, None)
        if not callable(hook):
            return
        try:
            if accepted:
                hook()
            else:
                hook(reason)
        except Exception:  # pragma: no cover - member isolation
            log.exception(
                "member %s %s hook failed",
                member,
                "accepted" if accepted else "rejected",
            )

    def _pending_open_count(
        self, now_ms: int, member: str | None = None
    ) -> int:
        """Count submitted orders not yet visible in the position snapshot.

        Without this, every member signalling on the same bar sees the same
        stale snapshot and the position caps can be exceeded by N-1 orders.
        Entries expire after the budget reservation TTL so a rejected or lost
        order cannot block a slot forever.
        """
        for client_order_id, (created_ms, _notional, _is_buy, _symbol) in list(
            self._pending_opens.items()
        ):
            if now_ms - created_ms > RESERVATION_TTL_MS:
                self._pending_opens.pop(client_order_id, None)
        if member is None:
            return len(self._pending_opens)
        return sum(
            1
            for client_order_id in self._pending_opens
            if self._member_of(client_order_id) == member
        )

    def _pending_net(self, symbol: str, now_ms: int) -> float:
        """Signed notional of same-symbol orders not yet visible."""
        return sum(
            notional if is_buy else -notional
            for created_ms, notional, is_buy, pending_symbol in (
                self._pending_opens.values()
            )
            if pending_symbol == symbol
            and now_ms - created_ms <= RESERVATION_TTL_MS
        )

    # ------------------------------------------------------------------
    # Position guard (M2)
    # ------------------------------------------------------------------

    def _feed_guard(self, bar: Any) -> None:
        """Update the guard's mark and 1m SuperTrend from one closed bar.

        The leader keeps its own per-symbol history (independent of every
        member's) because the guard's trail must be computable even when a
        member of that symbol is disabled or has diverged.
        """
        if self._guard is None or self._guard_supertrend is None:
            return
        symbol = str(bar.symbol)
        history = self._guard_bars.get(symbol)
        if history is None:
            history = deque(maxlen=GUARD_HISTORY_BARS)
            self._guard_bars[symbol] = history
        history.append(bar)
        reading = self._guard_supertrend.update(history)
        if reading is not None:
            self._guard.update_supertrend(
                symbol, reading.bullish, reading.value
            )
        self._guard.update_mark(symbol, float(bar.close))

    def _seed_guard(self, symbol: str, bars: list[Any]) -> None:
        """Replay startup history into the guard's SuperTrend (no actions).

        Warm-up only makes the indicator ready; the guard is not evaluated
        here, so a fresh process never "acts" on the history it downloaded.
        """
        if self._guard is None or self._guard_supertrend is None:
            return
        history = self._guard_bars.get(symbol)
        if history is None:
            history = deque(maxlen=GUARD_HISTORY_BARS)
            self._guard_bars[symbol] = history
        reading = None
        for bar in bars:
            if getattr(bar, "closed", False) is not True:
                continue
            history.append(bar)
            reading = self._guard_supertrend.update(history)
        if reading is not None:
            self._guard.update_supertrend(
                symbol, reading.bullish, reading.value
            )
        if history:
            self._guard.update_mark(symbol, float(history[-1].close))

    def _run_guard(self, ctx: Any, now_ms: int) -> None:
        """Evaluate the guard over team positions and execute its actions.

        Only positions attributed to this team (``<team>:<member>:<seq>``)
        are passed, so a manual or foreign position is never tightened or
        closed here. Each engine call is isolated: one failure must not stop
        the remaining actions, and the guard must not break the bar loop.
        """
        guard = self._guard
        if guard is None:
            return

        try:
            actions = guard.evaluate(self._team_positions(ctx), now_ms)
        except Exception as exc:  # noqa: BLE001 - never kill the bar loop
            ctx.log("GUARD evaluate failed: %s", exc)
            return

        for action in actions:
            try:
                if action.kind == "close":
                    ctx.close_position(action.position_id)
                elif action.kind == "modify" and action.sl_price is not None:
                    ctx.modify_sl_tp(
                        action.position_id, sl_price=action.sl_price
                    )
                else:
                    continue
            except Exception as exc:  # noqa: BLE001 - retry on the next tick
                # Re-arm the guard: a failed stop move must be retried, not
                # silently suppressed until the position disappears.
                guard.note_action_failed(action.position_id)
                ctx.log(
                    "GUARD %s failed for %s: %s",
                    action.reason,
                    action.position_id,
                    exc,
                )
                continue
            ctx.log(
                "GUARD %s %s sl=%s reason=%s",
                action.kind,
                action.position_id,
                action.sl_price,
                action.reason,
            )

    def _team_positions(self, ctx: Any) -> list[dict[str, Any]]:
        """Current positions whose attribution belongs to this team."""
        prefix = f"{self.name}:"
        return [
            position
            for position in ctx.positions()
            if str(position.get("strategy_id") or "").startswith(prefix)
        ]

    # ------------------------------------------------------------------
    # State helpers
    # ------------------------------------------------------------------

    def _member_of(self, strategy_id: str) -> str:
        parts = strategy_id.split(":")
        if len(parts) >= 2 and parts[0] == self.name:
            return parts[1]
        return ""

    def _position_key(self, position: dict[str, Any]) -> str:
        """Ledger key (``<team>:<member>``) for one position snapshot row."""
        strategy_id = str(position.get("strategy_id") or "")
        parts = strategy_id.split(":")
        if len(parts) >= 3 and parts[0] == self.name and parts[1]:
            return f"{parts[0]}:{parts[1]}"
        return parts[0] if parts else self.name

    def _is_spike(self, bar: Any) -> bool:
        """True when this bar's move exceeds ``spike_pct`` vs the last close.

        Always stores the close, so the comparison survives a skipped bar.
        """
        symbol = str(getattr(bar, "symbol", ""))
        close = float(getattr(bar, "close", 0.0) or 0.0)
        previous = self._last_close.get(symbol)
        self._last_close[symbol] = close
        if previous is None or previous <= 0.0:
            return False
        return abs(close / previous - 1.0) > self.config.spike_pct

    def _group_positions(
        self, positions: list[dict[str, Any]]
    ) -> dict[str, list[dict[str, Any]]]:
        grouped: dict[str, list[dict[str, Any]]] = {}
        for position in positions:
            member = self._member_of(str(position.get("strategy_id") or ""))
            if member:
                grouped.setdefault(member, []).append(position)
        return grouped

    # ------------------------------------------------------------------
    # Per-member protections and portfolio caps
    # ------------------------------------------------------------------

    def _ensure_member_state_attrs(self) -> None:
        """Initialise optional protection state on partial test objects.

        Existing unit tests build TeamLeader with ``object.__new__`` and set
        only the attributes the older approval path touched. Defaults here
        keep those objects working without weakening any configured check.
        """
        if not hasattr(self, "_member_daily_day"):
            self._member_daily_day = -1
        if not hasattr(self, "_member_daily_realized"):
            self._member_daily_realized = {}
        if not hasattr(self, "_member_consecutive_losses"):
            self._member_consecutive_losses = {}
        if not hasattr(self, "_member_last_exit_ms"):
            self._member_last_exit_ms = {}
        if not hasattr(self, "_member_trip_counts"):
            self._member_trip_counts = {}
        if not hasattr(self, "_member_trip_counts_restored"):
            self._member_trip_counts_restored = False
        if not hasattr(self, "_member_state_restored"):
            self._member_state_restored = False
        if not hasattr(self, "_member_outcomes_baselined"):
            self._member_outcomes_baselined = False
        if not hasattr(self, "_applied_trip_counts"):
            self._applied_trip_counts = Counter()
        if not hasattr(self, "_member_seen_positions"):
            self._member_seen_positions = {}
        if not hasattr(self, "_member_positions_initialized"):
            self._member_positions_initialized = False

    def _member_protections_configured(self) -> bool:
        """True when any member enables a per-member protection.

        The ledger outcome scan is skipped entirely otherwise, so configs
        without these opt-in fields (all research configs, the live paper
        config until an operator opts in) pay no extra I/O or CPU.
        """
        return any(
            cfg.max_daily_loss_usdt is not None
            or cfg.max_consecutive_losses is not None
            or cfg.exit_cooldown_sec > 0
            for cfg in getattr(self, "_configs", {}).values()
        )

    def _ensure_member_day(self, now_ms: int) -> None:
        """Reset the per-member realized map when the UTC day rolls over."""
        self._ensure_member_state_attrs()
        day = int(now_ms) // 86_400_000
        if self._member_daily_day == day:
            return
        self._member_daily_day = day
        self._member_daily_realized = {}
        self._save_risk_state()

    @staticmethod
    def _trip_key(trip: Any) -> tuple[Any, ...]:
        """Stable fingerprint for one ledger round trip.

        Fake ledgers in unit tests expose only a subset of RoundTrip fields,
        so missing attributes fall back to None. Identical fingerprints are
        counted with multiplicity by the caller, which keeps two genuinely
        identical test trips as two separate outcomes.
        """
        try:
            net = round(float(getattr(trip, "net_pnl", 0.0) or 0.0), 8)
        except (TypeError, ValueError):
            net = 0.0
        return (
            str(getattr(trip, "strategy_id", "")),
            getattr(trip, "opened_at_ns", None),
            getattr(trip, "closed_at_ns", None),
            str(getattr(trip, "exit_order_id", "") or ""),
            net,
        )

    def _observe_member_outcomes(self, ctx: Any, now_ms: int) -> None:
        """Fold newly closed team trades into the per-member state.

        Closed outcomes come from the ledger's non-repaired round trips (the
        same view the team brakes use). Steps:
        1. Skip the whole scan when no member has a protection configured.
        2. Roll the per-member UTC day so realized losses reset daily.
        3. Walk the team trips oldest-first, counting fingerprints seen in
           THIS call; occurrences already folded in a prior call (or restored
           from the state file) are skipped.
        4. When the leader was restored from a state file, the first
           observation treats trips at/before the persisted last-exit
           watermark as already accounted for, so rebuilding a leader from
           the same ledger does not double-count historical losses.
        5. Update realized PnL for today, the consecutive-loss streak (a
           strictly positive outcome resets it; breakeven leaves it
           unchanged) and the last exit timestamp.
        6. Also treat a team position disappearing from the snapshot as an
           observed exit for the cooldown (covers venue exits whose ledger
           fill poll lags or drops the trip), then persist once.
        """
        if not self._member_protections_configured():
            return
        self._ensure_member_state_attrs()
        self._ensure_member_day(now_ms)
        prefix = f"{self.name}:"
        configs = getattr(self, "_configs", {})
        day_start_ms = int(now_ms) - (int(now_ms) % 86_400_000)
        changed = self._observe_member_trips(
            ctx, now_ms, prefix, configs, day_start_ms
        )
        if self._observe_member_position_exits(ctx, now_ms):
            changed = True
        if changed:
            self._save_risk_state()

    def _observe_member_trips(
        self,
        ctx: Any,
        now_ms: int,
        prefix: str,
        configs: dict[str, MemberConfig],
        day_start_ms: int,
    ) -> bool:
        """Fold newly closed ledger trips into the per-member state.

        Reads the same non-repaired round-trip view as the team brakes.
        Returns True when at least one new outcome was applied.
        """
        try:
            trips = ctx.ledger.round_trips(include_repaired=False)
        except Exception:  # noqa: BLE001 - keep persisted state on ledger failure
            return False
        first_after_restore = (
            self._member_state_restored and not self._member_outcomes_baselined
        )
        occurrences: Counter[tuple[Any, ...]] = Counter()
        member_totals: Counter[str] = Counter()
        old_candidates: Counter[str] = Counter()
        changed = False
        for trip in trips or []:
            strategy_id = str(getattr(trip, "strategy_id", ""))
            if strategy_id != self.name and not strategy_id.startswith(prefix):
                continue
            member = self._member_of(strategy_id)
            if not member or member not in configs:
                continue
            member_totals[member] += 1
            key = self._trip_key(trip)
            occurrences[key] += 1
            occurrence = occurrences[key]
            if occurrence <= self._applied_trip_counts[key]:
                continue  # this occurrence was folded into state already
            self._applied_trip_counts[key] = occurrence
            closed_ns = getattr(trip, "closed_at_ns", None)
            closed_ms = (
                int(closed_ns) // 1_000_000 if closed_ns is not None else None
            )
            if first_after_restore:
                watermark = self._member_last_exit_ms.get(member)
                candidate_old = closed_ms is None or (
                    watermark is not None and closed_ms <= watermark
                )
                if candidate_old:
                    old_candidates[member] += 1
                    if self._member_trip_counts_restored:
                        # Skip only as many candidate-old occurrences as the
                        # restored snapshot counted; extra occurrences are
                        # new trips sharing the same timestamp.
                        if old_candidates[member] <= self._member_trip_counts.get(
                            member, 0
                        ):
                            continue
                    else:
                        # Legacy member snapshot without trip counts: keep
                        # the original watermark rule and skip all old ones.
                        continue
            net_pnl = float(getattr(trip, "net_pnl", 0.0) or 0.0)
            if closed_ms is not None and closed_ms >= day_start_ms:
                self._member_daily_realized[member] = (
                    self._member_daily_realized.get(member, 0.0) + net_pnl
                )
            if net_pnl < 0.0:
                self._member_consecutive_losses[member] = (
                    self._member_consecutive_losses.get(member, 0) + 1
                )
            elif net_pnl > 0.0:
                self._member_consecutive_losses[member] = 0
            if closed_ms is not None:
                prior = self._member_last_exit_ms.get(member)
                if prior is None or closed_ms > prior:
                    self._member_last_exit_ms[member] = closed_ms
            changed = True
        for member, total in member_totals.items():
            if self._member_trip_counts.get(member, 0) != int(total):
                self._member_trip_counts[member] = int(total)
                changed = True
        self._member_outcomes_baselined = True
        return changed

    def _observe_member_position_exits(self, ctx: Any, now_ms: int) -> bool:
        """Start the exit cooldown when a team position disappears.

        A venue SL/TP exit can vanish from the position snapshot before the
        ledger's fill poll produces its round trip (the 2026-12-11 orphan
        case). Treating the disappearance itself as an observed exit keeps
        the cooldown active; a ledger trip processed in the same pass still
        provides the exact close timestamp (the later of the two wins).
        """
        try:
            positions = list(ctx.positions())
        except Exception:  # noqa: BLE001 - snapshot failure must not break risk
            return False
        current: dict[str, set[str]] = {}
        for position in positions:
            member = self._member_of(str(position.get("strategy_id") or ""))
            position_id = str(position.get("position_id") or "")
            if member and position_id:
                current.setdefault(member, set()).add(position_id)
        if not self._member_positions_initialized:
            self._member_seen_positions = current
            self._member_positions_initialized = True
            return False
        changed = False
        for member, seen_ids in self._member_seen_positions.items():
            gone = seen_ids - current.get(member, set())
            if not gone:
                continue
            prior = self._member_last_exit_ms.get(member)
            if prior is None or int(now_ms) > prior:
                self._member_last_exit_ms[member] = int(now_ms)
                changed = True
        self._member_seen_positions = current
        return changed

    def _member_protection_problem(
        self, member: str, cfg: MemberConfig, ctx: Any, now_ms: int
    ) -> str | None:
        """Return the first per-member protection rejection, or None."""
        self._ensure_member_state_attrs()
        self._observe_member_outcomes(ctx, now_ms)
        if cfg.max_daily_loss_usdt is not None:
            realized = self._member_daily_realized.get(member, 0.0)
            if realized <= -cfg.max_daily_loss_usdt + DAILY_HEADROOM_EPS:
                return (
                    f"member_daily_loss:realized={realized:.2f} "
                    f"limit={cfg.max_daily_loss_usdt:.2f}"
                )
        if cfg.max_consecutive_losses is not None:
            streak = self._member_consecutive_losses.get(member, 0)
            if streak >= cfg.max_consecutive_losses:
                return (
                    f"member_consecutive_losses:{streak}"
                    f">={cfg.max_consecutive_losses}"
                )
        if cfg.exit_cooldown_sec > 0:
            last_exit = self._member_last_exit_ms.get(member)
            if last_exit is not None:
                cooldown_ms = int(cfg.exit_cooldown_sec) * 1000
                elapsed_ms = now_ms - last_exit
                if elapsed_ms < cooldown_ms:
                    return (
                        f"member_exit_cooldown:elapsed={elapsed_ms}ms"
                        f"<{cooldown_ms}ms"
                    )
        return None

    def _portfolio_cap_problem(
        self,
        intent: Intent,
        cfg: MemberConfig,
        positions: list[dict[str, Any]],
        now_ms: int,
    ) -> str | None:
        """Enforce family and same-direction position caps for one entry.

        Counts both visible positions and same-bar pending entries (the
        reservation markers) so two members entering on the same bar cannot
        exceed a cap before the next position snapshot arrives. The family
        cap maps positions to members through MemberConfig.family; the
        same-direction cap measures the whole snapshot for the intent's
        symbol and checks the side against the intent's direction.
        """
        # Expire stale pending markers before counting them.
        self._pending_open_count(now_ms)
        max_family = getattr(self.config, "max_positions_per_family", None)
        if max_family is not None and cfg.family:
            # Map every configured member (enabled or not) to the family so a
            # position held by a temporarily disabled member still counts.
            family_members = {
                member_cfg.name
                for member_cfg in getattr(self.config, "members", [])
                if member_cfg.family == cfg.family
            }
            family_members.update(
                name
                for name, member_cfg in getattr(self, "_configs", {}).items()
                if member_cfg.family == cfg.family
            )
            family_count = 0
            for position in positions:
                owner = self._member_of(
                    str(position.get("strategy_id") or "")
                )
                if owner in family_members:
                    family_count += 1
            for client_order_id in self._pending_opens:
                if self._member_of(client_order_id) in family_members:
                    family_count += 1
            if family_count >= max_family:
                return (
                    f"family_max_positions:{cfg.family}:"
                    f"{family_count}>={max_family}"
                )
        max_same = getattr(self.config, "max_same_direction_positions", None)
        if max_same is not None:
            # Directional concentration is measured over the whole position
            # snapshot for the symbol (team, manual and foreign rows all add
            # to the account's one-way exposure).
            same_count = 0
            for position in positions:
                if str(position.get("symbol") or "") != intent.symbol:
                    continue
                side = str(position.get("side") or "").lower()
                if side not in ("buy", "sell"):
                    continue
                if (side == "buy") == intent.is_buy:
                    same_count += 1
            for _created, _notional, is_buy, symbol in (
                self._pending_opens.values()
            ):
                if symbol == intent.symbol and is_buy == intent.is_buy:
                    same_count += 1
            if same_count >= max_same:
                return (
                    f"same_direction_max_positions:{intent.symbol}:"
                    f"{same_count}>={max_same}"
                )
        return None

    def _current_daily_pnl(self, ctx: Any, now_ms: int | None = None) -> float:
        """Today's team PnL (realized since UTC midnight + unrealized).

        Mirrors the view _refresh_risk uses for the daily brake, including
        the venue-equity override when a same-day equity baseline exists.
        Computed on demand so direct approval calls (tests, or a host that
        submits an intent before the next risk refresh) see current values.
        """
        now_ms = self._now_ms() if now_ms is None else int(now_ms)
        daily_pnl = self._collect_pnl(ctx, now_ms)
        day = now_ms // 86_400_000
        start = getattr(self, "_daily_start_equity", None)
        if start is not None and getattr(self, "_daily_equity_day", -1) == day:
            equity_getter = getattr(ctx, "account_equity", None)
            equity = None
            if callable(equity_getter):
                try:
                    equity = equity_getter()
                except Exception:  # noqa: BLE001 - the ledger view remains
                    equity = None
            if equity is not None:
                daily_pnl = min(daily_pnl, equity - start)
        return daily_pnl

    def _reconcile(
        self, positions: list[dict[str, Any]], ctx: Any, now_ms: int
    ) -> None:
        actual: dict[str, float] = {}
        live_ids: set[str] = set()
        for position in positions:
            strategy_id = str(position.get("strategy_id") or "")
            member = self._member_of(strategy_id)
            if not member:
                continue
            actual[member] = actual.get(member, 0.0) + float(
                position.get("notional_value") or 0.0
            )
            live_ids.add(strategy_id)
        self._budget.reconcile(actual, live_ids, now_ms)
        # A visible position supersedes its pending marker; anything older than
        # the reservation TTL is treated as a dead order.
        for strategy_id in live_ids:
            self._pending_opens.pop(strategy_id, None)
        self._pending_open_count(self._now_ms())

    @staticmethod
    def _net_notional(
        positions: list[dict[str, Any]], symbol: str
    ) -> float:
        net = 0.0
        for position in positions:
            if str(position.get("symbol") or "") != symbol:
                continue
            notional = float(position.get("notional_value") or 0.0)
            net += notional if position.get("side") == "buy" else -notional
        return net

    def _team_pnl_parts(
        self, ctx: Any, *, day_start_ms: int | None
    ) -> tuple[float, dict[str, float]]:
        """Sum team trips (optionally today only) plus open unrealized PnL.

        The runner keys team fills as ``xau_team:<member>``; legacy rows use
        the bare ``xau_team``. Both count toward the team total, and the
        prefixed ones are also attributed per member for the member-level
        session-loss rules.
        """
        prefix = f"{self.name}:"
        per_member: dict[str, float] = {}
        total = 0.0
        try:
            trips = ctx.ledger.round_trips(include_repaired=False)
        except Exception:  # ledger unavailable must not read as "no loss"
            # Keep the logger call minimal: lightweight test/host contexts may
            # only accept positional message arguments.
            ctx.log("team pnl: ledger unavailable")
            trips = []
        for trip in trips:
            strategy_id = str(getattr(trip, "strategy_id", ""))
            if strategy_id != self.name and not strategy_id.startswith(prefix):
                continue
            if day_start_ms is not None:
                closed_ns = getattr(trip, "closed_at_ns", None)
                if (
                    closed_ns is None
                    or int(closed_ns) // 1_000_000 < day_start_ms
                ):
                    continue
            value = float(trip.net_pnl)
            total += value
            member = self._member_of(strategy_id)
            if member:
                per_member[member] = per_member.get(member, 0.0) + value
        # A position closed by a venue exit can linger in the cached snapshot
        # for up to one poll interval. If the ledger already netted it out
        # (no open row), counting its unrealized PnL again would double-count
        # the same loss and can trip a brake.
        try:
            open_index = ctx.ledger.open_positions_index()
        except Exception:
            open_index = None
        for position in self._team_positions(ctx):
            if open_index is not None:
                key = self._position_key(position)
                symbol = str(position.get("symbol") or "")
                market_type = str(position.get("market_type") or "")
                if (key, symbol, market_type) not in open_index:
                    continue
            total += float(position.get("unrealized_pnl") or 0.0)
        return total, per_member

    def _collect_pnl(
        self, ctx: Any, now_ms: int | None = None
    ) -> float:
        """Today's team PnL (realized since UTC midnight + unrealized)."""
        now_ms = self._now_ms() if now_ms is None else int(now_ms)
        day_start_ms = now_ms - (now_ms % 86_400_000)
        total, per_member = self._team_pnl_parts(
            ctx, day_start_ms=day_start_ms
        )
        self._member_pnl = per_member
        return total

    def _collect_total_pnl(self, ctx: Any) -> float:
        """Cumulative team PnL since the ledger was created (kill input)."""
        total, _ = self._team_pnl_parts(ctx, day_start_ms=None)
        return total

    def _refresh_risk(self, ctx: Any, now_ms: int | None = None) -> None:
        now_ms = self._now_ms() if now_ms is None else int(now_ms)
        day = now_ms // 86_400_000
        # Fold newly closed trips into the per-member protection state before
        # any brake evaluation (no-op unless a member opts into protections).
        self._observe_member_outcomes(ctx, now_ms)
        daily_pnl = self._collect_pnl(ctx, now_ms)
        ledger_total = self._collect_total_pnl(ctx)
        total_pnl = ledger_total
        # Venue truth: the ledger only books round trips it could pair; a
        # venue SL/TP exit whose fill the poll missed becomes an orphan and
        # never reaches the brake (2026-12-11: ledger +18.75 vs account
        # -9.53). Track the simulated account's equity and take the worse of
        # the two views. The ledger still supplies per-member attribution.
        equity = None
        equity_getter = getattr(ctx, "account_equity", None)
        if callable(equity_getter):
            try:
                equity = equity_getter()
            except Exception:  # noqa: BLE001 - the ledger path remains
                equity = None
        if equity is not None:
            if (self._daily_equity_day != day
                    or self._daily_start_equity is None):
                self._daily_start_equity = equity
                self._daily_equity_day = day
                self._save_risk_state()
            seeded_baseline = False
            if self._initial_equity is None:
                # First equity observation: adopt the current ledger total as
                # the drawdown baseline too. Measuring the new equity view
                # against the prior book's cumulative PnL would manufacture an
                # instant drawdown on the first pass (e.g. a restart after a
                # -20 USD session with a 20 USD brake).
                self._initial_equity = equity
                self._ledger_offset = ledger_total
                self._peak_pnl = 0.0
                seeded_baseline = True
            daily_pnl = min(daily_pnl, equity - self._daily_start_equity)
            total_pnl = min(
                ledger_total - self._ledger_offset,
                equity - self._initial_equity,
            )
            if seeded_baseline:
                # Both views are zero at the baseline; start the high-water
                # mark there instead of 0.0 (which would keep a prior loss).
                self._peak_pnl = total_pnl
                self._save_risk_state()
        elif self._initial_equity is not None:
            # Equity feed unavailable this tick: keep the ledger view relative
            # to the same baseline so a transient failure cannot manufacture
            # a drawdown from the prior book.
            total_pnl = ledger_total - self._ledger_offset
        self._daily_pnl = daily_pnl
        if total_pnl > self._peak_pnl:
            self._peak_pnl = total_pnl
            self._save_risk_state()
        drawdown = self._peak_pnl - total_pnl
        # A daily-loss pause is scoped to its UTC day; the kill and the
        # peak-drawdown pause stay latched (and are persisted).
        if (
            self._paused
            and self._pause_reason.startswith("daily_loss")
            and self._pause_day != day
        ):
            self._paused = False
            self._pause_reason = ""
            self._save_risk_state()
            ctx.log("TEAM RESUMED: new UTC day")
        if daily_pnl <= -self.config.daily_loss_usdt and not self._paused:
            self._paused = True
            self._pause_day = day
            self._pause_reason = f"daily_loss:{daily_pnl:.2f}"
            self._save_risk_state()
            ctx.log(
                "TEAM PAUSED: %s (entries blocked, exits allowed)",
                self._pause_reason,
            )
        if drawdown >= self.config.max_drawdown_usdt and not self._paused:
            self._paused = True
            self._pause_reason = f"max_drawdown:{drawdown:.2f}"
            self._save_risk_state()
            ctx.log(
                "TEAM PAUSED: %s (entries blocked, exits allowed)",
                self._pause_reason,
            )
        if drawdown >= self.config.kill_usdt and not self._kill_done:
            self._kill_done = True
            self._paused = True
            self._pause_reason = f"kill:drawdown={drawdown:.2f}"
            self._save_risk_state()
            ctx.log(
                "TEAM KILL: flattening %d position(s)",
                len(ctx.positions()),
            )
            for position in list(ctx.positions()):
                if self._member_of(str(position.get("strategy_id") or "")):
                    try:
                        ctx.close_position(
                            str(position.get("position_id") or "")
                        )
                    except Exception as exc:  # pragma: no cover - defensive
                        ctx.log("TEAM KILL close failed: %s", exc)

    def _load_risk_state(self) -> None:
        """Restore pause/kill/peak after a restart (docs require it)."""
        path = self._risk_state_path
        if path is None or not path.is_file():
            return
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            if not isinstance(data, dict):
                raise ValueError("risk state must be a JSON object")
            paused = bool(data.get("paused", False))
            pause_reason = str(data.get("pause_reason", ""))
            pause_day = int(data.get("pause_day", -1))
            kill_done = bool(data.get("kill_done", False))
            peak_pnl = float(data.get("peak_pnl", 0.0))
            ledger_offset = float(data.get("ledger_offset_usdt", 0.0))
            initial = data.get("initial_equity_usdt")
            initial_equity = float(initial) if initial is not None else None
            daily = data.get("daily_start_equity_usdt")
            daily_start_equity = float(daily) if daily is not None else None
            daily_equity_day = int(data.get("daily_equity_day", -1))
            # New optional fields: old state files lack them and load with
            # defaults (sequence 0, empty per-member state) so upgrades are
            # backward compatible. Malformed optional fields must NOT discard
            # the legacy brake fields loaded above: log and use defaults for
            # the optional block, then still restore paused/kill/peak.
            order_seq = 0
            member_daily_day = -1
            member_daily_realized: dict[str, float] = {}
            member_consecutive_losses: dict[str, int] = {}
            member_last_exit_ms: dict[str, int] = {}
            member_trip_counts: dict[str, int] = {}
            member_state_present = False
            try:
                raw_seq = data.get("order_seq", 0)
                if raw_seq is None:
                    raw_seq = 0
                if isinstance(raw_seq, bool):
                    raise ValueError("order_seq must be an integer")
                order_seq = int(raw_seq)
                if order_seq < 0:
                    raise ValueError("order_seq must be >= 0")
                raw_member_day = data.get("member_daily_day", -1)
                member_daily_day = (
                    -1 if raw_member_day is None else int(raw_member_day)
                )
                raw_realized = data.get("member_daily_realized")
                raw_streaks = data.get("member_consecutive_losses")
                raw_exits = data.get("member_last_exit_ms")
                if raw_realized is None:
                    raw_realized = {}
                if raw_streaks is None:
                    raw_streaks = {}
                if raw_exits is None:
                    raw_exits = {}
                for field_name, mapping in (
                    ("member_daily_realized", raw_realized),
                    ("member_consecutive_losses", raw_streaks),
                    ("member_last_exit_ms", raw_exits),
                ):
                    if not isinstance(mapping, dict):
                        raise ValueError(
                            f"{field_name} must be a JSON object"
                        )
                    for member_name, value in mapping.items():
                        if isinstance(value, bool) or value is None:
                            raise ValueError(
                                f"{field_name}[{member_name!r}] must be numeric"
                            )
                member_daily_realized = {
                    str(name): float(value)
                    for name, value in raw_realized.items()
                }
                if not all(
                    math.isfinite(value)
                    for value in member_daily_realized.values()
                ):
                    raise ValueError(
                        "member_daily_realized values must be finite"
                    )
                member_consecutive_losses = {
                    str(name): int(value)
                    for name, value in raw_streaks.items()
                }
                if any(
                    value < 0
                    for value in member_consecutive_losses.values()
                ):
                    raise ValueError(
                        "member_consecutive_losses values must be >= 0"
                    )
                member_last_exit_ms = {
                    str(name): int(value)
                    for name, value in raw_exits.items()
                }
                raw_trip_counts = data.get("member_trip_counts")
                if raw_trip_counts is None:
                    raw_trip_counts = {}
                if not isinstance(raw_trip_counts, dict):
                    raise ValueError(
                        "member_trip_counts must be a JSON object"
                    )
                for member_name, value in raw_trip_counts.items():
                    if isinstance(value, bool) or value is None:
                        raise ValueError(
                            f"member_trip_counts[{member_name!r}] must be "
                            "numeric"
                        )
                member_trip_counts = {
                    str(name): int(value)
                    for name, value in raw_trip_counts.items()
                }
                if any(value < 0 for value in member_trip_counts.values()):
                    raise ValueError(
                        "member_trip_counts values must be >= 0"
                    )
                member_state_present = any(
                    key in data for key in _MEMBER_STATE_KEYS
                )
            except (TypeError, ValueError) as exc:
                log.warning(
                    "team risk state optional fields unreadable (%s): %s; "
                    "using defaults for order_seq/member state (brakes "
                    "restored)",
                    path,
                    exc,
                )
                order_seq = 0
                member_daily_day = -1
                member_daily_realized = {}
                member_consecutive_losses = {}
                member_last_exit_ms = {}
                member_trip_counts = {}
                member_state_present = False
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            # Operator-edited file: fail open on bad types instead of
            # aborting embedded startup, but never apply a half-restored set.
            log.warning("team risk state unreadable (%s): %s", path, exc)
            return
        self._ensure_member_state_attrs()
        self._paused = paused
        self._pause_reason = pause_reason
        self._pause_day = pause_day
        self._kill_done = kill_done
        self._peak_pnl = peak_pnl
        self._ledger_offset = ledger_offset
        self._initial_equity = initial_equity
        self._daily_start_equity = daily_start_equity
        self._daily_equity_day = daily_equity_day
        # Never move the sequence backwards if this instance already placed
        # orders before the load; a restarted process starts at the file.
        self._seq = max(int(getattr(self, "_seq", 0) or 0), order_seq)
        self._member_daily_day = member_daily_day
        self._member_daily_realized = member_daily_realized
        self._member_consecutive_losses = member_consecutive_losses
        self._member_last_exit_ms = member_last_exit_ms
        self._member_trip_counts = member_trip_counts
        self._member_trip_counts_restored = "member_trip_counts" in data
        self._member_state_restored = member_state_present
        self._member_outcomes_baselined = False
        self._applied_trip_counts = Counter()
        log.info(
            "team risk state restored: paused=%s kill=%s peak=%.2f "
            "equity_base=%s ledger_offset=%.2f order_seq=%d",
            self._paused,
            self._kill_done,
            self._peak_pnl,
            self._initial_equity,
            self._ledger_offset,
            self._seq,
        )

    def _save_risk_state(self) -> None:
        """Atomically persist the brake state (no-op when unconfigured)."""
        path = getattr(self, "_risk_state_path", None)
        if path is None:
            return
        self._ensure_member_state_attrs()
        payload = {
            "paused": self._paused,
            "pause_reason": self._pause_reason,
            "pause_day": self._pause_day,
            "kill_done": self._kill_done,
            "peak_pnl": self._peak_pnl,
            "ledger_offset_usdt": self._ledger_offset,
            "initial_equity_usdt": self._initial_equity,
            "daily_start_equity_usdt": self._daily_start_equity,
            "daily_equity_day": self._daily_equity_day,
            # Persisted so a restarted leader never reuses a client_order_id
            # inside the engine's 600 s idempotency window (research mode has
            # no state path and keeps its deterministic 0-based in-memory
            # sequence).
            "order_seq": int(getattr(self, "_seq", 0) or 0),
            "member_daily_day": int(self._member_daily_day),
            "member_daily_realized": {
                str(name): float(value)
                for name, value in sorted(
                    self._member_daily_realized.items()
                )
            },
            "member_consecutive_losses": {
                str(name): int(value)
                for name, value in sorted(
                    self._member_consecutive_losses.items()
                )
            },
            "member_last_exit_ms": {
                str(name): int(value)
                for name, value in sorted(self._member_last_exit_ms.items())
            },
            "member_trip_counts": {
                str(name): int(value)
                for name, value in sorted(self._member_trip_counts.items())
            },
        }
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            tmp.write_text(
                json.dumps(payload, indent=1) + "\n", encoding="utf-8"
            )
            tmp.replace(path)
        except OSError as exc:
            log.warning("team risk state write failed (%s): %s", path, exc)

    @staticmethod
    def _now_ms() -> int:
        import time

        return int(time.time() * 1000)


#: Runner entry point: ``--strategy app.team.leader:TEAM``
TEAM = TeamLeader
