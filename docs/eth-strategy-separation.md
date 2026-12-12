# ETH Strategy Pack — Separation Design

> Status: **implemented** (2026-12-12); operator decisions recorded in §7.
> Phase 0 (identity), Phase 1 (config isolation / atomic_params / post-only)
> and Phase 2 (family-scoped AI, unit-aware bounds, configurable grid gate,
> state/exit split) are in the tree and green. Phase 3's live path is enabled:
> ETH mode's 8081 real-account engine trades the pack. The remaining Phase 3
> items are the maker fill model in the backtester and the 1R sizing study.
> This document is the source of truth for how the ETH strategy family is
> separated from the existing XAUUSD/CFD strategy surface.
>
> Operator decision: ETH strategies are initially modelled on the CFD
> strategies, but will be optimised independently for ETH market conditions.
> ETH optimisation must never change the existing XAU/CFD strategies.
> Naming rule: every ETH strategy name starts with `eth_`; every existing
> XAU/CFD name stays byte-identical.

## 1. Goal and non-goals

**Goal.** Give the ETH strategy pack its own identity, configuration,
parameters, tuning and (later) code, so that an ETH-only change cannot alter
the behaviour of:

1. the GT Python gold team (`gt/**`, `gt/config/*.json`);
2. the C++ CFD strategies in `trading.toml` / `trading.paper.toml`
   (momentum / mean_reversion / supertrend on XAUUSD);
3. the L7 `gold_trader` and its `risk/SuperTrend` implementation;
4. the sim→real gold mirror and the generated gold live profile.

**Non-goals (for this design):**

- Rewriting the CFD strategy classes or their defaults.
- Co-hosting ETH futures and XAUUSD CFD strategies in one engine process.
  The single `active_market` gate and the global risk book make this
  unsafe; the existing process-level separation is the right boundary.
- Changing the GT runtime, its team roster or the XAU pack.

**Success criteria:**

- An ETH-only change (rule, parameter, class, config) ships without any diff
  to XAU/CFD files or runtime ids.
- The gold live/paper profiles and GT configs are pinned by golden tests.
- ETH strategy ids are `eth_*`; XAU/CFD ids are unchanged.
- ETH performance is attributable per strategy (`contributor_id`), and
  backtests can reproduce both maker and taker economics.

## 2. Current-state coupling (verified)

| Coupling | Evidence | Blast radius |
|---|---|---|
| One template-method base for all kline strategies | `src/strategy/scalping/UnifiedScalper.hpp:63-178`; gate order and `computeAtr`/`computeEma` shared | Any ETH edit to the base changes XAUUSD strategies |
| Generic classes instantiated on both markets | `trading.toml:242-321` (ETH_USDT) and `:330-373` (XAUUSD) configure the same `momentum_scalper`, `mean_reversion_scalper`, `supertrend_scalper` | Class edits change gold |
| One shared default block | `src/strategy/StrategyParams.hpp:71-98`; only `min_confidence`, `order_quantity`, `auto_trade` are seeded per instance (`apps/pulsetrader/main.cpp:1668-1686`) | Tuning an ETH period by editing defaults retunes gold |
| Runtime id is class-derived | `UnifiedScalper::id() = idPrefix() + "_" + symbol` (`UnifiedScalper.cpp:25-28`); each subclass hardcodes `idPrefix` | A config alias does not create a new id; attribution/params keyed by id |
| One flat `custom_params` namespace | `src/core/config.hpp:438-442`; static, read once (`UnifiedScalper.cpp:193-197`) | Wrong-family keys are silently ignored; no hot reload |
| AI applies one delta set to every handle | `src/ai/AiPipeline.cpp:114-138`; `PromptBuilder.cpp:125-130` | An ETH-context AI cycle can rewrite CFD atomics in a mixed process |
| Global direction gate | `src/strategy/StrategyManager.cpp:210-222`; `main.cpp:2802-2813` | `switch cfd` pauses all futures strategies, including ETH |
| One aggregator threshold/cooldown | `config.hpp:460-479`; `SignalAggregator.cpp:125-126` | One tuning value for both families if co-hosted |
| Mixed config files | `trading.toml` / `trading.paper.toml` contain both ETH and CFD instances and one `[risk]` block | ETH sizing edits are authored inside the CFD profile |
| Two ETH parameter sources, already drifted | `trading.toml:274-324` (disabled instances, order_quantity 20) vs `EngineLauncher.cpp:593-608` (generated profile, quantity 1) | No single source of truth |
| Hardcoded grid trend gate | `src/grid/GridManager.cpp:427` reads `"eth_scalper_" + symbol` | Renaming/splitting the ETH trend source silently freezes the grid |
| State and exit share one channel | `EthScalper` publishes Flat every candle; `main.cpp:1755-1758, 3225-3243` closes untagged positions on the symbol | An ETH state-only signal can close manual positions |
| Unit-blind AI bounds | `src/ai/ParamBounds.hpp:30-68` (`order_quantity` hard max 0.1) | ETH contract quantities can be silently clamped/display-corrupted |

