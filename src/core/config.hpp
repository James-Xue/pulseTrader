#pragma once
// config.hpp — Top-level configuration structs for pulseTrader
//
// Each struct maps to one subsystem and can be loaded from TOML/JSON.
// All fields have sensible defaults so the system can start with a minimal config.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/types.hpp"

namespace pulse
{

// ---------------------------------------------------------------------------
// StopMode — stop-loss strategy per position
//
//   1. Fixed     — absolute price level derived from entry price +/- fixed_pct
//   2. Trailing  — tracks best observed price with a percentage offset
//   3. TimeBased — forces close after max_hold_seconds elapsed
// ---------------------------------------------------------------------------
enum class StopMode : std::uint8_t
{
    Fixed,     ///< Absolute price level derived from entry price +/- fixed_pct.
    Trailing,  ///< Tracks best observed price with a percentage offset.
    TimeBased, ///< Forces close after max_hold_seconds elapsed.
};

// ---------------------------------------------------------------------------
// StopLossConfig — stop-loss parameters per position
//
// Fields:
//   1. mode              — Stop mode: Fixed, Trailing, or TimeBased
//   2. fixed_pct         — Fixed stop distance as fraction of entry price (e.g. 0.01 = 1%)
//   3. trailing_pct      — Trailing stop offset as fraction of best price (e.g. 0.005 = 0.5%)
//   4. max_hold_seconds  — Maximum hold duration before forced close (time-based stop)
// ---------------------------------------------------------------------------
struct StopLossConfig
{
    StopMode mode = StopMode::Trailing;   ///< Default to trailing stop.
    double fixed_pct = 0.01;              ///< 1% fixed stop distance.
    double trailing_pct = 0.005;          ///< 0.5% trailing offset.
    std::uint32_t max_hold_seconds = 300; ///< 5-minute max hold.
};

// ---------------------------------------------------------------------------
// TakeProfitConfig — partial take-profit ladder parameters
//
// Fields:
//   1. enabled       — Whether take-profit ladder is active
//   2. targets_pct   — Price targets as fractions above entry (Buy) or below (Sell)
//   3. fractions     — Fraction of position to close at each target (must sum to <= 1.0)
// ---------------------------------------------------------------------------
struct TakeProfitConfig
{
    bool enabled = true;
    std::vector<double> targets_pct = { 0.005, 0.01, 0.02 }; ///< 0.5%, 1%, 2% targets.
    std::vector<double> fractions = { 0.33, 0.33, 0.34 };    ///< Close 33%/33%/34% at each.
};

// ---------------------------------------------------------------------------
// ExchangeStopConfig — exchange-side protective stop for futures entries
//
// Fields:
//   1. enabled — place a reduce-only close trigger order on the exchange
//                immediately after a futures entry fills. Off by default
//                until the Gate price_orders semantics are validated on
//                testnet (audit B1, 2026-11-13).
//   2. pct     — stop distance from the fill price (0.01 = 1%).
//
// Why it matters: this is the ONLY protection that survives the engine
// process dying. The engine-side ProtectiveExitManager covers the live
// process; the two layers are complementary.
// ---------------------------------------------------------------------------
struct ExchangeStopConfig
{
    bool enabled = false;
    double pct = 0.01;
};

// ---------------------------------------------------------------------------
// GoldTraderConfig — USD-based dynamic stop supervisor for XAUUSD CFD
//
// Layer 7 strategy-1 policy ("dynamic stop-loss"):
//   1. Underwater position: hard stop at `hard_stop_usd` of unrealized loss.
//   2. Once peak floating profit exceeds `breakeven_trigger_usd`, the stop is
//      raised to break-even (entry price).
//   3. The 1-minute SuperTrend level participates as another candidate, with
//      `supertrend_buffer_usd` of extra distance (converted to price using the
//      position's ounce size) so a wick does not stop the trade out early.
//   4. Peak floating profit is sampled every `poll_interval_ms`; the stop
//      `peak_pnl - peak_drawdown_usd` also participates. When price trades
//      through it the position is closed at market immediately.
//   5. Candidates only tighten: the effective stop never moves backwards.
//
// The thresholds are ACCOUNT USD, not price points. For the minimum 0.01-lot
// XAUUSD contract (1 ounce) one USD of unrealized PnL equals a 1.00 price
// move; larger positions divide the same USD amount by their ounce size.
//
// `exchange_stop` mirrors every tightened stop to the exchange-native
// price_sl via modify_sl_tp, so the position remains protected if the engine
// process dies. The peak-drawdown rule is engine-side only: it requires a
// per-second mark and always closes at market.
//
// Loaded from the top-level `[gold_trader]` TOML section. `enabled = true`
// means the supervisor starts with the engine (no strategy instance needed).
// ---------------------------------------------------------------------------
struct GoldTraderConfig
{
    bool enabled = false;                     ///< Start the supervisor with the engine.
    std::string symbol = "XAUUSD";            ///< Managed symbol.
    MarketType market_type = MarketType::Cfd; ///< Managed venue (gold CFD only).
    double hard_stop_usd = 8.0;               ///< Hard loss stop (USD).
    double breakeven_trigger_usd = 2.0;       ///< Peak profit that arms break-even.
    double supertrend_buffer_usd = 1.0;       ///< Extra distance beyond the ST line.
    double peak_drawdown_usd = 5.0;           ///< Give-back allowed from peak profit.
    /// Peak PnL that arms the give-back candidate. 2.0 keeps the -8 USD hard
    /// stop as the real floor before break-even; set 0 to arm on any positive
    /// peak (the literal "peak - 5 USD always participates" reading).
    double peak_trail_arm_usd = 2.0;
    double supertrend_period = 10.0;          ///< 1m SuperTrend ATR period.
    double supertrend_multiplier = 3.0;       ///< 1m SuperTrend ATR multiplier.
    double contract_volume = 100.0;           ///< Expected oz per lot (XAUUSD = 100).
    std::uint32_t poll_interval_ms = 1000;    ///< Peak sampling / evaluation cadence.
    std::uint32_t retry_cooldown_sec = 10;    ///< Close / stop-push retry spacing.
    bool exchange_stop = true;                ///< Mirror tightened stops to price_sl.
};

// ---------------------------------------------------------------------------
// URL Constants — Gate.io mainnet and testnet endpoint addresses
//
// Centralised here to eliminate hardcoded URL strings across the codebase.
// When testnet=true, config_loader automatically switches URL defaults.
// ---------------------------------------------------------------------------
namespace url
{
    // Mainnet (production, real funds)
    inline constexpr const char* kMainnetRest = "https://api.gateio.ws";
    inline constexpr const char* kMainnetSpotWs = "wss://api.gateio.ws/ws/v4/";
    inline constexpr const char* kMainnetFuturesWs = "wss://fx-ws.gateio.ws/v4/ws/usdt";

