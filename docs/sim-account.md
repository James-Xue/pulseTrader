# Simulated Account Inside the Live Engine

| Field | Value |
| ----- | ----- |
| Status | Proposed — implementation in progress |
| Branch | `feat/sim-account` |
| Date | 2026-12-07 |
| Related | [paper-trading.md](paper-trading.md) · [architecture.md](architecture.md) · [qt-client-design.md](qt-client-design.md) |

## 1. Goal

One `pulsetrader trade` process must manage **two accounts at the same time**:

1. the **live account** on Gate.io (real money, real Gate execution), and
2. a **simulated account** with virtual funds that trades against the same real
   market data (currently XAUUSD CFD), executed by the local `PaperVenue`.

The Qt client shows both accounts and their CFD positions side by side. There
is no second engine to launch or manage: the simulated account starts and stops
with the live engine.

### Non-goals (P1)

- Simulated futures/spot trading (`PaperVenue` is CFD-only today).
- Simulated strategy instances inside the sim stack (P2); P1 accepts manual,
  REPL, MCP and GT/external-runtime orders.
- A single control port with an `account` selector (P3, optional).
- Gate's exchange-side demo account (no API access; CFD has no demo venue).

## 2. Current state

Today "paper" is a **separate process**: `pulsetrader paper --config
trading.paper.toml` requires `[paper].enabled = true`, forbids exchange
credentials, arms a process-wide REST/WS guard, and takes its own lock, state
file, trade DB and control port (8082). The engine core is single-account:
`EngineServices` infers "paper" from `m_paperVenue != nullptr`, and one
`PositionManager`, `RiskManager`, `DrawdownGuard`, `OrderFlowExecutor` and
`TradeRecorder` serve the whole process.

The Qt client already renders two accounts: a primary controller (live 8081 or
paper 8082) plus a read-only mirror controller attached to the opposite port.

## 3. Architecture decision

**Co-host a second, complete execution stack inside the live process**
(`SimAccountRuntime`). The live stack is not modified; the sim stack is a
second set of the existing components.

```
pulsetrader trade (one process, one engine.lock)
├── Live stack (unchanged)
│   ├── L1 Gate REST/WS (credentialed)
│   ├── L3 feeds · L6 strategies · L7 PositionManager/DrawdownGuard/RiskManager
│   ├── L8 OrderFlowExecutor → Gate execution
│   └── L9 EngineServices A + JsonRpcServer 127.0.0.1:8081
└── SimAccountRuntime (only when [sim_account].enabled)
    ├── public CFD REST client (empty credentials) + REST-poll MarketFeed
    ├── PaperAccount + PaperVenue + PaperAccountStore (data/paper-state.json)
    ├── PositionManager + DrawdownGuard + RiskManager (isolated book)
    ├── OrderFlowExecutor whose only CFD placer/tracker is PaperVenue
    ├── TradeRecorder (data/trades-paper.db)
    └── EngineServices B + JsonRpcServer 127.0.0.1:8082
```

### Why not an account dimension inside `EngineServices`

Routing live vs sim orders through one service bundle requires touching ~10
process-wide `m_paperVenue != nullptr` sentinels, account-less position/order
ids, one shared risk/drawdown stack, one idempotency cache and one trade
ledger. A single missed branch can route a real close into the venue (or a sim
close to the exchange). The co-host keeps isolation **structural**: the sim
stack has no live placer at all, so a misrouted sim order fails closed with
"No executor for market_type" instead of reaching Gate.

## 4. Safety invariants

1. **The process-wide paper guard stays OFF.** It would block every private
   REST/WS call of the live account. The sim stack is safe without it because
   its Gate client is constructed with **empty credentials** and its only
   order path is `PaperVenue`, which never calls Gate.
2. **No shared book.** Separate `PositionManager`, `DrawdownGuard`,
   `RiskManager`, `OrderRateLimiter`, `OrderFlowExecutor` and `TradeRecorder`.
   Live exit supervisors (`GoldTrader`, `ProtectiveExitManager`,
   `ensureFuturesStops`, the grid) never see sim positions; the sim stack never
   runs exchange reconciliation or ghost pruning.
3. **Separate locks.** The live process keeps `data/engine.lock`; the sim
   runtime takes `data/engine.paper.lock` (the standalone paper lock), so a
   standalone paper engine cannot run against the same state file at the same
   time.
4. **Config separation.** `[paper]` remains a standalone profile and stays
   mutually exclusive with `[sim_account]`. `[sim_account]` requires live
   credentials, CFD wiring and contract sizes; its state/DB paths must not
   collide with the live SQLite file.
5. **Sim failure is not live failure.** A lock/state/bind failure is logged
   critical and the sim stack stays down; the live engine keeps trading.
6. **No credential exposure.** The sim stack uses the live `ExchangeConfig`
   with `apiKey`/`apiSecret` cleared; only public market-data endpoints are
   reachable.

### 4.1 Shared market data (2026-12-10)

The dashboard renders the SIM (8082) and LIVE (8081) accounts side by side.
Each stack used to poll Gate's CFD ticker independently, so the two cards'
prices and floating PnL drifted apart by a poll phase. The live engine now
owns the only CFD ticker poll:

