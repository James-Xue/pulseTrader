"""Embedded GT runtime bootstrap.

The C++ ``pulse::gt::Runtime`` initializes an isolated CPython interpreter on
a dedicated thread and calls :func:`start`. This module then starts the two
live components on their own (non-daemon) Python threads:

* the team runner — ``app.runner.Runner`` hosting ``app.team.leader.TeamLeader``;
* the XAU pack executor — ``app.xau_pack.executor.XauPackExecutor``.

Both talk to the engine through ``embedded_transport.EmbeddedTransport`` and
the ``_ptbridge`` builtin module; no control socket and no Python subprocess is
involved. ``start`` blocks until the host's stop flag is set, then stops and
joins both components before returning, so the C++ side can finalize the
interpreter safely.

The XAU pack's strategy *producer* processes stay outside the client in P4:
the executor consumes the JSON signal files they write into the shared
``sim_data`` directory. Only the executor moves in.
"""

from __future__ import annotations

import json
import logging
import threading
import time
from dataclasses import replace
from pathlib import Path
from typing import Any

log = logging.getLogger("gt.runtime")

#: Upper bound for joining a component thread after the stop flag is set.
#: A runner can be inside a REST-bound control call; 30 s covers the observed
#: worst case (get_account ~27.6 s) before we log and let the process exit.
_JOIN_TIMEOUT_SEC = 30.0


def _configure_logging(log_dir: str | None) -> None:
    """Attach GT handlers to the root logger without clobbering the host's."""
    root = logging.getLogger()
    root.setLevel(logging.INFO)

    if any(getattr(handler, "_gt_handler", False) for handler in root.handlers):
        return

    formatter = logging.Formatter(
        "%(asctime)s %(levelname)s %(name)s %(message)s"
    )

    stream = logging.StreamHandler()
    stream.setFormatter(formatter)
    setattr(stream, "_gt_handler", True)
    root.addHandler(stream)

    if log_dir:
        directory = Path(log_dir).expanduser()
        directory.mkdir(parents=True, exist_ok=True)
        file_handler = logging.FileHandler(
            directory / "gt.log", encoding="utf-8"
        )
        file_handler.setFormatter(formatter)
        setattr(file_handler, "_gt_handler", True)
        root.addHandler(file_handler)


def _absolute(value: str | None, default: str | None = None) -> str:
    """Resolve a configured path, keeping the JSON/bootstrap CWD-independent."""
    raw = value or default
    if not raw:
        return ""
    return str(Path(raw).expanduser().resolve())


def _scoped_state_file(base: Path, account_id: str, scope: str, *,
                       primary: bool) -> Path:
    """Per-credential mirror state file.

    Switching an account's API key must not reuse the previous key's mirror
    records (stale venue ids / arming flags could reopen or adopt positions on
    a different Gate account). The primary account keeps the historical
    ``state.json`` for the key recorded in ``state.json.legacy-owner`` and uses
    ``state.<scope>.json`` for every other key; followers use
    ``state.<account-id>.<scope>.json``. Without a scope (standalone/older
    host) the historical naming is preserved.
    """
    suffix = base.suffix or ".json"
    if not scope:
        if primary:
            return base
        return base.with_name(f"{base.stem}.{account_id}{suffix}")

    if primary:
        marker = base.with_name(base.name + ".legacy-owner")
        owner = ""
        try:
            if marker.exists():
                owner = marker.read_text(encoding="utf-8").strip()
        except OSError:
            owner = ""
        if not owner:
            try:
                if base.exists():
                    marker.write_text(scope + "\n", encoding="utf-8")
                    owner = scope
                else:
                    marker.write_text("none\n", encoding="utf-8")
                    owner = "none"
            except OSError:
                owner = "none"
        if owner == scope:
            return base
        return base.with_name(f"{base.stem}.{scope}{suffix}")

    return base.with_name(f"{base.stem}.{account_id}.{scope}{suffix}")