    // Testnet (virtual funds, futures only)
    inline constexpr const char* kTestnetRest = "https://api-testnet.gateapi.io";
    inline constexpr const char* kTestnetSpotWs = "wss://api.gateio.ws/ws/v4/"; ///< No separate testnet spot WS.
    inline constexpr const char* kTestnetFuturesWs = "wss://fx-ws.gateio.ws/v4/ws/usdt"; ///< Testnet has no separate futures WS; market data is identical.
} // namespace url

// ---------------------------------------------------------------------------
// ExchangeConfig — Gate.io REST + WebSocket connection parameters
//
// Fields:
//   1. apiKey / apiSecret  — HMAC-SHA512 credentials from Gate.io API management
//   2. restBaseUrl         — v4 REST endpoint (public + private)
//   3. wsUrl               — v4 WebSocket endpoint for spot real-time feeds
//   4. futuresWsUrl        — v4 WebSocket endpoint for futures real-time feeds
//   5. restTimeoutMs       — Per-request HTTP timeout in milliseconds
//   6. maxRetries          — Retry count for transient network failures
//   7. testnet             — True = use Gate.io testnet (URLs auto-switch in config_loader)
// ---------------------------------------------------------------------------
struct ExchangeConfig
{
    std::string apiKey;
    std::string apiSecret;
    std::string restBaseUrl = url::kMainnetRest;         ///< v4 REST endpoint.
    std::string wsUrl = url::kMainnetSpotWs;             ///< Spot WebSocket endpoint.
    std::string futuresWsUrl = url::kMainnetFuturesWs;   ///< Futures WebSocket endpoint (USDT-settled).
    std::string proxyUrl;                                ///< HTTP proxy URL (e.g. "http://127.0.0.1:7897"). Falls back to HTTPS_PROXY env var.
    bool proxyUrlExplicit = false;                       ///< True if proxyUrl was explicitly set in config (even to empty string).
    std::uint32_t restTimeoutMs = 10'000;    ///< Per-request timeout in milliseconds.
    std::uint32_t maxRetries = 3;            ///< Retries before giving up on a request.
    std::uint32_t wsReconnectBaseMs = 1'000; ///< Base backoff for WS reconnection (ms).
    std::uint32_t wsReconnectMaxMs = 30'000; ///< Max backoff cap for WS reconnection (ms).
    bool testnet = false;                     ///< True = use Gate.io testnet (virtual funds, futures only).
};

// ---------------------------------------------------------------------------
// AiConfig — LLM backend for sentiment / signal analysis
//
// Fields:
//   1. backend             — Provider name ("claude" or "openai")
//   2. model               — Model identifier (e.g. "claude-sonnet-4-6")
//   3. apiKey              — API key for the chosen provider
//   4. heartbeatIntervalSec — Seconds between AI inference cycles (default 5 min)
//   5. requestTimeoutMs    — Max wait time for a single LLM request
// ---------------------------------------------------------------------------
struct AiConfig
{
    std::string backend = "claude"; ///< "claude" or "openai"
    std::string model;              ///< e.g. "claude-sonnet-4-6"
    std::string apiKey;
    std::string baseUrl;            ///< Auto-resolved per backend if empty.
    std::uint32_t heartbeatIntervalSec = 300; ///< AI cycle period (default 5 min).
    std::uint32_t requestTimeoutMs = 30'000;  ///< Max wait for a single LLM request.
    std::uint32_t maxRetries = 2;   ///< Retry count for transient LLM failures.
    int stats_lookback_hours = 24;  ///< Per-strategy performance window for the AI prompt.
};

// ---------------------------------------------------------------------------
// TwitterConfig — X (Twitter) API v2 social signal ingestion
//
// Fields:
//   1. enabled      — Whether Twitter feed polling is active
//   2. bearerToken  — X API v2 bearer token for recent-search endpoint
//   3. baseUrl      — X API v2 base URL (default: https://api.twitter.com/2)
//   4. keywords     — Search keywords for filtered stream (comma-separated)
//   5. maxTweets    — Maximum tweets to keep in the rolling window
//   6. pollIntervalSec — Seconds between poll requests
// ---------------------------------------------------------------------------
struct TwitterConfig
{
    bool enabled = false;                              ///< Disabled by default.
    std::string bearerToken;                           ///< X API v2 bearer token.
    std::string baseUrl = "https://api.twitter.com/2"; ///< X API v2 base URL.
    std::vector<std::string> keywords;                 ///< Search keywords.
    std::uint32_t maxTweets = 20;                      ///< Rolling window size.
    std::uint32_t pollIntervalSec = 300;               ///< Poll every 5 min.
};

// ---------------------------------------------------------------------------
// NewsConfig — News article ingestion from NewsAPI or CryptoPanic
//
// Fields:
//   1. enabled      — Whether news feed polling is active
//   2. apiKey       — API key for the news provider
//   3. provider     — Provider name ("newsapi" or "cryptopanic")
//   4. baseUrl      — News provider base URL (auto-resolved if empty)
//   5. keywords     — Search keywords for news articles
//   6. maxArticles  — Maximum articles to keep in the rolling window
//   7. pollIntervalSec — Seconds between poll requests
// ---------------------------------------------------------------------------
struct NewsConfig
{
    bool enabled = false;           ///< Disabled by default.
    std::string apiKey;             ///< News provider API key.
    std::string provider = "newsapi"; ///< "newsapi" or "cryptopanic".
    std::string baseUrl;            ///< Auto-resolved per provider if empty.
    std::vector<std::string> keywords; ///< Search keywords.
    std::uint32_t maxArticles = 20; ///< Rolling window size.
    std::uint32_t pollIntervalSec = 300; ///< Poll every 5 min.
};

// ---------------------------------------------------------------------------
// RiskConfig — Position and drawdown limits
//
// Fields:
//   1. maxPositionNotional — Maximum open notional value in USDT
//   2. maxOpenPositions    — Maximum number of concurrent open positions
//   3. maxDailyDrawdown    — Maximum daily loss as a fraction of equity (e.g. 0.02 = 2%)
//   4. maxDrawdown         — Maximum total drawdown before trading halts
//   5. maxOrdersPerSec     — Token-bucket capacity for order rate limiting
//   6. maxSymbolNotional   — Maximum notional exposure per individual symbol (USDT)
//   7. maxPositionNotional{Futures,Cfd,Spot} — Optional per-market-type overrides
//      for the position-notional cap; when unset, maxPositionNotional applies.
//   8. stop_loss           — Default stop-loss configuration for new positions
//   9. take_profit         — Default take-profit ladder configuration
//  10. drawdownFlowPolicy  — How transfers adjust the drawdown baselines
// ---------------------------------------------------------------------------

/// How an external cash flow is folded into the drawdown baselines.
///
/// Shift is the historical behaviour: both the peak and the daily start move
/// by the full flow. A profitable withdrawal therefore shrinks the capital
/// base by the withdrawn profit, which turns that profit into a fresh loss
/// buffer and understates later drawdowns (principal 100, profit 20 taken
/// out: the account can lose 20 again before the ratio leaves zero).
///
/// ProfitFirst treats the day's profit as a buffer: a withdrawal consumes
/// max(0, equity - daily_start) first and only the remainder reduces the
/// principal (daily start). The peak still drops by the full withdrawal
/// because that equity left the account. A withdrawal made while the account
/// is under water therefore reduces the principal by the full amount (the
/// remaining capital carries the same absolute loss, as it should).
enum class DrawdownFlowPolicy
{
    Shift,
    ProfitFirst,
};

struct RiskConfig
{
    double maxPositionNotional = 1'000.0; ///< Max open notional value (USDT), per market type.
    int maxOpenPositions = 5;             ///< Max concurrent open positions (all markets).
    double maxDailyDrawdown = 0.02;       ///< Max daily loss as fraction of equity.
    double maxDrawdown = 0.05;            ///< Max total drawdown before halt.
    /// Transfer handling for the drawdown baselines (see DrawdownFlowPolicy).
    /// Shift keeps the historical behaviour; ProfitFirst lets a profitable
    /// withdrawal come out of the day's profit before it shrinks principal.
    DrawdownFlowPolicy drawdownFlowPolicy = DrawdownFlowPolicy::Shift;
    /// Master switch for the engine-side ProtectiveExitManager (the percentage
    /// stop-loss / take-profit supervisor). When false the engine never closes
    /// a position on its own — every exit belongs to its strategy or to the
    /// operator. The drawdown breaker is INDEPENDENT of this flag: it still
    /// halts new entries, it just cannot close anything.
    bool protectiveExitEnabled = true;
    std::uint32_t maxOrdersPerSec = 5;    ///< Token-bucket capacity for rate limiting.
    double maxSymbolNotional = 500.0;     ///< Max notional per individual symbol (USDT).
    /// Per-market overrides for the position-notional cap. Each falls back to
    /// maxPositionNotional when unset, so the cap is enforced per market type
    /// (a futures position does not consume the CFD budget).
    std::optional<double> maxPositionNotionalFutures; ///< Futures notional cap override.
    std::optional<double> maxPositionNotionalCfd;     ///< CFD notional cap override.
    std::optional<double> maxPositionNotionalSpot;    ///< Spot notional cap override.
    /// Minimum free margin (USD) that must remain AFTER a stop-loss on the
    /// new position is paid: available - margin - stop_loss_amount >= this.
    /// Guards against a thin account where one stop exhausts trading
    /// capacity entirely (M22, after the 2026-08-18 -5.53 spike-through-SL
    /// stop that left the CFD account untradeable). Unset/0 = disabled.
    std::optional<double> minAvailableAfterStopUsd;

