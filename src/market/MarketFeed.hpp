#pragma once
// market_feed.hpp — Layer 3 Market Data dispatcher
//
// Integrates all L3 components (TickerCache, SymbolRegistry, KlineBuffer, OrderBookManager)
// and subscribes to Gate.io WebSocket channels to route incoming events to the appropriate
// data structure. Supports spot, futures and TradFi CFD markets via MarketType parameter.
// CFD has no WebSocket market data — MarketType::Cfd switches the feed to a REST
// polling loop (ticker request-latency-bound with a 200ms yield, klines ~60s) driven by a dedicated std::jthread.
//
// Usage:
//   MarketFeed feed(&ws_client, rest_client);                    // spot (default)
//   MarketFeed futures_feed(&ws_client, rest_client, Futures);   // futures
//   MarketFeed cfd_feed(nullptr, rest_client, Cfd, &rest_mutex); // CFD (REST poll)
//   feed.start({"BTC_USDT", "ETH_USDT"});
//   auto ticker = feed.tickerCache().get("BTC_USDT");
//   auto book = feed.orderbookManager().topBids("BTC_USDT", 5);
//   feed.stop();

#include "core/types.hpp"
#include "exchange/GateRestClient.hpp"
#include "exchange/GateWsClient.hpp"
#include "market/KlineBuffer.hpp"
#include "market/OrderBookManager.hpp"
#include "market/SymbolRegistry.hpp"
#include "market/TickerCache.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pulse::market
{

class MarketDataSink; // Forward declaration — see MarketDataSink.hpp.

// ---------------------------------------------------------------------------
// FeedStats — snapshot of MarketFeed event counters
//
// All counters are monotonically increasing since MarketFeed::start().
// Thread-safe: each counter is an independent std::atomic with relaxed ordering.
// The snapshot itself is NOT atomic (each field is read independently) —
// this is acceptable for monitoring/logging where slight inconsistency
// between fields is harmless.
// ---------------------------------------------------------------------------
struct FeedStats
{
    std::uint64_t ticker_count;    ///< Total ticker updates successfully processed.
    std::uint64_t orderbook_count; ///< Total order book updates successfully processed.
    std::uint64_t kline_count;     ///< Total K-line updates successfully processed.
};

// ---------------------------------------------------------------------------
// MarketFeed — dispatcher that wires WS events to L3 components
// ---------------------------------------------------------------------------
class MarketFeed
{
  public:
    /// Construct a MarketFeed with the WS and REST clients.
    ///
    /// Does NOT start subscriptions — call start() explicitly.
    /// MarketType selects which WS channels to subscribe to (spot.* vs futures.*).
    /// ws_client may be nullptr for MarketType::Cfd (no WebSocket channel exists —
    /// the feed runs a REST polling loop instead).
    /// rest_mutex (optional) serialises REST polling with the rest of the engine.
    /// Pass nullptr (recommended for CFD) when rest_client is dedicated to this
    /// feed: every request then runs on the feed's own persistent connection and
    /// never waits for order/close/account REST. Ignored for WS-based markets.
    /// load_symbol_metadata (default true) controls whether start() calls
    /// SymbolRegistry::loadFromRest(). The credential-less simulated stack
    /// passes false: the CFD detail endpoint requires API credentials it never
    /// has, so the call could only fail with a misleading startup warning; it
    /// seeds contract volumes from [paper.contract_volume] instead.
    MarketFeed(exchange::GateWsClient *ws_client, exchange::GateRestClient &rest_client,
               MarketType market_type = MarketType::Spot, std::mutex *rest_mutex = nullptr,
               bool load_symbol_metadata = true);

    /// Stops and joins the REST poll thread if stop() was not called. No logging
    /// (the Logger may already be shut down during static destruction).
    ~MarketFeed();

    /// Start subscribing to market data channels for the given symbols.
    ///
    /// Subscribes to:
    ///   - spot.tickers (real-time price updates)
    ///   - spot.order_book (incremental order book, 10 levels, 100ms interval)
    ///   - spot.candlesticks (1-minute K-lines)
    ///
    /// MarketType::Cfd instead spawns a REST poll thread (ticker request-latency-bound with a 200ms yield, 1m klines ~60s).
    ///
    /// Also loads symbol metadata from REST (SymbolRegistry).
    void start(const std::vector<Symbol> &symbols);

    /// Stop all subscriptions / poll thread and clean up.
    void stop();

    /// Access the ticker cache (read-only for strategy threads).
    [[nodiscard]] TickerCache &tickerCache();

    /// Enable/disable the CFD REST ticker poll (default enabled).
    ///
    /// The co-hosted simulated account calls this with `false` and feeds its
    /// ticker cache from the LIVE stack's cache instead, so both accounts mark
    /// positions against the exact same quote. K-line polling is unaffected:
    /// the sim stack still owns its bar history.
    void setTickerPollingEnabled(bool enabled);

    /// Access the symbol registry (read-only after start()).
    [[nodiscard]] SymbolRegistry &symbolRegistry();

    /// Access the K-line buffer (read-only for strategy threads).
    ///
    /// Note: KlineBuffer is per-symbol. Use getKlineBuffer(symbol) for a specific symbol.
    [[nodiscard]] KlineBuffer &getKlineBuffer(const Symbol &symbol);

    /// Access the order book manager (read-only for strategy threads).
    [[nodiscard]] OrderBookManager &orderbookManager();

    /// Wall-clock time (Unix ms) at which the last SUCCESSFUL kline fetch for
    /// `symbol` was issued. Nullopt when no fetch has succeeded yet.
    ///
    /// Why consumers need it: the CFD REST feed returns the still-forming
    /// 1-minute bar and updates it in place. A bar must therefore be trusted
    /// as final only when its close_time is <= this anchor — otherwise the
    /// reader may consume the partial snapshot taken at the bar's first
    /// appearance. The gold trader's SuperTrend leg uses exactly this rule.
    [[nodiscard]] std::optional<std::int64_t> lastKlineFetchMs(
        const Symbol &symbol) const;

    /// Return a snapshot of the event counters.
    ///
    /// Thread-safe (relaxed atomic loads). Suitable for periodic polling
    /// from a monitoring thread — NOT for precise per-event accounting.
    [[nodiscard]] FeedStats stats() const;

    /// Attach a market data sink (ticker/kline events). The sink is invoked
    /// on the feed's I/O thread and MUST NOT block (see MarketDataSink.hpp).
    ///
    /// May be null (default) — no events are dispatched. Call before start()
    /// or while the feed is stopped; the pointer is not owned by the feed.
    void setMarketDataSink(MarketDataSink *sink);

    /// Optional listener invoked ONCE per finished kline bar, on the feed I/O
    /// thread. Used by the control plane to push market data to external
    /// strategy runtimes.
    ///
    /// Thread-safety: called from the feed thread; the implementation MUST NOT
    /// block (the publisher only enqueues into bounded per-subscriber queues).
    /// Bars are emitted only when `closed` is true, so a consumer never sees a
    /// half-formed candle.
    using KlineListener =
        std::function<void(const Symbol &, MarketType, const Kline &)>;
    void setKlineListener(KlineListener listener);

    /// Parse a ticker update JSON (WS spot/futures ticker channel).
    ///
    /// Test/diagnostic seam: kept public so sink dispatch can be unit-tested
    /// without a live WebSocket connection.
    void onTickerUpdate(const nlohmann::json &result, const nlohmann::json &full_frame);

    /// Parse a K-line update JSON (WS spot/futures candlestick channel).
    ///
    /// Test/diagnostic seam: kept public so sink dispatch can be unit-tested
    /// without a live WebSocket connection.
    void onKlineUpdate(const nlohmann::json &result, const nlohmann::json &full_frame,
                       const std::string &fallback_symbol = "");

    /// Parse a TradFi ticker object into a Ticker (pure, unit-testable).
    ///
    /// Expected shape (probe-verified 2026-08-15):
    ///   { "last_price": "4376.45", "bid_price": "...", "ask_price": "...",
    ///     "price_change": "0.58", ... } — all values are strings.
    /// symbol is supplied by the caller (the ticker object itself may omit it).
    [[nodiscard]] static std::optional<Ticker> parseCfdTicker(const nlohmann::json &obj,
                                                              const Symbol &symbol);

    /// Parse a TradFi 1m kline object into a Kline (pure, unit-testable).
    ///
    /// Expected shape (probe-verified 2026-08-15):
    ///   { "o": "4375.88", "h": "4375.91", "l": "4375.4", "c": "4375.62",
    ///     "t": 1786740960 } — t is Unix seconds; no volume field exists.
    [[nodiscard]] static std::optional<Kline> parseCfdKline(const nlohmann::json &obj);

    /// Default ceiling for the CFD REST failure backoff (10 s).
    ///
    /// 10 s keeps the worst-case quote-recovery lag small (an exchange that
    /// recovers is polled again within one backoff window) while still cutting
    /// a timeout storm: a failing bounded-read round already costs up to
    /// 2 x 4 s, so the 10 s cap spaces failing rounds ~18 s apart instead of
    /// the unthrottled ~7 s. A 30 s cap would triple the recovery window
    /// without reducing load enough to justify it.
    static constexpr std::int64_t kCfdFailureBackoffCapMs = 10000;
    /// Backoff base: the second consecutive failure waits 2^0 * base = 1 s.
    static constexpr std::int64_t kCfdFailureBackoffBaseMs = 1000;

    /// Backoff delay for an endpoint with `consecutive_failures` failed poll
    /// rounds (pure helper, unit-testable).
    ///
    /// Returns 0 for fewer than two consecutive failures, otherwise
    /// min(2^(consecutive_failures - 2) * 1 s, cap_ms): 1 s, 2 s, 4 s, 8 s,
    /// then the default 10 s cap for 2, 3, 4, 5, 6+ consecutive failures.
    /// A successful poll resets the counter (see CfdFailureGate).
    [[nodiscard]] static std::int64_t cfdFailureBackoffMs(
        int consecutive_failures, std::int64_t cap_ms = kCfdFailureBackoffCapMs);

    /// Per-endpoint consecutive-failure tracker for the CFD poll loop.
    ///
    /// The feed keeps one gate for the ticker endpoint and one for the kline
    /// endpoint. A poll round that fails on any symbol records one failure;
    /// a fully successful round resets the count. The poll loop consults
    /// backoffMs() to decide how long to sleep before touching that endpoint
    /// again.
    struct CfdFailureGate
    {
        int consecutive_failures{ 0 };

        void recordFailure() noexcept { ++consecutive_failures; }
        void recordSuccess() noexcept { consecutive_failures = 0; }

        [[nodiscard]] std::int64_t backoffMs(
            std::int64_t cap_ms = kCfdFailureBackoffCapMs) const noexcept
        {
            return MarketFeed::cfdFailureBackoffMs(consecutive_failures, cap_ms);
        }
    };

  private:
    exchange::GateWsClient *m_wsClient; ///< Null for MarketType::Cfd (REST-poll mode).
    exchange::GateRestClient &m_restClient;
    MarketType m_marketType;
    std::mutex *m_restMutex;            ///< Shared REST mutex for the CFD poll thread (may be null).
    /// Whether start() loads instrument metadata from REST. Immutable after
    /// construction; false for the credential-less simulated stack.
    bool m_loadSymbolMetadata{ true };
    std::jthread m_pollThread;          ///< REST poll thread (CFD only).

    TickerCache m_tickerCache;
    SymbolRegistry m_symbolRegistry;
    OrderBookManager m_orderbookManager;
    std::unordered_map<Symbol, KlineBuffer> m_klineBuffers; ///< Per-symbol K-line buffers.

    std::vector<Symbol> m_subscribedSymbols;

    // --- Event counters (relaxed atomics, incremented on WS I/O thread) ---
    //
    // These use std::memory_order_relaxed because:
    //   1. They are monitoring counters, not synchronization primitives
    //   2. The only ordering guarantee needed is "increment happens before read"
    //      which is satisfied by the atomic itself on x86 (strongly ordered)
    //   3. On ARM, relaxed avoids expensive barrier instructions on the hot path
    std::atomic<std::uint64_t> m_tickerCount{ 0 };
    std::atomic<std::uint64_t> m_orderbookCount{ 0 };
    std::atomic<std::uint64_t> m_klineCount{ 0 };
    /// CFD poll loop: fetch tickers? The sim stack disables this and mirrors
    /// the live stack's ticker cache so both accounts share one mark.
    std::atomic<bool> m_tickerPollingEnabled{ true };

    MarketDataSink *m_dataSink{ nullptr }; ///< Optional event consumer (not owned).

    KlineListener m_klineListener; ///< Optional closed-bar consumer (not owned).

    /// Last kline open_time emitted to the sink/listener per symbol. Keeps
    /// "one event per bar" even when Gate re-pushes a final bar. Only touched
    /// by the owning feed thread (WS I/O thread or the CFD poll thread).
    std::unordered_map<Symbol, std::int64_t> m_lastEmittedKline;

    /// Last successful kline-fetch anchor per symbol (Unix ms, request start).
    /// Guarded by a shared mutex: the poll thread writes, main-loop consumers
    /// read once per second.
    mutable std::shared_mutex m_klineFetchMutex;
    std::unordered_map<Symbol, std::int64_t> m_lastKlineFetchMs;

    /// Parse an order book update JSON and apply to OrderBookManager.
    void onOrderbookUpdate(const nlohmann::json &result, const nlohmann::json &full_frame);

    /// REST polling loop for MarketType::Cfd (no WebSocket channel).
    ///
    /// Polls the ticker at request-latency cadence (200 ms yield) and 1m klines
    /// once per minute (first kline fetch happens immediately as backfill).
    /// Holds m_restMutex only around each request — never while sleeping — and
    /// skips locking entirely when the mutex is nullptr (dedicated feed client).
    void pollLoop(std::stop_token stoken);

};

} // namespace pulse::market
