"""Data model for the trader team (leader + members).

See ``docs/trader-team.md`` for the design. This module holds the immutable
value types and the JSON loader; it deliberately contains no trading logic.
"""

from __future__ import annotations

import json
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any


class TeamConfigError(ValueError):
    """Raised when the team configuration is missing or malformed."""


@dataclass(frozen=True)
class Intent:
    """One member's request to open a position.

    Members never call the control socket themselves: they return an Intent
    and the leader runs it through the approval chain (geometry, risk, budget,
    net exposure, concurrency) before placing anything.
    """

    symbol: str
    side: str  # "buy" | "sell"
    quantity: float
    sl_price: float
    tp_price: float
    reason: str
    confidence: float = 0.0

    @property
    def is_buy(self) -> bool:
        return self.side == "buy"

    def geometry_error(self, entry_price: float | None = None) -> str | None:
        """Return a human-readable problem, or None when the intent is sane.

        CFD orders in this project are market orders with a mandatory
        exchange-native stop: buy needs tp > sl, sell needs tp < sl.

        When ``entry_price`` is supplied, the full SL/TP bracket is also
        validated against the planned entry (buy: sl < entry < tp, sell:
        tp < entry < sl). The leader passes ``bar.close`` — the same entry
        basis it uses for the risk/budget math. Callers that only have an
        intent (for example strategies self-checking their own levels before
        the leader has the bar close) keep the original two-level behaviour.
        """
        if self.side not in ("buy", "sell"):
            return f"side must be buy|sell, got {self.side!r}"
        if self.quantity <= 0.0:
            return f"quantity must be > 0, got {self.quantity}"
        if self.sl_price <= 0.0 or self.tp_price <= 0.0:
            return "sl_price and tp_price must be > 0"
        if self.is_buy and not (self.tp_price > self.sl_price):
            return (
                f"buy geometry invalid: tp ({self.tp_price}) must be above "
                f"sl ({self.sl_price})"
            )
        if (not self.is_buy) and not (self.tp_price < self.sl_price):
            return (
                f"sell geometry invalid: tp ({self.tp_price}) must be below "
                f"sl ({self.sl_price})"
            )
        if entry_price is not None:
            return self.bracket_error(entry_price)
        return None

    def bracket_error(self, entry_price: float) -> str | None:
        """Validate SL/TP around a planned entry price.

        Buy: sl_price < entry_price < tp_price.
        Sell: tp_price < entry_price < sl_price.

        Both levels must sit on the correct side of the entry and must not
        equal it: an entry at (or beyond) its own stop/target would open a
        position whose exchange-native exit triggers immediately, so the
        comparison is strict. Returns a human-readable reason or None.
        """
        if self.side not in ("buy", "sell"):
            return f"side must be buy|sell, got {self.side!r}"
        entry = float(entry_price)
        if not math.isfinite(entry) or entry <= 0.0:
            return f"entry price must be finite and > 0, got {entry_price}"
        if self.is_buy:
            if not (self.sl_price < entry):
                return (
                    f"buy bracket invalid: sl ({self.sl_price}) must be below "
                    f"entry ({entry})"
                )
            if not (entry < self.tp_price):
                return (
                    f"buy bracket invalid: tp ({self.tp_price}) must be above "
                    f"entry ({entry})"
                )
        else:
            if not (self.tp_price < entry):
                return (
                    f"sell bracket invalid: tp ({self.tp_price}) must be below "
                    f"entry ({entry})"
                )
            if not (entry < self.sl_price):
                return (
                    f"sell bracket invalid: sl ({self.sl_price}) must be above "
                    f"entry ({entry})"
                )
        return None


