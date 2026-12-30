# Single-Process Client — Target Architecture and Migration Plan

> **Branch policy (2026-12-09, operator decision): this branch is an
> independent technical route. Do NOT merge it into `main`; `main` and
> `refactor/single-process-client` evolve separately from here.**
>
> Status: P1–P4 implemented; P5 largely landed (runtime status surface, Team
> page parity, GT ledger history, embedded paper mode); P6 pending. This
> document is the source of truth for the single-process line; update it as
> phases land.

## 1. Goal

One process, one binary: the PT desktop client owns the trading engine, both
account stacks, the GT strategy runtime, the offline tools, and the MCP control
surface. The UI never talks to the engine over a socket, and no engine/runtime
process is spawned.

Non-goals (for now):

- Rewriting the QML UI or the engine's trading logic.
- Replacing Gate.io or changing the risk model.
- Keeping the GT (gold-trader-mind) repository's *research* notebooks and
  analysis scripts inside the client; only its live runtime and operator UI
  move in.

## 1a. Implementation status (2026-12-08)

P1–P3 are implemented and pushed on `refactor/single-process-client`:

- **P1/P2** (`b7fb015`): the engine is compiled as the static library
  `pulse::engine_embedded` (`PULSE_EMBEDDED` hides the headless `main()` and
  exports `pulse::engine::runEmbedded`). The Qt client starts it in-process;
  `RpcClient` dispatches control methods through the engine's
  `MethodRegistry` on the thread pool, with the same JSON-RPC shapes the
  socket served. `EngineLauncher` writes the profile TOML as before but no
  longer spawns `pulsetrader`; the UI never dials 8081/8082.
- **Combined build**: `build_single`
  (`cmake -S . -B build_single -DPULSE_BUILD_QT_CLIENT=ON
  -DPULSE_ENABLE_SQLITE=ON -DCMAKE_PREFIX_PATH="...Qt 6.12..."`), binary
  `build_single/client/qt/pulseTraderQt`. The desktop entry now points at it.
  Dual-build policy (2026-12-30): Debug builds (`build_debug/`) are for
  verification only; the long-running client is the Release build
  (`build_release/`) — verify on Debug first, then build the new Release and
  restart the long-running Release client. See
  [ms-client-debug-release-policy.md](ms-client-debug-release-policy.md).
- **P3** (`ff52eca`): `McpHttpServer` serves Streamable HTTP `POST /mcp` on
  `127.0.0.1:8095` (`PULSE_MCP_PORT` overrides), reusing
  `pulse::control::McpServer` for `server/discover`, `tools/list` and
  `tools/call`. Registered once with Claude Code:
  `claude mcp add --transport http pulsetrader http://127.0.0.1:8095/mcp`.
  The tool arguments accept `"stack":"sim"` to target the simulated book.
- **Bring-up fixes**: `d0033cf` — `runEmbedded` passed the program name as
  `argv[0]`, which `runTrade` rejected, so the engine exited before taking
  the lock; the launcher now also surfaces a self-exited engine. `PackControl`
  propagates a failed control-file write.

Verified with the live client unlocked (2026-12-08 15:47):

- one process (`pulseTraderQt`) hosts the UI, the live stack and the sim
  stack; there is no `pulsetrader` child process;
- the UI makes no TCP connections to 8081/8082. The established connections
  there belong to the external GT Python processes, kept during the
  migration;
- MCP `get_status` returns live mode (XAUUSD, 500 CFD klines, 1 strategy,
  0 positions); `get_account` returns CFD 40.0009 USD; `get_status` with
  `"stack":"sim"` returns paper mode with 85.33 USDT equity.