**Already separated (keep it):** the ETH paper profile has its own TOML,
ledger, lock, DB and control port (`EngineLauncher.cpp:555-662`); it is a
different process from the gold live stack. The GT Python team shares no
strategy code with C++. The gold live profile emits **zero** C++ strategy
instances (`EngineLauncher.cpp:290-299`) — gold trading is the GT team + XAU
pack + mirror. The dangerous C++ CFD surface is `trading.toml` /
`trading.paper.toml` (headless and CFD paper), backtests, and any future
co-hosted run.

## 3. Target architecture — five ownership planes

### 3.1 Rule/docs plane (contract first)

Create `docs/strategies/eth-strategy-pack.md` as the single ETH rule baseline
(following the `iron-trader.md` template): scope and ownership boundary, the
five strategy instances and their per-strategy docs, parameter provenance,
entry/exit and state-publishing rules, execution semantics (futures,
maker/taker, catastrophe stop), risk envelope, acceptance evidence, and a
change-control clause:

> The generic `StrategyParams` defaults, the XAU/CFD configs, `gt/**`,
> `gold_trader` and the mirror are outside the ETH pack's change scope.

Per the project rule, each new ETH strategy also gets a Chinese rule document
(`docs/strategies/eth-<name>.md`) **before** its code.

### 3.2 Naming and identity plane

**Registry keys / classes / config `name` / runtime id all use the same ETH
name.** Do not use config aliases: an alias of a generic class produces the
same class-derived id and no separation.

| Role | ETH name (class, registry, TOML `name`, doc) | Runtime id |
|---|---|---|
| momentum | `eth_momentum_scalper` | `eth_momentum_scalper_ETH_USDT` |
| mean reversion | `eth_mean_reversion_scalper` | `eth_mean_reversion_scalper_ETH_USDT` |
| supertrend | `eth_supertrend_scalper` | `eth_supertrend_scalper_ETH_USDT` |
| spike/trend state | `eth_scalper` (existing name) | `eth_scalper_ETH_USDT` |
| EMA resonance | `eth_ema_resonance_scalper` | `eth_ema_resonance_scalper_ETH_USDT` |

Rules:

1. **XAU/CFD names are frozen.** `momentum_scalper`, `mean_reversion_scalper`,
   `supertrend_scalper`, `orderbook_scalper`, `iron_trader`, all GT member
   names (`xau_*`), `gold_trader` and any existing ids stay unchanged.
2. Never instantiate a generic-named class on an ETH symbol, and never reuse
   an `eth_*` name on a non-ETH symbol.
3. The documented `eth_scalper` instance on `BTC_USDT`
   (`trading.toml:111`) is a legacy ambiguity. It is **not** part of the ETH
   pack. Either leave it frozen as a legacy signal source or (separately,
   with its own migration) rename it to a non-ETH name. This is an open
   decision (§7).
4. A validator check rejects duplicate `<name>_<symbol>` ids across the
   instance list, so two aliases can never share a runtime id.
5. `GridManager`'s trend-gate source must become configurable
   (`[grid].trend_gate_source_id`) before any ETH rename; the grid must not
   depend on a hardcoded string.

**Migration note:** runtime ids are persisted in the signal journal, trade
history, `get_strategy_params`/`param_history`, the grid gate and external
scripts. Rename the ETH pack **once**, in a coordinated change; historical
rows keep their old `strategy` labels, new rows use `eth_*`. Start a fresh ETH
paper ledger or document the id mapping; do not rewrite the trade DB.

### 3.3 Configuration plane

1. **One ETH source of truth.** Move the five instance definitions out of the
   C++ string block in `EngineLauncher::buildPaperConfig` into a checked-in
   `config/eth-pack.toml` (or a generated profile that `#include`s it). The
   client loads it instead of emitting literals. This makes ETH tuning a
   reviewable diff and removes the 20-vs-1 drift.
2. **Split the builder.** Extract the shared paper preamble; keep
   `buildPaperProfileGold` and `buildPaperProfileEth` as separate functions;
   dispatch on an explicit `PaperProfile` enum, not symbol sniffing. The
   standalone-build guard must key on the profile, not a hardcoded
   `cfd/XAUUSD` test.