    /// Aggregate stop-risk cap for LIVE CFD entries, as a fraction of the
    /// CFD account equity (e.g. 0.05 = 5%).
    ///
    /// Every open CFD position with an attached stop contributes
    /// |entry - stop| * qty * contract_volume; a new entry must fit the same
    /// budget. At ~60 USD equity a 5% cap is ~3 USD, which intentionally
    /// rejects the 5 USD stops of the current XAU pack members — the
    /// account geometry cannot carry them (docs/llm-strategy-integration.md
    /// P0 kill criterion).
    ///
    /// Disabled by default so existing configs and tests keep their
    /// behaviour; the Qt client's generated live profile enables it
    /// explicitly (0.05 / 1). Set <=0 to disable.
    double maxAggregateStopRiskFraction = 0.0;

    /// Maximum simultaneous LIVE CFD positions in the same direction on the
    /// same symbol (the stop-risk budget's sibling rule). 0 disables it;
    /// the generated live profile sets 1.
    int maxSameDirectionPositions = 0;

    double max_leverage = 10.0;           ///< Maximum leverage allowed per position (futures).
    double max_margin_used = 0.5;         ///< Maximum fraction of equity used as margin (futures).
    StopLossConfig stop_loss;             ///< Default stop-loss configuration.
    TakeProfitConfig take_profit;         ///< Default take-profit configuration.
    ExchangeStopConfig exchange_stop;     ///< Exchange-side stop for futures entries.
};

// ---------------------------------------------------------------------------
// LogConfig — Logging subsystem configuration
//
// Fields:
//   1. level     — Minimum log level: trace/debug/info/warn/error/critical/off
//   2. logDir    — Directory for per-module log files (created if missing)
//   3. toConsole — Whether to also write logs to stdout
//   4. toFile    — Whether to write per-module .log files to logDir
// ---------------------------------------------------------------------------
struct LogConfig
{
    std::string level = "info";  ///< trace/debug/info/warn/error/critical/off
    std::string logDir = "logs"; ///< Directory for per-module log files.
    bool toConsole = true;       ///< Write logs to stdout.
    bool toFile = true;          ///< Write per-module .log files.
};

// ---------------------------------------------------------------------------
// ControlConfig — JSON-RPC control socket (CLI/MCP control plane)
//
// Security model:
//   1. Bind to localhost only by default (no external access)
//   2. Newline-delimited JSON-RPC 2.0 over TCP
// ---------------------------------------------------------------------------
struct ControlConfig
{
    bool enabled = true;                   ///< Enable TCP control socket.
    std::string bindAddress = "127.0.0.1"; ///< Localhost only by default.
    std::uint16_t port = 8081;             ///< Control socket listen port.