- **P4** (`src/gt/`, vendored `gt/`): one isolated CPython 3.14 interpreter
  runs on a dedicated thread inside the engine process. It hosts the team
  runner (`app.runner.Runner` + `app.team.leader.TeamLeader`) and the XAU pack
  executor (`app.xau_pack.executor.XauPackExecutor`) against the co-hosted
  simulated account. Python reaches the engine through the `_ptbridge` builtin
  module (`call`, `wait_push`, `should_stop`), which dispatches into the same
  `MethodRegistry` the 8082 socket serves; closed bars and order events are
  forwarded by `JsonRpcServer::addPushObserver` into per-stack bounded queues.
  The build is gated by `-DPULSE_ENABLE_GT=ON`; the generated profile carries a
  `[gt]` section. P4 is SIM-ONLY by validation: `[gt].stack` must be `"sim"`
  and `[sim_account]` must be enabled. The vendored tree is refreshed with
  `gt/sync-gt-runtime.sh` and records its source commit in `gt/PROVENANCE.md`;
  the XAU pack's strategy *producer* processes stay outside the client (they
  are the signal producers; only the executor moved in).

Verified in P4 (all automated):

- `test_control_push_observer` — exact notification bytes, removal, throwing
  observer isolation, concurrent publishers.
- `test_gt_runtime` — interpreter init on its thread, `_ptbridge.call`,
  `wait_push` from an engine thread, stop flag, clean `Py_FinalizeEx`.
- `gt/tests/test_embedded_transport.py` — transport contract, local
  subscription handling, push filtering and callbacks.
- `gt/tests/test_runtime_bootstrap.py` — the real vendored team + pack start
  and stop against a fake bridge.
- `test_integration_embedded_gt_sim` — the real vendored team + pack run
  against a real `SimAccountRuntime` (its own `EngineServices` and
  `JsonRpcServer`), with a push delivered through the observer queue.

Still open: the P5 remainder (Orders/Positions member attribution, retiring
the PySide viewer) and P6 (offline tools and the socket/DataServer/binary
cleanup). The 8081/8082 control sockets and the 8090 DataServer stay until
those phases retire them.
**During the migration, stop the external GT runner and XAU pack executor
before launching a GT-enabled client**: both would trade the same SIM book and
write the same ledger.

## 2. Why

Measured on this machine on 2026-12-08 (live engine started by the client):

| Symptom | Measurement |
|---|---|
| Engine start → control socket bound | `15:10:39.120` → `15:11:31.205` = **52 s** |
| Live `get_account` round trip | **27.6 s** (Gate REST retries; sim returns in ~0 s) |
| Processes for one operator session | PT client, live engine (hosting SIM), GT runner(s), GT PySide app |
| IPC surfaces | control JSON-RPC 8081/8082, data IPC 8090, files `control.json`, `gold.exec/1` |

The socket hop itself is cheap; the cost is the process lifecycle: spawn,
config generation, lock, port binding, and a UI that polls a peer that may not
be listening yet. The refactor removes that boundary first, then removes the
remaining process boundaries one by one.

## 3. Current building blocks (facts the plan relies on)

- `pulse::control::makeMethodRegistry(EngineServices&)` already binds all 38
  registry methods to a `MethodRegistry` (`src/control/JsonRpcServer.hpp:216`).
  `JsonRpcServer` and the embedded REPL both dispatch through it; the socket is
  only one transport.
- `McpServer::handleLine(line, backend, should_exit)` is transport-agnostic
  and already implements MCP 2026-07-28 (`server/discover`, per-request
  `_meta`) plus the legacy handshake. Its `Backend` is
  `RpcResult(method, params)` — an in-process registry fits it directly.
- The Qt client's `EngineController` polls JSON methods and updates its models;
  replacing its transport preserves every model and QML binding.
- GT's live runtime (`app/runner.py`, `app/team`, `app/xau_pack`,
  `app/strategies`) is **pure Python standard library**; PySide6 is only used
  by the desktop viewer (`app/ui.py`, `app/main.py`).
- Python 3.14.4 with embedding headers and `libpython3.14.so` is installed
  (`pkg-config python3-embed` = 3.14).
- GT's current live entry points: `app.runner` and the team runner (orders via
  the PT control socket with `size_authority="caller"`), the XAU pack executor
  (reads `control.json`, emits `gold.exec/1`), and the PySide viewer (reads the
  PT DataServer on 8090).

## 4. Target architecture