3. **Per-instance parameters.** Add an optional `atomic_params = { ... }`
   table to `[[strategy.instances]]` (EMA/BB/SuperTrend periods, cooldown,
   stop/take-profit, `order_type`, `maker_timeout_ms`). Parse it strictly
   (unknown key = hard error), seed it in `main.cpp` and the backtest/replay
   drivers, and reuse the existing `applyAtomicParam` mapping. This removes
   ETH's dependence on the shared `StrategyParams` defaults without touching
   them. `custom_params` stays for construction-time coin knobs.
4. **Execution semantics.** The ETH pack's basic order unit is **10
   contracts = 0.1 ETH** (operator decision 2026-12-12); the risk envelope
   must admit it (`maxPositionNotionalFutures`/`maxSymbolNotional = 600`,
   `maxOpenPositions = 2`). **Maker (post-only) execution is mandatory**
   (operator decision 2026-12-12): Gate futures fees are 0.02% maker vs
   0.05% taker per side, so a taker round trip costs 2.5x the maker round
   trip. ETH instances use `order_type = "post_only"` — strict maker, no
   taker fallback: a signal that cannot rest at the touch is dropped rather
   than converted into a taker order. Market orders are reserved for
   catastrophe/forced exits (venue stop, risk flatten). The current paper
   profile omits `order_type`, so Phase 1 sets `post_only`; a maker fill
   model in the backtester is a promotion prerequisite. Every fee is rounded
   **UP** to 0.0001 USDT (never floor) in the shared `fill_math` and the
   client displays four decimals.

   **Leverage and margin (operator decision 2026-12-12):** every ETH
   instance runs **200x, cross margin only** — Gate ETH_USDT advertises
   `leverage_max = 200`, and the client's leverage endpoint always selects
   cross (`leverage=0&cross_leverage_limit=200`). Isolated margin is not
   used: isolated positions are liquidated too easily. `risk.max_leverage`
   must therefore be 200 in the ETH profiles.
5. **Separate risk/ledger.** The ETH paper profile already has its own
   ledger/lock/DB/port; keep the gold `[risk]` block untouched. A future live
   ETH profile carries its own risk envelope and capital.
6. **No ETH instances in `trading.toml` / `trading.paper.toml`.** Remove the
   disabled ETH blocks from the CFD files (after the ETH pack config exists),
   so the CFD profiles contain no ETH strategy at all. Backtests point at the
   ETH pack names/symbols explicitly.

### 3.4 Code plane

1. Create `src/strategy/eth/` with ETH-owned classes:
   `EthMomentumScalper`, `EthMeanReversionScalper`, `EthSuperTrendScalper`,
   plus the already-ETH `EthScalper` / `EmaResonanceScalper` moved or
   re-homed. Register them under the `eth_*` names in
   `makeBuiltinStrategyRegistry` and add them to the explicit CMake source
   list.
2. Start each ETH class as a **thin subclass** of the generic class,
   overriding only `className()` and `idPrefix()` (and, when the rule doc
   proves divergence, `evaluateEntry()`/`buildSignal()` — both virtual).
   `id()`, `params()`, `onTick()` and `onKline()` are `final`, so the
   warmup/news/cooldown/min-confidence safety envelope stays shared.
3. **Freeze the shared framework for ETH work:** `UnifiedScalper`,
   `MomentumScalper`, `MeanReversionScalper`, `SuperTrendScalper`,
   `StrategyParams` defaults, `StrategyRegistry` generic entries, the AI
   pipeline, `SignalAggregator` and the risk book. ETH optimisation changes
   ETH classes/config only. If ETH needs behaviour the base cannot express,
   duplicate the small helper (e.g. ATR/EMA computation) inside the ETH class
   rather than refactoring the base.
4. **Freeze the gold surface explicitly:** `gt/**`, `gt/config/*.json`,
   `src/gt/**`, `src/risk/GoldTrader.*`, `src/risk/SuperTrend.*`,
   `src/control/SimAccountRuntime.*`, the `[gt]`/`[sim_account]`/live `[risk]`
   blocks of `buildConfig`, the non-ETH half of `buildPaperConfig`, and the
   CFD branch of `PaperVenue` / gold methods of `EngineServices`.
5. **Split state from exit.** Give `TradingSignal` an explicit `is_state`
   flag (or a dedicated `SignalBoard::publishState`) so `eth_scalper`'s
   per-candle Flat state cannot close untagged positions. This is a
   prerequisite for adding more ETH state-publishing strategies.
6. **Make the grid gate configurable** (see naming rule 5).

### 3.5 Tuning, AI and backtest plane

