"""gold.exec/1 executor for the vendored XAU strategy pack.

The pack's strategy processes write signal files (``external_signal_<id>.json``
or the legacy ``external_signal.json``) into a shared ``sim_data`` directory
and wait for an ack.  This executor consumes them and drives the pulseTrader
**simulated account** (control socket 8082 by default).

The simulated account ALWAYS follows the strategy unchanged: the signal's
side, stop and target are the simulated order, and the pack keeps seeing its
own orientation in ``external_state.json`` so its position manager keeps
working.  Two mutually exclusive operator toggles decide the optional real
mirror (control socket 8081), both default OFF:

* ``sync_real`` — mirror every simulated open/modify/close onto the real
  account in the SAME direction, with the same stop/target.
* ``reverse`` — mirror the simulated position onto the real account on the
  OPPOSITE side, with stop/target reflected around the entry (the strategy's
  stop becomes the real take-profit and vice versa).

Both place REAL orders, so they may never be on together.  A control file
that asks for both is normalized to ``reverse`` (that preserves what the old
both-on combination did to the real account) and rewritten.  Only new opens
are mirrored; flipping a switch never retro-opens or re-orients a position
that is already live.

The two globals are the default for every simulated position.  A ``members``
map in the control file overrides them per GT team member (the
``<member>`` segment of ``xau_team:<member>:<seq>``): ``"sync"`` and
``"reverse"`` choose the direction for that member only, ``"off"`` disables
its real mirror even when a global switch is on.  A member absent from the
map inherits the globals.  Per-member changes follow the same "only new
opens" rule: switching a member on never retro-opens its already-open
simulated position.

An optional ``members_enabled`` master map sits in front of both: an explicit
``false`` disables that member's real mirror no matter what the globals or
its ``members`` entry say, and a missing map or name means enabled.  A
disabled member is disarmed, so re-enabling it re-seeds the positions that
were open while it was off instead of back-filling them.  Mirrors that
already exist keep following their simulated leg to the close, exactly like
the explicit ``"off"`` mode.

The executor never imports or executes pack code; it only reads JSON signals.
"""

from __future__ import annotations

import json
import logging
import math
import os
import threading
import time
from dataclasses import dataclass, field, replace
from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path
from typing import Any

from . import mapping
from .mapping import PositionView, SignalError

log = logging.getLogger("gt.xau_pack")

REPO_ROOT = Path(__file__).resolve().parents[2]
STATE_SCHEMA = "gt.xau_pack.state/1"
EXTERNAL_STATE_SCHEMA = "pulsetrader.external_state/1"
ACK_SCHEMA = "gold.exec/1/ack"
CONTROL_SCHEMA = "gt.xau_pack.control/5"
# Older generations that share the current semantics; refresh_control()
# rewrites them to CONTROL_SCHEMA. /3 added the ``members`` map, /4 the
# ``members_enabled`` master map, and /5 the per-account ``accounts`` map
# (enabled + lot_multiplier) used by the multi-account mirror.
COMPATIBLE_CONTROL_SCHEMAS = (
    CONTROL_SCHEMA,
    "gt.xau_pack.control/4",
    "gt.xau_pack.control/3",
    "gt.xau_pack.control/2",
)
LEGACY_CONTROL_SCHEMA = "gt.xau_pack.control/1"
# Primary real account id: the [exchange] account on the main control socket.
# [[real_accounts]] entries carry their own generated ids.
PRIMARY_ACCOUNT_ID = "live"
# Gate TradFi XAUUSD order size rules (public symbol detail): min 0.01 lots,
# step 0.01 lots, max 10 lots. The mirror computes each account's real size as
# sim_lots * lot_multiplier and rounds to the 0.01 step; anything below the
# minimum is skipped (never silently upsized).
MIN_REAL_LOTS = 0.01
LOT_STEP = Decimal("0.01")
MAX_LOT_MULTIPLIER = 1000.0
# Per-member real-mirror modes. "sync" and "reverse" place real orders;
# "off" disables that member's mirror even while a global switch is on. A
# member missing from the map inherits the globals (see _member_mode).
MIRROR_MODES = ("sync", "reverse", "off")
MAX_PROCESSED_IDS = 200
MAX_ACKS = 50
# How long reconcile waits before retrying a real-account action that failed.
# The executor polls at sub-second rate; without this an unavailable 8081
# would be dialed twice per poll.
REAL_RETRY_INTERVAL_MS = 5000
# Position-id resolution is on the critical path for the mirror: the open is
# already on the venue, and the close cannot start until its id is adopted.
# Retry it fast for the first attempts instead of waiting the full action
# backoff (2026-12-11: the 5 s throttle put the live leg 10+ s behind).
REAL_RESOLVE_RETRY_MS = 250
# A transport timeout does not prove the open failed: the venue can fill the
# order seconds later (measured 2026-12-11: Gate filled 12 s after the 15 s
# client timeout). Keep the mirror pending this long before an empty real book
# is accepted as proof that the order never landed. Adopting a late fill is far
# cheaper than leaving an unmanaged real position behind; a definitive coded
# engine rejection still ignores the record immediately, while the engine's
# "outcome unknown" code (9107) gets the same grace as a client timeout.
ACCOUNT_OPEN_GRACE_MS = 180000
# Engine verdict "the order may have reached the exchange"
# (ControlOrderOutcomeUnknown, pulseTrader src/core/PulseError.hpp): its REST
# POST failed after the order may have been delivered. It travels in two
# shapes: the socket transport wraps every error in the JSON-RPC envelope
# (-32603) and puts the PulseError code in ``error.data.code``; the embedded
# transport raises the raw code as ``error.code`` with no data.
OUTCOME_UNKNOWN_CODE = 9107
# The fingerprint fallback may only adopt a position opened around the time
# the order was sent; a manual or another member's same-side/0.01-lot
# position that appears later in the grace window must not be captured.
OPEN_TIME_TOLERANCE_MS = 120000
# Leverage the real mirror is sized against. Gate TradFi's XAUUSD ladder is
# 5 / 10 / 20 / 50 / 100 / 200 / 500 / 1000 (verified 2026-12-10 against the
# public symbol list; the engine now sends this rung in the CFD order body),
# so the mirror uses the top rung. It must stay <= [risk] max_leverage.
REAL_CFD_LEVERAGE = 1000.0
# The engine marks operator-recorded manual hedges with origin="hedge" (and
# manual_hedge=true) in get_positions. The mirror must never adopt, modify or
# close one. The identity set is cached this long so the per-record sync path
# does not issue one real-book request per mirrored leg per poll.
REAL_HEDGE_TTL_MS = 5000
# Price increment the real mirror quantizes its stop/target levels to. Gate
# accepts off-tick prices on some endpoints and rejects the WHOLE position
# modify with HTTP 400 INVALID_ARGUMENT when either price_sl or price_tp is
# off-tick (observed 2026-12-18: raw ATR levels like 3702.8475 made every
# follow-up modify fail). XAUUSD CFD trades on a 0.01 USD tick; the
# ``price_tick`` key in xau_pack.json overrides the default for other symbols.
DEFAULT_PRICE_TICK = 0.01
# A transient open failure (rate limit / engine busy) is retried while the
# simulated leg stays open. Back off exponentially from REAL_RETRY_INTERVAL_MS
# so a throttled venue is not hammered every poll.
ACCOUNT_OPEN_RETRY_MAX_MS = 60000
# Engine error codes for failures that prove the venue did NOT receive the
# order, yet the same call may succeed shortly:
#   RateLimitExceeded = 2000 (Gate REST HTTP 429)
#   RateLimitHit = 3003 (engine order token bucket empty)
#   ControlBusy = 9108 (control-plane/idempotency backpressure)
# Some venue throttles arrive as a generic 400/ExchangeError carrying a Gate
# label instead of a dedicated code, so the message is checked too.
_TRANSIENT_OPEN_CODES = frozenset({2000, 3003, 9108})
_TRANSIENT_OPEN_MARKERS = (
    "repeat_request",
    "too many requests",
    "too_many_requests",
    "rate limit",
    "rate_limit",
    "ratelimit",
    "http 429",
)


def _resolve(path: str) -> Path:
    value = Path(path)
    return value if value.is_absolute() else REPO_ROOT / value


def _atomic_write(path: Path, payload: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n",
                   encoding="utf-8")
    os.replace(tmp, path)


def _load_json(path: Path, default: dict[str, Any]) -> dict[str, Any]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else default
    except (OSError, json.JSONDecodeError):
        return default


def _is_ambiguous_open_error(exc: BaseException) -> bool:
    """True when a failed real open may still have reached the venue.

    A client-side timeout or a dropped socket never returns a venue verdict.
    The engine's 9107 means its own REST POST failed after the order may have
    been delivered. Both must keep the mirror pending so a late fill is
    adopted; only a definitive engine verdict may ignore the record.
    """
    if isinstance(exc, TimeoutError):
        return True
    code = getattr(exc, "code", None)
    if not isinstance(code, int):
        # No engine verdict at all (for example PtConnectionError): the
        # request may have reached the engine, so it is not a rejection.
        return True
    if OUTCOME_UNKNOWN_CODE == code:
        return True
    data = getattr(exc, "data", None)
    data_code = data.get("code") if isinstance(data, dict) else None
    return isinstance(data_code, int) and OUTCOME_UNKNOWN_CODE == data_code


def _error_codes(exc: BaseException) -> set[int]:
    """Every engine error code carried by one control-transport failure.

    The socket transport wraps a logical error in JSON-RPC -32603 and keeps
    the engine code in ``error.data.code``; the embedded bridge raises the raw
    code as ``error.code``. Both shapes are collected so the classification
    below is transport-agnostic (same handling as ``_is_ambiguous_open_error``).
    """
    codes: set[int] = set()
    code = getattr(exc, "code", None)
    if isinstance(code, int):
        codes.add(code)
    data = getattr(exc, "data", None)
    if isinstance(data, dict):
        data_code = data.get("code")
        if isinstance(data_code, int):
            codes.add(data_code)
    return codes


def _is_transient_open_error(exc: BaseException) -> bool:
    """True when an open failed transiently and may be retried.

    Only failures that prove the venue did NOT receive the order qualify:
    rate limits and engine backpressure. A timeout / dropped socket / 9107 is
    ambiguous instead (``_is_ambiguous_open_error``) and keeps the correlation
    id so a late fill can be adopted; risk-gate and validation verdicts are
    definitive rejections and stay permanently ignored.
    """
    if _error_codes(exc) & _TRANSIENT_OPEN_CODES:
        return True
    text = str(exc).lower()
    return any(marker in text for marker in _TRANSIENT_OPEN_MARKERS)


def _parse_price_tick(raw: Any) -> float:
    """Validate the configured price increment, falling back to the default."""
    try:
        value = float(raw)
    except (TypeError, ValueError):
        return DEFAULT_PRICE_TICK
    if not math.isfinite(value) or value <= 0.0:
        return DEFAULT_PRICE_TICK
    return value


# Engine/venue verdicts where retrying the identical call cannot change the
# outcome. The close path uses these to fall back to a position-book lookup or
# an immediate id-adopting retry instead of burning a reconnect attempt.
_DEFINITIVE_MIRROR_ERRORS = (
    "position not found",
    "Record not found",
    "position is no longer open",
    "already closed",
    "manual hedge",
)


def _is_definitive_mirror_error(exc: BaseException) -> bool:
    """True when a failed real call has a definitive engine/venue verdict.

    Transport errors, client timeouts and the engine's outcome-unknown 9107
    stay retryable: the request may have reached the venue. Everything else
    whose message carries a definitive not-found / closed / hedge verdict is
    not helped by reconnecting and resending.
    """
    if isinstance(exc, TimeoutError):
        return False
    code = getattr(exc, "code", None)
    if OUTCOME_UNKNOWN_CODE == code:
        return False
    data = getattr(exc, "data", None)
    data_code = data.get("code") if isinstance(data, dict) else None
    if OUTCOME_UNKNOWN_CODE == data_code:
        return False
    text = str(exc)
    return any(marker in text for marker in _DEFINITIVE_MIRROR_ERRORS)


def _member_of_strategy(strategy_id: str) -> str:
    """GT team member named by ``xau_team:<member>[:<seq>]``.

    Scoped strategies keep the member after the team prefix; anything else
    (pack strategies, manual flow) has no member and inherits the globals.
    """
    parts = strategy_id.split(":")
    if len(parts) >= 2 and "xau_team" == parts[0] and parts[1]:
        return parts[1]
    return ""


def _parse_member_modes(data: dict[str, Any]) -> dict[str, str]:
    """Read the optional per-member overrides from a control payload.

    Unknown keys and values are dropped rather than guessed: an invalid entry
    must fall back to the globals, never silently arm a real order.
    """
    raw = data.get("members")
    if not isinstance(raw, dict):
        return {}
    modes: dict[str, str] = {}
    for key, value in raw.items():
        if (isinstance(key, str) and key
                and isinstance(value, str) and value in MIRROR_MODES):
            modes[key] = value
    return modes