    /// Timezone for human-readable timestamps in control-plane output
    /// (JSON-RPC *_str fields, REPL tables). One of:
    ///   "local" — machine local time (default)
    ///   "utc"   — UTC
    ///   "±HH:MM" — fixed UTC offset, e.g. "-04:00" for US Eastern summer
    /// time or "+08:00" for Beijing. Lets you align displayed times with a
    /// phone app showing a different timezone.
    std::string displayTimezone = "local";

    // -----------------------------------------------------------------------
    // Transport security (M-Q4).
    //
    // Defaults keep the historical behaviour: plaintext on loopback, no
    // authentication. Both security features are opt-in, and each is
    // independent — a tunnel (Tailscale/SSH) can replace TLS, but the token
    // still protects against any local process that reaches the port.
    // -----------------------------------------------------------------------

    /// Wrap accepted sockets in TLS. Requires tlsCertPath and tlsKeyPath.
    bool tlsEnabled = false;
    /// PEM certificate chain presented to clients.
    std::string tlsCertPath;
    /// PEM private key matching the certificate.
    std::string tlsKeyPath;
    /// CA bundle used to verify client certificates (mTLS only).
    std::string tlsCaPath;
    /// Require and verify a client certificate. Off in v1.
    bool tlsRequireClientCert = false;
    /// Shared bearer secret. Empty disables authentication. Prefer
    /// token = "from_env:PULSE_CONTROL_TOKEN" so the secret stays out of the
    /// TOML file.
    std::string token;

    /// Independent external-order gate: [control] external_orders_enabled.
    ///
    /// While false (the fail-safe default) `open_order` rejects
    /// caller-authoritative opens — `size_authority = "caller"`, not
    /// reduce_only — with ControlInvalidRequest before the risk gate or any
    /// REST call. Engine-authority opens (the REPL / MCP / UI one-shots) and
    /// every reduce-only close remain allowed, so the manual path and the
    /// ability to close a position are never blocked by this flag.
    ///
    /// Why a control flag rather than another strategy parameter: an external
    /// strategy runtime (GT) places orders through the same socket while its
    /// PT strategies stay in signal-only mode, and the operator must be able
    /// to kill that runtime instantly — `set_external_orders enabled=false`
    /// — without restarting the engine.
    bool externalOrdersEnabled = false;
};

// ---------------------------------------------------------------------------
// NewsWindow — one preset UTC news/event window (scheduled-news event gate)
//
// Major scheduled events (FOMC/CPI/NFP ...) close positions and block new
// entries around the event instant. Judged ONLY on candle open_time ms UTC
// (no wall clock) so live and backtest behave identically — see
// strategy/NewsGate.hpp for the full gate semantics.
// ---------------------------------------------------------------------------
struct NewsWindow
{
    std::int64_t event_open_ms = 0;  ///< Event instant (UTC epoch ms).
    double close_before_min = 15.0;  ///< X: flatten starts at T−X; entries block from T−X.
    double resume_after_min = 15.0;  ///< Y: entries resume at first open_time ≥ T+Y.
};

// ---------------------------------------------------------------------------
// StrategyInstanceConfig — one strategy's runtime parameters
//
// Fields:
//   1. name              — strategy class name (e.g. "momentum_scalper")
//   2. symbol            — trading pair this strategy operates on
//   3. order_quantity    — base order size in base currency
//   4. min_confidence    — minimum signal confidence to emit (0.0–1.0)
//   5. enabled           — whether this strategy is active
//   6. poll_interval_ms  — how often the strategy thread polls market data
//   7. order_type        — "market" (default) | "post_only" | "maker_first"
//   8. maker_timeout_ms  — maker_first: ms to wait for a maker fill before
//                          falling back to a taker (market) order; 0 = never
// ---------------------------------------------------------------------------
struct StrategyInstanceConfig
{
    std::string name;                         ///< Strategy class name (e.g. "momentum_scalper").
    std::string symbol;                       ///< Trading pair (e.g. "BTC_USDT").
    /// Tuning family for the AI pipeline ("eth" / "cfd" / "" = legacy).
    /// Deltas from one family must never be applied to another family's
    /// atomics; an empty tag preserves the pre-separation broadcast behavior.
    std::string family;
    double order_quantity = 0.001;            ///< Base order size in base currency.
    double min_confidence = 0.6;              ///< Minimum confidence to emit a signal.
    bool enabled = true;                      ///< Whether this strategy is active.
    std::uint32_t poll_interval_ms = 500;     ///< Poll interval in milliseconds.
    MarketType market_type = MarketType::Spot; ///< Market type: Spot or Futures.
    double leverage = 1.0;                    ///< Leverage multiplier (1.0 = no leverage / spot).
    MarginMode margin_mode = MarginMode::Cross; ///< Margin mode for futures (Cross or Isolated).
    OrderType order_type = OrderType::Market;  ///< Market, PostOnly (resting maker), or
                                               ///< MakerFirst (post-only + taker fallback).
    std::uint32_t maker_timeout_ms = 0;        ///< Maker fill wait before taker fallback (ms).