@dataclass
class MemberConfig:
    """One member trader's static configuration."""

    name: str
    strategy: str  # "module:Class" — same convention as the runner's --strategy
    enabled: bool = True
    weight: float = 1.0
    budget_usdt: float | None = None  # None → derive from weight/capital
    risk_per_trade_usdt: float = 12.0
    max_open_positions: int = 1
    priority: int = 100
    params: dict[str, Any] = field(default_factory=dict)
    #: Optional risk family. Members sharing a non-empty family are counted
    #: together by TeamConfig.max_positions_per_family. Empty = ungrouped.
    family: str = ""
    #: Optional per-member UTC-day realized loss cap in USDT. Once today's
    #: realized member PnL reaches -cap the leader rejects new entries for
    #: this member until the next UTC day. None disables the cap.
    max_daily_loss_usdt: float | None = None
    #: Optional consecutive-loss circuit breaker: after this many losing
    #: closed trades in a row the member is paused until a winning closed
    #: trade resets the streak. None disables the breaker.
    max_consecutive_losses: int | None = None
    #: Optional cooldown (seconds) after this member's last observed exit
    #: during which new entries are rejected. 0 disables the cooldown.
    exit_cooldown_sec: int = 0


@dataclass
class GuardConfig:
    """Leader-level dynamic stop (UeHao's 8/2/5U roster entry)."""

    enabled: bool = False
    hard_stop_usd: float = 8.0
    breakeven_trigger_usd: float = 2.0
    supertrend_buffer_usd: float = 1.0
    peak_drawdown_usd: float = 5.0