1. `SimAccountRuntime` receives a `SimTickerSource` (the live feed's
   `TickerCache`) and disables its own REST ticker poll
   (`MarketFeed::setTickerPollingEnabled(false)`) — K-line polling is
   untouched, the sim stack still owns its bar history.
2. Every 200 ms the sim tick loop copies the live ticker into the sim cache,
   so PaperVenue fills/stops and the GT runtime mark against the live quote.
3. The same source is installed with `EngineServices::setMarkSource`, so both
   `get_positions` replies re-mark CFD positions from the live cache at
   serialization time and carry the SAME current price.
4. The live engine also refreshes its CFD position marks from that cache every
   200 ms; the exchange sync alone only re-marks every ~10 s.

The Qt client additionally phase-locks the two controllers' poll timers
(`EngineController::alignPolling`). Result: the SIM and LIVE cards update on
the same tick and show identical market prices.

## 5. Configuration

```toml
# Live profile (trading.toml). The sim account is optional and off by default.
[sim_account]
enabled = true
account_id = "sim-default"
db_path = "data/trades-paper.db"

# The same venue economics as [paper], minus the process-mode switch.
state_file = "data/paper-state.json"      # continues the existing paper wallet
lock_file = "data/engine.paper.lock"
history_db = "data/trades.db"             # read-only 1m warmup history
initial_balance_usdt = 10000.0
seed_from_live = true                     # first-run seed = live balances
maker_fee_rate = 0.0002
taker_fee_rate = 0.0005
spot_fee_rate = 0.001
cfd_commission_usdt_per_lot = 6.0
cfd_swap_usdt_per_lot_per_day = 0.0
slippage_bps = 0.0                        # set 0.12 for XAUUSD (~0.10 USD spread)
fill_ratio = 1.0
max_mark_age_ms = 5000
maintenance_rate = 0.005
cfd_stop_out_level = 0.4                  # CFD cross-margin: equity <= 40% of margin
stop_out_enabled = true
snapshot_interval_ms = 1000

symbols = ["XAUUSD"]
[sim_account.contract_volume]
XAUUSD = 100.0        # 1 lot = 100 oz
[sim_account.price_tick]
XAUUSD = 0.01

[sim_account.control]
bind_address = "127.0.0.1"
port = 8082
```

