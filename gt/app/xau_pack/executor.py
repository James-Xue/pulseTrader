"""gold.exec/1 executor for the vendored XAU strategy pack.

The pack's strategy processes write signal files (``external_signal_<id>.json``
or the legacy ``external_signal.json``) into a shared ``sim_data`` directory
and wait for an ack.  This executor consumes them and drives the pulseTrader
**simulated account** (control socket 8082 by default).

Two operator toggles, both default OFF:

* ``reverse`` — open the opposite side and mirror the stop/target levels
  around the entry (the strategy's stop becomes the actual take-profit and
  vice versa).  The pack keeps seeing its original orientation in
  ``external_state.json`` so its position manager keeps working.
* ``sync_real`` — mirror every simulated open/modify/close onto the real
  account (control socket 8081).  This places REAL orders and is off unless
  explicitly enabled in the control file / UI.

The executor never imports or executes pack code; it only reads JSON signals.
"""

from __future__ import annotations

import json
import logging
import os
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import mapping
from .mapping import PositionView, SignalError

log = logging.getLogger("gt.xau_pack")

REPO_ROOT = Path(__file__).resolve().parents[2]
STATE_SCHEMA = "gt.xau_pack.state/1"
EXTERNAL_STATE_SCHEMA = "pulsetrader.external_state/1"
ACK_SCHEMA = "gold.exec/1/ack"
CONTROL_SCHEMA = "gt.xau_pack.control/1"
MAX_PROCESSED_IDS = 200
MAX_ACKS = 50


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