def _parse_member_enabled(data: dict[str, Any]) -> dict[str, bool]:
    """Read the optional per-member master switches from a control payload.

    Only real JSON booleans are kept: an entry that says anything else is
    dropped so the member falls back to enabled, never to a guessed state.
    An empty map (or a missing one) means every member stays enabled, which
    keeps /2 and /3 files working unchanged.
    """
    raw = data.get("members_enabled")
    if not isinstance(raw, dict):
        return {}
    enabled: dict[str, bool] = {}
    for key, value in raw.items():
        if isinstance(key, str) and key and isinstance(value, bool):
            enabled[key] = value
    return enabled


def _parse_accounts(data: dict[str, Any]) -> dict[str, dict[str, Any]]:
    """Read the per-account follow switches and lot multipliers (schema 5).

    ``accounts`` maps account id -> ``{"enabled": bool, "lot_multiplier": n}``.
    Invalid entries are dropped as a whole (the account then falls back to the
    fail-safe default: the primary "live" account stays enabled on a legacy
    file, every follower stays off until explicitly enabled). ``enabled`` must
    be a real JSON boolean; the multiplier, when present, must be a finite
    positive number within the documented cap.
    """
    raw = data.get("accounts")
    if not isinstance(raw, dict):
        return {}
    accounts: dict[str, dict[str, Any]] = {}
    for key, value in raw.items():
        if not isinstance(key, str) or not key or not isinstance(value, dict):
            continue
        enabled = value.get("enabled")
        if not isinstance(enabled, bool):
            continue
        multiplier = value.get("lot_multiplier", 1.0)
        if isinstance(multiplier, bool) or not isinstance(multiplier, (int, float)):
            continue
        multiplier = float(multiplier)
        if (not math.isfinite(multiplier) or multiplier <= 0.0
                or multiplier > MAX_LOT_MULTIPLIER):
            continue
        accounts[key] = {
            "enabled": enabled,
            "lot_multiplier": multiplier,
        }
    return accounts