1. **AI family scope.** Add a family tag (`eth` / `cfd`) to
   `StrategyInstanceConfig`/`StrategyHandle`, and make `AiPipeline` only
   apply deltas to handles of the same family as the prompt. Until that
   lands, never enable `[ai]` in a process that contains both families.
2. **Per-family bounds/catalog.** Move `order_quantity` and other
   unit-blind bounds to per-family tables; fix the [0.0001, 0.1] hard cap for
   ETH contract quantities.
3. **Parameter persistence.** ETH runtime tuning must land in the ETH pack
   config or a per-pack param-state file; `set_strategy_param` alone is
   in-memory and is lost on restart.
4. **Backtest discipline.** ETH backtests use the `eth_*` names and
   `ETH_USDT`, run from 2026-08-01, with a small grid and out-of-sample
   split. Evaluate **1m, 5m, 15m and 1h** (operator decision 2026-12-12);
   the pack may carry per-timeframe instances and no timeframe is
   pre-selected. Report **both** maker (2 bp/side, price-cross fill) and
   taker (5 bp/side) results; maker is the default execution mode, and the
   current backtester has no maker fill model, so that model is a promotion
   prerequisite. Keep the per-strategy `contributor_id` attribution so paper
   results are measurable per strategy.
5. **Economics guardrail.** Recorded ETH research: 1m median absolute return
   ≈ 3.09 bp vs a 10 bp taker round trip; 1h ≈ 22.1 bp. The 1m taker pack is
   cost-negative; the ETH pack must justify maker execution, a higher
   timeframe, or a volatility/regime filter before any live promotion.

### 3.6 GT member roster on ETH paper (2026-12-12)

The operator asked the ETH team to mirror the GT Python member set. The gold
GT runtime cannot host futures members: the team config has no symbol/market
field, the member classes hardcode `XAUUSD`/`cfd`, the leader uses a 0.01-lot
grid with mandatory CFD sl/tp, and the embedded `stack="sim"` account is
CFD-only. The ETH team therefore runs as a **standalone Python runner**
against the ETH paper engine:

- `gt/config/team.eth.paper.json` — the same seven enabled members with
  `symbol="ETH_USDT"`, `market_type="futures"`, 10 contracts (0.1 ETH), and
  USD distances/caps scaled for ETH (~1460 vs XAU ~4000).
- `scripts/run-eth-team.py` — connects to `127.0.0.1:8082`, ledger
  `data/eth-team-ledger.db`, fee 5 bp/side. The ETH paper profile enables
  `[control] external_orders_enabled` for this caller-authoritative path.
- `TeamLeader` gained a futures branch (whole contracts, no CFD sl/tp,
  futures equity); the gold CFD path is unchanged.
- The Team page loads the ETH roster when the paper profile is `eth` and
  renders the GT member table (`eth_team:<member>:<seq>` attribution).
- **Paper only.** Live GT-on-ETH needs a maker execution model and a reviewed
  change to the sim-only/CFD GT runtime; the C++ ETH pack remains the live
  path.

## 4. Phased delivery

Every phase is independently shippable and must leave the gold side
byte-identical.

**Implementation status (2026-12-12):** Phase 0, Phase 1 and Phase 2 are
shipped in the working tree. Phase 3 is partially shipped — live ETH execution
is enabled through the ETH mode's 8081 engine; the maker fill model in the
backtester and the 1R study remain open.

### Phase 0 — Identity and source of truth (smallest change)

- Add the `eth_*` thin classes (className/idPrefix only) and register them.
- Rename the ETH pack instances in the generated config to the `eth_*` names;
  add `eth_scalper`/`eth_ema_resonance_scalper` as ETH-pack members.
- Add the duplicate-id validator check.
- Create `docs/strategies/eth-strategy-pack.md` + the per-strategy rule docs
  (Chinese, per the project rule).
- Add golden tests for the gold live/paper profiles; update the pinned
  registry/ETH-profile tests.
- Result: ETH strategy ids are `eth_*`; XAU/CFD unchanged.

### Phase 1 — Config isolation and per-instance parameters

- Checked-in ETH pack config; split `buildPaperConfig` into gold/ETH builders
  with an explicit profile enum.
- `atomic_params` per instance + strict parsing + seeding in engine/replay.
- Maker-first execution config for ETH; parameter persistence.
- Result: ETH tuning lives entirely in ETH files; shared defaults untouched.

### Phase 2 — Runtime guardrails

- Family-aware AI (no cross-family deltas), per-family bounds.
- Configurable grid trend-gate source.
- State/exit split.
- Result: ETH and CFD can share a binary without cross-writing, even before
  a live ETH stack exists.