@dataclass
class PackConfig:
    symbol: str = "XAUUSD"
    lots: float = 0.01
    leverage: float = 1000.0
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
        self.reverse = config.reverse_default
        self.sync_real = config.sync_real_default
        self.state: dict[str, Any] = _load_json(config.state_file, {})
        self.state.setdefault("schema", STATE_SCHEMA)
        self.state.setdefault("processed", [])
        self.state.setdefault("acks", {})
        self.state.setdefault("positions", {})
        self.state.setdefault("seq", 0)
        self.state.setdefault("last_processed_signal_id", "")
        self._control_mtime = 0.0

    # -- lifecycle -------------------------------------------------------

    def connect(self) -> None:
        if self.sim is None:
            from app.pt_control import PtControlClient
            self.sim = PtControlClient(host=self.config.sim_host,
                                       port=self.config.sim_port)
            self.sim.connect()

    def connect_real(self) -> Any | None:
        if not self.sync_real:
            return None
        if self.real is None:
            from app.pt_control import PtControlClient
            try:
                client = PtControlClient(host=self.config.real_host,
                                         port=self.config.real_port)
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
            if data:
                self.reverse = bool(data.get("reverse", self.reverse))
                self.sync_real = bool(data.get("sync_real", self.sync_real))
            self._control_mtime = mtime
        if not path.exists():
            _atomic_write(path, {
                "schema": CONTROL_SCHEMA,
                "reverse": self.reverse,
                "sync_real": self.sync_real,
                "updated_at": mapping.now_tz().isoformat(timespec="seconds"),
            })

    def set_control(self, *, reverse: bool | None = None,
                    sync_real: bool | None = None) -> dict[str, Any]:
        if reverse is not None:
            self.reverse = bool(reverse)
        if sync_real is not None:
            self.sync_real = bool(sync_real)
        payload = {
            "schema": CONTROL_SCHEMA,
            "reverse": self.reverse,
            "sync_real": self.sync_real,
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

    def _sim_positions(self) -> list[dict[str, Any]]:
        try:
            result = self.sim.get_positions()
        except Exception as exc:  # noqa: BLE001
            log.debug("get_positions failed: %s", exc)
            return []
        return list((result or {}).get("positions") or [])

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
            row = self._find_position(self._sim_positions(), prefix, symbol)
            if row is not None:
                return row
            time.sleep(0.15)
        return None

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

        actual_side, actual_stop, actual_target = PositionView.actual_levels(
            price, self.reverse, stance, stop, target)

        if self.dry_run:
            return self._ack(
                signal, "accepted", "DRY_RUN",
                f"would open {actual_side} {lots} @~{price} "
                f"sl={actual_stop} tp={actual_target}",
                stance=stance, filled_price=price, risk_usd=abs(price - stop),
                stop=actual_stop, targets=[actual_target])

        seq = int(self.state.get("seq") or 0) + 1
        self.state["seq"] = seq
        client_id = f"xau_pack:{strategy}:{seq}"
        order = self.sim.open_order(
            self.config.symbol,
            actual_side,
            lots,
            market_type="cfd",
            order_type="market",
            leverage=leverage,
            client_order_id=client_id,
            size_authority="caller",
            sl_price=actual_stop,
            tp_price=actual_target,
        )
        log.warning("SIM open %s %s lots=%s sl=%s tp=%s id=%s",
                    strategy, actual_side, lots, actual_stop, actual_target,
                    client_id)

        row = self._wait_for_position(f"xau_pack:{strategy}:",
                                      self.config.symbol)
        position_id = str((row or {}).get("position_id") or client_id)
        entry = float((row or {}).get("entry_price") or price)
        view = PositionView.from_open(
            strategy, position_id, entry, lots, self.reverse, stance, stop,
            target, opened_ms=int(time.time() * 1000))
        view.extra["client_order_id"] = client_id
        view.extra["order"] = order

        if self.sync_real:
            self._mirror_open(view, lot=len(self.state["positions"]) + 1)

        self._store_position(view)
        self._save_state()

        return self._ack(
            signal, "accepted", "OK",
            f"opened {actual_side} {lots} @ {entry}",
            stance=stance, filled_price=entry, position_id=position_id,
            risk_usd=abs(entry - stop) * lots * 100.0,
            stop=actual_stop, targets=[actual_target])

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

        if self.dry_run:
            return self._ack(
                signal, "accepted", "DRY_RUN",
                f"would modify {view.position_id} sl={view.actual_stop} "
                f"tp={view.actual_target}",
                stance=view.view_stance, position_id=view.position_id,
                stop=view.actual_stop,
                targets=[view.actual_target])

        self.sim.modify_sl_tp(view.position_id,
                              sl_price=view.actual_stop,
                              tp_price=view.actual_target)
        log.warning("SIM modify %s %s sl=%s tp=%s", strategy,
                    view.position_id, view.actual_stop, view.actual_target)
        if self.sync_real and view.real_position_id:
            self._mirror_modify(view)
        self._store_position(view)
        self._save_state()
        return self._ack(
            signal, "accepted", "OK", "modified",
            stance=view.view_stance, position_id=view.position_id,
            stop=view.actual_stop, targets=[view.actual_target])

    def _handle_close(self, signal: dict[str, Any]) -> dict[str, Any]:
        strategy = str(signal["strategy_id"])
        view = self._position(strategy)
        if view is None:
            raise SignalError("INVALID",
                              f"{strategy} has no open position to close")
        closed = self._close_record(view, reason="signal")
        return self._ack(
            signal, "accepted", "OK", "closed",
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
        if self.sync_real and view.real_position_id:
            self._mirror_close(view)
        self._drop_position(view)
        self._save_state()
        return closed_id

    # -- real mirror -----------------------------------------------------

    def _mirror_open(self, view: PositionView, *, lot: int) -> None:
        client = self.connect_real()
        if client is None:
            return
        client_id = f"xau_pack:{view.strategy_id}:real:{lot}"
        try:
            client.open_order(
                self.config.symbol,
                view.actual_side,
                view.lots,
                market_type="cfd",
                order_type="market",
                leverage=self.config.leverage,
                client_order_id=client_id,
                size_authority="caller",
                sl_price=view.actual_stop,
                tp_price=view.actual_target,
            )
            log.warning("REAL mirror open %s %s lots=%s sl=%s tp=%s id=%s",
                        view.strategy_id, view.actual_side, view.lots,
                        view.actual_stop, view.actual_target, client_id)
            row = self._find_position(client.get_positions()
                                      .get("positions") or [],
                                      f"xau_pack:{view.strategy_id}:real:",
                                      self.config.symbol)
            if row is not None:
                view.real_position_id = str(row.get("position_id") or "")
        except Exception as exc:  # noqa: BLE001 - sim must keep running
            log.error("REAL mirror open failed for %s: %s",
                      view.strategy_id, exc)

    def _mirror_modify(self, view: PositionView) -> None:
        client = self.connect_real()
        if client is None or not view.real_position_id:
            return
        try:
            client.modify_sl_tp(view.real_position_id,
                                sl_price=view.actual_stop,
                                tp_price=view.actual_target)
            log.warning("REAL mirror modify %s %s sl=%s tp=%s",
                        view.strategy_id, view.real_position_id,
                        view.actual_stop, view.actual_target)
        except Exception as exc:  # noqa: BLE001
            log.error("REAL mirror modify failed for %s: %s",
                      view.strategy_id, exc)

    def _mirror_close(self, view: PositionView) -> None:
        client = self.connect_real()
        if client is None or not view.real_position_id:
            return
        try:
            client.close_position(view.real_position_id)
            log.warning("REAL mirror close %s %s",
                        view.strategy_id, view.real_position_id)
        except Exception as exc:  # noqa: BLE001
            log.error("REAL mirror close failed for %s: %s",
                      view.strategy_id, exc)

    # -- reconciliation / external state ---------------------------------

    def reconcile(self) -> None:
        """Drop records the venue already closed (SL/TP) and mirror the close."""
        rows = self._sim_positions()
        by_id = {str(row.get("position_id")): row for row in rows}
        changed = False
        for strategy, raw in list(self.state["positions"].items()):
            view = PositionView.from_dict(raw)
            if view.position_id in by_id:
                continue
            log.info("position %s (%s) is flat at the venue; dropping",
                     view.position_id, strategy)
            if self.sync_real and view.real_position_id:
                self._mirror_close(view)
            self.state["positions"].pop(strategy, None)
            changed = True
        if changed:
            self._save_state()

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

        rows = {str(row.get("position_id")): row
                for row in self._sim_positions()}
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
        acks = self.process_pending()
        self.reconcile()
        self.write_external_state()
        return acks

    def run_forever(self, stop_event: Any | None = None) -> None:
        self.connect()
        interval = max(0.05, self.config.poll_interval_ms / 1000.0)
        while not (stop_event and stop_event.is_set()):
            try:
                self.refresh_control()
                self.process_pending()
                self.reconcile()
                self.write_external_state()
            except Exception:  # noqa: BLE001 - keep the executor alive
                log.exception("executor loop iteration failed")
            time.sleep(interval)