def _accounts_payload(accounts: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Canonical serialization of the per-account map for the control file."""
    return {
        str(key): {
            "enabled": bool(value.get("enabled", False)),
            "lot_multiplier": float(value.get("lot_multiplier", 1.0)),
        }
        for key, value in sorted(accounts.items())
    }


def _exclusive_toggles(reverse: bool,
                       sync_real: bool) -> tuple[bool, bool, bool]:
    """Enforce the one-real-mode rule on a pair of switch values.

    Both switches place real orders (one same-direction, one opposite), so
    they are mutually exclusive.  When a control file carries both, keep
    ``reverse``: that is the orientation the old executor's real mirror had
    when both were on, so the operator's real-account exposure is preserved
    across the split.  Returns (reverse, sync_real, was_normalized).
    """
    if reverse and sync_real:
        return True, False, True
    return reverse, sync_real, False


def _migrate_control(data: dict[str, Any]) -> tuple[bool, bool, bool, str]:
    """Translate any control-file generation to the current semantics.

    Version 1 predates the split: ``reverse`` flipped the SIMULATED position
    and placed no real orders; ``sync_real`` mirrored to the real account;
    both together mirrored the reversed side to the real account.  Carrying
    those values into version 2 unchanged would silently arm real orders for
    a reverse-only file, so version 1 is migrated explicitly:

    * both on    -> reverse (preserves the old real-account orientation)
    * reverse    -> both off (the old flag never placed real orders)
    * sync_real  -> preserved (same-direction mirroring is unchanged)
    * neither    -> preserved

    Version 2, 3 and 4 files only need the mutual-exclusion normalization; the
    differences between them are the optional per-member ``members`` and
    ``members_enabled`` maps, read separately by _parse_member_modes and
    _parse_member_enabled.  Returns
    (reverse, sync_real, rewrite_required, reason).
    """
    reverse = bool(data.get("reverse", False))
    sync_real = bool(data.get("sync_real", False))
    schema = str(data.get("schema") or "")

    if schema in COMPATIBLE_CONTROL_SCHEMAS:
        reverse, sync_real, normalized = _exclusive_toggles(reverse, sync_real)
        return reverse, sync_real, normalized, (
            "both switches were on" if normalized else "")

    if reverse and sync_real:
        return True, False, True, (
            "legacy both-on file: keeping reverse (the old real mirror)")
    if reverse:
        return False, False, True, (
            "legacy reverse-only file: old behavior placed no real orders, "
            "so both switches are now off")
    return reverse, sync_real, True, "upgrading the control-file schema"


@dataclass
class PackConfig:
    symbol: str = "XAUUSD"
    lots: float = 0.01
    leverage: float = 1000.0
    price_tick: float = DEFAULT_PRICE_TICK
    sim_host: str = "127.0.0.1"
    sim_port: int = 8082
    real_host: str = "127.0.0.1"
    real_port: int = 8081
    reverse_default: bool = False
    sync_real_default: bool = False
    control_file: Path = REPO_ROOT / "data/xau_pack/control.json"
    state_file: Path = REPO_ROOT / "data/xau_pack/state.json"
    sim_data_dir: Path = REPO_ROOT / "data/xau_pack/sim_data"
    poll_interval_ms: int = 500
    max_mark_age_ms: int = 5000
    # Multi-account target identity (set by gt_runtime.py, one executor
    # instance per real account). The primary instance keeps the historical
    # behaviour: it handles signal files and writes external_state.json.
    account_id: str = PRIMARY_ACCOUNT_ID
    is_primary: bool = True
    handle_signals: bool = True
    write_external_state: bool = True
    raw: dict[str, Any] = field(default_factory=dict)

    @classmethod
    def load(cls, path: Path | str) -> "PackConfig":
        data = _load_json(_resolve(str(path)), {})
        toggles = data.get("toggles") or {}
        sim = data.get("sim") or {}
        real = data.get("real") or {}
        return cls(
            symbol=str(data.get("symbol") or "XAUUSD"),
            lots=float(data.get("lots") or 0.01),
            leverage=float(data.get("leverage") or 1000.0),
            price_tick=_parse_price_tick(
                data.get("price_tick", DEFAULT_PRICE_TICK)),
            sim_host=str(sim.get("host") or "127.0.0.1"),
            sim_port=int(sim.get("port") or 8082),
            real_host=str(real.get("host") or "127.0.0.1"),
            real_port=int(real.get("port") or 8081),
            reverse_default=bool(toggles.get("reverse", False)),
            sync_real_default=bool(toggles.get("sync_real", False)),
            control_file=_resolve(str(data.get("control_file")
                                      or "data/xau_pack/control.json")),
            state_file=_resolve(str(data.get("state_file")
                                    or "data/xau_pack/state.json")),
            sim_data_dir=_resolve(str(data.get("sim_data_dir")
                                      or "data/xau_pack/sim_data")),
            poll_interval_ms=int(data.get("poll_interval_ms") or 500),
            max_mark_age_ms=int(data.get("max_mark_age_ms") or 5000),
            raw=data,
        )


class XauPackExecutor:
    """Consume pack signals and execute them on the PT control sockets."""

    def __init__(self, config: PackConfig, *,
                 sim_client: Any | None = None,
                 real_client: Any | None = None,
                 dry_run: bool = False) -> None:
        self.config = config
        self.dry_run = dry_run
        self.sim = sim_client
        self.real = real_client
        self.owns_sim = sim_client is None
        self.owns_real = real_client is None
        # Config defaults are a third writer of the pair; normalize them too
        # so a legacy both-on config cannot seed a contradictory control file
        # on the first run.
        self.reverse, self.sync_real, _ = _exclusive_toggles(
            config.reverse_default, config.sync_real_default)
        # Per-member overrides (control file ``members`` map); empty means
        # every member inherits the global pair above.
        self.member_modes: dict[str, str] = {}
        # Per-member master switches (control file ``members_enabled`` map).
        # Missing name means enabled; only an explicit false disables.
        self.member_enabled: dict[str, bool] = {}
        # Multi-account identity: one executor instance runs per real account.
        # The primary instance keeps the historical "live" id and signal duties.
        self.account_id = str(getattr(config, "account_id", "")
                              or PRIMARY_ACCOUNT_ID)
        self.is_primary = bool(getattr(config, "is_primary", True))
        # Per-account follow switches and lot multipliers (control file
        # ``accounts`` map). Empty until refresh_control() reads the file.
        self.accounts: dict[str, dict[str, Any]] = {}
        self.state: dict[str, Any] = _load_json(config.state_file, {})
        self.state.setdefault("schema", STATE_SCHEMA)
        self.state.setdefault("processed", [])
        self.state.setdefault("acks", {})
        self.state.setdefault("positions", {})
        # Closes whose real leg could not be confirmed. Kept in a separate
        # map so a same-strategy re-entry cannot overwrite the pending
        # record before the real position is actually closed.
        self.state.setdefault("pending_closes", {})
        self.state.setdefault("seq", 0)
        self.state.setdefault("last_processed_signal_id", "")
        # Account-level real mirror (operator sync_real / reverse): every
        # simulated position the pack does not own — the GT team and any
        # manual/REPL flow — is mirrored onto the real account. Keyed by the
        # simulated position id; an `ignored` record marks a position that
        # was already open when a switch was armed (never retro-opened).
        self.state.setdefault("account_mirror", {})
        self.state.setdefault("account_mirror_armed", False)
        # Members whose explicit on-mode has been observed at least once. The
        # list is persisted so a restart never retro-opens a position that was
        # already live when the member was armed; turning a member off removes
        # it here, so re-enabling re-seeds instead of back-filling.
        self.state.setdefault("member_armed", [])
        self._control_mtime = 0.0
        # Order-push wake-up: the loop sleeps at poll_interval_ms, and a sim
        # fill/close must trigger the account mirror immediately rather than
        # after the next tick (2026-12-11 latency requirement).
        self._mirror_wake = threading.Event()
        self._order_push_ready = False

    # -- lifecycle -------------------------------------------------------

    def connect(self) -> None:
        if self.sim is None:
            from app.pt_control import PtControlClient
            # 15 s: the embedded engine's CFD open path includes venue REST
            # work (~2-6 s observed). The 5 s default produced false
            # timeouts while the order still landed (2026-12-11).
            self.sim = PtControlClient(host=self.config.sim_host,
                                       port=self.config.sim_port,
                                       timeout=15.0)
            self.sim.connect()
            self._order_push_ready = False
        # Order push is a latency hint only: reconcile_account() stays the
        # source of truth. A client without the API (tests) keeps polling.
        if not self._order_push_ready and hasattr(self.sim, "on_order"):
            self.sim.on_order(self._on_sim_order)
            if hasattr(self.sim, "subscribe_orders"):
                try:
                    self.sim.subscribe_orders([self.config.symbol],
                                              market_type="cfd")
                except Exception as exc:  # noqa: BLE001 - optional channel
                    log.warning("sim order push unavailable (%s); polling",
                                exc)
            self._order_push_ready = True

    def _on_sim_order(self, _update: Any) -> None:
        """Reader-thread callback: wake the loop for an immediate mirror pass."""
        self._mirror_wake.set()

    def connect_real(self, *, force: bool = False) -> Any | None:
        # Either switch means the real mirror is active; reverse is not a
        # modifier of sync_real any more. force=True is for managing an
        # already-open mirror: that must keep working after the operator
        # turns both switches off (see _mirror_modify/_mirror_close).
        if not force and not (self.sync_real or self.reverse):
            return None
        if self.real is None:
            from app.pt_control import PtControlClient
            try:
                client = PtControlClient(host=self.config.real_host,
                                         port=self.config.real_port,
                                         timeout=15.0)
                client.connect()
                self.real = client
            except Exception as exc:  # noqa: BLE001 - live sync is best effort
                log.warning("real sync unavailable: %s", exc)
                self.real = None
        return self.real

    def close(self) -> None:
        for client, owns in ((self.sim, self.owns_sim),
                             (self.real, self.owns_real)):
            if owns and client is not None:
                try:
                    client.close()
                except Exception:  # noqa: BLE001
                    pass
        self.sim = None
        self.real = None

    # -- control file ----------------------------------------------------

    def refresh_control(self) -> None:
        path = self.config.control_file
        try:
            mtime = path.stat().st_mtime
        except OSError:
            mtime = -1.0
        if mtime != self._control_mtime:
            data = _load_json(path, {})
            rewrite = False
            reason = ""
            if data:
                reverse, sync_real, rewrite, reason = _migrate_control(data)
                self.reverse = reverse
                self.sync_real = sync_real
                # Invalid entries are dropped here; the member then inherits
                # the globals instead of arming on a malformed value.
                self.member_modes = _parse_member_modes(data)
                self.member_enabled = _parse_member_enabled(data)
                # Per-account follow switches + lot multipliers (schema 5).
                # Missing map = legacy behaviour (primary follows, followers
                # stay off until bound and enabled).
                self.accounts = _parse_accounts(data)
                if str(data.get("schema") or "") != CONTROL_SCHEMA:
                    rewrite = True
                    reason = reason or "upgrading the control-file schema"
            if rewrite and self.is_primary:
                # Rewrite so every reader (the dashboards poll the file)
                # sees the mode the executor actually runs. set_control()
                # also refreshes _control_mtime. Follower instances only read:
                # one writer keeps the shared file's mtime stable.
                log.warning("control file normalized (%s); rewriting the "
                            "file", reason)
                self.set_control(reverse=self.reverse,
                                 sync_real=self.sync_real)
            else:
                self._control_mtime = mtime
        if not path.exists() and self.is_primary:
            _atomic_write(path, {
                "schema": CONTROL_SCHEMA,
                "reverse": self.reverse,
                "sync_real": self.sync_real,
                "members": dict(sorted(self.member_modes.items())),
                "members_enabled": dict(
                    sorted(self.member_enabled.items())),
                "accounts": _accounts_payload(self.accounts),
                "updated_at": mapping.now_tz().isoformat(timespec="seconds"),
            })

    def set_control(self, *, reverse: bool | None = None,
                    sync_real: bool | None = None,
                    members: dict[str, str] | None = None,
                    members_enabled: dict[str, bool] | None = None,
                    accounts: dict[str, dict[str, Any]] | None = None
                    ) -> dict[str, Any]:
        # Turning one switch on explicitly turns the other off: both place
        # real orders (same direction vs opposite) and may never run
        # together. Passing both as True is contradictory; reverse wins
        # (see _exclusive_toggles).
        if reverse is True and sync_real is None:
            self.sync_real = False
        if sync_real is True and reverse is None:
            self.reverse = False
        if reverse is not None:
            self.reverse = bool(reverse)
        if sync_real is not None:
            self.sync_real = bool(sync_real)
        self.reverse, self.sync_real, _ = _exclusive_toggles(
            self.reverse, self.sync_real)
        if members is not None:
            # Replace, not merge: a member the caller omitted returns to
            # inheriting the globals, which is what the Team page's explicit
            # choices represent. Invalid values are dropped (inherit).
            self.member_modes = {
                str(key): str(value) for key, value in members.items()
                if isinstance(key, str) and key
                and isinstance(value, str) and value in MIRROR_MODES
            }
        if members_enabled is not None:
            # Same replace rule as the directional map: a member the caller
            # omitted returns to enabled. Only real booleans are stored; a
            # malformed value is dropped so it can never disable a member.
            self.member_enabled = {
                str(key): value
                for key, value in members_enabled.items()
                if isinstance(key, str) and key and isinstance(value, bool)
            }
        if accounts is not None:
            # Replace rule (same as the maps above): the caller supplies the
            # complete per-account map; malformed entries are dropped.
            self.accounts = _parse_accounts({"accounts": accounts})
        else:
            # Preserve account switches other writers may have set since this
            # instance's last poll; never erase them with a stale cache.
            current = _load_json(self.config.control_file, {})
            parsed_accounts = _parse_accounts(current)
            if parsed_accounts:
                self.accounts = parsed_accounts
        payload = {
            "schema": CONTROL_SCHEMA,
            "reverse": self.reverse,
            "sync_real": self.sync_real,
            "members": dict(sorted(self.member_modes.items())),
            "members_enabled": dict(sorted(self.member_enabled.items())),
            "accounts": _accounts_payload(self.accounts),
            "updated_at": mapping.now_tz().isoformat(timespec="seconds"),
        }
        _atomic_write(self.config.control_file, payload)
        self._control_mtime = self.config.control_file.stat().st_mtime
        return payload

    # -- state -----------------------------------------------------------

    def _save_state(self) -> None:
        processed = self.state.get("processed") or []
        self.state["processed"] = processed[-MAX_PROCESSED_IDS:]
        acks = self.state.get("acks") or {}
        if len(acks) > MAX_ACKS:
            keep = list(acks)[-MAX_ACKS:]
            self.state["acks"] = {key: acks[key] for key in keep}
        self.state["last_processed_signal_id"] = \
            self.state.get("last_processed_signal_id") or ""
        _atomic_write(self.config.state_file, self.state)

    def _position(self, strategy_id: str) -> PositionView | None:
        raw = self.state["positions"].get(strategy_id)
        return PositionView.from_dict(raw) if raw else None

    def _store_position(self, view: PositionView) -> None:
        self.state["positions"][view.strategy_id] = view.to_dict()

    def _drop_position(self, view: PositionView) -> None:
        self.state["positions"].pop(view.strategy_id, None)

    # -- PT helpers ------------------------------------------------------

    def _call(self, client: Any, method: str,
              params: dict[str, Any] | None = None) -> Any:
        return client.call(method, params or {})

    def _last_price(self) -> tuple[float | None, int | None]:
        try:
            result = self.sim.get_market(self.config.symbol, "cfd")
        except Exception as exc:  # noqa: BLE001
            log.debug("get_market failed: %s", exc)
            return None, None
        ticker = (result or {}).get("ticker") or {}
        price = ticker.get("last")
        stamp = ticker.get("timestamp")
        if not price:
            return None, None
        return float(price), int(stamp) if stamp else None

    def _sim_positions(self) -> list[dict[str, Any]] | None:
        """Simulated position book, or None when the snapshot failed.

        None is deliberately distinct from an empty list: a transport error
        must never be mistaken for "the book is flat", which would make
        reconcile() close real mirrors and drop their state records.
        """
        try:
            result = self.sim.get_positions()
        except Exception as exc:  # noqa: BLE001
            log.debug("get_positions failed: %s", exc)
            return None
        return list((result or {}).get("positions") or [])

    def _real_positions(self) -> list[dict[str, Any]] | None:
        """Real-account position book, or None when it cannot be read."""
        client = self.connect_real(force=True)
        if client is None:
            return None
        try:
            result = client.get_positions()
        except Exception as exc:  # noqa: BLE001
            log.warning("real get_positions failed: %s", exc)
            self._discard_real_client()
            return None
        return list((result or {}).get("positions") or [])

    def _discard_real_client(self) -> None:
        """Drop a dead real client so the next call reconnects.

        PtControlClient documents that reconnection is the caller's job. Only
        owned clients are touched: an injected client belongs to the caller
        (the tests and the embedded bootstrap) and must never be closed here.
        """
        if self.real is None or not self.owns_real:
            return
        try:
            self.real.close()
        except Exception:  # noqa: BLE001 - closing a dead client is best effort
            pass
        self.real = None

    @staticmethod
    def _retry_due(view: PositionView) -> bool:
        """True when a previously failed real action may be retried."""
        now_ms = int(time.time() * 1000)
        return now_ms >= int(view.extra.get("real_retry_next_ms") or 0)

    @staticmethod
    def _defer_retry(view: PositionView) -> None:
        """Back off a failed real action for REAL_RETRY_INTERVAL_MS."""
        view.extra["real_retry_next_ms"] = \
            int(time.time() * 1000) + REAL_RETRY_INTERVAL_MS

    def _call_real(self, action: Any) -> tuple[bool, Any]:
        """Run one real-account action, reconnecting once if the socket died.

        Returns (ok, value). The retry makes a mirror survive an engine
        restart between two polls: the first call fails and discards the dead
        client, the second opens a fresh connection.
        """
        client = self.connect_real(force=True)
        for attempt in (0, 1):
            if client is None:
                return False, None
            try:
                return True, action(client)
            except Exception as exc:  # noqa: BLE001 - reported to the caller
                log.error("real mirror call failed (attempt %d) [%s]: %s",
                          attempt + 1, self.account_id, exc)
                # A definitive engine/venue verdict (e.g. "position not
                # found" after a stale id, or gate "Record not found") will
                # not change on a new socket. Return at once; callers inspect
                # the real book / adopt the rebuilt id and retry deliberately.
                if attempt == 1 or _is_definitive_mirror_error(exc):
                    return False, None
                self._discard_real_client()
                client = self.connect_real(force=True)
        return False, None

    @staticmethod
    def _find_position(rows: list[dict[str, Any]], prefix: str,
                       symbol: str) -> dict[str, Any] | None:
        matches = [
            row for row in rows
            if str(row.get("strategy_id") or "").startswith(prefix)
            and str(row.get("symbol") or "") == symbol
        ]
        return matches[-1] if matches else None

    def _wait_for_position(self, prefix: str, symbol: str,
                           timeout: float = 3.0) -> dict[str, Any] | None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rows = self._sim_positions()
            row = (self._find_position(rows, prefix, symbol)
                   if rows is not None else None)
            if row is not None:
                return row
            time.sleep(0.15)
        return None

    def _resolve_real_position(self, view: PositionView) -> str:
        """Recover the real position id for a mirror whose open response was lost.

        Returns "resolved" (id stored), "absent" (a successful snapshot shows
        no live position for this client_order_id) or "unknown" (the snapshot
        could not be read, or the retry throttle has not elapsed). The lookup
        is throttled because a mirror whose open was actually rejected would
        otherwise be queried on every poll.
        """
        client_id = str(view.extra.get("real_client_order_id") or "")
        if not client_id:
            return "absent"
        now_ms = int(time.time() * 1000)
        if now_ms < int(view.extra.get("real_resolve_next_ms") or 0):
            return "unknown"
        client = self.connect_real(force=True)
        if client is None:
            return "unknown"
        try:
            rows = list((client.get_positions() or {}).get("positions") or [])
        except Exception as exc:  # noqa: BLE001 - retried on a later poll
            log.warning("real position lookup failed: %s", exc)
            self._discard_real_client()
            view.extra["real_resolve_next_ms"] = now_ms + 5000
            return "unknown"
        matches = [row for row in rows
                   if str(row.get("strategy_id") or "").startswith(client_id)]
        if matches:
            view.real_position_id = str(matches[-1].get("position_id") or "")
            view.extra.pop("real_resolve_next_ms", None)
            log.warning("REAL mirror %s resolved to real position %s",
                        view.strategy_id, view.real_position_id)
            return "resolved"
        # The snapshot succeeded, but a timed-out open may still be in flight.
        # Keep it unresolved inside the grace window so reconcile() adopts a
        # late fill instead of dropping the record and orphaning it.
        view.extra["real_resolve_next_ms"] = now_ms + 5000
        deadline = int(view.extra.get("real_resolve_deadline_ms") or 0)
        if deadline and now_ms < deadline:
            return "unknown"
        return "absent"

    # -- ack -------------------------------------------------------------

    def _write_ack(self, signal: dict[str, Any], ack: dict[str, Any],
                   legacy: bool = False) -> None:
        strategy = str(signal.get("strategy_id") or "unknown")
        path = self.config.sim_data_dir / f"external_ack_{strategy}.json"
        _atomic_write(path, ack)
        if legacy or strategy == "v10":
            _atomic_write(self.config.sim_data_dir / "external_ack.json", ack)

    def _ack(self, signal: dict[str, Any], status: str, code: str,
             message: str = "", **extra: Any) -> dict[str, Any]:
        payload = {
            "schema": ACK_SCHEMA,
            "signal_id": signal.get("signal_id") or "",
            "round": signal.get("round") or "",
            "strategy_id": signal.get("strategy_id") or "",
            "processed_at": mapping.now_tz().isoformat(timespec="seconds"),
            "status": status,
            "code": code,
            "message": message,
            "action": signal.get("action") or "",
            "stance": extra.pop("stance", signal.get("stance") or "flat"),
            "filled_price": extra.pop("filled_price", 0.0),
            "position_id": extra.pop("position_id", ""),
            "closed_position_id": extra.pop("closed_position_id", ""),
            "balance_usdt": extra.pop("balance_usdt", 0.0),
            "risk_usd": extra.pop("risk_usd", 0.0),
            "risk_pct": extra.pop("risk_pct", 0.0),
            "reference_price": signal.get("reference_price") or 0.0,
            "stop": extra.pop("stop", signal.get("stop") or 0.0),
            "leverage": extra.pop("leverage", signal.get("leverage") or 0),
            "lots": extra.pop("lots", (signal.get("sizing") or {}).get("lots") or 0.0),
            "targets": extra.pop("targets", signal.get("targets") or []),
            **extra,
        }
        self._write_ack(signal, payload,
                        legacy=(signal.get("_legacy") is True))
        return payload

    # -- signal processing ----------------------------------------------

    def scan_signals(self) -> list[Path]:
        base = self.config.sim_data_dir
        if not base.exists():
            return []
        paths = sorted(base.glob("external_signal_*.json"))
        legacy = base / "external_signal.json"
        if legacy.exists():
            paths.append(legacy)
        return paths

    def process_pending(self, limit: int = 20) -> list[dict[str, Any]]:
        acks: list[dict[str, Any]] = []
        for path in self.scan_signals()[:limit]:
            try:
                signal = mapping.load_signal(path)
            except (OSError, json.JSONDecodeError) as exc:
                log.warning("unreadable signal %s: %s", path.name, exc)
                continue
            if path.name == "external_signal.json":
                signal["_legacy"] = True
            ack = self.process_signal(signal)
            acks.append(ack)
        return acks

    def process_signal(self, signal: dict[str, Any]) -> dict[str, Any]:
        signal_id = str(signal.get("signal_id") or "")
        processed = self.state.get("processed") or []
        if signal_id and signal_id in processed:
            cached = (self.state.get("acks") or {}).get(signal_id)
            if cached:
                self._write_ack(signal, cached,
                                legacy=(signal.get("_legacy") is True))
                return cached
            return self._ack(signal, "accepted", "DUPLICATE",
                             "signal already processed")

        try:
            mapping.validate_signal(signal)
        except SignalError as exc:
            ack = self._ack(signal, "rejected", exc.code, exc.message)
            self._remember(signal, ack)
            return ack

        action = str(signal.get("action") or "")
        try:
            if action == "none":
                ack = self._ack(signal, "accepted", "OK", "no action")
            elif action == "open":
                ack = self._handle_open(signal)
            elif action == "modify":
                ack = self._handle_modify(signal)
            else:
                ack = self._handle_close(signal)
        except SignalError as exc:
            ack = self._ack(signal, "rejected", exc.code, exc.message)
        except Exception as exc:  # noqa: BLE001 - one bad signal must not stop
            log.exception("signal %s failed", signal_id)
            ack = self._ack(signal, "rejected", "INTERNAL", str(exc))
        self._remember(signal, ack)
        return ack

    def _remember(self, signal: dict[str, Any], ack: dict[str, Any]) -> None:
        signal_id = str(signal.get("signal_id") or "")
        if not signal_id:
            return
        processed = self.state.setdefault("processed", [])
        if signal_id not in processed:
            processed.append(signal_id)
        self.state.setdefault("acks", {})[signal_id] = ack
        self.state["last_processed_signal_id"] = signal_id
        self._save_state()

    # -- actions ---------------------------------------------------------

    def _handle_open(self, signal: dict[str, Any]) -> dict[str, Any]:
        strategy = str(signal["strategy_id"])
        stance = str(signal["stance"])
        reference = float(signal["reference_price"])
        stop = float(signal["stop"])
        target = float(mapping._first_target(signal))
        lots = float((signal.get("sizing") or {}).get("lots") or
                     self.config.lots)
        leverage = float(signal.get("leverage") or self.config.leverage)
        max_drift = float((signal.get("trigger") or {})
                          .get("max_drift_usd") or 5.0)

        existing = self._position(strategy)
        if existing is not None:
            if signal.get("close_existing") is not True:
                raise SignalError("POSITION_EXISTS",
                                  f"{strategy} already has an open position")
            self._close_record(existing, reason="close_existing")
            existing = None

        price, stamp = self._last_price()
        if price is None:
            raise SignalError("NO_ENGINE", "no fresh XAUUSD mark")
        age_ms = int(time.time() * 1000) - (stamp or 0)
        if age_ms > self.config.max_mark_age_ms:
            raise SignalError("STALE", f"mark is {age_ms} ms old")
        if abs(price - reference) > max_drift:
            raise SignalError("DRIFT",
                              f"price {price} drifted > {max_drift} from "
                              f"reference {reference}")

        # 1. The simulated order always carries the strategy's own
        #    orientation — the operator switches never touch it.
        sim_side, sim_stop, sim_target = PositionView.mirror_levels(
            price, False, stance, stop, target)

        # 2. The real mirror is optional and decided per open: `reverse`
        #    opens the opposite side with reflected levels, `sync_real`
        #    opens the same side untouched. The two are mutually exclusive
        #    (see _exclusive_toggles); an orientation is latched on the
        #    position so later switch flips cannot re-orient it.
        mirror_real = self._account_enabled() and (
            self.reverse or self.sync_real)
        real_side, real_stop, real_target = PositionView.mirror_levels(
            price, self.reverse, stance, stop, target)

        if self.dry_run:
            message = (f"would open {sim_side} {lots} @~{price} "
                       f"sl={sim_stop} tp={sim_target}")
            if mirror_real:
                message += (f"; real mirror {real_side} "
                            f"sl={real_stop} tp={real_target}")
            return self._ack(
                signal, "accepted", "DRY_RUN", message,
                stance=stance, filled_price=price, risk_usd=abs(price - stop),
                stop=sim_stop, targets=[sim_target])

        seq = int(self.state.get("seq") or 0) + 1
        self.state["seq"] = seq
        client_id = f"xau_pack:{strategy}:{seq}"
        order = self.sim.open_order(
            self.config.symbol,
            sim_side,
            lots,
            market_type="cfd",
            order_type="market",
            leverage=leverage,
            client_order_id=client_id,
            size_authority="caller",
            sl_price=sim_stop,
            tp_price=sim_target,
        )
        log.warning("SIM open %s %s lots=%s sl=%s tp=%s id=%s",
                    strategy, sim_side, lots, sim_stop, sim_target,
                    client_id)

        row = self._wait_for_position(f"xau_pack:{strategy}:",
                                      self.config.symbol)
        position_id = str((row or {}).get("position_id") or client_id)
        entry = float((row or {}).get("entry_price") or price)
        view = PositionView.from_open(
            strategy, position_id, entry, lots, stance=stance, stop=stop,
            target=target, real_reversed=self.reverse,
            opened_ms=int(time.time() * 1000))
        view.extra["client_order_id"] = client_id
        # Stable identity of the simulated leg (see _sim_identity): the
        # engine position id above is regenerated by a restart, this one
        # survives in the venue state.
        view.extra["sim_exchange_position_id"] = str(
            (row or {}).get("exchange_position_id") or "")
        view.extra["order"] = order

        mirror_status = ""
        if mirror_real:
            # The real order id is derived from the same persisted monotonic
            # sequence as the sim id. Using the open-position count here
            # would repeat after a close and collide with the engine's
            # 600 s client_order_id idempotency cache.
            mirror_status = self._mirror_open(view, seq=seq)

        self._store_position(view)
        self._save_state()

        message = f"opened {sim_side} {lots} @ {entry}"
        if mirror_real:
            message += {
                "ok": f"; real mirror {real_side}",
                "unconfirmed": ("; real mirror unconfirmed (will reconcile)"),
                "failed": "; REAL MIRROR FAILED",
            }.get(mirror_status, "; real mirror unknown")
        return self._ack(
            signal, "accepted", "OK", message,
            stance=stance, filled_price=entry, position_id=position_id,
            risk_usd=abs(entry - stop) * lots * 100.0,
            stop=sim_stop, targets=[sim_target])

    def _handle_modify(self, signal: dict[str, Any]) -> dict[str, Any]:
        strategy = str(signal["strategy_id"])
        view = self._position(strategy)
        if view is None:
            raise SignalError("INVALID",
                              f"{strategy} has no open position to modify")
        stop = (float(signal["stop"]) if signal.get("stop") is not None
                else None)
        target = (float(signal["targets"][0])
                  if signal.get("targets") else None)
        view.apply_view_levels(stop, target)
        _, sim_stop, sim_target = view.sim_levels()

        if self.dry_run:
            message = (f"would modify {view.position_id} sl={sim_stop} "
                       f"tp={sim_target}")
            if view.real_position_id:
                _, real_stop, real_target = view.real_levels()
                message += f"; real mirror sl={real_stop} tp={real_target}"
            return self._ack(
                signal, "accepted", "DRY_RUN", message,
                stance=view.view_stance, position_id=view.position_id,
                stop=sim_stop, targets=[sim_target])

        self.sim.modify_sl_tp(view.position_id,
                              sl_price=sim_stop,
                              tp_price=sim_target)
        log.warning("SIM modify %s %s sl=%s tp=%s", strategy,
                    view.position_id, sim_stop, sim_target)

        # An existing real mirror always follows its simulated counterpart,
        # even if the operator has switched the toggle off meanwhile: the
        # mirror's orientation was latched at open, and leaving it behind
        # would strand real money on stale levels.
        if view.real_position_id:
            # A failed mirror modify is retried by reconcile() from the
            # persisted desired levels; never leave the exchange stop stale
            # without a retry marker.
            if self._mirror_modify(view):
                view.extra.pop("real_dirty", None)
            else:
                view.extra["real_dirty"] = True
                self._defer_retry(view)
        self._store_position(view)
        self._save_state()
        return self._ack(
            signal, "accepted", "OK", "modified",
            stance=view.view_stance, position_id=view.position_id,
            stop=sim_stop, targets=[sim_target])

    def _handle_close(self, signal: dict[str, Any]) -> dict[str, Any]:
        strategy = str(signal["strategy_id"])
        view = self._position(strategy)
        if view is None:
            raise SignalError("INVALID",
                              f"{strategy} has no open position to close")
        closed = self._close_record(view, reason="signal")
        message = ("closed; real close pending"
                   if view.extra.get("real_close_pending") else "closed")
        return self._ack(
            signal, "accepted", "OK", message,
            stance=view.view_stance, position_id=closed,
            closed_position_id=closed)

    def _close_record(self, view: PositionView, *,
                      reason: str) -> str:
        closed_id = view.position_id
        if self.dry_run:
            log.info("[dry-run] would close %s (%s)", closed_id, reason)
            return closed_id
        try:
            self.sim.close_position(closed_id)
            log.warning("SIM close %s (%s)", closed_id, reason)
        except Exception as exc:  # noqa: BLE001 - venue may have closed first
            log.info("close %s failed (already flat?): %s", closed_id, exc)
        # Close the real mirror whenever one exists, regardless of the
        # current toggle: the switch only decides whether NEW opens are
        # mirrored, never whether an existing real position gets closed.
        # A close that cannot be confirmed keeps the record (marked pending)
        # so reconcile() retries; dropping it would orphan the real position.
        if not view.real_position_id and view.extra.get(
                "real_client_order_id"):
            # The real open timed out and is still unresolved. Closing the
            # simulated leg must not discard the correlation id: the venue
            # may fill the order seconds later, and pending_closes is the
            # only path that still knows to adopt and close it.
            status = self._resolve_real_position(view)
            if "unknown" == status:
                view.extra["real_close_pending"] = True
                self._defer_retry(view)
                self._move_to_pending(view)
                self._save_state()
                return closed_id
            # "resolved" falls through with the adopted id; "absent" proves
            # no real leg exists and the record may be dropped below.
        if view.real_position_id:
            if self._mirror_close(view):
                view.extra.pop("real_close_pending", None)
            else:
                view.extra["real_close_pending"] = True
                self._defer_retry(view)
                self._move_to_pending(view)
                self._save_state()
                return closed_id
        self._drop_position(view)
        self._save_state()
        return closed_id

    def _move_to_pending(self, view: PositionView) -> None:
        """Park a close whose real leg is unconfirmed, keyed by position."""
        pending = self.state.setdefault("pending_closes", {})
        pending[f"{view.strategy_id}:{view.position_id}"] = view.to_dict()
        self._drop_position(view)

    # -- real mirror -----------------------------------------------------

    def _mirror_open(self, view: PositionView, *, seq: int) -> str:
        """Place the real mirror and try to resolve its position id.

        Returns "ok" (order accepted and the position id is tracked),
        "unconfirmed" (the order may exist but its id is not known yet;
        reconcile() will retry the lookup by client_order_id) or "failed"
        (no real connection, so no order was sent).
        """
        client = self.connect_real()
        if client is None:
            return "failed"
        real_lots = self._real_lots(view.lots)
        if real_lots is None:
            log.warning("%s pack mirror %s skipped: lot_multiplier leaves "
                        "%.4f lots below the 0.01 minimum",
                        self.account_id, view.strategy_id, view.lots)
            return "failed"
        side, stop, target = view.real_levels()
        stop = self._round_price(stop)
        target = self._round_price(target)
        client_id = (
            f"xau_pack:{view.strategy_id}:real:{seq}"
            if self.is_primary
            else f"xau_pack:{view.strategy_id}:real:{self.account_id}:{seq}")
        # Persist the id BEFORE sending: if the response is lost, the lookup
        # in reconcile() can still recover the real position instead of
        # leaving it untracked.
        view.extra["real_client_order_id"] = client_id
        view.extra["real_lots"] = real_lots
        # Same late-fill window as the account mirror: a lost reply does not
        # prove the pack's real order failed.
        sent_ms = int(time.time() * 1000)
        view.extra["real_open_sent_ms"] = sent_ms
        view.extra["real_resolve_deadline_ms"] = (
            sent_ms + ACCOUNT_OPEN_GRACE_MS)
        try:
            client.open_order(
                self.config.symbol,
                side,
                real_lots,
                market_type="cfd",
                order_type="market",
                leverage=REAL_CFD_LEVERAGE,
                client_order_id=client_id,
                size_authority="caller",
                sl_price=stop,
                tp_price=target,
            )
        except Exception as exc:  # noqa: BLE001 - sim must keep running
            log.error("REAL mirror open failed for %s: %s",
                      view.strategy_id, exc)
            self._discard_real_client()
            if not _is_ambiguous_open_error(exc):
                # A definitive engine verdict: the order was not placed. Drop
                # the correlation id and the grace so reconcile() does not
                # spend three minutes resolving a rejected open.
                view.extra.pop("real_resolve_deadline_ms", None)
                view.extra.pop("real_client_order_id", None)
                log.warning("REAL mirror %s rejected by engine: %s",
                            view.strategy_id, exc)
                return "failed"
            return "unconfirmed"
        log.warning("REAL mirror open %s %s lots=%s sl=%s tp=%s id=%s",
                    view.strategy_id, side, real_lots, stop, target,
                    client_id)
        return "ok" if self._resolve_real_position(view) == "resolved" \
            else "unconfirmed"

    def _mirror_modify(self, view: PositionView) -> bool:
        """Push the latched real levels; False means reconcile must retry."""
        if not view.real_position_id:
            return True
        _, stop, target = view.real_levels()
        stop = self._round_price(stop)
        target = self._round_price(target)
        ok, _ = self._call_real(
            lambda client: client.modify_sl_tp(view.real_position_id,
                                               sl_price=stop,
                                               tp_price=target))
        if ok:
            log.warning("REAL mirror modify %s %s sl=%s tp=%s",
                        view.strategy_id, view.real_position_id,
                        stop, target)
        return ok

    def _mirror_close(self, view: PositionView) -> bool:
        """Close the real mirror; False means the record must stay tracked."""
        if not view.real_position_id:
            return True
        ok, _ = self._call_real(
            lambda client: client.close_position(view.real_position_id))
        if ok:
            log.warning("REAL mirror close %s %s",
                        view.strategy_id, view.real_position_id)
            return True
        # A close that failed because the position is already gone (venue
        # SL/TP or a manual close) counts as done. Only a successful
        # snapshot is evidence: a failed query proves nothing.
        rows = self._real_positions()
        if rows is not None and not any(
                str(row.get("position_id")) == view.real_position_id
                for row in rows):
            log.info("real mirror %s is already flat; dropping it",
                     view.real_position_id)
            return True
        log.error("REAL mirror close pending for %s (%s)",
                  view.strategy_id, view.real_position_id)
        return False

    # -- reconciliation / external state ---------------------------------

    def reconcile(self) -> None:
        """Reconcile tracked positions with the sim venue and the real mirror.

        Steps per tracked position:
        1. Recover a real position id whose open response was lost.
        2. Retry a real modify that failed while the sim position is open.
        3. Retry a pending real close (and, if it is still open, the sim leg).
        4. A sim position the venue already closed (SL/TP) drops its record,
           but only after the real mirror is confirmed closed.

        A failed sim snapshot is NOT an empty book: the pass is skipped so a
        transport error can never close real positions or delete state.
        """
        rows = self._sim_positions()
        if rows is None:
            log.debug("reconcile skipped: sim position snapshot unavailable")
            return
        by_pid = {str(row.get("position_id")): row for row in rows}
        by_venue = {str(row.get("exchange_position_id")): row
                    for row in rows if row.get("exchange_position_id")}
        changed = False
        for strategy, raw in list(self.state["positions"].items()):
            view = PositionView.from_dict(raw)

            # A record left with the old in-place pending flag (written by an
            # earlier build) moves to the dedicated pending map.
            if view.extra.get("real_close_pending"):
                self._move_to_pending(view)
                changed = True
                continue

            # 1. Recover a real position id whose open response was lost.
            if not view.real_position_id and view.extra.get(
                    "real_client_order_id"):
                if "resolved" == self._resolve_real_position(view):
                    self._store_position(view)
                    changed = True

            # The engine regenerates position ids on restart; find the leg by
            # its stable identity first, or a restored position would read as
            # "flat at the venue" and its real mirror would be closed while
            # the simulated leg is still open (2026-12-10).
            row = self._match_tracked_sim_row(view, by_pid, by_venue, rows)
            if row is not None and self._rebind_view_to_sim_row(view, row):
                self._store_position(view)
                changed = True
            sim_present = row is not None

            # 2. Retry a mirror modify that failed earlier.
            if (sim_present and view.extra.get("real_dirty")
                    and self._retry_due(view)):
                if self._mirror_modify(view):
                    view.extra.pop("real_dirty", None)
                else:
                    self._defer_retry(view)
                self._store_position(view)
                changed = True

            # 3. The venue closed the sim leg (SL/TP): mirror the exit.
            if not sim_present:
                log.info("position %s (%s) is flat at the venue",
                         view.position_id, strategy)
                if not view.real_position_id and view.extra.get(
                        "real_client_order_id"):
                    status = self._resolve_real_position(view)
                    if "unknown" == status:
                        view.extra["real_close_pending"] = True
                        self._move_to_pending(view)
                        changed = True
                        continue
                if view.real_position_id and not self._mirror_close(view):
                    view.extra["real_close_pending"] = True
                    self._defer_retry(view)
                    self._move_to_pending(view)
                    changed = True
                    continue
                self.state["positions"].pop(strategy, None)
                changed = True

        # Pending closes are retried until the real leg is confirmed closed
        # (or absent). The simulated leg, if still open, is retried first.
        for key, raw in list(self.state.get("pending_closes", {}).items()):
            view = PositionView.from_dict(raw)
            if not self._retry_due(view):
                continue

            if not view.real_position_id and view.extra.get(
                    "real_client_order_id"):
                status = self._resolve_real_position(view)
                if "unknown" == status:
                    continue
                if "resolved" == status:
                    self.state["pending_closes"][key] = view.to_dict()

            row = self._match_tracked_sim_row(view, by_pid, by_venue, rows)
            if row is not None and self._rebind_view_to_sim_row(view, row):
                self.state["pending_closes"][key] = view.to_dict()
                changed = True

            if view.position_id in by_pid:
                try:
                    self.sim.close_position(view.position_id)
                    log.warning("SIM retry close %s", view.position_id)
                except Exception as exc:  # noqa: BLE001
                    log.info("sim retry close %s failed: %s",
                             view.position_id, exc)
                    self._defer_retry(view)
                    self.state["pending_closes"][key] = view.to_dict()
                    changed = True
                    continue
                refreshed = self._sim_positions()
                if refreshed is None:
                    continue
                by_pid = {str(row.get("position_id")): row
                          for row in refreshed}
                if view.position_id in by_pid:
                    self._defer_retry(view)
                    self.state["pending_closes"][key] = view.to_dict()
                    changed = True
                    continue

            if view.real_position_id and not self._mirror_close(view):
                self._defer_retry(view)
                self.state["pending_closes"][key] = view.to_dict()
                changed = True
                continue
            self.state["pending_closes"].pop(key, None)
            changed = True

        if changed:
            self._save_state()

    @staticmethod
    def _match_tracked_sim_row(
        view: PositionView,
        by_pid: dict[str, dict[str, Any]],
        by_venue: dict[str, dict[str, Any]],
        rows: list[dict[str, Any]],
    ) -> dict[str, Any] | None:
        """Locate a tracked pack position's simulated leg in a snapshot.

        The engine regenerates position ids on restart, so the id recorded at
        open time is not a reliable key. Preference, strictest first:
        1. the venue id stored when the position was opened;
        2. the engine id, when the process has not restarted;
        3. the entry's client order tag — the engine stores it as the
           position's ``strategy_id`` — which migrates state written before
           the venue id was tracked.
        """
        venue = str(view.extra.get("sim_exchange_position_id") or "")
        if venue and venue in by_venue:
            return by_venue[venue]
        if view.position_id in by_pid:
            return by_pid[view.position_id]
        client_id = str(view.extra.get("client_order_id") or "")
        if client_id:
            matches = [row for row in rows
                       if str(row.get("strategy_id") or "") == client_id]
            if 1 == len(matches):
                return matches[0]
        return None

    @staticmethod
    def _rebind_view_to_sim_row(view: PositionView,
                                row: dict[str, Any]) -> bool:
        """Point a tracked position at the current id of its simulated leg.

        Returns True when anything changed, so the caller can persist it.
        """
        changed = False
        new_pid = str(row.get("position_id") or "")
        if new_pid and new_pid != view.position_id:
            log.warning("pack position %s -> %s after restart",
                        view.position_id, new_pid)
            view.position_id = new_pid
            changed = True
        venue = str(row.get("exchange_position_id") or "")
        if venue and view.extra.get("sim_exchange_position_id") != venue:
            view.extra["sim_exchange_position_id"] = venue
            changed = True
        return changed

    # -- account-level real mirror ---------------------------------------
    #
    # The pack's own positions keep the dedicated mirror above: their real
    # levels derive from the signal and are latched per position. This pass
    # mirrors the REST of the simulated account — the GT team, manual/REPL
    # order flow — so an operator switch means "the real account follows the
    # simulated account", not "the pack mirrors itself".

    def _account_enabled(self) -> bool:
        """True when this account's follow switch is on.

        ``accounts[id].enabled`` is authoritative; a missing entry falls back
        to the legacy rule: the primary "live" account follows (matching
        pre-schema-5 files), every follower account stays off until explicitly
        enabled in the control file.
        """
        entry = self.accounts.get(self.account_id)
        if entry is not None:
            return bool(entry.get("enabled", False))
        return self.is_primary and PRIMARY_ACCOUNT_ID == self.account_id

    def _lot_multiplier(self) -> float:
        """Per-account quantity multiplier; 1.0 when unset or malformed."""
        entry = self.accounts.get(self.account_id)
        if entry is None:
            return 1.0
        try:
            value = float(entry.get("lot_multiplier", 1.0))
        except (TypeError, ValueError):
            return 1.0
        if not math.isfinite(value) or value <= 0.0:
            return 1.0
        return value

    def _real_lots(self, sim_lots: float) -> float | None:
        """Real order quantity for this account, or None when below minimum.

        Gate's TradFi XAUUSD contract accepts 0.01-lot steps with a 0.01-lot
        minimum: the simulated quantity is multiplied by the account's
        lot_multiplier and rounded half-up to the step. A size that still
        rounds below 0.01 is refused instead of silently upsized.
        """
        try:
            raw = float(sim_lots) * self._lot_multiplier()
        except (TypeError, ValueError):
            return None
        if not math.isfinite(raw) or raw <= 0.0:
            return None
        raw_decimal = Decimal(str(raw))
        # Below the venue minimum is refused rather than rounded up: a 0.5x
        # multiplier on a 0.01-lot sim position would otherwise double the
        # operator's intended size to the 0.01 minimum.
        if raw_decimal < LOT_STEP:
            return None
        rounded = raw_decimal.quantize(LOT_STEP, rounding=ROUND_HALF_UP)
        if rounded < Decimal(str(MIN_REAL_LOTS)):
            return None
        return float(rounded)

    def _account_active(self) -> bool:
        """True while this account's switch and any operator switch ask the
        real account to follow.

        A member whose master switch is off never counts, even when its
        ``members`` entry names a real mode: the master switch wins. A disabled
        account never counts either: it behaves like every switch being off
        (existing mirrors still follow to the close; re-enabling re-seeds).
        """
        if not self._account_enabled():
            return False
        return (self.reverse or self.sync_real
                or any("off" != self._member_effective_mode(member)
                       for member in self.member_modes))

    def _member_is_enabled(self, member: str) -> bool:
        """Master switch for one member; only an explicit false disables.

        The map is optional, so a /2 or /3 file (or a control file the Team
        page has not written yet) leaves every member enabled.
        """
        return not (member and self.member_enabled.get(member) is False)

    def _member_is_explicit(self, member: str) -> bool:
        """True when the file carries an explicit policy for this member.

        Either the directional ``members`` entry or the ``members_enabled``
        entry counts: both are operator decisions about that member, so both
        own the arming edge instead of the global pair. This is what stops a
        disabled-then-re-enabled member from back-filling a position that
        opened while it was off.
        """
        return bool(member) and (member in self.member_modes
                                 or member in self.member_enabled)

    def _member_effective_mode(self, member: str) -> str:
        """Effective real-mirror mode for one member name.

        Resolution order:
        0. A disabled account forces "off" for every member.
        1. An explicit ``members_enabled: false`` forces "off" (master wins).
        2. An explicit ``members`` mode wins.
        3. Otherwise the global pair applies (reverse beats sync).
        """
        if not self._account_enabled():
            return "off"
        if not self._member_is_enabled(member):
            return "off"
        explicit = self.member_modes.get(member) if member else None
        if explicit in MIRROR_MODES:
            return explicit
        if self.reverse:
            return "reverse"
        if self.sync_real:
            return "sync"
        return "off"

    def _member_mode(self, row: dict[str, Any]) -> str:
        """Effective real-mirror mode for one simulated position.

        "off" means the row must not be mirrored, and an existing mirror
        keeps following it to the close.
        """
        member = _member_of_strategy(str(row.get("strategy_id") or ""))
        return self._member_effective_mode(member)

    def _round_price(self, price: float) -> float:
        """Quantize one real-order price level to the symbol's price tick.

        Strategy levels are raw floats (ATR multiples, reflected levels) that
        Gate's position-modify endpoint rejects when off-tick — the whole
        PUT fails with HTTP 400 INVALID_ARGUMENT, including a valid stop.
        Rounding here (once, before the level is persisted or sent) keeps
        order create, modify and the venue echo in agreement. A zero level is
        the "no stop/target" sentinel and stays zero.
        """
        tick = self.config.price_tick
        if (price == 0.0 or not math.isfinite(price)
                or not math.isfinite(tick) or tick <= 0.0):
            return price
        steps = (Decimal(str(price)) / Decimal(str(tick))).quantize(
            Decimal("1"), rounding=ROUND_HALF_UP)
        return float(steps * Decimal(str(tick)))

    def _account_levels(self, row: dict[str, Any], reversed_: bool
                        ) -> tuple[str, float, float]:
        """Real side/stop/target for one simulated position row.

        The simulated row already carries its native levels (``sl_price`` /
        ``tp_price``). Reversing opens the opposite side with both levels
        reflected around the entry — the same transformation the pack's own
        mirror applies to its signals. Levels are rounded to the price tick
        so every real order carries venue-valid prices.
        """
        side = str(row.get("side") or "buy")
        entry = float(row.get("entry_price") or 0.0)
        sl = float(row.get("sl_price") or 0.0)
        tp = float(row.get("tp_price") or 0.0)
        if not reversed_:
            return side, self._round_price(sl), self._round_price(tp)
        return (
            "sell" if side == "buy" else "buy",
            self._round_price(mapping.reflection(sl, entry))
            if sl > 0.0 else 0.0,
            self._round_price(mapping.reflection(tp, entry))
            if tp > 0.0 else 0.0,
        )

    @staticmethod
    def _account_retry_due(rec: dict[str, Any]) -> bool:
        """True when a previously failed real action may be retried."""
        return int(time.time() * 1000) >= int(rec.get("retry_next_ms") or 0)

    @staticmethod
    def _account_defer(rec: dict[str, Any]) -> None:
        """Back off a failed real action for REAL_RETRY_INTERVAL_MS."""
        rec["retry_next_ms"] = int(time.time() * 1000) + \
            REAL_RETRY_INTERVAL_MS

    @staticmethod
    def _account_defer_open(rec: dict[str, Any], attempt: int) -> None:
        """Back off a transient open retry (5 s doubling, capped at 60 s)."""
        delay_ms = min(ACCOUNT_OPEN_RETRY_MAX_MS,
                       REAL_RETRY_INTERVAL_MS * (2 ** min(attempt, 4)))
        rec["retry_next_ms"] = int(time.time() * 1000) + delay_ms

    @staticmethod
    def _is_manual_hedge_row(row: dict[str, Any]) -> bool:
        """True when a real position is an operator-recorded manual hedge.

        The engine publishes both the origin tag and an explicit boolean; the
        tag is authoritative when present, the boolean covers older engines
        that still serialise it. The mirror treats such a row as untouchable:
        it is not a mirror leg, and adopting it would modify or close the
        operator's hedge.
        """
        return (str(row.get("origin") or "") == "hedge"
                or bool(row.get("manual_hedge")))

    @classmethod
    def _manual_hedge_ids(cls, rows: list[dict[str, Any]] | None) -> set[str]:
        """Venue identity of every manual hedge in a real-book snapshot.

        Only the exchange position id is included. Engine-local position ids
        are regenerated on every engine restart (``XAUUSD_Buy_sync`` moves
        between rows when a new same-side lot appears), so a stale local id on
        a mirror record could name the hedge in the new run and make the
        mirror abandon its own leg. The exchange id is stable.
        """
        ids: set[str] = set()
        for row in rows or []:
            if not cls._is_manual_hedge_row(row):
                continue
            value = str(row.get("exchange_position_id") or "")
            if value:
                ids.add(value)
        return ids

    def _real_hedge_ids(self) -> set[str] | None:
        """Cached manual-hedge identities, or None when the book is unreadable.

        The cache exists because _account_sync runs once per mirrored leg per
        poll; an uncached get_positions there would double the mirror's REST
        traffic. A failed read returns None (callers fail closed, leaving the
        engine's own hard guards as the last line of defence).
        """
        now_ms = int(time.time() * 1000)
        cached = getattr(self, "_hedge_ids_cache", None)
        if cached is not None and now_ms - cached[0] < REAL_HEDGE_TTL_MS:
            return cached[1]
        rows = self._real_positions()
        if rows is None:
            return None
        ids = self._manual_hedge_ids(rows)
        self._hedge_ids_cache = (now_ms, ids)
        return ids

    def _unclaimed_real_ids(self, rec: dict[str, Any]) -> set[str]:
        """Real ids already referenced by another account-mirror record.

        The unique-fingerprint fallback must never adopt a position another
        mirror record already owns: two members can hold the same side and
        lot size, and the second record would otherwise repoint its SL/TP at
        the first position and close it with the wrong leg (2026-12-11
        review).
        """
        claimed: set[str] = set()
        for other in (self.state.get("account_mirror") or {}).values():
            if other is rec:
                continue
            for field in ("real_position_id", "real_exchange_position_id"):
                value = str(other.get(field) or "")
                if value:
                    claimed.add(value)
        return claimed

    @staticmethod
    def _open_time_matches(rec: dict[str, Any],
                           row: dict[str, Any]) -> bool:
        """True when a fingerprint candidate opened around our send time.

        A venue row without an open_time cannot be checked and is left to the
        other guards; a row that reports a time far from our send is a
        different position and must not be adopted.
        """
        sent = int(rec.get("open_sent_ms") or 0)
        opened = row.get("open_time")
        if not sent or opened is None:
            return True
        try:
            return abs(int(opened) - sent) <= OPEN_TIME_TOLERANCE_MS
        except (TypeError, ValueError):
            return True

    def _account_resolve(self, rec: dict[str, Any]) -> str:
        """Recover the real position id of a mirror whose open may have landed.

        Returns "resolved" (id stored), "absent" (a successful snapshot shows
        no real position carrying this client_order_id) or "unknown" (no
        connection, or the lookup throttle has not elapsed).
        """
        client_id = str(rec.get("client_order_id") or "")
        if not client_id:
            return "absent"
        now_ms = int(time.time() * 1000)
        if now_ms < int(rec.get("resolve_next_ms") or 0):
            return "unknown"
        client = self.connect_real(force=True)
        if client is None:
            return "unknown"
        try:
            rows = list((client.get_positions() or {}).get("positions") or [])
        except Exception as exc:  # noqa: BLE001 - retried on a later poll
            log.warning("account mirror position lookup failed: %s", exc)
            self._discard_real_client()
            rec["resolve_next_ms"] = now_ms + REAL_RESOLVE_RETRY_MS
            return "unknown"
        # Operator-recorded manual hedges are never mirror legs. Excluding
        # them from every match path here also keeps the direct strategy-id
        # and exchange-id fallbacks from claiming one.
        hedge_ids = self._manual_hedge_ids(rows)
        matches = [row for row in rows
                   if str(row.get("strategy_id") or "").startswith(client_id)
                   and str(row.get("position_id") or "") not in hedge_ids
                   and str(row.get("exchange_position_id") or "")
                   not in hedge_ids]
        # The engine rebuilds its local position ids on restart and an
        # imported exchange position loses the client tag, so the strategy-id
        # match above goes blind. The EXCHANGE position id survives both, so
        # fall back to it before declaring the mirror absent (otherwise a
        # restart would orphan the real leg).
        exchange_id = str(rec.get("real_exchange_position_id") or "")
        if not matches and exchange_id:
            matches = [row for row in rows
                       if str(row.get("exchange_position_id") or "")
                       == exchange_id
                       and str(row.get("position_id") or "") not in hedge_ids
                       and str(row.get("exchange_position_id") or "")
                       not in hedge_ids]
        # Last resort: the engine rebuilds local ids on restart and a CFD fill
        # stores the opening ORDER ticket, not the venue position-record id.
        # Adopt the single same-symbol/side/lots position; an ambiguous book
        # (two strategies holding the same side and size) is left alone.
        if not matches:
            reversed_ = bool(rec.get("reversed", False))
            want_side = str(rec.get("side") or "")
            if reversed_:
                want_side = "sell" if want_side == "buy" else "buy"
            want_lots = float(rec.get("real_lots")
                              or rec.get("lots") or 0.0)
            claimed = self._unclaimed_real_ids(rec) | hedge_ids
            candidates = [
                row for row in rows
                if str(row.get("symbol") or "") == self.config.symbol
                and str(row.get("side") or "") == want_side
                and abs(float(row.get("quantity") or 0.0) - want_lots) < 1e-9
                and str(row.get("position_id") or "") not in claimed
                and str(row.get("exchange_position_id") or "") not in claimed
                and self._open_time_matches(rec, row)
            ]
            if len(candidates) == 1:
                log.warning(
                    "account mirror %s adopted the only matching real position",
                    client_id)
                matches = candidates
        if matches:
            rec["real_position_id"] = str(matches[-1].get("position_id") or "")
            rec["real_exchange_position_id"] = str(
                matches[-1].get("exchange_position_id") or "") or exchange_id
            # The open carried real_sl/real_tp. If the venue already shows
            # them, record them as applied so the first _account_sync does
            # not issue a redundant modify (2026-12-11 400-loop).
            want_sl = float(rec.get("real_sl") or 0.0)
            want_tp = float(rec.get("real_tp") or 0.0)
            have_sl = float(matches[-1].get("sl_price") or 0.0)
            have_tp = float(matches[-1].get("tp_price") or 0.0)
            if (want_sl and want_tp
                    and abs(have_sl - want_sl) < 1e-9
                    and abs(have_tp - want_tp) < 1e-9):
                rec["applied_sl"], rec["applied_tp"] = want_sl, want_tp
            rec.pop("resolve_next_ms", None)
            log.warning("account mirror resolved %s -> real position %s",
                        client_id, rec["real_position_id"])
            return "resolved"
        rec["resolve_next_ms"] = now_ms + REAL_RESOLVE_RETRY_MS
        # A timed-out open can land seconds later. Only after the grace window
        # does an empty book prove the order never landed; until then keep the
        # record pending so the late fill is adopted instead of ignored
        # (2026-12-11: pp-756 landed 12 s after the timeout, was marked
        # absent, and lost 6.96 USD unmanaged against 0.96 USD of sim risk).
        deadline = int(rec.get("resolve_deadline_ms") or 0)
        if deadline and now_ms < deadline:
            return "unknown"
        return "absent"

    @staticmethod
    def _sim_identity(row: dict[str, Any]) -> str:
        """Stable identity of one simulated position across engine restarts.

        The engine's in-memory position ids are regenerated when the process
        restarts (a restored position comes back as ``XAUUSD_Buy_1``,
        whatever it was called before), so they cannot key mirror state that
        must survive a restart. The paper venue's ``exchange_position_id`` is
        persisted with the venue state and does survive. Rows without one
        (legacy or test doubles) fall back to the engine id.
        """
        return str(row.get("exchange_position_id")
                   or row.get("position_id") or "")

    def _account_open(self, row: dict[str, Any], *,
                      attempt: int = 0) -> dict[str, Any]:
        """Place the real mirror for one pack-unowned simulated position.

        ``attempt`` counts earlier transient failures for this same simulated
        leg (0 = first try). A retry uses a fresh correlation id because the
        engine's idempotency cache pins a rejected POST for its TTL; reusing
        the id would replay the cached rejection instead of submitting.
        """
        # Key the record and the correlation id by the STABLE identity: a
        # restart regenerates the engine position id, and a record keyed by
        # it would read the restored leg as closed and flatten a real
        # position that is still mirrored (2026-12-10 incident).
        mode = self._member_mode(row)
        if "off" == mode:
            # Defensive: the caller filters off-mode rows, but an explicit
            # ignore record here keeps a mis-routed call from placing a real
            # order the operator disabled.
            return {"ignored": True}
        reversed_ = "reverse" == mode
        sim_id = self._sim_identity(row)
        side, sl, tp = self._account_levels(row, reversed_)
        rec: dict[str, Any] = {
            "strategy_id": str(row.get("strategy_id") or ""),
            "side": str(row.get("side") or "buy"),
            "lots": float(row.get("quantity") or 0.0),
            "reversed": reversed_,
            "real_sl": sl,
            "real_tp": tp,
            # Stored so a restart can match the record to the restored row
            # even if the venue id ever changes.
            "sim_exchange_position_id": str(
                row.get("exchange_position_id") or ""),
        }
        if sl <= 0.0:
            # Caller-authoritative CFD opens must carry an exchange-native
            # stop (protection floor); without one the engine refuses them,
            # so the mirror would only retry forever.
            log.warning("account mirror %s skipped [%s]: no stop-loss to "
                        "mirror", sim_id, self.account_id)
            rec["ignored"] = True
            return rec
        real_lots = self._real_lots(rec["lots"])
        if real_lots is None:
            reason = (f"lot_multiplier leaves {rec['lots']} lots below the "
                      "0.01 lot minimum")
            log.warning("account mirror %s skipped [%s]: %s", sim_id,
                        self.account_id, reason)
            rec["ignored"] = True
            rec["ignore_reason"] = reason
            return rec
        rec["real_lots"] = real_lots
        client = self.connect_real(force=True)
        if client is None:
            self._account_defer(rec)
            return rec
        base_id = (f"sim_mirror:{sim_id}" if self.is_primary
                   else f"sim_mirror:{self.account_id}:{sim_id}")
        client_id = base_id if attempt <= 0 else f"{base_id}:r{attempt}"
        # Persist the id BEFORE sending: a lost response is recovered by
        # reconcile from the real position book, keyed on this id.
        rec["client_order_id"] = client_id
        # A lost reply may still be in flight (see ACCOUNT_OPEN_GRACE_MS).
        sent_ms = int(time.time() * 1000)
        rec["open_sent_ms"] = sent_ms
        rec["resolve_deadline_ms"] = sent_ms + ACCOUNT_OPEN_GRACE_MS
        # Persist before the blocking call: a crash while open_order waits
        # must not lose the correlation id, or the restart would submit a
        # second real leg under the same deterministic client id.
        self.state["account_mirror"][sim_id] = rec
        self._save_state()
        try:
            client.open_order(
                self.config.symbol,
                side,
                real_lots,
                market_type="cfd",
                order_type="market",
                leverage=REAL_CFD_LEVERAGE,
                client_order_id=client_id,
                size_authority="caller",
                sl_price=sl,
                tp_price=tp,
                # The correlation id above names the mirror, not the strategy
                # that caused the position: carry the simulated leg's
                # attribution (e.g. ``xau_team:<member>:<seq>``) so the live
                # engine can show which strategy opened it.
                attribution=rec.get("strategy_id") or None,
            )
        except Exception as exc:  # noqa: BLE001 - the sim must keep running
            log.error("account REAL mirror open failed for %s (%s) [%s]: %s",
                      sim_id, rec.get("strategy_id"), self.account_id, exc)
            self._discard_real_client()
            # A transport failure that may have been delivered (client
            # timeout, dropped socket, or the engine's 9107) must defer so
            # _account_resolve can adopt a late fill from the real book.
            if _is_ambiguous_open_error(exc):
                self._account_defer(rec)
                return rec
            # A rate limit / engine-busy verdict proves the order was NOT
            # placed, yet the same call can succeed shortly. Keep the leg
            # retryable while the simulated position stays open instead of
            # permanently ignoring it (2026-12-18: Gate's HTTP 400
            # REPEAT_REQUEST made the primary skip pp-1362 forever).
            if _is_transient_open_error(exc):
                rec.pop("client_order_id", None)
                rec.pop("open_sent_ms", None)
                rec.pop("resolve_deadline_ms", None)
                rec["open_retry_count"] = attempt + 1
                rec["ignore_reason"] = ""
                self._account_defer_open(rec, attempt)
                log.warning(
                    "account REAL mirror %s deferred after transient error "
                    "[%s]: %s", sim_id, self.account_id, exc)
                return rec
            # Only a definitive engine verdict may ignore the record: the
            # order was NOT placed, and retro-opening an old simulated leg at
            # a moved price with stale SL/TP would violate the "only new
            # opens" rule.
            rec["ignored"] = True
            rec["ignore_reason"] = f"rejected by engine: {exc}"
            log.warning("account REAL mirror %s ignored [%s]: %s",
                        sim_id, self.account_id, exc)
            return rec
        log.warning("account REAL mirror open %s %s lots=%s (sim %s) "
                    "sl=%s tp=%s id=%s account=%s",
                    rec.get("strategy_id"), side, real_lots, rec["lots"],
                    sl, tp, client_id, self.account_id)
        rec["applied_sl"] = sl
        rec["applied_tp"] = tp
        if "resolved" != self._account_resolve(rec):
            self._account_defer(rec)
        return rec

    def _account_sync(self, rec: dict[str, Any],
                      row: dict[str, Any]) -> bool:
        """Keep one mirrored real position in step with its simulated leg."""
        changed = False
        if not rec.get("client_order_id") and not rec.get("real_position_id"):
            # The open never reached the real client (no connection at the
            # time) or failed transiently (rate limit / busy). Retry it, but
            # only while this member's effective mode still asks for a real
            # order. ``open_retry_count`` carries the backoff attempt across
            # _account_open calls.
            if "off" != self._member_mode(row) and self._account_retry_due(rec):
                fresh = self._account_open(
                    row, attempt=int(rec.get("open_retry_count") or 0))
                rec.clear()
                rec.update(fresh)
                return True
            return False
        if not rec.get("real_position_id"):
            resolved = self._account_resolve(rec)
            if "resolved" == resolved:
                changed = True
            elif "absent" == resolved:
                # A successful real-book snapshot proves the open never
                # landed (for example a lost reply whose order the engine
                # rejected). Never retro-open the old simulation leg; mark
                # the record ignored so it stops querying and the sim/real
                # divergence is explicit instead of silently retrying.
                rec["ignored"] = True
                rec["ignore_reason"] = "real order absent from the book"
                log.warning(
                    "account REAL mirror %s ignored [%s]: real order absent",
                    rec.get("sim_exchange_position_id")
                    or rec.get("strategy_id"),
                    self.account_id)
                changed = True
        reversed_ = bool(rec.get("reversed", False))
        _, sl, tp = self._account_levels(row, reversed_)
        rec["real_sl"], rec["real_tp"] = sl, tp
        real_id = str(rec.get("real_position_id") or "")
        if not real_id:
            return changed
        # Operator manual hedges are untouchable. This can only be hit by a
        # record adopted by an older build, but releasing custody here is what
        # keeps a stale mirror from rewriting the hedge's stops every poll.
        hedge_ids = self._real_hedge_ids()
        hedge_exchange_id = str(rec.get("real_exchange_position_id") or "")
        if hedge_ids and (real_id in hedge_ids
                          or (hedge_exchange_id
                              and hedge_exchange_id in hedge_ids)):
            log.warning(
                "account REAL mirror %s points at a manual hedge %s; "
                "releasing custody",
                rec.get("sim_exchange_position_id") or rec.get("strategy_id"),
                real_id)
            rec["ignored"] = True
            rec["ignore_reason"] = "operator manual hedge"
            rec["real_position_id"] = ""
            return True
        if (sl, tp) == (rec.get("applied_sl"), rec.get("applied_tp")):
            return changed
        if not self._account_retry_due(rec):
            return changed
        ok, _ = self._call_real(
            lambda client: client.modify_sl_tp(real_id, sl_price=sl,
                                               tp_price=tp))
        if ok:
            rec["applied_sl"], rec["applied_tp"] = sl, tp
            log.warning("account REAL mirror modify %s sl=%s tp=%s account=%s",
                        real_id, sl, tp, self.account_id)
        else:
            # A 400 on modify is usually the venue's id/semantics, not a
            # stale engine id. Keeping the id avoids the 5 s resolve/modify
            # churn (2026-12-11); clear it only when the real book no longer
            # carries the position (a restart rebuilt its local id).
            rows = self._real_positions()
            if rows is not None:
                exchange_id = str(rec.get("real_exchange_position_id") or "")
                current = next(
                    (row for row in rows
                     if str(row.get("position_id") or "") == real_id
                     or (exchange_id
                         and str(row.get("exchange_position_id") or "")
                         == exchange_id)),
                    None)
                if current is None:
                    rec["real_position_id"] = ""
                else:
                    new_id = str(current.get("position_id") or "")
                    if new_id and new_id != real_id:
                        # The engine rebuilt its local id across a restart:
                        # retry against the id the book carries now instead
                        # of re-resolving from scratch.
                        rec["real_position_id"] = new_id
                        log.warning(
                            "account real mirror %s -> %s after restart",
                            real_id, new_id)
            self._account_defer(rec)
        return True

    def _account_close(self, rec: dict[str, Any]) -> bool:
        """Close one real mirror after its simulated leg disappeared.

        Returns True when the record may be dropped (closed, or proven never
        placed) and False when it must stay for a later retry.
        """
        if not rec.get("real_position_id") and rec.get("client_order_id"):
            status = self._account_resolve(rec)
            if "unknown" == status:
                return False
            if "absent" == status:
                # The open was definitively never placed (or already gone).
                return True
        real_id = str(rec.get("real_position_id") or "")
        if not real_id:
            return True
        # Never close an operator-recorded manual hedge. Dropping the record
        # is correct here: the hedge belongs to the operator, not the mirror.
        hedge_ids = self._real_hedge_ids()
        hedge_exchange_id = str(rec.get("real_exchange_position_id") or "")
        if hedge_ids and (real_id in hedge_ids
                          or (hedge_exchange_id
                              and hedge_exchange_id in hedge_ids)):
            log.warning(
                "account REAL mirror %s pointed at a manual hedge %s; "
                "leaving it untouched",
                rec.get("sim_exchange_position_id") or rec.get("strategy_id"),
                real_id)
            return True
        if not self._account_retry_due(rec):
            return False
        ok, _ = self._call_real(lambda client: client.close_position(real_id))
        if ok:
            log.warning("account REAL mirror close %s", real_id)
            return True
        rows = self._real_positions()
        if rows is not None:
            hedge_ids = self._manual_hedge_ids(rows)
            current = next(
                (row for row in rows
                 if str(row.get("position_id")) == real_id), None)
            exchange_id = str(rec.get("real_exchange_position_id") or "")
            if current is None and exchange_id:
                current = next(
                    (row for row in rows
                     if str(row.get("exchange_position_id") or "")
                     == exchange_id), None)
            if current is not None and (
                    str(current.get("position_id") or "") in hedge_ids
                    or str(current.get("exchange_position_id") or "")
                    in hedge_ids):
                log.warning(
                    "account REAL mirror %s resolved onto a manual hedge; "
                    "leaving it untouched", real_id)
                return True
            if current is None:
                # Last resort: a restart rewrites a restored CFD position's
                # local id and drops the client attribution (origin=manual).
                # If the exchange id was never captured at open, both keys go
                # blind; adopt the single same-symbol/side/lots position and
                # close it instead of dropping the record and leaving an
                # unmanaged real leg behind (2026-12-11 XAUUSD_Sell_sync).
                reversed_ = bool(rec.get("reversed", False))
                want_side = str(rec.get("side") or "")
                if reversed_:
                    want_side = "sell" if want_side == "buy" else "buy"
                want_lots = float(rec.get("real_lots")
                              or rec.get("lots") or 0.0)
                claimed = self._unclaimed_real_ids(rec) | hedge_ids
                candidates = [
                    row for row in rows
                    if str(row.get("symbol") or "") == self.config.symbol
                    and str(row.get("side") or "") == want_side
                    and abs(float(row.get("quantity") or 0.0) - want_lots)
                    < 1e-9
                    and str(row.get("position_id") or "") not in claimed
                    and str(row.get("exchange_position_id") or "")
                    not in claimed
                    and self._open_time_matches(rec, row)
                ]
                if len(candidates) == 1:
                    current = candidates[0]
                    log.warning(
                        "account real mirror %s adopted the only matching "
                        "real position %s for the close",
                        real_id, current.get("position_id"))
            if current is None:
                log.info("account real mirror %s is already flat; dropping it",
                         real_id)
                return True
            new_id = str(current.get("position_id") or "")
            if new_id and new_id != real_id:
                # The engine rebuilt its local id across a restart. Retry the
                # close immediately against the id the book carries now
                # instead of deferring 5 s (2026-12-17: the defer doubled the
                # end-to-end mirror-close latency after every restart).
                log.warning("account real mirror %s -> %s after restart",
                            real_id, new_id)
                rec["real_position_id"] = new_id
                rec["real_exchange_position_id"] = (
                    str(current.get("exchange_position_id") or "")
                    or exchange_id)
                ok_retry, _ = self._call_real(
                    lambda client: client.close_position(new_id))
                if ok_retry:
                    log.warning("account REAL mirror close %s", new_id)
                    return True
        self._account_defer(rec)
        return False

    def reconcile_account(self) -> None:
        """Mirror every simulated position the pack does not own onto real.

        Rules:
        1. Only new opens are mirrored: arming a switch (or the first pass
           after a restart that finds it armed) seeds the positions already
           open as ignored. Flipping a switch never retro-opens.
        2. A failed sim snapshot is not an empty book: the pass is skipped so
           a transport error can never close real positions or drop state.
        3. Pack-owned positions are skipped here; their dedicated mirror
           path above owns them.
        4. Records are keyed by the simulated leg's STABLE identity (the
           venue's exchange_position_id), never by the engine's in-memory
           position id: the engine regenerates those on restart, and a
           record keyed by one would read the restored leg as closed and
           flatten a real position that is still mirrored (2026-12-10).
        5. Per-member overrides: an explicit ``members`` mode arms that
           member independently of the globals (even while both globals are
           off). "off" skips a member's new opens; mirrors that already
           exist keep following their simulated legs to the close.
        6. Per-member master switch (``members_enabled``): an explicit
           false behaves exactly like "off" for the arming edge, so a
           disabled member is disarmed and re-enabling it re-seeds the
           positions that were open meanwhile instead of back-filling them.
        """
        active = self._account_active()
        mirrors: dict[str, Any] = self.state.setdefault("account_mirror", {})
        if not active and not mirrors:
            # Nothing is mirrored and nothing is open, so every persisted
            # arming flag is stale. Clear both: otherwise a member re-enabled
            # after an off period would skip its no-retro seeding and open a
            # real order for a position that was live while it was disabled
            # (2026-12-10 review).
            if (self.state.get("account_mirror_armed")
                    or self.state.get("member_armed")):
                self.state["account_mirror_armed"] = False
                self.state["member_armed"] = []
                self._save_state()
            return
        rows = self._sim_positions()
        if rows is None:
            log.debug("account mirror skipped: sim snapshot unavailable")
            return
        # Index the book twice: stable identities drive every decision, the
        # engine ids are kept only to migrate records written by older
        # builds (or keyed before this fix).
        by_key: dict[str, dict[str, Any]] = {}
        by_pid: dict[str, dict[str, Any]] = {}
        for row in rows:
            key = self._sim_identity(row)
            if key:
                by_key[key] = row
            pid = str(row.get("position_id") or "")
            if pid:
                by_pid[pid] = row
        changed = self._rekey_account_mirrors(mirrors, by_key, by_pid)

        # Global off -> on edge (unchanged semantics): seed the whole book so
        # a global switch never retro-opens. This only tracks the GLOBAL pair;
        # an explicit member mode must not consume the global edge, or a later
        # global-on would back-fill instead of seeding.
        global_on = self._account_enabled() and (self.reverse or self.sync_real)
        if global_on and not self.state.get("account_mirror_armed"):
            for key, row in by_key.items():
                member = _member_of_strategy(str(row.get("strategy_id") or ""))
                if member and self._member_is_explicit(member):
                    # An explicit member policy owns its own arming edge
                    # below. Seeding here would swallow a fresh open of a
                    # member that is already armed (2026-12-10 review). A
                    # ``members_enabled`` entry counts as explicit policy so
                    # a disabled member is seeded when it is re-enabled.
                    continue
                rec = mirrors.get(key)
                deferred = (rec is not None
                            and not rec.get("ignored")
                            and not rec.get("client_order_id")
                            and not rec.get("real_position_id"))
                if deferred:
                    # A deferred open (client unreachable / transient
                    # rejection) from the earlier on-window never reached the
                    # account. Re-arming must not turn it into a real order
                    # after the switch spent time off — the member path below
                    # has the same rule.
                    mirrors[key] = {"ignored": True}
                else:
                    mirrors.setdefault(key, {"ignored": True})
            self.state["account_mirror_armed"] = True
            changed = True
        elif not global_on and self.state.get("account_mirror_armed"):
            # Persist the off state: otherwise a restart while the switch is
            # off would load a stale "armed" flag and the next arming would
            # skip the no-retro seeding.
            self.state["account_mirror_armed"] = False
            changed = True

        # Per-member arming. An explicit on-mode arms the member once seen —
        # even with an empty book, so the member's first trade mirrors — and
        # every row it already holds becomes an ignored record (a setting
        # change never retro-opens). An explicit off or a members_enabled
        # false disarms it, so turning it back on re-seeds instead of
        # back-filling. The armed set is persisted to keep that rule across
        # restarts.
        armed = {str(member) for member in (self.state.get("member_armed") or [])}
        # A member that disappears from both maps (entry removed, or dropped
        # as invalid) inherits the globals again. Its stale arming flag must
        # not survive, or re-adding it would skip the no-retro seeding.
        for member in list(armed):
            if not self._member_is_explicit(member):
                armed.discard(member)
                changed = True
        # The master-switch map can name a member the directional map never
        # mentions (it then inherits the globals), so walk the union.
        for member in sorted(set(self.member_modes) | set(self.member_enabled)):
            mode = self._member_effective_mode(member)
            if "off" == mode:
                # Disabled now: drop the arming flag so the next enable
                # re-seeds every position that opened in the meantime.
                if member in armed:
                    armed.discard(member)
                    changed = True
                continue
            if member in armed:
                continue
            for row in rows:
                if _member_of_strategy(str(row.get("strategy_id") or "")) != member:
                    continue
                key = self._sim_identity(row)
                if not key:
                    continue
                rec = mirrors.get(key)
                deferred = (rec is not None
                            and not rec.get("ignored")
                            and not rec.get("client_order_id")
                            and not rec.get("real_position_id"))
                if deferred:
                    # A deferred open (the real client was unreachable) from an
                    # earlier on-window never reached the account. Arming
                    # again must not turn it into a real order after the
                    # member spent time disabled (2026-12-10 review).
                    mirrors[key] = {"ignored": True}
                else:
                    mirrors.setdefault(key, {"ignored": True})
            armed.add(member)
            changed = True
        if sorted(armed) != sorted(self.state.get("member_armed") or []):
            self.state["member_armed"] = sorted(armed)
            changed = True

        # Pack-owned positions are excluded by engine id AND stable identity:
        # the pack's book has its own mirror path, and the two books must
        # never both claim the same venue position.
        owned: set[str] = set()
        for raw in self.state["positions"].values():
            owned.add(str(raw.get("position_id") or ""))
            owned.add(str((raw.get("extra") or {})
                          .get("sim_exchange_position_id") or ""))
        for raw in (self.state.get("pending_closes") or {}).values():
            owned.add(str(raw.get("position_id") or ""))
            owned.add(str((raw.get("extra") or {})
                          .get("sim_exchange_position_id") or ""))
        owned.discard("")

        if active:
            global_armed = bool(self.state.get("account_mirror_armed"))
            for key, row in by_key.items():
                pid = str(row.get("position_id") or "")
                if not key or key in owned or pid in owned or key in mirrors:
                    continue
                if self._is_manual_hedge_row(row):
                    # A simulated leg can never be the operator's real hedge;
                    # defensive only, but never mirror it if one is tagged.
                    continue
                if "off" == self._member_mode(row):
                    continue
                member = _member_of_strategy(str(row.get("strategy_id") or ""))
                if member and self._member_is_explicit(member):
                    # Explicit policy: only an armed member opens. The arming
                    # pass above guarantees a newly enabled member is armed
                    # and its pre-existing rows are ignored records.
                    if member not in armed:
                        continue
                elif not global_armed:
                    continue
                mirrors[key] = self._account_open(row)
                changed = True

        for key, rec in list(mirrors.items()):
            if rec.get("ignored"):
                if key not in by_key:
                    mirrors.pop(key, None)
                    changed = True
                continue
            row = by_key.get(key)
            if row is not None:
                changed |= self._account_sync(rec, row)
            elif self._account_close(rec):
                mirrors.pop(key, None)
                changed = True

        if changed:
            self._save_state()

    def _rekey_account_mirrors(
        self,
        mirrors: dict[str, Any],
        by_key: dict[str, dict[str, Any]],
        by_pid: dict[str, dict[str, Any]],
    ) -> bool:
        """Move mirror records onto the simulated leg's stable identity.

        Two kinds of drift are repaired, in order:
        1. A record keyed by the engine position id whose leg is still in the
           book: adopt the venue id as the key.
        2. A record whose leg was restored under a new engine id after a
           restart: match the restored row by the venue id stored at open
           time (``sim_exchange_position_id``), or — for records written
           before that field existed — by the unique
           (strategy_id, side, lots) fingerprint.

        Records that cannot be matched stay untouched; only then does the
        caller treat them as genuinely closed.
        """
        changed = False
        claimed = set(mirrors)
        for key, rec in list(mirrors.items()):
            if key in by_key:
                continue  # already keyed by the stable identity
            row = by_pid.get(key)
            if row is None:
                row = self._find_restored_sim_row(rec, by_key, claimed)
            if row is None:
                continue
            new_key = self._sim_identity(row)
            if not new_key or new_key == key or new_key in mirrors:
                continue
            mirrors[new_key] = mirrors.pop(key)
            rec["sim_exchange_position_id"] = str(
                row.get("exchange_position_id") or "")
            claimed.discard(key)
            claimed.add(new_key)
            log.warning("account mirror %s -> %s after restart", key, new_key)
            changed = True
        return changed

    @staticmethod
    def _find_restored_sim_row(
        rec: dict[str, Any],
        by_key: dict[str, dict[str, Any]],
        claimed: set[str],
    ) -> dict[str, Any] | None:
        """Match a mirror record to its restored simulated position.

        The venue id stored at open time is authoritative; records written
        before it existed fall back to the (strategy_id, side, lots)
        fingerprint — the strategy id carries the entry sequence, so two
        entries of one strategy stay distinct. A row already claimed by
        another record is never matched twice: binding one real leg to two
        sim records is worse than treating the record as closed.
        """
        venue = str(rec.get("sim_exchange_position_id") or "")
        if venue and venue in by_key and venue not in claimed:
            return by_key[venue]
        strategy = str(rec.get("strategy_id") or "")
        side = str(rec.get("side") or "")
        lots = float(rec.get("lots") or 0.0)
        if not strategy:
            return None
        matches = [
            row for key, row in by_key.items()
            if key not in claimed
            and str(row.get("strategy_id") or "") == strategy
            and str(row.get("side") or "") == side
            and abs(float(row.get("quantity") or 0.0) - lots) < 1e-9
        ]
        return matches[0] if 1 == len(matches) else None

    def write_external_state(self) -> dict[str, Any]:
        price, stamp = self._last_price()
        now_ms = int(time.time() * 1000)
        age_ms = now_ms - (stamp or 0)
        account = {}
        try:
            account = self.sim.call("get_account", {}) or {}
        except Exception as exc:  # noqa: BLE001
            log.debug("get_account failed: %s", exc)
        cfd = account.get("cfd") or {}
        paper = account.get("paper") or {}
        balance = float(cfd.get("total") or paper.get("cash_usdt") or 0.0)
        equity = float(cfd.get("total") or paper.get("equity_usdt") or 0.0)

        snapshot = self._sim_positions()
        if snapshot is None:
            # Keep the last published file: reporting an empty book on a
            # transport error would tell the pack every position is gone.
            log.debug("external_state not written: sim snapshot unavailable")
            return {}
        rows = {str(row.get("position_id")): row for row in snapshot}
        positions = []
        for raw in self.state["positions"].values():
            view = PositionView.from_dict(raw)
            row = rows.get(view.position_id) or {}
            actual_pnl = float(row.get("unrealized_pnl") or 0.0)
            positions.append(view.external_state_row(actual_pnl))

        payload = {
            "schema": EXTERNAL_STATE_SCHEMA,
            "updated_at": mapping.now_tz().isoformat(timespec="seconds"),
            "balance_usdt": balance,
            "equity_usdt": equity,
            "last_price": price or 0.0,
            "last_price_age_ms": age_ms if stamp else 10**9,
            "engine_running": bool(self.sim is not None),
            "market_open": bool(stamp and age_ms <= self.config.max_mark_age_ms),
            "last_processed_signal_id":
                self.state.get("last_processed_signal_id") or "",
            "recent_signal_ids": (self.state.get("processed") or [])[-20:],
            "positions": positions,
        }
        _atomic_write(self.config.sim_data_dir / "external_state.json",
                      payload)
        return payload

    # -- loops -----------------------------------------------------------

    def run_once(self) -> list[dict[str, Any]]:
        self.refresh_control()
        self.connect()
        acks = self.process_pending() if self.config.handle_signals else []
        if self.config.handle_signals:
            self.reconcile()
        self.reconcile_account()
        if self.config.write_external_state:
            self.write_external_state()
        return acks

    def run_forever(self, stop_event: Any | None = None) -> None:
        self.connect()
        interval = max(0.05, self.config.poll_interval_ms / 1000.0)
        while not (stop_event and stop_event.is_set()):
            try:
                self.refresh_control()
                if self.config.handle_signals:
                    self.process_pending()
                    self.reconcile()
                self.reconcile_account()
                if self.config.write_external_state:
                    self.write_external_state()
            except Exception:  # noqa: BLE001 - keep the executor alive
                log.exception("executor loop iteration failed")
            # Wake immediately on a sim order event; the timeout keeps the
            # normal poll cadence as a fallback (source of truth).
            self._mirror_wake.wait(interval)
            self._mirror_wake.clear()
