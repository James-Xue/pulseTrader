# Weekend ETH mode — one-click paper simulation

> Status: implemented 2026-12-12 on `refactor/single-process-client`.
> Operator decision: the CFD gold market is closed on weekends, so the
> operator runs ETH futures in **simulation** instead of shutting the desk
> down. This document is the source of truth for that mode.

## What the switch does

One button on the Dashboard (`ETH 模拟`) performs this sequence:

1. **Disarms the gold mirror first.** It writes `sync_real = false` and
   `reverse = false` through `PackControl` into
   `<gold-trader-mind>/data/xau_pack/control.json`. That file survives the
   engine stop, so leaving it armed would keep the gold executor aimed at a
   live account with no CFD stack.
2. **Stops the live engine.** The embedded GT runtime and the co-hosted
   gold sim stop with it (operator choice: both stop for the weekend).
   Existing real positions stay on the exchange; nothing is flattened.
3. **Starts the embedded paper engine** with a generated ETH profile and
   attaches the primary controller to `127.0.0.1:8082`.

The Dashboard then renders the paper account scoped to the **futures** leg:
ETH_USDT quotes, positions, orders, signals and the five strategies.

`回切黄金` stops the paper engine, restores the live preferences and asks
for a client restart. The restart is required because the embedded GT
runtime finalizes CPython when its engine stops and cannot re-initialize in
the same process (`GtRuntime::start()` refuses with "restart the process").
The vault is unlocked on restart only through the operator-authorized local
exception (2026-12-30): an owner-only 0600 `vault.pass` next to `vault.bin`
(default `~/.config/pulseTrader/pulseTrader/vault.pass`;
`PULSE_VAULT_PASSWORD_FILE` overrides the path to that password file, never
`vault.bin`) lets the client auto-unlock and auto-connect without operator
input; deleting or renaming that file disables auto-unlock, and it is never
committed. Do not point `PULSE_VAULT_PASSWORD_FILE` at `vault.bin`:
`changePassword()` would treat it as a valid password file and replace the
vault with the plaintext password (known residual, not yet guarded).

## Generated ETH profile

`EngineLauncher::buildPaperConfig(proxy, repoRoot, "futures", "ETH_USDT")`
emits:

| Setting | Value |
|---|---|
| symbol / market | `ETH_USDT` / futures (USDT-M perpetual) |
| strategies | `momentum_scalper`, `mean_reversion_scalper`, `supertrend_scalper`, `eth_scalper`, `ema_resonance_scalper` |
| auto-trading | `signal_only = false` (all five place paper orders) |
| order unit | **10 contracts = 0.1 ETH per strategy order** (Gate ETH_USDT is 0.01 ETH/contract); one contract was too small |
| ledger seed | 100 USDT per leg (the futures leg is the one that trades) |
| notional caps | `maxPositionNotionalFutures = 600`, `maxSymbolNotional = 600` (two 10-contract positions up to ~$3000 ETH), `maxOpenPositions = 2` |
| drawdown | 50% paper-only breaker |
| venue stop | `futures_catastrophe_stop_pct = 0.05` (5% from entry) |
| fees | maker 0.02% / taker 0.05%; every fee is rounded **UP** to 0.0001 USDT (ceiling rule, never floor) and the client displays four decimals |
| ledger files | `data/eth-paper-state.json`, `data/eth-trades-paper.db`, `data/engine.eth-paper.lock` |

The ETH ledger is deliberately separate from the gold paper ledger. A
weekend ETH run never overwrites `paper-state.json` or `trades-paper.db`,
and both engines can never run against the same state file.

## PaperVenue futures semantics

`PaperVenue` now simulates two markets:

- **CFD** — unchanged: flat 6 USDT/lot commission on the buy leg,
  `sl_price`/`tp_price` attached to the entry order.
- **Futures** — notional margin at the order's leverage, maker/taker fees on
  the fill notional, and **one-way netting**: an opposite-side fill closes
  existing positions FIFO and opens only the remainder (Gate's USDT-M
  account is one-way, and the engine's completion handler nets the same
  way). Reduce-only orders are pure closes. A hedge-style venue left the
  engine book flat while the venue held two positions — found in the
  2026-12-12 smoke test and fixed before hand-off.
- The venue cannot place exchange trigger orders, so a futures position gets
  the configured catastrophe stop (`futures_catastrophe_stop_pct`) when the
  entry order carries none. `tick()` exits it gap-honest at the observed
  mark, exactly like a CFD stop.
- Restored positions persist their `market_type`; state files written before
  this change load as CFD.

The paper venue is wired as **both** the CFD and futures placer/tracker in
paper mode (`apps/pulsetrader/main.cpp`). The symbol registry is seeded from
`[paper.contract_volume]` with the market inferred from the strategy
instances, so ETH_USDT's quanto (0.01 ETH/contract) is correct without an
authenticated symbol-detail call.

## Per-strategy attribution

The aggregator keeps its public id `signal_aggregator`, but now carries
`contributor_id` — the instance id of the strongest signal on the winning
side. `OrderFlowExecutor` uses it for the position attribution and the trade
recorder, and `matchInstanceConfig` recognises the runtime id form
`<name>_<symbol>`. Without this, every aggregated fill was attributed to the
first instance on the symbol, which made a five-strategy simulation useless
for per-strategy PnL.

## Operating notes

- The switch needs the embedded client build
  (`PULSE_BUILD_QT_CLIENT=ON`, `PULSE_ENABLE_GT=ON`). A standalone client
  refuses the ETH paper profile rather than silently starting the gold one.
- `engine.paperProfile` (`gold` / `eth`) is persisted in QSettings, so
  reopening the client returns to the same paper mode.
- The mode is simulation only: no real order path is created (empty
  credentials, paper guard armed, `PaperVenue` is the only placer).
- To debug the engine without the UI, generate the profile and run it:
  `./build_single/apps/pulsetrader/pulsetrader paper --config <eth.toml>`.
- Unit coverage: `test_paper_venue.cpp` (futures leg, fees, reduce-only
  close, catastrophe stop), `test_config_paper.cpp` (new parser key),
  `tst_secretstore.cpp` (generated ETH profile).