```
┌────────────────────────── pulseTrader (single process) ──────────────────────────┐
│                                                                                  │
│  Qt Quick UI (existing QML + models)                                             │
│    EngineController (LIVE) ─┐                                                    │
│    EngineController (SIM)  ─┤→ LocalEngineApi → MethodRegistry → EngineServices  │
│    GT pages (ported QML)  ──┘                      (live + sim stacks)           │
│                                                                                  │
│  pulse::engine::EngineRuntime                                                     │
│    ├─ live stack: L1–L8, feeds, strategies, risk, execution, recorder            │
│    └─ SimAccountRuntime: isolated ledger/risk/DB/PaperVenue                      │
│                                                                                  │
│  GtRuntime (embedded CPython 3.14, dedicated thread)                             │
│    ├─ app.runner / team leader+members / strategies                              │
│    ├─ XAU pack executor (direct bridge; no control.json, no gold.exec socket)    │
│    └─ pt_call(method, params) → MethodRegistry (same shapes as today)            │
│                                                                                  │
│  McpHttpServer (Streamable HTTP, 127.0.0.1:<port>)                               │
│    └─ backend → live registry | sim registry | GT tools | offline tools          │
│                                                                                  │
│  Offline services: backtest engine, kline store, sweep (linked libraries)        │
└──────────────────────────────────────────────────────────────────────────────────┘
```

Design decisions:

1. **Keep JSON DTOs inside the process.** The control methods already return
   ready-to-serialize JSON; reusing them keeps the 1,700-line controller and
   every QML binding unchanged, and makes the socket and in-process paths
   byte-for-byte equivalent during migration. Typed facades can come later
   where they pay off.
2. **The engine is a library.** `apps/pulsetrader/main.cpp`'s `runTrade()` is
   extracted into `EngineRuntime` (owns components, exposes `start()`,
   `stop()`, `services()`, `registry()`). The headless binary becomes a thin
   wrapper so CI, backtests and the transition period keep working.
3. **CPython embedding, not a rewrite.** GT's live runtime is stdlib-only and
   small (~2.9k lines plus strategies). Reimplementing it in C++ would be
   weeks of risk; embedding Python 3.14 preserves behavior. The PySide6
   *viewer* is not embedded — two Qt event loops cannot share one process —
   it is ported to QML pages over the in-process GT state.
4. **MCP is HTTP, embedded.** The client listens on loopback and serves the
   same tool set; Claude Code connects by URL. No bridge process and no stdio
   ownership coupling.
5. **No runtime control socket in the client path.** `EngineLauncher`,
   generated runtime TOMLs, and the client's `ControlClient` are removed from
   the normal launch path in P2. The socket may stay available behind an
   explicit debug/headless flag until P6.

### 4.1 Ports and state after the refactor

- 8081/8082: no longer used by the client (kept only by the headless engine
  during migration; removed in P6).
- 8090: freed from the DataServer; reused for MCP HTTP (configurable
  `[mcp] bind_address/port`).
- State paths: one `data/` tree for live, one for sim, plus the GT state that
  currently lives in `11_gold-trader-mind/data` (pack control, ledgers) —
  reviewed in P4 so the client owns them.

## 5. Migration phases

Each phase is independently shippable and must keep the full test suite green.

### P0 — Branch and design (this document)

- Branch `refactor/single-process-client` from `main`.
- No behavior change.

### P1 — Extract `pulse::engine` ✅

- Create `src/engine/EngineRuntime.{hpp,cpp}` (namespace `pulse::engine`).
- Move the ownership/wiring that is currently the body of `runTrade()` into
  the class: config validation, single-instance guard, clients, feeds,
  strategies, risk, execution, sim stack, registries, services.
- Public API (first cut):
  ```cpp
  class EngineRuntime {
    struct Options { bool paper = false; std::string configPath; };
    bool start(const Options&);           // idempotent
    void stop();
    control::EngineServices& live();
    control::EngineServices* sim();       // null when [sim_account] is off
    control::MethodRegistry& liveRegistry();
    control::MethodRegistry* simRegistry();
    const PulseConfig& config() const;
    bool running() const;
  };
  ```