### Phase 3 — ETH logic and live readiness

- ETH classes diverge (entry/exit/state) only where the rule doc requires it;
  shared framework stays frozen.
- Backtest campaign across 1m/5m/15m/1h (maker + taker, 2026-08-01+, small
  grid, OOS) and a paper run with per-strategy attribution.
- Live ETH execution (2026-12-12 operator decision): ETH mode's 8081
  real-account engine trades the five-instance pack directly — 200x cross,
  post-only, its own risk envelope and the live trades DB — while the gold
  GT/sim stack stays stopped. 1R sizing remains the next refinement once the
  backtest campaign fixes the stop policy.
- Result: ETH is a separately owned product line.

## 5. Regression gates (required on every ETH change)

| Gate | What it proves |
|---|---|
| Golden gold live + gold paper profiles | ETH work cannot alter gold config text |
| `gt/config/*.json` checksum/lint | GT roster/thresholds unchanged |
| `test_paper_venue` CFD cases | Shared venue CFD behaviour unchanged |
| `test_gt_runtime`, `test_integration_embedded_gt_sim` | Gold team path unchanged |
| `test_strategy_registry` id/name expectations | ETH ids added, gold ids intact |
| `tst_secretstore` gold profile + ETH profile | Client generation unchanged/consistent |
| ETH backtest (1m/5m/15m/1h, maker + taker, 2026-08-01+, OOS) | No promotion without positive net edge |
| ETH paper run with `contributor_id` attribution | Per-strategy PnL measurable |

The reverse gate also applies: a CFD/gold change must run the ETH pack tests.
The CFD class files and `StrategyParams` defaults are **read-only** for ETH
work; a diff touching them fails review unless it is an explicit, separately
approved shared-framework change.

## 6. Rename impact checklist

- Runtime ids in the signal journal, `param_history`, trade history, grid
  gate, external scripts and `get_signals` consumers.
- `OrderFlowExecutor::matchInstanceConfig` requires the TOML `name` to equal
  the class `idPrefix` (and `<name>_<symbol>` to equal the runtime id);
  thin ETH subclasses satisfy this by construction. Never rely on the
  fallback-first-instance path for attribution.
- Pinned tests: `tests/unit/strategy/test_strategy_registry.cpp` (names, ids,
  count), `test_eth_scalper.cpp`, `client/qt/tests/tst_secretstore.cpp`
  (generated profiles).
- The running ETH paper session must be restarted after the rename; existing
  positions keep their old attribution until closed.

## 7. Operator decisions (resolved 2026-12-12)

1. **Legacy `eth_scalper` on BTC_USDT** (`trading.toml:111`) — **frozen as a
   legacy signal source and grandfathered out of the ETH pack.** It is
   disabled and signal-only today; its documented purpose is a future BTC
   grid trend gate (`GridManager` reads `eth_scalper_<symbol>`). Rename it to
   a non-ETH name only when a BTC grid is actually enabled, and only after
   the grid trend-gate source becomes configurable. Do not extend it, do not
   register an `eth_*` class for BTC under the ETH pack, and do not let the
   grandfather clause authorize new non-ETH uses of the `eth_` prefix.
2. **ETH live capital, 1R sizing and exit authority** — provisional default
   (finalize at Phase 3 with concrete numbers): ETH live is a separate
   profile/process with its own risk envelope and dedicated capital, running
   200x **cross** margin (operator decision 2026-12-12); sizing starts at 10
   contracts (0.1 ETH) and moves to a 1R rule (risk budget ÷ stop distance)
   once the backtest campaign fixes the stop policy; exits are owned by the
   ETH strategy signals plus the engine's L7 protective exits, exactly like
   BTC futures — never by GT/gold. The gold live stack and its capital stay
   untouched.
3. **Maker vs taker** — **maker (post-only) is mandatory.** Gate futures
   maker 0.02% vs taker 0.05% per side means a taker round trip costs 2.5x
   the maker round trip. ETH instances use `order_type = "post_only"` with
   **no taker fallback**: a signal that cannot rest at the touch is dropped.
   Taker is reserved for catastrophe/forced exits. The backtester needs a
   maker fill model before any maker-first hypothesis is promoted.
4. **ETH timeframe** — evaluate **1m, 5m, 15m and 1h** in the backtest
   campaign. The pack may carry per-timeframe instances; promotion requires
   positive net edge after maker fees on an out-of-sample split, and no
   timeframe is pre-selected.
5. **Docs language** — confirmed: architecture docs English (project rule),
   per-strategy rule docs Chinese (operator rule); the ETH pack doc follows
   the same split.