`seed_from_live = true` seeds a **first-run** ledger from the live account's
real per-leg balances (spot USDT / futures USDT / CFD USD) instead of
`initial_balance_usdt`. All three legs must be readable: a partial snapshot
(any leg's REST query failed) falls back to `initial_balance_usdt` rather than
seeding the missing leg as zero. Once the state file exists the option is
inert, and an unauthenticated live lookup also falls back.

Rules enforced by the validator:

- `[sim_account]` + `[paper]` is rejected (two simulation identities).
- `testnet = true` is rejected (the TradFi CFD venue is mainnet-only).
- `control.port` must differ from the live control port and bind loopback.
- Every `symbols[]` entry needs a positive `contract_volume` (the
  authenticated symbol-detail endpoint is unavailable to the sim client).
- `db_path` must differ from `[sqlite].dbPath`; the state file must not equal
  the live trade DB.
- Unknown keys inside `[sim_account]` are hard errors (same fail-closed rule
  as `[paper]`).

## 6. Control plane

The sim stack reuses `makeMethodRegistry(EngineServices&)`, so **port 8082
speaks exactly the same 41 methods and JSON shapes** as the standalone paper
engine. Nothing on 8081 changes. P1 does not add an account selector or a
`sim_account` block to `get_status`; those are P3/P1.1 respectively. The sim
stack enables the external-order gate unconditionally — its exposure is
virtual, so GT may trade it without touching the live profile's
`[control] external_orders_enabled`. Manual/REPL/MCP/GT order paths are
unchanged. GT's runner keeps targeting 8082 and now reaches a stack inside
the live process.

## 7. Client

- The engine already exposes both accounts; the client's primary/ mirror
  controllers (8081 live, 8082 sim) need no wiring change.
- The live config the Qt client generates includes `[sim_account]` with
  `enabled = true`, port 8082 and the paper defaults, so every client-managed
  live engine co-hosts the simulated account.
- The dashboard keeps two account cards and two CFD position tables; the
  paper side is relabelled **SIM** ("模拟") and the endpoint is 8082.
- P1 leaves the controller/transport wiring untouched. A `sim_account` block
  in `get_status` and hiding the legacy "Start paper engine" control while the
  live engine hosts a sim account are follow-ups (P1.1).

## 8. Persistence and migration

- P1 reuses `data/paper-state.json` and `data/trades-paper.db`, preserving the
  existing paper wallet, positions and trade history.
- Before starting a live engine with `[sim_account].enabled`, stop any
  standalone paper engine: the shared `data/engine.paper.lock` enforces this.
- The standalone `paper` subcommand and `trading.paper.toml` remain available
  as a development tool (e.g. no live account available).

## 9. Lifecycle

1. `runTrade` builds and starts the live stack exactly as today.
2. Once the live stack is up (and the CFD symbol metadata is known), the sim
   runtime is constructed: config copy → credentials cleared → lock → state
   load → venue/feed/tracker → EngineServices → RPC start → tick thread.
   Before the feed starts, the trailing 500 1m bars are seeded read-only from
   `[sim_account].history_db` (`data/trades.db` carries the accumulated XAUUSD
   CFD history); the control port opens only after the buffer is warm, or
   after a 15 s fallback wait. This is what lets GT's `on_start` warmup see
   bars immediately instead of starting cold behind the REST backfill.
3. The tick thread calls `services.tickPaperVenue(now_ms)` every 200 ms and
   feeds the sim drawdown guard; `PaperAccountStore` owns its writer thread.
4. Shutdown stops the RPC server, then the store (final snapshot), then the
   feed; the live stack then shuts down as usual.

## 10. Acceptance tests

- Config: live credentials + `[sim_account]` accepted; `[paper]` + sim
  rejected; port collision / testnet / missing contract volume rejected;
  unknown key rejected.
- Runtime: a sim market order fills through `PaperVenue`; a sim futures order
  fails closed with "No executor for market_type" and never touches Gate.
- Isolation: opening/closing a sim position leaves the live `PositionManager`
  untouched; the live 8081 `get_status` response is unchanged (no
  `sim_account` block until P1.1, see §6), while the sim stack's 8082
  `get_status` reports `mode = "paper"` / `simulated = true`.
- Regression: the existing engine suite stays green; the Qt client tests stay
  green.

## 11. Phases

| Phase | Scope |
| ----- | ----- |
| **P1 (this branch)** | `[sim_account]`, `SimAccountRuntime`, live-engine wiring, client generated config + SIM label; manual/REPL/MCP/GT orders only |
| P2 | Simulated strategy instances (`[sim_account.strategy]`) and a per-account risk overlay |
| P3 | Optional `account=live\|sim` selector on the 8081 control plane; retire the mirror |
| P4 | Retire the standalone paper process if it is no longer used |

## 12. Risks

- **Duplicated market data**: the sim stack polls the public CFD REST feed.
  One extra poller per live engine; no WebSocket, no private calls.
- **Co-hosted sim runtime is CFD-only**: the shared `PaperVenue` now also
  models USDT-M futures for the standalone/embedded paper engine (the weekend
  ETH mode, see `docs/eth-weekend-mode.md`), but `SimAccountRuntime` still
  wires only the CFD feed and placer. Spot simulation remains unsupported.
- **Operator cost**: the second control port is another surface; in P1 it is
  loopback plaintext (the Qt client's transport is plaintext too, and the live
  `[control]` token/TLS is not inherited). TLS/token parity is a follow-up.

## 13. Signal silence watchdog

A quiet sim account is normal when no strategy setup fires, but a dead
runtime or a forgotten brake must not look the same. `scripts/sim_silence_notify.py`
is a read-only watchdog that tails the embedded GT runner log
(`$XDG_RUNTIME_DIR/pulseTrader/logs/gt/gt.log`) and counts member entry signals
(`<member>: <reason> entry=...`) and leader intents (`OPEN xau_team ...` /
`REJECT xau_team ...`).

- **Silence alert**: when the XAUUSD CFD market is open and no signal/intent
  has appeared for `PULSE_SIM_SILENCE_MIN` minutes (default **90**), it sends
  one alert through the existing ntfy `alerts` channel. It re-arms on new
  activity; `PULSE_SIM_SILENCE_REPEAT_MIN` > 0 repeats during a long episode.
- **Market gate**: trades Sunday 18:00 ET through Friday 17:00 ET with the
  daily 17:00–18:00 ET break (America/New_York, DST-aware). A session also
  needs a fresh 1m bar (`PULSE_SIM_BAR_FRESH_SEC`, default 300 s), so
  weekends, the daily break and holidays do not raise false silence alerts;
  each reopen starts a fresh silence window.
- **Brake alerts**: `TEAM PAUSED:` / `TEAM KILL:` lines are reported
  immediately (with the reason); `TEAM RESUMED:` clears the pause state.
  Silence alerts are suppressed while the team is paused.
- **State**: `~/.local/state/pulse-sim-silence/state.json` remembers the last
  activity/alert so a service restart does not duplicate an alert.
- **Read-only**: it reads the log and calls only `get_market`,
  `get_gt_status` and `get_status` on the sim control socket (8082). It never
  places, closes or modifies an order.
- **Service**: `deploy/pulse-sim-silence.service` (systemd user unit) runs the
  loop every 15 s with `PULSE_SIM_SILENCE_MIN=90`. Override settings in
  `~/.config/pulse-sim-silence.env` and restart the unit.

```bash
# inspect the current evaluation without sending anything
python3 scripts/sim_silence_notify.py --status
# send one test alert through ntfy
python3 scripts/sim_silence_notify.py --test
# install / operate the unit
cp deploy/pulse-sim-silence.service ~/.config/systemd/user/
systemctl --user daemon-reload && systemctl --user enable --now pulse-sim-silence
journalctl --user -u pulse-sim-silence -f
```