- `apps/pulsetrader` keeps its CLI surface and behavior by constructing one
  `EngineRuntime`; the control socket, REPL and MCP subcommand remain for
  compatibility.
- Acceptance: `ctest` (1341) green; `./run.sh trade` boots and the control
  socket serves the same methods; no config or log format changes.

### P2 — In-process UI ✅

- Link `pulse::engine` into `pulseTraderQt`.
- Add `LocalEngineApi` implementing the controller transport against
  `MethodRegistry`; swap it in for `ControlClient`. Polling cadence and JSON
  shapes are unchanged, so `EngineController` and the models keep working.
- The profile/vault flow now starts `EngineRuntime` in-process (live and sim at
  once) instead of writing a runtime TOML and spawning the engine.
- Delete the `EngineLauncher` path from the client's normal startup; keep the
  class until P6 for the transition/CI.
- Acceptance: with no `pulsetrader` process running, the client shows live and
  sim data; closing the client stops both stacks; no 8081/8082 listeners are
  opened by the client; the dashboard's position/order/account flows match the
  old client.

### P3 — Embedded HTTP MCP ✅

- Add `McpHttpServer` (Qt `QTcpServer`): POST JSON-RPC, `server/discover`,
  modern `_meta` handling, `resultType` on every result, no sessions. Reuse
  `McpServer::handleLine` for the protocol layer.
- Backend dispatches to the live/sim registries plus the new GT/offline tools;
  a `stack` parameter (default live) selects the account.
- Register once for Claude Code:
  `claude mcp add --transport http pulsetrader http://127.0.0.1:8090/mcp`.
- Acceptance: Claude Code lists all tools and can call `get_status`,
  `get_positions`, `set_strategy_param`, `open_order` (subject to the existing
  gates); results match the UI immediately.

### P4 — Embed the GT runtime ✅

Landed as a library + vendored tree, started by the engine's `runTrade()`:

- `PULSE_ENABLE_GT=ON` finds Python 3.14 (`Development.Embed`) and links
  `Python3::Python` through the new static library `pulse::gt`
  (`src/gt/GtRuntime.{hpp,cpp}`, `src/gt/PtBridge.cpp`). The engine and the Qt
  client inherit the dependency; `PULSE_ENABLE_GT=OFF` keeps the configure
  path byte-identical.
- `GtRuntime::start()` launches one `std::thread` that owns the interpreter for
  its whole life: `PyImport_AppendInittab("_ptbridge")`, an isolated
  `PyConfig` (`site_import=0`, no environment, no bytecode), the vendored root
  at `sys.path[0]`, then `gt_runtime.start(config_json)`. `stop()` sets the
  flag and joins with a 35 s bound; `Py_FinalizeEx` runs only after the
  bootstrap has joined its Python threads.
- `_ptbridge` exposes `call(method, params_json, stack)`,
  `wait_push(stack, timeout_ms)` and `should_stop()`. Both blocking functions
  release the GIL; the engine never calls into Python.
- `JsonRpcServer::addPushObserver` / `removePushObserver` deliver the exact
  socket notification bytes to in-process consumers on the publishing thread.
  The engine registers one observer per stack; the observer only enqueues into
  `GtRuntime`'s bounded per-stack queue (drop-oldest).
- The vendored tree is `gt/app` (runner, team, xau_pack executor, strategies,
  ledger, indicators, pt_control), `gt/config`, and the two local modules
  `gt/gt_runtime.py` (bootstrap) and `gt/embedded_transport.py`
  (`PtControlClient` transport). `gt/sync-gt-runtime.sh` refreshes the copied
  files and `gt/PROVENANCE.md` records the source commit; the research tree
  stays in `11_gold-trader-mind`.
- `app/pt_control.py` gained an optional `transport=` keyword; the six existing
  construction sites are unchanged. The embedded transport answers the four
  connection-scoped subscription methods locally (the registry does not have
  them) and applies the same channel/market/symbol filters to pushed events.