@dataclass
class TeamConfig:
    """Whole-team configuration."""

    name: str = "xau_team"
    capital_usdt: float = 2000.0
    reserve_pct: float = 0.20
    allocation_mode: str = "fixed"  # fixed | equal
    daily_loss_usdt: float = 30.0
    max_drawdown_usdt: float = 80.0
    kill_usdt: float = 150.0
    max_open_positions: int = 4
    net_exposure_mode: str = "net"  # net | hedge
    max_net_notional_per_symbol: float = 4000.0
    #: Reject new entries when the last closed bar is older than this; 0
    #: disables the gate. Covers weekend / CFD session gaps.
    max_mark_age_ms: int = 180_000
    #: Skip all member entries on a 1m move larger than this fraction.
    spike_pct: float = 0.03
    #: Persisted pause/kill/peak state; empty disables persistence.
    risk_state_file: str = ""
    #: Close team positions on graceful shutdown and, on restart, close any
    #: team positions that predate this process (an ungraceful stop). Keeps a
    #: paper position from sitting unprotected while the runtime is down.
    #: Backtest replays clear this in build_team_leader.
    flatten_on_stop: bool = False
    #: Operator-approved event blackout calendar (gt.events/1). Empty
    #: disables the gate; a missing file is treated as an empty calendar, so
    #: the mechanism can be enabled before the first FOMC window is approved.
    #: Relative paths resolve against the repository root (config/..).
    events_file: str = ""
    # CFD execution leverage. The paper venue locks notional / leverage as
    # margin, so a small account needs an explicit high value to trade one
    # 0.01 lot (~3,579 USD notional). 1.0 keeps legacy configs on full margin.
    leverage: float = 1.0
    contract_volume: dict[str, float] = field(
        default_factory=lambda: {"XAUUSD": 100.0}
    )
    #: Optional cap on concurrently open positions (plus pending entries)
    #: belonging to members with the same non-empty MemberConfig.family.
    #: None disables the cap; 0 blocks every family-tagged entry (fail-closed).
    max_positions_per_family: int | None = None
    #: Optional team-wide cap on open positions (plus pending entries) in the
    #: same direction for one symbol. None disables the cap; 0 blocks all
    #: same-direction entries (fail-closed).
    max_same_direction_positions: int | None = None
    members: list[MemberConfig] = field(default_factory=list)
    guard: GuardConfig = field(default_factory=GuardConfig)

    # ------------------------------------------------------------------
    # Derived / validated values
    # ------------------------------------------------------------------

    @property
    def deployable_capital(self) -> float:
        return self.capital_usdt * (1.0 - self.reserve_pct)

    def member_budget(self, member: MemberConfig) -> float:
        """Budget for one member under the configured allocation mode."""
        if member.budget_usdt is not None:
            return float(member.budget_usdt)
        enabled = [m for m in self.members if m.enabled]
        if not enabled:
            return 0.0
        if self.allocation_mode == "equal":
            return self.deployable_capital / len(enabled)
        weight_sum = sum(max(0.0, m.weight) for m in enabled)
        if weight_sum <= 0.0:
            return self.deployable_capital / len(enabled)
        return self.deployable_capital * max(0.0, member.weight) / weight_sum

    def enabled_members(self) -> list[MemberConfig]:
        # Stable, deterministic order: priority first, then name.
        return sorted(
            (m for m in self.members if m.enabled),
            key=lambda m: (m.priority, m.name),
        )

    def validate(self) -> None:
        if not (0.0 <= self.reserve_pct < 1.0):
            raise TeamConfigError("reserve_pct must be in [0, 1)")
        if self.capital_usdt <= 0.0:
            raise TeamConfigError("capital_usdt must be > 0")
        if self.leverage <= 0.0:
            raise TeamConfigError("leverage must be > 0")
        if self.allocation_mode not in ("fixed", "equal"):
            raise TeamConfigError(
                f"allocation_mode must be fixed|equal, got {self.allocation_mode!r}"
            )
        if self.net_exposure_mode not in ("net", "hedge"):
            raise TeamConfigError(
                "net_exposure_mode must be net|hedge, "
                f"got {self.net_exposure_mode!r}"
            )
        if self.max_mark_age_ms < 0:
            raise TeamConfigError("max_mark_age_ms must be >= 0")
        if not (0.0 <= self.spike_pct < 1.0):
            raise TeamConfigError("spike_pct must be in [0, 1)")
        if (
            self.max_positions_per_family is not None
            and self.max_positions_per_family < 0
        ):
            raise TeamConfigError(
                "max_positions_per_family must be >= 0 or null"
            )
        if (
            self.max_same_direction_positions is not None
            and self.max_same_direction_positions < 0
        ):
            raise TeamConfigError(
                "max_same_direction_positions must be >= 0 or null"
            )
        if not self.members:
            raise TeamConfigError("at least one member is required")
        names = set()
        for member in self.members:
            if member.name in names:
                raise TeamConfigError(f"duplicate member name {member.name!r}")
            names.add(member.name)
            if not member.strategy:
                raise TeamConfigError(f"member {member.name!r} has no strategy")
            if member.risk_per_trade_usdt <= 0.0:
                raise TeamConfigError(
                    f"member {member.name!r} risk_per_trade_usdt must be > 0"
                )
            if member.max_open_positions < 0:
                raise TeamConfigError(
                    f"member {member.name!r} max_open_positions must be >= 0"
                )
            if member.max_daily_loss_usdt is not None and (
                not math.isfinite(member.max_daily_loss_usdt)
                or member.max_daily_loss_usdt <= 0.0
            ):
                raise TeamConfigError(
                    f"member {member.name!r} max_daily_loss_usdt must be "
                    "> 0 or null"
                )
            if (
                member.max_consecutive_losses is not None
                and member.max_consecutive_losses < 1
            ):
                raise TeamConfigError(
                    f"member {member.name!r} max_consecutive_losses must be "
                    ">= 1 or null"
                )
            if member.exit_cooldown_sec < 0:
                raise TeamConfigError(
                    f"member {member.name!r} exit_cooldown_sec must be >= 0"
                )

    # ------------------------------------------------------------------
    # Loading
    # ------------------------------------------------------------------

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "TeamConfig":
        team = payload.get("team") or {}
        members_raw = payload.get("members") or []
        guard_raw = payload.get("guard") or {}

        config = cls(
            name=str(team.get("name", "xau_team")),
            capital_usdt=float(team.get("capital_usdt", 2000.0)),
            reserve_pct=float(team.get("reserve_pct", 0.20)),
            allocation_mode=str(team.get("allocation_mode", "fixed")),
            daily_loss_usdt=float(team.get("daily_loss_usdt", 30.0)),
            max_drawdown_usdt=float(team.get("max_drawdown_usdt", 80.0)),
            kill_usdt=float(team.get("kill_usdt", 150.0)),
            max_open_positions=int(team.get("max_open_positions", 4)),
            net_exposure_mode=str(team.get("net_exposure_mode", "net")),
            max_net_notional_per_symbol=float(
                team.get("max_net_notional_per_symbol", 4000.0)
            ),
            max_mark_age_ms=int(team.get("max_mark_age_ms", 180_000)),
            spike_pct=float(team.get("spike_pct", 0.03)),
            risk_state_file=str(team.get("risk_state_file", "")),
            flatten_on_stop=bool(team.get("flatten_on_stop", False)),
            events_file=str(team.get("events_file", "")),
            leverage=float(team.get("leverage", 1.0)),
            contract_volume=dict(
                team.get("contract_volume", {"XAUUSD": 100.0})
            ),
            max_positions_per_family=(
                None
                if team.get("max_positions_per_family") is None
                else int(team["max_positions_per_family"])
            ),
            max_same_direction_positions=(
                None
                if team.get("max_same_direction_positions") is None
                else int(team["max_same_direction_positions"])
            ),
            guard=GuardConfig(
                enabled=bool(guard_raw.get("enabled", False)),
                hard_stop_usd=float(guard_raw.get("hard_stop_usd", 8.0)),
                breakeven_trigger_usd=float(
                    guard_raw.get("breakeven_trigger_usd", 2.0)
                ),
                supertrend_buffer_usd=float(
                    guard_raw.get("supertrend_buffer_usd", 1.0)
                ),
                peak_drawdown_usd=float(
                    guard_raw.get("peak_drawdown_usd", 5.0)
                ),
            ),
        )

        for raw in members_raw:
            config.members.append(
                MemberConfig(
                    name=str(raw["name"]),
                    strategy=str(raw["strategy"]),
                    enabled=bool(raw.get("enabled", True)),
                    weight=float(raw.get("weight", 1.0)),
                    budget_usdt=(
                        None
                        if raw.get("budget_usdt") is None
                        else float(raw["budget_usdt"])
                    ),
                    risk_per_trade_usdt=float(
                        raw.get("risk_per_trade_usdt", 12.0)
                    ),
                    max_open_positions=int(raw.get("max_open_positions", 1)),
                    priority=int(raw.get("priority", 100)),
                    params=dict(raw.get("params") or {}),
                    family=str(raw.get("family", "") or ""),
                    max_daily_loss_usdt=(
                        None
                        if raw.get("max_daily_loss_usdt") is None
                        else float(raw["max_daily_loss_usdt"])
                    ),
                    max_consecutive_losses=(
                        None
                        if raw.get("max_consecutive_losses") is None
                        else int(raw["max_consecutive_losses"])
                    ),
                    exit_cooldown_sec=int(raw.get("exit_cooldown_sec", 0) or 0),
                )
            )

        config.validate()
        return config

    @classmethod
    def from_file(cls, path: str | Path) -> "TeamConfig":
        file_path = Path(path)
        if not file_path.is_file():
            raise TeamConfigError(f"team config not found: {file_path}")
        try:
            payload = json.loads(file_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            raise TeamConfigError(
                f"team config is not valid JSON: {file_path}: {exc}"
            ) from exc
        if not isinstance(payload, dict):
            raise TeamConfigError(f"team config must be a JSON object: {file_path}")
        config = cls.from_dict(payload)
        # Resolve the optional event calendar and risk-state file against the
        # repository root (config/..), so the same relative paths work from
        # the research tree and from the vendored runtime regardless of the
        # process CWD.
        root = file_path.resolve().parent.parent
        if config.events_file and not Path(config.events_file).is_absolute():
            config.events_file = str(root / config.events_file)
        if (
            config.risk_state_file
            and not Path(config.risk_state_file).is_absolute()
        ):
            config.risk_state_file = str(root / config.risk_state_file)
        return config
