# pulseTrader — Architecture

> **Branch note (2026-12-09):** this document describes
> `refactor/single-process-client`, an independent technical route. It is NOT
> merged into `main`; the two lines evolve separately.
>
> **Version:** 0.1.0-dev\
> **Language:** C++20\
> **Exchange:** Gate.io (REST + WebSocket)\
> **Namespace:** `pulse::`\
> **Build system:** CMake + vcpkg

---

## Table of Contents

- [pulseTrader — Architecture](#pulsetrader--architecture)
  - [Table of Contents](#table-of-contents)
  - [1. Project Overview](#1-project-overview)
  - [2. High-Level Architecture](#2-high-level-architecture)
  - [3. Module Reference](#3-module-reference)
    - [Layer 1 — Exchange](#layer-1--exchange)
    - [Layer 2 — Logging \& Monitoring](#layer-2--logging--monitoring)
    - [Layer 3 — Market Data](#layer-3--market-data)
    - [Layer 4 — AI Analysis](#layer-4--ai-analysis)
    - [Layer 5 — Heartbeat Scheduler](#layer-5--heartbeat-scheduler)
    - [Layer 6 — Strategy Engine](#layer-6--strategy-engine)
    - [Layer 7 — Risk Management](#layer-7--risk-management)
    - [Layer 8 — Order Execution](#layer-8--order-execution)
    - [Layer 9 — WebUI (cross-cutting, read-only)](#layer-9--webui-cross-cutting-read-only)
  - [4. Data Flow](#4-data-flow)
    - [Market data hot path (latency-critical)](#market-data-hot-path-latency-critical)
    - [AI analysis cycle (background, every 5 minutes)](#ai-analysis-cycle-background-every-5-minutes)
    - [WebUI snapshot path (background, 200 ms – 5 min)](#webui-snapshot-path-background-200-ms--5-min)
  - [5. Threading Model](#5-threading-model)
  - [6. Key Design Decisions](#6-key-design-decisions)
    - [1. C++20 over C++17](#1-c20-over-c17)
    - [2. Heartbeat fully decoupled from the market data thread](#2-heartbeat-fully-decoupled-from-the-market-data-thread)
    - [3. Lock-free strategy parameter hot-update](#3-lock-free-strategy-parameter-hot-update)
    - [4. Fixed JSON schema for AI output](#4-fixed-json-schema-for-ai-output)
    - [5. Single exchange focus](#5-single-exchange-focus)
    - [6. WebUI as a read-only observability layer](#6-webui-as-a-read-only-observability-layer)
  - [7. Third-Party Dependencies](#7-third-party-dependencies)

---

## 1. Project Overview

pulseTrader is a C++20 high-frequency scalping framework that integrates real-time market data, AI-driven sentiment analysis, and adaptive parameter tuning into a single cohesive system. It targets the Gate.io spot and futures markets exclusively, favouring depth of integration over breadth of exchange support.

The system is structured as eight vertical layers. Each layer has a single well-defined responsibility and communicates with adjacent layers through narrow, typed interfaces. This design keeps the hot market-data path free of latency spikes caused by AI inference, disk I/O, or network calls.

---

## 2. High-Level Architecture

```
┌──────────────────────────────────────┐
│                            pulseTrader Process                             │
│                                                                            │
│  ┌──────────────────────────────────┐  │
│  │  Layer 5: HeartbeatScheduler  (every 5 min)                        │  │
│  │    └─► TaskQueue ──► AIAnalyzer (L4) ──► ParamAdvisor     │  │
│  └──────────────────────────────────┘  │
│                                      ▼ param updates (atomic writes)      │
│  ┌──────────────────────────────────┐  │
│  │  Layer 6: Strategy Engine                                          │  │
│  │    MomentumScalper | OrderBookScalper | MeanReversionScalper       │  │
│  │    SignalAggregator (weighted voting)                              │  │
│  └──────────────────────────────────┘  │
│                                      ▼ signals                            │
│  ┌──────────────────────────────────┐  │
│  │  Layer 7: Risk Management                                          │  │
│  │    RiskManager | PositionManager | StopLoss/TakeProfit Engines     │  │
│  └──────────────────────────────────┘  │
│                                      ▼ approved orders                    │
│  ┌──────────────────────────────────┐  │
│  │  Layer 8: Order Execution                                          │  │
│  │    OrderExecutor | OrderTracker | ExecutionReport                  │  │
│  └──────────────────────────────────┘  │
│                                                                            │
│  ┌──────────────────────────────────┐  │
│  │  Layer 3: Market Data  (hot path -- dedicated thread)              │  │
│  │    MarketFeed | OrderBookManager | KlineBuffer | TickerCache       │  │
│  └──────────────────────────────────┘  │
│                                      ▼ raw frames                         │
│  ┌──────────────────────────────────┐  │
│  │  Layer 1: Exchange  (Gate.io REST + WebSocket)                     │  │
│  │    GateRestClient | GateWsClient | GateWsChannels | GateAuth       │  │
│  └──────────────────────────────────┘  │
│                                                                            │
│  ┌──────────────────────────────────┐  │
│  │  Layer 2: Logging & Monitoring  (cross-cutting)                    │  │
│  │    Logger | TradeRecorder | MetricsCollector | AlertManager        │  │
│  └──────────────────────────────────┘  │
│                                                                            │
│  ┌──────────────────────────────────┐  │
│  │  Layer 9: WebUI  (cross-cutting, read-only)                        │  │
│  │    WebServer | WsServer | DashboardState                          │  │
│  │    ◄── snapshot reads from L2-L8 (lock-free / copy-on-query)      │  │
│  └──────────────────────────────────┘  │
│                                                                            │
└──────────────────────────────────────┘
```

---

## 3. Module Reference

### Layer 1 — Exchange

| Property | Value                     |
| -------- | ------------------------- |
| Headers  | `include/pulse/exchange/` |
| Sources  | `src/exchange/`           |

**Responsibility**

The Exchange layer is the sole point of contact with Gate.io. It abstracts all protocol-level details so that higher layers never need to construct HTTP signatures or handle WebSocket frames directly.

- **REST client** — Constructs signed HTTP requests using HMAC-SHA512. Handles rate limiting, retries with exponential back-off, and JSON deserialization of responses.
- **WebSocket client** — Maintains a persistent connection to the Gate.io WS gateway with automatic reconnection (exponential back-off, jitter) and heartbeat pings. Dispatches raw JSON frames to registered channel handlers.
- **Channel subscriptions** — Typed subscription helpers for each channel (order book, trades, tickers, K-lines, user orders). Each subscription maps to a concrete callback interface consumed by the Market Data layer.
- **Authentication** — Generates API key / secret based HMAC-SHA512 signatures for both REST and WebSocket private channels.

**Key files**

| File                          | Description                                               |
| ----------------------------- | --------------------------------------------------------- |
| `gate_rest_client.hpp / .cpp` | Signed REST client (libcurl + OpenSSL)                    |
| `gate_ws_client.hpp / .cpp`   | WebSocket client with auto-reconnect (websocketpp + asio) |
| `gate_ws_channels.hpp / .cpp` | Typed channel subscription registry                       |
| `gate_auth.hpp / .cpp`        | HMAC-SHA512 request signing utilities                     |

---

### Layer 2 — Logging & Monitoring

| Property | Value                    |
| -------- | ------------------------ |
| Headers  | `include/pulse/logging/` |
| Sources  | `src/logging/`           |

**Responsibility**

The Logging & Monitoring layer provides observability for all system activity without imposing latency on the hot path. All I/O in this layer is asynchronous. This is a cross-cutting infrastructure layer used by all other layers.

- **Logger** — Wraps `spdlog` with per-module named loggers (exchange, market, strategy, heartbeat, ai, risk, execution, system). Log level is configurable per module at runtime. Asynchronous sink with a bounded queue to prevent back-pressure on callers. The `system` module emits a periodic heartbeat log every 60 seconds summarizing market data rates, WS status, strategy activity, and position exposure.
- **TradeRecorder** — Persists `ExecutionReport` records to CSV (default) or SQLite (optional, via SQLiteCpp). Used for post-session PnL analysis and audit trail. The SQLite `trades` table (schema v3, 2026-12-09) also stores `mfe_usd` / `mae_usd` on close rows: the position's peak favourable and adverse floating PnL measured by `PositionManager`, surfaced by `get_trade_history` and rendered as the history view's "MFE / MAE" column.
- **MetricsCollector** — Accumulates and computes trading performance metrics on a rolling basis: net PnL, gross PnL, win rate, average win/loss ratio, Sharpe ratio, maximum drawdown, and trade count. Metrics are queryable at any time by the alert system or an external monitoring interface.
- **AlertManager** — Fires outbound alerts when configurable thresholds are breached (e.g., daily loss limit approached, strategy halted, WebSocket disconnect). Supports webhook (generic HTTP POST with JSON payload) and Telegram Bot API transports.

**Key files**

| File                           | Description                           |
| ------------------------------ | ------------------------------------- |
| `logger.hpp / .cpp`            | Per-module spdlog wrapper             |
| `trade_recorder.hpp / .cpp`    | CSV / SQLite execution record writer  |
| `metrics_collector.hpp / .cpp` | Rolling PnL, Sharpe, drawdown metrics |
| `alert_manager.hpp / .cpp`     | Webhook and Telegram alert dispatcher |

---

### Layer 3 — Market Data

| Property | Value                   |
| -------- | ----------------------- |
| Headers  | `include/pulse/market/` |
| Sources  | `src/market/`           |

**Responsibility**

The Market Data layer receives raw frames from the Exchange layer (Layer 1) and maintains authoritative, always-consistent in-memory views of the market that strategy threads can query with minimal latency.

- **Market feed dispatcher** — Routes incoming WebSocket events to the appropriate sub-component (order book, K-line, ticker). Runs on a single dedicated thread to avoid lock contention on the hot path. Maintains atomic event counters (`FeedStats`) for monitoring — ticker, orderbook, and kline counts — with negligible hot-path cost (relaxed `fetch_add`).
- **Order book manager** — Applies incremental updates (snapshot + delta sequence) to maintain a full sorted order book. Validates sequence numbers and requests re-subscription on gaps.
- **K-line ring buffer** — Thread-safe circular buffer storing the N most recent candles per symbol/interval. Readers (strategy threads) hold no locks; they read via a snapshot copy-on-query pattern backed by a seqlock.
- **Ticker cache** — Lock-free cache of the latest ticker (best bid/ask, last price, 24h vol) per symbol, updated via `std::atomic` stores.
- **Symbol registry** — Central repository of instrument metadata (tick size, lot size, min notional, trading status) populated from REST at startup and refreshed periodically.

**Key files**

| File                           | Description                            |
| ------------------------------ | -------------------------------------- |
| `market_feed.hpp / .cpp`       | Event dispatcher and thread management |
| `orderbook_manager.hpp / .cpp` | Incremental order book reconstruction  |
| `kline_buffer.hpp / .cpp`      | Thread-safe ring buffer for candles    |
| `ticker_cache.hpp / .cpp`      | Lock-free latest ticker store          |
| `symbol_registry.hpp / .cpp`   | Instrument metadata and validation     |

---

### Layer 4 — AI Analysis

| Property | Value               |
| -------- | ------------------- |
| Headers  | `include/pulse/ai/` |
| Sources  | `src/ai/`           |

**Responsibility**

The AI Analysis layer collects real-time social and news signals, assembles a structured prompt, calls a Large Language Model, and translates the response into actionable parameter deltas that the Strategy Engine can consume. It depends on the Exchange layer (Layer 1) for HTTP connectivity (libcurl + OpenSSL).

- **TwitterFeed** — Connects to the X (Twitter) API v2 filtered stream to gather tweets for tracked keywords (coin names, tickers, macro events). Maintains a rolling window of recent tweets for inclusion in prompts.
- **NewsFeed** — Polls NewsAPI and CryptoPanic for recent crypto headlines. Deduplicates and ranks articles by relevance score.
- **PromptBuilder** — Assembles the final prompt from current market snapshot, recent K-line data, tweet excerpts, news headlines, and current strategy parameters. Uses a fixed system prompt that enforces the JSON output schema.
- **AIClient** — Sends the assembled prompt to an LLM backend (OpenAI GPT-4o or Anthropic Claude) via HTTP (libcurl + OpenSSL). Handles authentication, request serialization, and response deserialization. Configurable backend and model via config file.
- **AnalysisResult** — C++ struct that is the exact mapping of the fixed JSON output schema:

```
{
  "sentiment":              "bullish" | "bearish" | "neutral",
  "direction_bias":         float,          // -1.0 to +1.0
  "volatility_forecast":    "low" | "medium" | "high",
  "confidence":             float,          // 0.0 to 1.0
  "recommended_param_deltas": {
    "entry_threshold_delta":  float,
    "position_size_delta":    float,
    "stop_loss_delta":        float,
    "take_profit_delta":      float
  }
}
```

- **ParamAdvisor** — Receives `AnalysisResult`, validates deltas against safety bounds, and applies them atomically to each active strategy's `StrategyParams`.

**Key files**

| File                        | Description                                   |
| --------------------------- | --------------------------------------------- |
| `twitter_feed.hpp / .cpp`   | X API v2 filtered stream client               |
| `news_feed.hpp / .cpp`      | NewsAPI / CryptoPanic polling client          |
| `prompt_builder.hpp / .cpp` | Context assembly and system prompt management |
| `ai_client.hpp / .cpp`      | HTTP LLM backend client (OpenAI / Claude)     |
| `analysis_result.hpp`       | Fixed JSON schema C++ mapping                 |
| `param_advisor.hpp / .cpp`  | Delta validation and atomic param application |

---

### Layer 5 — Heartbeat Scheduler

| Property | Value                      |
| -------- | -------------------------- |
| Headers  | `include/pulse/heartbeat/` |
| Sources  | `src/heartbeat/`           |

**Responsibility**

The Heartbeat Scheduler is the system's master clock for the AI analysis cycle. It fires every 5 minutes and drives the full chain from data collection through strategy parameter update, entirely asynchronously with respect to the market data thread. It depends on the AI Analysis layer (Layer 4).

- **HeartbeatScheduler** — Uses `asio::steady_timer` for high-precision 5-minute ticks. On each tick it enqueues an `OnBeat` task into the `TaskQueue`.
- **TaskQueue** — Thread-safe priority queue consumed by a dedicated worker thread. Supports cancellable tasks and prioritised execution. Prevents the WebSocket hot path from ever blocking on AI I/O.
- **Events**
  - `OnBeat` — Triggers the AI analysis pipeline.
  - `OnAnalysisDone` — Fired when `AIAnalyzer` completes; carries the `AnalysisResult` payload.
  - `OnParamUpdate` — Fired when `ParamAdvisor` has computed new parameter deltas and committed them to `StrategyParams`.

**Heartbeat flow**

```
HeartbeatScheduler (asio::steady_timer, 5 min)
        |
        v  enqueue OnBeat task
    TaskQueue  (priority queue, dedicated worker thread)
        |
        v
    AIAnalyzer  (Layer 4: TwitterFeed + NewsFeed + PromptBuilder + AIClient)
        |  AnalysisResult
        v
    ParamAdvisor  (Layer 4: computes parameter deltas)
        |  atomic writes to StrategyParams
        v
    StrategyManager  (Layer 6: strategies read new params on next tick, lock-free)
```

**Key files**

| File                             | Description                                             |
| -------------------------------- | ------------------------------------------------------- |
| `heartbeat_scheduler.hpp / .cpp` | `asio::steady_timer`-based 5-minute clock               |
| `task_queue.hpp / .cpp`          | Thread-safe priority task queue                         |
| `heartbeat_events.hpp`           | `OnBeat`, `OnAnalysisDone`, `OnParamUpdate` event types |

---

### Layer 6 — Strategy Engine

| Property | Value                     |
| -------- | ------------------------- |
| Headers  | `include/pulse/strategy/` |
| Sources  | `src/strategy/`           |

**Responsibility**

The Strategy Engine hosts one or more concurrent strategy instances, each running on its own `std::jthread`. It provides the lifecycle framework, context injection, and signal aggregation that turn market observations into trading signals. It depends on Market Data (Layer 3) for real-time data and receives parameter updates from the Heartbeat/AI layers (Layer 5 → Layer 4).

- **Abstract strategy base** — Defines the strategy contract via pure-virtual lifecycle hooks:
  - `on_tick(const Ticker&)` — called on every best-bid/ask update
  - `on_orderbook(const OrderBook&)` — called when the top N levels change
  - `on_kline(const Kline&)` — called on candle close
  - `on_heartbeat(const HeartbeatEvent&)` — called every 5 minutes
  - `on_ai_update(const AnalysisResult&)` — called after each AI analysis cycle
- **Strategy manager** — Instantiates, starts, and stops strategies. Broadcasts market events to all running strategies. Applies `ParamAdvisor` deltas by writing to each strategy's `StrategyParams`.
- **Strategy context** — Dependency-injection bundle passed to each strategy at construction: market data views, risk manager handle, order executor handle, and logger.
- **Strategy params (hot-reload)** — `StrategyParams` stores key tunable values as `std::atomic<double>` fields. `ParamAdvisor` writes updated values after each AI cycle; strategy threads read atomically without acquiring any lock.

**Built-in scalping strategies**

| Class                  | Algorithm                                                                                                                                                   |
| ---------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `MomentumScalper`      | Detects short-term momentum via EMA crossover on K-lines; enters in the direction of the cross, exits on reversal or stop-loss.                             |
| `OrderBookScalper`     | Analyses order book imbalance (bid/ask volume ratios at top N levels) to predict short-term price direction; places limit orders at optimal queue position. |
| `MeanReversionScalper` | Tracks Bollinger Band deviations on tick data; fades extremes with a tight profit target and stop-loss.                                                     |

**Signal aggregator**

When multiple strategies are active, the `SignalAggregator` collects individual buy/sell/flat signals, weights them by per-strategy confidence scores (updated dynamically by the AI layer), and emits a single consolidated signal to the Risk Management layer (Layer 7).

**Key files**

| File                                | Description                                         |
| ----------------------------------- | --------------------------------------------------- |
| `strategy_base.hpp`                 | Abstract base class and lifecycle hook declarations |
| `strategy_manager.hpp / .cpp`       | Multi-strategy orchestration                        |
| `strategy_context.hpp`              | Dependency bundle injected into each strategy       |
| `strategy_params.hpp`               | Hot-reloadable atomic parameter struct              |
| `momentum_scalper.hpp / .cpp`       | EMA crossover momentum strategy                     |
| `orderbook_scalper.hpp / .cpp`      | Order book imbalance strategy                       |
| `mean_reversion_scalper.hpp / .cpp` | Bollinger Band mean-reversion strategy              |
| `signal_aggregator.hpp / .cpp`      | Weighted voting signal combiner                     |

---

### Layer 7 — Risk Management

| Property | Value                 |
| -------- | --------------------- |
| Headers  | `include/pulse/risk/` |
| Sources  | `src/risk/`           |

**Responsibility**

Every order signal from the Strategy Engine (Layer 6) must pass through the Risk Management layer before reaching the Order Execution layer (Layer 8). This layer acts as a gate that enforces position limits, loss limits, and order rate limits.

- **RiskManager** — Central order gate. Evaluates each proposed order against all active risk rules. Returns an approval, a modification (reduced size), or a rejection with reason code.
- **PositionManager** — Tracks open positions across all strategies in real time. Aggregates net exposure per symbol and enforces portfolio-level limits (max notional, max number of open positions).
- **StopLossEngine** — Supports three stop modes per position: fixed (absolute price level), trailing (tracks best price with a percentage offset), and time-based (closes position after a maximum hold duration).
- **TakeProfitEngine** — Supports partial take-profit ladders: closes a configurable fraction of the position at each of N price targets, letting the remainder run until the stop.
- **DrawdownGuard** — Monitors rolling PnL (per strategy and aggregate). Automatically halts new order signals when daily drawdown or peak-to-valley drawdown exceeds configured thresholds. Its equity is the sum of the **mark-to-market** accounts the stack actually trades — the futures wallet and/or the CFD account, selected from the markets wired for execution (`[execution].markets`, enabled strategies, `[gold_trader]`) by `DrawdownEquityInputs::futures_enabled` / `cfd_enabled` (`computeDrawdownEquity()`). A market the stack does not trade is neither fetched nor required, so a CFD-only live profile on a CFD-only API key still feeds the breaker (2026-12-16: the futures leg 403ed and the guard had been silently skipped); every enabled leg must fetch successfully or the snapshot is skipped as incomplete (with a warning), and a snapshot with no enabled leg is never fed as zero. The leg set is persisted with the baselines (`legs` in the drawdown state file; a legacy file without it is treated as the historical two-leg basis); when the wired markets change under the same API key the saved baselines are ignored and the guard re-arms from the next heartbeat instead of comparing one leg set's peak against another leg set's equity. The spot USDT cash balance is excluded because a spot entry spends the cash leg without the token value entering the same snapshot, which read as a loss and latched a 20-hour halt on 2026-11-17. External CFD transfers are handled by **shifting the baselines**, not the equity: each new transfer in `GET /tradfi/transactions` (`exchange/CfdTransfers.hpp`) raises/lowers both the peak and the day-start baseline through `DrawdownGuard::applyExternalFlow()`, so a withdrawal neither reads as a loss nor breaks continuity at UTC midnight, and a deposit is capitalized rather than masking later losses (2026-12-10: a 27.68 USDT withdrawal produced a fake 31.6% DD). `risk.drawdown_flow_policy` selects the withdrawal rule: `shift` (default, historical) moves both baselines by the full flow; `profit_first` (2026-12-14 operator decision) spends the day's profit `max(0, equity - daily_start)` first and reduces principal only by the remainder — a profitable withdrawal therefore does not turn the withdrawn profit into a fresh loss buffer, while a withdrawal made under water still reduces the principal in full. The transfer window is bounded by the asset reply's server timestamp and checkpointed in the state file; a failed history fetch still evaluates raw equity (fail-safe against a missed loss) with a warning, and on the heartbeat that arms the first baseline a failed history read anchors the window at that snapshot's server timestamp so a later withdrawal is not skipped permanently. A snapshot that jumps more than 50% above the peak is held back until the same level repeats; downward moves are never gated, so a genuine loss always trips the breaker. The **live** baselines plus the transfer checkpoint are persisted to the account-scoped state directory (`accountStateDir()/drawdown-state.json`, resolved from `primaryAccountDb.stateDir` / the account scope — normally `data/accounts/<api-key-hash>/drawdown-state.json`; follower stacks keep their own copy under their account scope) and restored on restart (`risk/DrawdownStateStore`); the peak is continuous across days while the persisted day key lets the first heartbeat roll the daily baseline. Requirement #29 also persists the **halt latch** in the same file (`halted`, `halt_reason`, `halted_at_s`): a persisted halt is restored before traffic starts independently of the leg match (`DrawdownGuard::restoreHalt()`), an operator halt/resume is persisted immediately by `EngineServices::haltTrading()`/`resumeTrading()` (persist hook), and an existing file that cannot be read is fail-closed (`DrawdownLimitHit` 3001) rather than treated as fresh/unhalted; a legacy v1 file without halt fields loads as not halted, and zero-baseline halt-only/empty v2 states are supported — including a no-leg (`legs` `""`/`"none"`) state on a spot-only profile so the wiring-independent halt latch still persists and resumes even when no mark-to-market leg feeds baselines. The simulated account persists its baselines in the paper state file instead (paper halts are not persisted; accepted scope residual for requirement #29 — paper mode is not live risk and persisting its latch in `PaperAccount` state remains a follow-up).
- **OrderRateLimiter** — Implements a token-bucket algorithm to enforce Gate.io order submission rate limits and prevent API bans.
- **ProtectiveExitManager** — Engine-side stop-loss / take-profit supervisor. Refreshes every open position with the live ticker, evaluates the percentage-based stop and take-profit engines, and closes through `EngineServices` (the CFD close endpoint included). This is the backstop while the process is alive.
- **GoldTrader** — USD-based dynamic stop supervisor for XAUUSD CFD (strategy 1). Manages every open XAUUSD CFD position with a tighten-only ladder: hard stop at -8 USD, break-even after +2 USD of peak profit, a 1-minute SuperTrend candidate with a 1 USD buffer, and a peak-profit give-back of 5 USD that closes at market. Every tightened stop is mirrored to the exchange-native `price_sl`, so protection survives a process crash. Exit-only: it never opens positions.

**Key files**

| File                              | Description                                      |
| --------------------------------- | ------------------------------------------------ |
| `risk_manager.hpp / .cpp`         | Order gate and rule evaluation                   |
| `position_manager.hpp / .cpp`     | Cross-strategy position tracking                 |
| `stop_loss_engine.hpp / .cpp`     | Fixed / trailing / time-based stops              |
| `take_profit_engine.hpp / .cpp`   | Partial take-profit ladder                       |
| `protective_exit_manager.hpp/.cpp`| Engine-side stop / take-profit supervisor        |
| `gold_trader.hpp / .cpp`          | XAUUSD USD dynamic stop ladder (exit-only)       |
| `supertrend.hpp / .cpp`           | Stateless 1m SuperTrend used by the gold trader  |
| `drawdown_guard.hpp / .cpp`       | Rolling drawdown circuit breaker                 |
| `order_rate_limiter.hpp / .cpp`   | Token-bucket rate limiter                        |

---

### Layer 8 — Order Execution

| Property | Value                      |
| -------- | -------------------------- |
| Headers  | `include/pulse/execution/` |
| Sources  | `src/execution/`           |

**Responsibility**

The Order Execution layer is responsible for the reliable placement and lifecycle tracking of orders on Gate.io. It isolates the rest of the system from the complexity of network failures, partial fills, and exchange state inconsistencies. It depends on Risk Management (Layer 7) for approved orders and the Exchange layer (Layer 1) for order submission.

- **OrderExecutor** — Submits orders via `GateRestClient`. Implements configurable retry logic (max attempts, back-off strategy) for transient failures. Supports market, limit, and post-only order types.
- **OrderTracker** — Monitors order state after submission. Primary path: listens to private order-update events on the WebSocket. Fallback path: polls REST order status endpoint when WS events are missed or the connection is interrupted.
- **ExecutionReport** — Immutable record generated for each completed order lifecycle. Contains: symbol, side, requested quantity, filled quantity, average fill price, slippage (vs. mid-price at submission), fees paid, and latency metrics.

**Key files**

| File                        | Description                                        |
| --------------------------- | -------------------------------------------------- |
| `order_executor.hpp / .cpp` | Order submission with retry logic                  |
| `order_tracker.hpp / .cpp`  | WS push + REST polling order state tracker         |
| `execution_report.hpp`      | Immutable fill record with slippage and fee fields |

---

### Layer 9 — WebUI (cross-cutting, read-only)

> **Historical.** The WebUI was removed on the `headless` branch (2026-11);
> Layer 9 is now the JSON-RPC control plane (`src/control/`), the embedded
> HTTP MCP server, and the Qt 6 client. See §8 for the current shape.

| Property | Value                  |
| -------- | ---------------------- |
| Headers  | `include/pulse/webui/` |
| Sources  | `src/webui/`           |
| Feature  | `-DPULSE_ENABLE_WEBUI=ON` (default OFF) |

**Responsibility**

The WebUI layer provides a browser-based real-time dashboard for monitoring system activity. It is a cross-cutting observability layer — architecturally analogous to Layer 2 (Logging & Monitoring) — that reads from all other layers without participating in or influencing the trading hot path. All data access is strictly read-only.

- **DashboardState** — A dedicated low-priority thread that periodically polls snapshot data from each layer and assembles a unified dashboard state object. Poll frequencies are tiered by data volatility:

| Data source              | Access pattern                | Poll frequency |
| ------------------------ | ----------------------------- | -------------- |
| TickerCache (L3)         | `std::atomic` load            | 200 ms         |
| OrderBookManager (L3)    | seqlock snapshot copy         | 200 ms         |
| KlineBuffer (L3)         | seqlock snapshot copy         | per candle     |
| StrategyManager (L6)     | read-only query interface     | 1 s            |
| PositionManager (L7)     | read-only query interface     | 500 ms         |
| OrderTracker (L8)        | read-only query interface     | 500 ms         |
| MetricsCollector (L2)    | periodic snapshot copy        | 1 s            |
| AnalysisResult (L4)      | `atomic<shared_ptr>` load     | 5 min          |
| DrawdownGuard (L7)       | read-only query interface     | 1 s            |

- **WebServer** — Embedded HTTP server (uWebSockets) that serves the static frontend SPA and exposes REST endpoints for historical queries. Binds to `127.0.0.1` by default. All endpoints require a bearer token configured via `WebUiConfig::authToken`.
- **WsServer** — WebSocket server that pushes JSON-encoded dashboard state updates to connected browsers. Enforces a configurable maximum client limit to bound resource usage.

**Security**

- Default bind address is `127.0.0.1` (localhost only). Binding to `0.0.0.0` requires explicit configuration.
- All HTTP and WebSocket endpoints require bearer token authentication.
- The `Host` header is validated on every request to prevent DNS rebinding attacks.
- Optional TLS support is available via the existing OpenSSL dependency.

**Shutdown ordering**

The WebUI server must be stopped before any layer it reads from. On shutdown, the WebUI thread is cancelled first (via `std::stop_token`), then remaining layers proceed with their shutdown sequence. The DashboardState thread tolerates stale reads during the shutdown window.

**Dashboard panels**

| Panel                          | Data source                    | Refresh    |
| ------------------------------ | ------------------------------ | ---------- |
| Real-time order book depth map | OrderBookManager (L3)          | 200 ms     |
| K-line chart with signal marks | KlineBuffer (L3) + signals (L6)| per candle |
| Open positions & exposure      | PositionManager (L7)           | 500 ms     |
| Active order list              | OrderTracker (L8)              | 500 ms     |
| PnL curve & key metrics        | MetricsCollector (L2)          | 1 s        |
| AI analysis result card        | AnalysisResult (L4)            | 5 min      |
| Strategy status cards          | StrategyManager (L6)           | 1 s        |
| Risk status & circuit breaker  | DrawdownGuard (L7)             | 1 s        |

**Key files**

| File                           | Description                                         |
| ------------------------------ | --------------------------------------------------- |
| `dashboard_state.hpp / .cpp`   | Tiered snapshot aggregator thread                   |
| `web_server.hpp / .cpp`        | uWebSockets HTTP server with auth and static files  |
| `ws_server.hpp / .cpp`         | WebSocket push server with client limit             |
| `snapshot_types.hpp`           | Per-layer snapshot data structures                  |

---

## 4. Data Flow

### Market data hot path (latency-critical)

```
Gate.io WS Gateway
      |  raw JSON frames
      v
GateWsClient  (Layer 1)
      |  typed channel callbacks
      v
MarketFeed dispatcher  (Layer 3)
      +--► OrderBookManager  (incremental update, seqlock)
      +--► KlineBuffer       (ring buffer, seqlock)
      +--► TickerCache       (atomic store)
              |
              v  lock-free reads
      StrategyEngine  (Layer 6)  -- on_tick / on_orderbook / on_kline
              |
              v  trading signal
      RiskManager  (Layer 7)
              |  approved order
              v
      OrderExecutor  (Layer 8)
              |  ExecutionReport
              v
      TradeRecorder / MetricsCollector  (Layer 2)
```

### AI analysis cycle (background, every 5 minutes)

```
HeartbeatScheduler  (Layer 5)
      |  OnBeat task
      v
TaskQueue  (Layer 5)  -- background worker thread
      |
      v
AIAnalyzer  (Layer 4)
      +--► TwitterFeed   (X API v2 filtered stream)
      +--► NewsFeed      (NewsAPI / CryptoPanic)
      +--► PromptBuilder (market snapshot + signals)
      +--► AIClient      (OpenAI / Claude HTTP API)
              |  AnalysisResult (JSON)
              v
      ParamAdvisor  (Layer 4)
              |  atomic writes to StrategyParams
              v
      StrategyManager  (Layer 6)  -- on_ai_update / param hot-reload
```

### WebUI snapshot path (background, 200 ms – 5 min)

```
DashboardState thread  (Layer 9, low priority, independent of hot path)
      |
      |  tiered polling (frequency matches data volatility)
      |
      +--► TickerCache       (L3)  atomic load              every 200 ms
      +--► OrderBookManager  (L3)  seqlock snapshot copy    every 200 ms
      +--► KlineBuffer       (L3)  seqlock snapshot copy    per candle
      +--► StrategyManager   (L6)  read-only query          every 1 s
      +--► PositionManager   (L7)  read-only query          every 500 ms
      +--► OrderTracker      (L8)  read-only query          every 500 ms
      +--► MetricsCollector  (L2)  snapshot copy            every 1 s
      +--► AnalysisResult    (L4)  atomic<shared_ptr> load  every 5 min
      +--► DrawdownGuard     (L7)  read-only query          every 1 s
              |
              v  assembled JSON snapshot
      WsServer  (Layer 9)
              |  WebSocket push
              v
      Browser dashboard  (SPA)
```

---

## 5. Threading Model

| Thread                      | Responsibility                                                           | Lifecycle                          |
| --------------------------- | ------------------------------------------------------------------------ | ---------------------------------- |
| Main thread                 | Startup, config loading, component wiring; periodic system heartbeat log (60s) | Blocks on shutdown signal          |
| WebSocket I/O thread        | `asio::io_context` for WS connection and heartbeat pings                 | Runs for process lifetime          |
| Market data dispatch thread | Routes WS frames to Layer 3 sub-components                               | Runs for process lifetime          |
| Strategy threads (N)        | One `std::jthread` per active strategy; reads market data, emits signals | Started/stopped by StrategyManager |
| Heartbeat worker thread     | Consumes `TaskQueue`; runs AI analysis cycle                             | Runs for process lifetime          |
| Logger async thread         | spdlog async queue consumer                                              | Runs for process lifetime          |
| WebUI thread *(optional)*   | DashboardState snapshot polling + uWebSockets HTTP/WS server (low priority) | Runs when `-DPULSE_ENABLE_WEBUI=ON`; stopped first on shutdown |

Strategies use `std::stop_token` (C++20) for cooperative cancellation. The heartbeat worker thread is the only thread that performs blocking network I/O to external APIs (AI, Twitter, News); it is explicitly isolated from all market data paths.

---

## 6. Key Design Decisions

### 1. C++20 over C++17

`std::jthread` paired with `std::stop_token` gives each strategy a clean, cooperative shutdown mechanism without manually managing `std::thread` join logic. `std::ranges` and range adaptors simplify K-line window operations (sliding windows, filtered projections) that would require verbose iterator arithmetic in C++17.

### 2. Heartbeat fully decoupled from the market data thread

AI inference calls (OpenAI, Claude) typically complete in 1–5 seconds and occasionally longer. Running them synchronously on the WebSocket I/O thread or the strategy dispatch thread would introduce multi-second stalls into the hot path, causing missed ticks and stale order book state. The `TaskQueue` ensures all AI I/O executes on a dedicated background thread with no shared locks on any market data structure.

### 3. Lock-free strategy parameter hot-update

`StrategyParams` stores all tunable numerical values as `std::atomic<double>`. This makes every read from a strategy thread a single relaxed atomic load — no mutex, no condition variable, no risk of priority inversion. `ParamAdvisor` uses `store(value, std::memory_order_release)` after each AI cycle; strategy threads use `load(std::memory_order_acquire)` on the next tick, guaranteeing visibility without a lock.

### 4. Fixed JSON schema for AI output

Open-ended LLM text responses are brittle to parse reliably. pulseTrader's system prompt instructs the LLM to return exactly one JSON object conforming to a documented schema (see `AnalysisResult` above). The `AIClient` validates the response against this schema using `nlohmann/json`; if validation fails, the result is discarded and the previous parameters remain in effect. This eliminates an entire class of runtime parsing failures.

### 5. Single exchange focus

Supporting multiple exchanges requires abstracting away the differences in WebSocket protocols, order types, rate limit semantics, and fee structures. This abstraction has a real cost: deeper per-exchange optimisations become harder to implement, and the code grows substantially more complex. pulseTrader intentionally targets Gate.io only, allowing it to exploit Gate.io-specific features (e.g., native order book channel with configurable depth levels, futures funding rate feed) without compromise.

### 6. WebUI as a read-only observability layer

The WebUI is strictly read-only by design. It reads data from all layers using the same lock-free mechanisms (atomic loads, seqlock snapshot copies) that strategy threads already use, so the hot path sees zero additional contention. A dedicated low-priority thread performs tiered polling — high-volatility data (ticker, order book) at 200 ms, low-volatility data (AI results) at the AI cycle frequency — avoiding wasteful uniform polling. The WebUI is gated behind a CMake feature flag (`-DPULSE_ENABLE_WEBUI=ON`, default OFF) so that headless production builds carry no HTTP server dependency. uWebSockets was chosen over Crow and Boost.Beast because it is a standalone library that does not depend on Boost.Asio, avoiding a dependency conflict with the standalone asio already used by websocketpp. Security is enforced at three levels: localhost-only binding by default, bearer token authentication on all endpoints, and `Host` header validation to prevent DNS rebinding attacks.

---

## 7. Third-Party Dependencies

| Library               | Version            | Purpose                                                          |
| --------------------- | ------------------ | ---------------------------------------------------------------- |
| **libcurl**           | ≥ 7.88             | HTTP client for REST API and AI backend calls                    |
| **OpenSSL**           | ≥ 3.0              | HMAC-SHA512 signing, TLS for all outbound connections            |
| **nlohmann/json**     | ≥ 3.11             | JSON serialization / deserialization throughout                  |
| **spdlog**            | ≥ 1.12             | Structured, asynchronous, per-module logging                     |
| **asio** (standalone) | ≥ 1.28             | Async I/O, `steady_timer` for heartbeat scheduler                |
| **websocketpp**       | ≥ 0.8.2            | WebSocket client (used by `GateWsClient`)                        |
| **GTest**             | ≥ 1.14             | Unit and integration test framework                              |
| **fmt**               | ≥ 10.0             | String formatting (used internally by spdlog and prompt builder) |
| **toml11**            | ≥ 3.8 *(optional)* | TOML configuration file parsing                                  |
| **SQLiteCpp**         | ≥ 3.3 *(optional)* | SQLite persistence for `TradeRecorder`                           |
| **uWebSockets**       | ≥ 20.0 *(optional)* | Embedded HTTP + WebSocket server for WebUI dashboard             |

All dependencies are managed via **vcpkg** and declared in `vcpkg.json`. The optional dependencies (`toml11`, `SQLiteCpp`, `uWebSockets`) are gated behind CMake feature flags (`-DPULSE_ENABLE_TOML=ON`, `-DPULSE_ENABLE_SQLITE=ON`, `-DPULSE_ENABLE_WEBUI=ON`).

---

## 8. Single-Process Client (2026-12)

The current Layer 9 is a **single process** owned by the Qt client:

- `pulse::control::JsonRpcServer` still serves the newline-delimited JSON-RPC
  2.0 socket for headless/CI use, but the client no longer connects to it:
  `RpcClient` dispatches into the same `MethodRegistry` in-process.
- `EmbeddedEngine` runs `runTrade()` on a worker thread of the client process;
  the live stack and the co-hosted `[sim_account]` stack are both published as
  `MethodRegistry` pointers.
- `McpHttpServer` serves Streamable HTTP MCP on loopback, with a `stack`
  parameter selecting live or sim.
- **P4 (2026-12-09):** `pulse::gt` embeds an isolated CPython 3.14 interpreter
  on its own thread and runs the vendored GT runtime (team runner + XAU pack
  executor) against the SIM stack. Python reaches the engine through the
  `_ptbridge` builtin module; `JsonRpcServer` push observers forward
  `market.kline` / `order.update` notifications into bounded queues drained by
  `wait_push`. The build is gated by `-DPULSE_ENABLE_GT=ON`, the runtime is
  SIM-only, and the Python sources are vendored under `gt/` (see
  `gt/PROVENANCE.md`).
- **P5 (largely landed):** `get_gt_status` exposes the embedded runtime's
  process-global status (config, run state, uptime, last error and the Python
  liveness snapshot) to the control socket, MCP and the Qt Team page; the
  Team page also renders the roster's team envelope, used/free budget, margin
  and a read-only GT ledger history dialog. Paper mode starts a credential-free
  paper engine in-process and attaches to its 8082 local dispatcher.

The full plan and phase status live in
[docs/single-process-client.md](single-process-client.md).