- `[gt]` configuration is parsed by `PulseConfig` and validated by the engine.
  The client's generated profile emits absolute paths for the team config,
  ledger, risk state, pack config, control/state files, signal directory and
  log directory, so the process CWD never decides where state lives.

Example `[gt]` section (all paths absolute in the generated profile):

```toml
[gt]
enabled = true
root = "/home/joey/1_Code/09_pulseTrader/gt"
stack = "sim"
team_config = "/home/joey/1_Code/11_gold-trader-mind/config/team.paper.json"
ledger_path = "/home/joey/1_Code/11_gold-trader-mind/data/pt_ledger-paper.db"
risk_state_path = "/home/joey/1_Code/11_gold-trader-mind/data/team-risk-state.json"
team_fee_bp = 3.85
xau_pack_config = "/home/joey/1_Code/11_gold-trader-mind/config/xau_pack.json"
control_file = "/home/joey/1_Code/11_gold-trader-mind/data/xau_pack/control.json"
state_file = "/home/joey/1_Code/11_gold-trader-mind/data/xau_pack/state.json"
sim_data_dir = "/home/joey/1_Code/11_gold-trader-mind/data/xau_pack/sim_data"
log_dir = "/run/user/1000/pulseTrader/logs/gt"
```

Known P4 boundary: the XAU pack strategy producer processes remain external
(they write the JSON signal files the executor consumes). The PySide6 viewer
still talks to the 8090 DataServer; P5 retires it.

During the migration the client emits `[gt] enabled = true`; set
`PULSE_GT_DISABLE=1` in the client's environment to keep the section but turn
the runtime off (`enabled = false`) when an external GT runner is still
running. `PULSE_GT_ROOT` / `PULSE_GT_MIND_ROOT` / `PULSE_XAU_PACK_CONTROL`
override the vendored root, the research checkout and the executor's control
file respectively.

### P5 — Port the GT UI (in progress, 2026-12-09)

Landed slice — the operator status surface and Team page parity:

- New control method / MCP tool `get_gt_status` (the 38th registry method).
  The handler calls `EngineServices::gtStatus()`, which invokes a provider
  installed by `main.cpp` on both stacks. `GtRuntime::status()` returns
  process-global C++ facts (running/stop_requested/finalized, stack, team and
  XAU pack enablement, uptime, last error) plus the latest `gt.runtime/1`
  liveness snapshot published by `gt_runtime.py` through the private
  `_ptbridge.publish_status` channel — never a control method, so a client
  cannot forge it. The provider holds a `weak_ptr`; shutdown clears it before
  the runtime is reset.
- EngineController polls it on the fast socket every 2 s (`gtStatus`,
  `lastGtMs`) and treats method-not-found from older engines as "no card",
  not an error. TeamPage shows a GT runtime card (state badge, stack, uptime,
  team/pack enablement, component liveness, snapshot age, last error) and a
  GT freshness label.
- Team page parity: the roster now carries `max_open_positions`, weight and
  the team envelope (`capital_usdt`, `daily_loss_usdt`, `max_drawdown_usdt`,
  `kill_usdt`, leverage/reserve/allocation); rows expose used/free USDT; the
  ledger card adds margin used, team capital and the risk envelope; the
  member dialog shows strategy, free, max-open and the leader envelope. The
  leader description is translated instead of hard-coded English.
- The new strings went through the `.ts` → `lrelease` → committed `.qm`
  pipeline; `tst_translator` covers both languages.
- GT ledger history: `Ledger.recent_round_trips()` (SQL LIMIT) and
  `summary_for()` (SQL aggregate) feed a bounded `team.ledger` section in the
  runner's 1 Hz state snapshot. `GtHistoryDialog` renders the newest 20 closed
  trips (net of fees) plus the team summary (trades / win rate / net / fees).
  The runner thread owns the SQLite connection; no control thread opens it.