    /// Coin-specific parameter channel: TOML instance-level inline table
    /// `custom_params = { key = value }`. Static (no hot reload); consumed by
    /// coin strategies via UnifiedScalper::customParam(key, fallback). Absent
    /// in legacy configs → empty map.
    std::map<std::string, double> custom_params;

    /// Per-instance hot-reloadable parameter seeds: TOML instance-level
    /// `atomic_params = { key = value }`. Keys are StrategyParams atomic keys
    /// (order_quantity, min_confidence, ema_fast_period, ...). Applied after
    /// the legacy scalar seeds (so an explicit table value wins) and unknown
    /// keys are a hard startup error. Unlike set_strategy_param, these are
    /// config and therefore survive a restart. Absent → empty map.
    std::map<std::string, double> atomic_params;

    /// Scheduled-news event gate windows: TOML instance-level
    /// `news_windows = [{ time = "2026-09-16T18:00:00Z", ... }]` (array of
    /// inline tables). Empty = gate off. PRESET-only (config edit + restart),
    /// deliberately NOT a custom_params/--param key — the double map cannot
    /// hold a time list. Times judged on candle open_time ms UTC (NewsGate).
    std::vector<NewsWindow> news_windows;
};

// ---------------------------------------------------------------------------
// StrategyConfig — strategy engine configuration (Layer 6)
//
// Fields:
//   1. strategies               — list of active strategy instances
//   2. signal_aggregator_threshold — minimum aggregated confidence to act
//   3. signal_cooldown_sec      — seconds between signals for the same symbol
//   4. signal_aggregator_window_sec — max age of signals counted by the aggregator
// ---------------------------------------------------------------------------
struct StrategyConfig
{
    std::vector<StrategyInstanceConfig> strategies; ///< Active strategy instances.
    double signal_aggregator_threshold = 0.7;       ///< Minimum aggregated confidence to act.
    std::uint32_t signal_cooldown_sec = 30;         ///< Cooldown between signals per symbol.

    /// Accumulation window for the signal aggregator, in seconds. When > 0,
    /// the per-symbol buy/sell sums and weights are reset once the oldest
    /// signal since the last emission is older than this window. Without it
    /// the sums never decay, so a balanced buy/sell mix can hold the
    /// normalized confidence below the threshold indefinitely (2026-12-13
    /// ETH paper starvation: 16 hours without a consensus). 0 = legacy
    /// unbounded accumulation.
    std::uint32_t signal_aggregator_window_sec = 0;

    /// Signal-only mode: strategies keep computing and publishing signals
    /// (signal board), but the aggregator output never reaches the order
    /// executor. Manual orders (REPL/CLI/MCP open_order) are unaffected —
    /// they are the sub-agent's execution path. Default false = current
    /// auto-trading behavior.
    bool signal_only = false;

    /// Startup kline preload (M30): fetch the last ~500 historical 1m candles
    /// into each feed's KlineBuffer before the strategy threads start, so
    /// warmup completes on the first poll instead of waiting for live WS
    /// pushes to accumulate (e.g. EmaResonance needs 201 candles ≈ 3.4h).
    /// Failure degrades gracefully to the traditional live warmup.
    bool preloadKlines = true;
};

// ---------------------------------------------------------------------------
// SqliteConfig — Optional SQLite trade recorder (requires -DPULSE_ENABLE_SQLITE=ON)
//
// Fields:
//   1. enabled — Whether SQLite trade recording is active
//   2. dbPath  — Path to the SQLite database file (created if missing)
// ---------------------------------------------------------------------------
struct SqliteConfig
{
    bool enabled = false;                ///< Disabled by default.
    std::string dbPath = "trades.db";    ///< SQLite database file path.
    /// Scope TRADE RECORDS (and the sibling drawdown/manual-hedge state) by a
    /// fingerprint of [exchange].apiKey: each distinct Gate API key/secret
    /// gets its own database under <dbPath parent>/accounts/<scope>/, while
    /// dbPath itself stays the shared market-data / kline DB. A legacy DB is
    /// adopted by the first key that runs with the flag (tracked in
    /// <dbPath parent>/trade-db-legacy-owner) so existing history stays with
    /// its key. Default false preserves the historical single-DB behaviour;
    /// the Qt client and trading.toml enable it for live profiles.
    bool tradeDbByAccount = false;
    bool recordMarketData = false;       ///< Persist ticker/kline to SQLite (M18).

    /// Persist every strategy signal to the `signals` table (M32 signal
    /// journal) — the raw pre-aggregation stream + aggregator consensus rows,
    /// replay source for the A/B weight trial. Append-only. Independent of
    /// record_market; requires enabled=true. Default true: signal journaling
    /// is cheap and is the strategy-behavior audit trail (set false to stop).
    bool recordSignals = true;

    /// Markets whose KLINE data is NOT persisted to kline_bars (M30).
    /// Ticker recording (ticker_ticks) is never affected. Gate REST serves
    /// live futures candles (~30s fresh), so futures self-recording is
    /// redundant. Empty = record all markets.
    std::vector<MarketType> skipKlineMarkets;

    /// Daily kline archival sync (M31): once per day pull ~10000 1m candles
    /// (Gate REST depth limit) for spot/futures + 500 gold candles (CFD) and
    /// merge into kline_bars (INSERT OR IGNORE). Backfills local history
    /// that M30 stopped self-recording. Default false (opt-in).
    bool dailyKlineSync = false;