def start(config_json: str) -> None:
    """Run the embedded GT runtime until the host asks it to stop."""
    config: dict[str, Any] = json.loads(config_json)
    _configure_logging(config.get("log_dir"))

    stack = str(config.get("stack") or "sim")
    stop_event = threading.Event()
    components: list[tuple[str, threading.Thread]] = []

    #: Latest runner snapshot (positions + ledger summary/trips). The runner
    #: thread replaces the dict at ~1 Hz; the publisher only copies the
    #: reference under this lock, so no large object is ever mutated in place.
    team_state: dict[str, Any] = {}
    team_state_lock = threading.Lock()

    runner = None
    executors: list[Any] = []
    pack_sim_clients: list[Any] = []

    # ------------------------------------------------------------------
    # 1. Team runner: TeamLeader hosted by Runner, one client per reconnect.
    # ------------------------------------------------------------------
    team = config.get("team") or {}
    if team.get("enabled", False):
        from app.pt_control import PtControlClient
        from app.runner import Runner, RunnerConfig
        from app.team.leader import TeamLeader
        from embedded_transport import EmbeddedTransport

        config_path = _absolute(team.get("config_path"))
        if not config_path:
            raise ValueError("[gt] team is enabled but team_config is empty")

        # The team config's risk_state_file is CWD-relative. The host passes
        # an absolute path so a client started from any directory restores
        # and writes the same state file the external runner used. Pass it
        # into the constructor: TeamLeader loads the persisted pause/kill/
        # peak state inside __init__, so overriding the path afterwards (as
        # an earlier version did) silently forgot a latched pause on restart.
        risk_state = _absolute(team.get("risk_state_path"))
        leader = TeamLeader(
            config_path, risk_state_path=risk_state or None
        )

        runner_config = RunnerConfig(
            # host/port are unused with a transport, but Runner logs them and
            # the dataclass requires defaults that read sensibly.
            host="embedded",
            port=0,
            token=None,
            ledger_path=_absolute(team.get("ledger_path"),
                                  "data/pt_ledger.db"),
            fee_bp=float(team.get("fee_bp", 3.85)),
            request_timeout=float(team.get("request_timeout", 5.0)),
            tick_interval_sec=float(team.get("tick_interval_sec", 2.0)),
            dry_run=bool(team.get("dry_run", False)),
        )

        def client_factory(_config: RunnerConfig) -> PtControlClient:
            # Runner.connect() requires a FRESH unconnected client on every
            # reconnect; a shared singleton would raise "already connected".
            return PtControlClient(transport=EmbeddedTransport(stack))

        runner = Runner(runner_config, leader, client_factory=client_factory)

        def on_team_state(snapshot: dict[str, Any]) -> None:
            nonlocal team_state
            with team_state_lock:
                team_state = snapshot

        runner.set_state_callback(on_team_state)
        components.append(
            ("gt-team", threading.Thread(
                target=runner.run, name="gt-team", daemon=False
            ), True)
        )
        log.info("team runtime armed (stack=%s, ledger=%s)",
                 stack, runner_config.ledger_path)

    # ------------------------------------------------------------------
    # 2. XAU pack executor: consumes signal files, drives the sim book.
    # ------------------------------------------------------------------
    pack = config.get("xau_pack") or {}
    if pack.get("enabled", False):
        from app.pt_control import PtControlClient
        from app.xau_pack.executor import PackConfig, XauPackExecutor
        from embedded_transport import EmbeddedTransport

        pack_config_path = _absolute(pack.get("config_path"))
        if not pack_config_path:
            raise ValueError(
                "[gt] xau_pack is enabled but xau_pack_config is empty"
            )

        base_config = PackConfig.load(pack_config_path)

        # Override the executor's REPO_ROOT-derived paths: the vendored copy
        # lives under the pulseTrader tree, while the pack's producer
        # processes still write into the gold-trader-mind data directory.
        for key in ("control_file", "state_file", "sim_data_dir"):
            value = _absolute(pack.get(key))
            if value:
                setattr(base_config, key, Path(value))

        # Real mirror targets: the host passes the primary live stack plus
        # every started [[real_accounts]] stack. Without a list (standalone or
        # older host) fall back to the single xau_pack.json real endpoint.
        raw_targets = pack.get("real_accounts") or []
        targets: list[dict[str, Any]] = []
        if isinstance(raw_targets, list):
            for item in raw_targets:
                if isinstance(item, dict) and item.get("id"):
                    targets.append(item)
        if not targets:
            targets.append({
                "id": "live",
                "host": base_config.real_host,
                "port": base_config.real_port,
                "primary": True,
            })

        # Exactly one instance is the primary: it consumes the pack signal
        # files and owns external_state.json; every other instance mirrors the
        # simulated book onto its own real account and keeps its own state.
        primary_index = next(
            (i for i, target in enumerate(targets)
             if bool(target.get("primary"))),
            0,
        )
        for index, target in enumerate(targets):
            account_id = str(
                target.get("id")
                or ("live" if index == primary_index else f"acct-{index}")
            )
            is_primary = index == primary_index
            scope = str(target.get("scope") or "")
            effective_state_file = _scoped_state_file(
                base_config.state_file, account_id, scope,
                primary=is_primary,
            )
            host = str(target.get("host") or "127.0.0.1")
            try:
                port = int(
                    target.get("port")
                    or (base_config.real_port if is_primary else 0)
                )
            except (TypeError, ValueError):
                port = 0
            if port <= 0:
                log.warning(
                    "XAU pack target %s has no valid real port; skipped",
                    account_id,
                )
                continue

            if is_primary:
                instance_config = replace(
                    base_config,
                    account_id=account_id,
                    real_host=host,
                    real_port=port,
                    state_file=effective_state_file,
                    is_primary=True,
                    handle_signals=True,
                    write_external_state=True,
                )
                thread_name = "gt-xau-pack"
                fatal = True
            else:
                # One state file per follower account AND per API-key scope:
                # its own arming edge, mirror records and retry deadlines,
                # never the primary's or another key's.
                instance_config = replace(
                    base_config,
                    account_id=account_id,
                    real_host=host,
                    real_port=port,
                    state_file=effective_state_file,
                    is_primary=False,
                    handle_signals=False,
                    write_external_state=False,
                )
                thread_name = f"gt-xau-pack-{account_id}"
                fatal = False

            sim_client = PtControlClient(transport=EmbeddedTransport(stack))
            # The executor treats an injected client as caller-owned and never
            # connects or closes it, so the bootstrap owns both ends.
            sim_client.connect()
            executor = XauPackExecutor(
                instance_config,
                sim_client=sim_client,
                dry_run=bool(pack.get("dry_run", False)),
            )
            executors.append(executor)
            pack_sim_clients.append(sim_client)
            components.append(
                (thread_name, threading.Thread(
                    target=executor.run_forever,
                    args=(stop_event,),
                    name=thread_name,
                    daemon=False,
                ), fatal)
            )
            log.info(
                "XAU pack executor armed for account %s (host=%s port=%s "
                "state=%s primary=%s sim_data=%s)",
                account_id, host, port, instance_config.state_file,
                is_primary, base_config.sim_data_dir,
            )

    # ------------------------------------------------------------------
    # 3. Start, then block until the host requests shutdown.
    # ------------------------------------------------------------------
    for name, thread, _fatal in components:
        thread.start()
        log.info("%s started", name)

    if not components:
        log.warning("embedded GT runtime has no enabled components")

    import _ptbridge  # type: ignore[import-not-found]

    # Liveness snapshot consumed by get_gt_status. This loop is the only
    # publisher; the C++ Runtime caches the document and never calls Python.
    publisher = getattr(_ptbridge, "publish_status", None)
    last_publish = 0.0

    def publish_status() -> None:
        nonlocal last_publish
        if publisher is None:
            return
        now = time.monotonic()
        if now - last_publish < 1.0:
            return
        last_publish = now
        payload = {
            "schema": "gt.runtime/1",
            "ts_ms": int(time.time() * 1000),
            "stack": stack,
            "components": [
                {"name": name, "alive": thread.is_alive(), "fatal": fatal}
                for name, thread, fatal in components
            ],
        }
        with team_state_lock:
            team_payload = team_state
        if team_payload:
            payload["team"] = team_payload
        try:
            publisher(json.dumps(payload))
        except Exception:  # noqa: BLE001 - status must never stop trading
            log.exception("status publish failed")

    publish_status()

    failure: str | None = None
    warned_dead: set[str] = set()
    while not _ptbridge.should_stop():
        publish_status()
        # A component thread that returns on its own is a real failure (bad
        # config, missing symbol, an uncaught strategy exception). Surface it
        # through the host's lastError instead of idling silently.
        for name, thread, fatal in components:
            if thread.is_alive():
                continue
            if fatal:
                failure = f"{name} exited unexpectedly"
                break
            if name not in warned_dead:
                warned_dead.add(name)
                log.error("%s exited unexpectedly; other components keep "
                          "running", name)
        if failure is not None:
            break
        time.sleep(0.2)

    log.info("stop requested; shutting down GT runtime")
    stop_event.set()
    if runner is not None:
        runner.stop()

    for name, thread, _fatal in components:
        thread.join(timeout=_JOIN_TIMEOUT_SEC)
        if thread.is_alive():
            # A stuck REST call can outlive the join budget. The interpreter
            # must not be finalized underneath it; the C++ side logs this and
            # lets the process exit instead of hanging the UI.
            log.error("%s did not stop within %.0f s", name, _JOIN_TIMEOUT_SEC)

    for executor in executors:
        try:
            executor.close()
        except Exception:  # noqa: BLE001 - shutdown is best effort
            log.exception("executor close failed")
    for sim_client in pack_sim_clients:
        try:
            sim_client.close()
        except Exception:  # noqa: BLE001 - shutdown is best effort
            log.exception("sim client close failed")

    log.info("embedded GT runtime stopped")

    if failure is not None:
        raise RuntimeError(failure)