- Embedded paper mode: ProfilePage's Paper selection starts a credential-free
  paper engine in-process (`runEmbedded(..., paper=true)`) and attaches the
  controller to its 8082 local dispatcher; the generated profile reuses the
  repo paper state/lock/ledger, so it cannot run beside an external paper
  engine. A live start clears the process-wide paper REST guard (profile
  switch), the Settings start/stop buttons are hidden in embedded builds, and
  the dual-engine mirror skips the missing live stack in embedded paper mode.

Still to do:

- Member attribution on the Orders/Positions pages (Active/Recent payloads
  already carry strategy/client_order_id).
- Retire `app/ui.py`/`app/main.py` and the 8090 DataServer dependency after
  operator sign-off; the gold quote/indicator/BTC/log panels are research-only
  and are not part of the QML port.

### P6 — Offline tools and cleanup

- Link the backtest/kline-store/sweep libraries and expose them as client
  pages and MCP tools; keep `--headless` subcommands on the same binary for CI.
- Remove `EngineLauncher`, the client's `ControlClient` path, the runtime
  control socket default, the DataServer, and the separate GT app/runner
  packaging.
- Update `AGENTS.md`, `docs/architecture.md`, `docs/control-push.md`, and the
  desktop packaging for the single binary.

## 6. Startup latency workstream (parallel with P1/P2)

The process merge removes spawn/bind/wait, but not Gate REST latency. Track
these separately:

1. Start the UI first; engine construction reports per-component state
   (`config → clients → feeds → metadata → strategies → ready`) to the
   dashboard instead of a blank "waiting for data".
2. Do not touch futures REST when the profile has no futures market; the
   2026-12-08 log shows a 20 s futures sync timeout before the live socket
   even came up.
3. Parallelize **CFD metadata** and **`get_account`**; the account call is
   REST-bound (27.6 s observed) and must never gate the UI.
4. Cache the last account snapshot and show it as stale while a fresh one is
   in flight (the UI already has freshness labels).
5. Keep `get_account(include_spot_balances=false)` for polling; request the
   per-currency breakdown only on the Account page.

## 7. Risks and mitigations

| Risk | Mitigation |
|---|---|
| Extracting 2,300 lines of `runTrade` changes behavior | Mechanical move, no logic edits in P1; full ctest; keep the headless binary as a reference path until P6 |
| QML UI and engine share a process → one crash kills trading | Crash-only failure either way; keep the single-instance lock, supervisor restart, and a `--headless` fallback |
| Python GIL stalls the UI | GT runs on its own thread; C++→Python calls acquire the GIL; never call Python from the hot path; bounded queues |
| Embedded interpreter lifecycle (shutdown, finalize) | Explicit stop order; `Py_FinalizeEx` after GT threads join; no Python callbacks after stop |
| GT UI port scope creep | Define the operator-critical checklist in P5; research views stay out |
| Socket-removal breaks external tools | Keep the headless mode and its socket until P6; document the MCP replacement |
| Build/deploy grows a Python dependency | Gate behind `PULSE_ENABLE_GT`; package `libpython3.14` and the vendored `gt/` tree with the client |
| CPython cannot be re-initialized after finalization | `GtRuntime` refuses a second `start()` in the same process (lastError says restart the process). A future stop/start of the engine inside one client process must either keep the interpreter alive or move GT to a restartable helper. |
| External and embedded GT trade the same SIM book | Stop the external runner/executor before launching a GT-enabled client: both write the same ledger and would send duplicate orders. |
| XAU pack producers remain external in P4 | The executor only consumes signal files; the vendored strategy processes are not embedded (they are the trusted data producers). P5/P6 can revisit if the pack moves fully in-process. |

## 8. P1 task list (first implementation slice)

1. Add `src/engine/CMakeLists.txt` and the `pulse::engine` target.
2. Move `runTrade()`'s component ownership into `EngineRuntime` without
   changing construction order or callbacks.
3. Keep `runTrade()` as: parse args → construct `EngineRuntime` → `start()` →
   wait for stop → `stop()`.
4. Move the signal handling/main loop into the runtime or keep it in the
   binary behind a callback; the client will use its own event loop.
5. Build, run the full `ctest`, and boot the headless engine against
   `trading.toml` to compare logs with the pre-refactor run.