    /// UTC day-boundary hour in Beijing time (UTC+8) for the daily sync.
    /// Default 8 → boundary at UTC 00:00 == Beijing 08:00.
    int dailySyncHour = 8;
};

// ---------------------------------------------------------------------------
// GridConfig — [grid] section: engine-native grid execution service (M27)
//
// The GridManager runs a short-only futures grid (levels of reduce-only TP
// buy orders) inside the engine, replacing the Python toolchain. Rules mirror
// the ETH grid v2 strategy document (commit_my_life gate-trading/eth):
// trend gate (EMA bearish only), spike freeze, protection lines A/B, daily
// loss stop (Beijing-day reset), re-anchor with cooldown.
// ---------------------------------------------------------------------------
struct GridConfig
{
    bool enabled = false;            ///< Grid service active at startup (grid_start can override).
    std::string symbol = "ETH_USDT"; ///< Futures contract the grid trades.
    std::string market_type = "futures"; ///< "futures" only (validated).
    /// SignalBoard source id for the trend gate. Empty keeps the legacy
    /// "eth_scalper_<symbol>" source (grandfathered BTC/ETH signal source);
    /// set it when the pack's producer id changes.
    std::string trend_gate_source_id;
    int levels = 12;                 ///< Number of grid levels.
    double qty_per_level = 0.02;     ///< Contracts per level (2 × 0.01 ETH).
    std::string step_mode = "atr";   ///< "atr" (clamp(0.5×ATR15m)) | "fixed".
    double step_fixed = 5.0;         ///< Fixed step when step_mode = "fixed".
    double step_atr_mult = 0.5;      ///< ATR multiplier for adaptive step.
    double step_min = 3.0;           ///< ATR-step lower clamp.
    double step_max = 8.0;           ///< ATR-step upper clamp.
    int atr_period = 40;             ///< ATR15m: mean of 1m TR over this many candles.
    double tp_distance_steps = 2.0;  ///< TP limit = fill_price - n×step.
    double anchor_offset_steps = 1.0; ///< Anchor = round(mid + n×step, step).
    double lower_reanchor_steps = 3.0; ///< mid < anchor - n×step → follow down.
    // (No upper_reanchor_steps: a breakout through the top never auto-re-anchors —
    // v2 spec §3.1b routes it to protection line A, covered by protect_line_a_steps.)
    double protect_line_a_steps = 2.0; ///< 15m/1m close > top + n×step → flatten grid share.
    double protect_line_b_usd = -30.0; ///< Grid floating loss ≤ this → flatten.
    double daily_loss_limit_usd = -10.0; ///< Realized ≤ this → freeze new levels.
    int daily_reset_hour = 8;        ///< Local+8 day boundary (Beijing 08:00 == UTC 00:00).
    int reanchor_cooldown_min = 30;  ///< Minutes between re-anchors.
    int spike_freeze_min = 30;       ///< Minutes new levels stay frozen after a spike.
    double spike_pct = 0.01;         ///< 1m gain > this fraction → spike freeze.
    double spike_atr_mult = 3.0;     ///< 1m gain > n×ATR15m → spike freeze.
    std::string state_file = "data/grid_state.json"; ///< Persistent state (tmp+rename).
    bool force = false;              ///< grid_start proceeds even with non-grid positions on the symbol.
};

// ---------------------------------------------------------------------------
// BacktestConfig — [backtest] backtest / kline-store tooling (M33)
//
// Optional section; absent values keep the tool defaults. Used by the
// `kline-store` subcommand (trailing kline accumulation) and by the
// `backtest` CLI as the contract-cache location default.
// ---------------------------------------------------------------------------
struct BacktestConfig
{
    /// kline-store target database (kline_bars table, same schema as the
    /// engine's data/trades.db). Default data/trades.db.
    std::string store_db = "data/trades.db";
    /// Futures symbols kline-store accumulates daily. Empty (default) =
    /// enabled futures strategy instances' symbols, mirroring symbols_for().
    std::vector<std::string> store_symbols;
    /// Contract-list cache shared with the backtest CLI (QuantoResolver).
    std::string contract_cache_path = "data/contracts_cache.json";
};

// ---------------------------------------------------------------------------
// FundingWatchConfig — [funding_watch] section: funding-rate window monitor
// ---------------------------------------------------------------------------
// Watches USDT-M perpetual funding rates (public endpoint, 8h cadence) and
// raises a signal-board window when the "crowd-long premium tax" is high and
// persistent — the harvest condition for a spot-long/perp-short funding
// carry. 7-year full-history validation (2026-09-06): with a 0.5bp gate the
// bull years 2020-21 paid +16~36%/yr net while flat years stay ≈0 — the
// watch's job is to sit silent most of the time and light up only when a
// harvest window actually opens. Pure observation: publishes to the signal
// board and logs; never places orders and never feeds the aggregator.
struct FundingWatchConfig
{
    bool enabled = false;                 ///< Service active at startup.
    std::vector<std::string> symbols;     ///< Futures contracts to watch (e.g. BTC_USDT).
    double threshold = 0.0005;            ///< Window = all of the last `consec_events`
                                          ///< funding applies > this (5bp/8h default).
    int consec_events = 6;                ///< Sustained high funding ≈ 6×8h = 48h.
    int poll_sec = 1800;                  ///< REST poll cadence (funding moves every 8h).
};

// ---------------------------------------------------------------------------
// PulseConfig — Top-level aggregate: one instance drives the entire system
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// ExecutionConfig — markets the engine must own even without a strategy
//
// An external strategy runtime drives PT over the control socket: it sends
// open_order and consumes pushed klines. PT only builds a market's feed,
// executor and tracker for markets it considers active, which historically
// meant "has at least one enabled strategy instance". Listing a market here
// decouples the two: the full execution path is wired at startup so an
// external client can trade that market without a matching TOML strategy.
// ---------------------------------------------------------------------------
struct ExecutionConfig
{
    /// Markets to wire for execution: "spot", "futures", "cfd".
    std::vector<std::string> markets;

    /// Symbols to stream for those markets when no strategy instance supplies
    /// them. Only list names that exist on the listed venues: a foreign
    /// symbol makes that market's registry detail load fail and can leave a
    /// contract multiplier unresolved.
    std::vector<std::string> symbols;

