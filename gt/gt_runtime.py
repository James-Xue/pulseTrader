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
    executor = None
    sim_client = None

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

        leader = TeamLeader(config_path)

        # The team config's risk_state_file is CWD-relative. The host passes
        # an absolute path so a client started from any directory writes the
        # same state file the external runner used.
        risk_state = _absolute(team.get("risk_state_path"))
        if risk_state:
            leader._risk_state_path = Path(risk_state)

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
            ))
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

        pack_config = PackConfig.load(pack_config_path)

        # Override the executor's REPO_ROOT-derived paths: the vendored copy
        # lives under the pulseTrader tree, while the pack's producer
        # processes still write into the gold-trader-mind data directory.
        for key in ("control_file", "state_file", "sim_data_dir"):
            value = _absolute(pack.get(key))
            if value:
                setattr(pack_config, key, Path(value))

        sim_client = PtControlClient(transport=EmbeddedTransport(stack))
        # The executor treats an injected client as caller-owned and never
        # connects or closes it, so the bootstrap owns both ends.
        sim_client.connect()

        executor = XauPackExecutor(
            pack_config,
            sim_client=sim_client,
            dry_run=bool(pack.get("dry_run", False)),
        )
        components.append(
            ("gt-xau-pack", threading.Thread(
                target=executor.run_forever,
                args=(stop_event,),
                name="gt-xau-pack",
                daemon=False,
            ))
        )
        log.info("XAU pack executor armed (stack=%s, sim_data=%s)",
                 stack, pack_config.sim_data_dir)

    # ------------------------------------------------------------------
    # 3. Start, then block until the host requests shutdown.
    # ------------------------------------------------------------------
    for name, thread in components:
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
                {"name": name, "alive": thread.is_alive()}
                for name, thread in components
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
    while not _ptbridge.should_stop():
        publish_status()
        # A component thread that returns on its own is a real failure (bad
        # config, missing symbol, an uncaught strategy exception). Surface it
        # through the host's lastError instead of idling silently.
        for name, thread in components:
            if not thread.is_alive():
                failure = f"{name} exited unexpectedly"
                break
        if failure is not None:
            break
        time.sleep(0.2)

    log.info("stop requested; shutting down GT runtime")
    stop_event.set()
    if runner is not None:
        runner.stop()

    for name, thread in components:
        thread.join(timeout=_JOIN_TIMEOUT_SEC)
        if thread.is_alive():
            # A stuck REST call can outlive the join budget. The interpreter
            # must not be finalized underneath it; the C++ side logs this and
            # lets the process exit instead of hanging the UI.
            log.error("%s did not stop within %.0f s", name, _JOIN_TIMEOUT_SEC)

    if executor is not None:
        executor.close()
    if sim_client is not None:
        sim_client.close()

    log.info("embedded GT runtime stopped")

    if failure is not None:
        raise RuntimeError(failure)