    /// Per-market symbol lists, e.g. `[execution.symbols_by_market]`
    /// `futures = ["BTC_USDT"]` / `cfd = ["XAUUSD"]`. Preferred over the
    /// single `symbols` list when a wired market has no enabled strategy:
    /// one shared list cannot describe two venues (XAUUSD exists on CFD,
    /// BTC_USDT on futures), and a foreign name poisons the registry load.
    std::map<std::string, std::vector<std::string>> symbols_by_market;
};

// ---------------------------------------------------------------------------
// PaperConfig — [paper] in-process simulated venue (2026-11-25)
//
// Paper mode replaces ONLY execution: market data stays the real public L1/L3
// feed, while orders are matched, margined and fee-charged against a local
// ledger. The mode is authoritative and fail-closed: a config with
// enabled = true must be started through the `paper` subcommand, and the
// paper process never constructs a credentialed exchange client.
// ---------------------------------------------------------------------------
struct PaperConfig
{
    /// Master switch. A config with this true must NOT be started as `trade`;
    /// startup aborts with "use ./run.sh paper".
    bool enabled = false;

    /// Ledger identity. Deliberately NOT an exchange API key — a paper run
    /// must never be mistakable for, or leak, a live credential.
    std::string account_id = "paper-default";

    /// Seeded available balance per wallet leg (spot / futures / cfd).
    double initial_balance_usdt = 10000.0;

    /// Wallet legs seeded with initial_balance_usdt at first start. Empty =
    /// all three legs (historical behaviour). A futures-only profile sets
    /// ["futures"] so spot and CFD start at zero instead of inflating the
    /// account total and the drawdown baseline with money no strategy uses.
    std::vector<std::string> funded_legs;

    /// Atomic JSON snapshot of cash, positions, peak equity and resting
    /// orders. tmp + fsync + rename + .bak; corruption is fail-closed.
    std::string state_file = "data/paper-state.json";

    /// Separate single-instance lock so a paper engine can run beside the
    /// live engine (which holds data/engine.lock).
    std::string lock_file = "data/engine.paper.lock";

    /// Fee model. Gate futures: maker 0.02% / taker 0.05%; spot 0.1% per leg.
    double maker_fee_rate = 0.0002;
    double taker_fee_rate = 0.0005;
    double spot_fee_rate = 0.001;

    /// TradFi CFD charges a flat commission on the BUY leg only (verified
    /// against the venue's own commission field: 6 USDT per 100 oz lot).
    double cfd_commission_usdt_per_lot = 6.0;

    /// Overnight swap per lot per day. 0 = not modelled (overstates multi-day
    /// PnL); set a real value once Gate's TradFi swap rate is known.
    double cfd_swap_usdt_per_lot_per_day = 0.0;

    /// Venue-side catastrophe stop for FUTURES positions, as a fraction of
    /// the entry price (0.05 = 5%). The paper venue does not place exchange
    /// trigger orders, so this is the floor a futures position gets when the
    /// entry order carries no explicit sl_price. 0 disables it; CFD positions
    /// keep their existing sl_price/tp_price model.
    double futures_catastrophe_stop_pct = 0.0;

    /// Execution realism knobs. slippage_bps is applied directionally to
    /// market fills; fill_ratio models partial fills (1.0 = all-or-nothing).
    double slippage_bps = 0.0;
    double fill_ratio = 1.0;

    /// A mark older than this refuses new orders and matches (weekend/holiday
    /// gate for CFD, whose TradFi feed goes stale outside session hours).
    int max_mark_age_ms = 5000;

    /// Margin maintenance and forced stop-out.
    double maintenance_rate = 0.005;
    /// CFD cross-margin stop-out level (2026-12-23 operator rule): close every
    /// CFD position only when TOTAL CFD equity (cash + locked margin +
    /// unrealized PnL of the whole CFD wallet) falls to this fraction of the
    /// TOTAL locked CFD margin. A single position losing more than its own
    /// locked margin does NOT force a close; Gate TradFi CFD is cross-margin.
    double cfd_stop_out_level = 0.40;
    bool stop_out_enabled = true;

    /// Snapshot cadence for the ledger writer thread.
    int snapshot_interval_ms = 1000;

    /// Contract size per symbol (XAUUSD = 100 oz per lot). Needed because the
    /// authenticated /tradfi/symbols/detail endpoint is unavailable in paper.
    std::map<std::string, double> contract_volume;

    /// Price tick per symbol (XAUUSD = 0.01).
    std::map<std::string, double> price_tick;
};

// ---------------------------------------------------------------------------
// SimAccountConfig — [sim_account] simulated account co-hosted by the live
// `trade` process (2026-12-07)
//
// Unlike [paper], this is NOT a process mode: the live engine keeps its
// credentials and opens a second, isolated execution stack for a virtual
// wallet. The venue economics are the [paper] ones, so the same keys are
// accepted here (minus the process switch), plus the sim control endpoint.
// ---------------------------------------------------------------------------
struct SimAccountConfig
{
    /// Master switch. The live process stays fully live with this false.
    bool enabled = false;

    /// Ledger identity, distinct from the live exchange account.
    std::string account_id = "sim-default";

    /// SQLite file for the simulated fills (must differ from [sqlite].dbPath).
    std::string db_path = "data/trades-paper.db";

    /// Control socket of the sim stack. Loopback only.
    std::string bind_address = "127.0.0.1";
    int control_port = 8082;

    /// CFD symbols the simulated venue accepts (XAUUSD today).
    std::vector<std::string> symbols{ "XAUUSD" };

    /// Read-only 1m history used to warm the sim feed BEFORE the control port
    /// opens. data/trades.db carries the accumulated XAUUSD CFD bars; empty
    /// disables the preload and the feed falls back to its REST backfill.
    std::string history_db = "data/trades.db";

    /// First-run seeding source. When true and no simulated state file exists
    /// yet, the live stack's real per-leg balances seed the three sim wallets
    /// instead of the uniform initial_balance_usdt below. The simulated
    /// account then starts where the operator's real account actually stands.
    /// A failed or unauthenticated live lookup falls back to
    /// initial_balance_usdt, so startup never depends on the exchange being
    /// reachable. Off by default; the single-process client turns it on.
    bool seed_from_live = false;

    /// Venue economics, state file and lock; loaded from the same keys as
    /// [paper]. `paper.enabled` stays false — it is not a process mode.
    PaperConfig paper;
};

// ---------------------------------------------------------------------------
// RealAccountConfig — additional real Gate account co-hosted by the live
// `trade` process ([[real_accounts]], 2026-12-16)
//
// Each entry is a second, fully isolated live execution stack: its own Gate
// credentials, clients, risk book, trade recorder, manual-hedge registry,
// drawdown state and loopback control socket. The primary account stays in
// [exchange] / [control] and is always mirror target id "live".
//
// The stack is CFD-only. Market data (the CFD ticker feed and the contract
// registry) is shared read-only with the primary stack; everything that can
// hold state or place an order belongs to the account alone. Per-account
// follow switches and lot multipliers live in the pack control file
// (gt.xau_pack.control/5 under the "accounts" map), not here.
// ---------------------------------------------------------------------------
struct RealAccountConfig
{
    /// Stable identity used by the control file, the mirror state file and
    /// the generated follow-target list. "live" is reserved for the primary
    /// account; generated ids look like "acct-1a2b3c4d".
    std::string id;

    /// Operator-facing label (account page / dashboard card). Defaults to id.
    std::string name;

    /// Master switch for this stack. false skips the stack entirely while
    /// keeping the entry (and its credentials) in the file.
    bool enabled = true;

    /// Gate API key/secret for this account. URLs, proxy, timeouts and the
    /// network mode are inherited from the primary [exchange] section (the
    /// same machine reaches Gate the same way for every bound account).
    std::string apiKey;
    std::string apiSecret;

    /// Loopback control socket of this stack; must be unique across accounts.
    std::string bind_address = "127.0.0.1";
    int control_port = 0;

    /// SQLite trade DB of this account. Its parent directory also holds the
    /// account's drawdown-state.json and manual-hedge-orders.json, so every
    /// account must own a distinct directory.
    std::string db_path;
};

/// [gt] — embedded GT Python runtime (single-process client, P4).
///
/// One isolated CPython 3.14 interpreter hosts the team runner and the XAU
/// pack executor on their own threads. They reach the engine through the
/// in-process MethodRegistry, never a socket, and the P4 safety rule pins
/// them to the simulated account: `stack` must be "sim" and [sim_account]
/// must be enabled.
struct GtConfig
{
    /// Master switch. A build without PULSE_ENABLE_GT logs a warning and
    /// continues without the runtime.
    bool enabled = false;

    /// Vendored runtime directory (contains gt_runtime.py and app/).
    std::string root;

    /// Python installation prefix; empty uses the CMake-detected default.
    std::string python_home;

    /// Account book the runtime targets. P4 only accepts "sim".
    std::string stack = "sim";

    /// Team runner (app.team.leader.TeamLeader hosted by app.runner.Runner).
    bool team_enabled = true;
    std::string team_config;    ///< config/team.paper.json
    std::string ledger_path;    ///< data/pt_ledger-paper.db
    std::string risk_state_path;///< data/team-risk-state.json
    double team_fee_bp = 3.85;  ///< estimated fee when the engine reports none

    /// XAU pack executor (consumes the pack's JSON signal files).
    bool xau_pack_enabled = true;
    std::string xau_pack_config;///< config/xau_pack.json
    std::string control_file;   ///< data/xau_pack/control.json
    std::string state_file;     ///< data/xau_pack/state.json
    std::string sim_data_dir;   ///< data/xau_pack/sim_data
    std::string log_dir;        ///< <runtime>/logs/gt
};

struct PulseConfig
{
    ExchangeConfig exchange;
    AiConfig ai;
    TwitterConfig twitter;
    NewsConfig news;
    RiskConfig risk;
    StrategyConfig strategy;
    LogConfig log;
    ControlConfig control;              ///< JSON-RPC control socket.
    SqliteConfig sqlite;                ///< SQLite trade recorder config.
    GridConfig grid;                    ///< [grid] engine-native grid service (M27).
    FundingWatchConfig funding_watch;   ///< [funding_watch] funding-window monitor.
    GoldTraderConfig gold_trader;       ///< [gold_trader] USD dynamic stop supervisor.
    BacktestConfig backtest;            ///< [backtest] backtest/kline-store tooling (M33).
    ExecutionConfig execution;          ///< [execution] markets wired without a strategy.
    PaperConfig paper;                  ///< [paper] in-process simulated venue (2026-11-25).
    SimAccountConfig sim_account;       ///< [sim_account] co-hosted simulated account (2026-12-07).
    std::vector<RealAccountConfig> real_accounts; ///< [[real_accounts]] extra live follower stacks (2026-12-16).
    GtConfig gt;                        ///< [gt] embedded GT Python runtime (2026-12-09 P4).
    /// Runtime account identity reported by get_status. Not a TOML key:
    /// main.cpp sets "live" for the primary stack, SimAccountRuntime sets the
    /// sim account id, and RealAccountRuntime sets the follower id.
    std::string account_id;
    std::vector<std::string> symbols; ///< Symbols to trade, e.g. {"BTC_USDT"}.
    /// Extra symbols to stream in the ACTIVE market only (watchlist). They are
    /// unioned into that market's feed subscriptions but create no strategy
    /// instances. Kept separate from `symbols` because the same ticker name
    /// may not exist on the other venues (e.g. XAU_USDT is futures-only), and
    /// a feed polling a foreign symbol logs SYMBOL_NOT_EXISTS every tick.
    std::vector<std::string> watch_symbols;
    MarketType default_market_type = MarketType::Spot; ///< Default market type for strategies without explicit setting.
    MarketType active_market = MarketType::Futures; ///< Single active trading direction at startup; runtime switch is ephemeral (restart returns here).
};

} // namespace pulse
