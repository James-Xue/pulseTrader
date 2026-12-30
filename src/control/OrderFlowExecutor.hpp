#pragma once
// OrderFlowExecutor.hpp — Risk-gated order execution flow (control plane)
//
// Extracted from apps/pulsetrader/main.cpp: owns the notional-reservation
// map (order_id → reservation_id) so BOTH the signal aggregator path and
// the manual CLI/MCP path share one consistent flow:
//
//   evaluateOrder → (Modified: reduce qty) → placeOrder (under rest_mutex)
//                → record reservation → trackOrder
//
// Order completion (WS/REST poll) consumes the reservation, opens/closes
// positions, updates the drawdown guard, and records the trade in SQLite.

#include "core/PulseError.hpp"
#include "core/config.hpp"
#include "execution/IOrderPlacer.hpp"
#include "execution/OrderExecutor.hpp"
#include "execution/OrderTracker.hpp"
#include "market/OrderBookManager.hpp"
#include "market/SymbolRegistry.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"
#include "strategy/signal_types.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef PULSE_ENABLE_SQLITE
#include "trade_recorder/TradeRecorder.hpp"
#endif

namespace pulse::control
{

// ---------------------------------------------------------------------------
// makeClientOrderId — Gate-safe idempotency / reconciliation key
// ---------------------------------------------------------------------------
//
// Gate.io requires the `text` field to start with "t-" (OrderExecutor adds
// that prefix) and limits the remainder to 26 bytes, so this returns at most
// 26 characters from [a-z0-9-].
//
// Shape: <sanitized strategy prefix>-<base36 epoch ms>-<base36 sequence>
// The timestamp keeps keys unique across process restarts; the sequence
// disambiguates orders placed within the same millisecond.
//
// NOTE: this key is NOT idempotency by itself — Gate does not guarantee that
// a duplicate `text` is rejected. The retry loop is disabled separately for
// order POSTs; the key exists so a lost response can be reconciled.
[[nodiscard]] std::string makeClientOrderId(std::string_view strategy,
                                            std::uint64_t seq,
                                            std::int64_t now_ms);

// ---------------------------------------------------------------------------
// ExecutorOrderPlacer — IOrderPlacer backed by a real OrderExecutor.
//
// The interface itself lives in L8 (execution/IOrderPlacer.hpp); this Gate
// adapter stays with the control-plane wiring. Unit tests and the paper venue
// supply their own IOrderPlacer implementations.
// ---------------------------------------------------------------------------
class ExecutorOrderPlacer final : public execution::IOrderPlacer
{
  public:
    explicit ExecutorOrderPlacer(execution::OrderExecutor &exec)
        : m_exec{ exec }
    {
    }

    [[nodiscard]] Result<execution::OrderResponse>
    place(const execution::OrderRequest &req) override;

    [[nodiscard]] bool cancel(const std::string &order_id) override;

    [[nodiscard]] Result<nlohmann::json>
    setLeverage(const std::string &contract, double leverage) override;

  private:
    execution::OrderExecutor &m_exec;
};

// ---------------------------------------------------------------------------
// OrderFlowExecutor
// ---------------------------------------------------------------------------
class OrderFlowExecutor
{
  public:
    /// Parameters:
    ///   1. strategy_cfg    — strategy config (quantity/leverage lookup by signal)
    ///   2. risk_mgr        — risk evaluation facade
    ///   3. position_mgr    — position bookkeeping (reservations, open/close)
    ///   4. drawdown_guard  — realized-PnL sink
    ///   5. spot_placer     — spot order placement (nullable if no spot)
    ///   6. futures_placer  — futures order placement (nullable if no futures)
    ///   7. cfd_placer      — TradFi CFD order placement (nullable if no CFD)
    ///   8. spot_tracker    — spot order tracker (nullable)
    ///   9. futures_tracker — futures order tracker (nullable)
    ///  10. cfd_tracker     — CFD order tracker (nullable)
    ///  11. spot_order_book — live spot order book (nullable; null → maker
    ///                        configs fall back to market orders)
    ///  12. futures_order_book — live futures order book (nullable; same)
    ///  13. rest_mutex      — shared serialization for non-thread-safe REST
    ///  14. trade_recorder  — SQLite recorder (nullable; only when PULSE_ENABLE_SQLITE)
    OrderFlowExecutor(const StrategyConfig &strategy_cfg,
                      risk::RiskManager &risk_mgr,
                      risk::PositionManager &position_mgr,
                      risk::DrawdownGuard &drawdown_guard,
                      execution::IOrderPlacer *spot_placer,
                      execution::IOrderPlacer *futures_placer,
                      execution::IOrderPlacer *cfd_placer,
                      execution::IOrderTracker *spot_tracker,
                      execution::IOrderTracker *futures_tracker,
                      execution::IOrderTracker *cfd_tracker,
                      market::OrderBookManager *spot_order_book,
                      market::OrderBookManager *futures_order_book,
                      std::mutex &rest_mutex,
#ifdef PULSE_ENABLE_SQLITE
                      trade_recorder::TradeRecorder *trade_recorder
#else
                      std::nullptr_t /*trade_recorder*/
#endif
    );

    /// Attach instrument metadata (contract multipliers etc.). Fetched once at
    /// startup from the exchange REST API and shared read-only afterwards.
    /// Safe to call before any signal/manual order is processed.
    void setSymbolRegistry(std::shared_ptr<const market::SymbolRegistry> registry);

    /// Terminal-report sink: (market type of the reporting tracker, report).
    ///
    /// The market type is the tracker's OWN type, fixed when the tracker was
    /// constructed — never inferred from the symbol, which can exist on more
    /// than one market (BTC_USDT is both spot and futures).
    using OrderUpdateFn =
        std::function<void(MarketType, const execution::ExecutionReport &)>;

    /// Install the terminal-report sink (subscribe_orders → order.update over
    /// the control socket).
    ///
    /// Call during startup, before any tracker can deliver a completion; the
    /// sink is invoked from the WS/REST tracker threads. A throwing sink is
    /// caught and logged, because the report has already been committed to the
    /// position book, the drawdown guard and the trade recorder by then.
    void setOrderUpdateCallback(OrderUpdateFn callback);

    /// Sink for the `submitted` push event of the manual open_order path.
    ///
    /// Invoked synchronously inside placeManualOrder(), immediately after the
    /// exchange accepted the order and BEFORE trackOrder() / the immediate
    /// fill poll. That position is load-bearing: a market order can fill
    /// inside the poll, which drives onOrderComplete() synchronously and
    /// publishes `completed`; emitting `submitted` after the call returns
    /// would put the terminal event first for exactly the orders a runtime
    /// waits on.
    ///
    /// The request carries the quantity the order flow actually sent (risk
    /// adjustments applied), and the response carries the exchange order id
    /// and its initial status. Only the manual path announces — signals and
    /// close flows are not part of the external push contract. A throwing
    /// callback is caught and logged so it cannot fail a placed order.
    using OrderSubmitFn = std::function<void(
        const execution::OrderRequest &, const execution::OrderResponse &)>;

    /// Install the submit sink. Call during startup, before any order can be
    /// placed (same contract as setOrderUpdateCallback()).
    void setOrderSubmitCallback(OrderSubmitFn callback);

    /// Contract multiplier for a symbol (1.0 if unknown or spot).
    [[nodiscard]] double quantoMultiplierFor(const Symbol &symbol) const;

    /// Signal-aggregator entry point (replaces the main.cpp lambda).
    ///
    /// In signal-only mode (config `[strategy] signal_only = true`) this is
    /// a no-op: strategies keep computing signals, but nothing is placed.
    /// Manual orders (placeOrder) are unaffected — they are the sub-agent's
    /// execution path.
    void onSignal(const strategy::TradingSignal &sig);

    /// Whether signal-driven orders are disabled (signal-only mode).
    [[nodiscard]] bool signalOnly() const;

    /// Full risk-gated flow for strategy-originated orders (signal path,
    /// maker-first fallback) and close flows.
    ///
    /// Evaluates the order once, applies a Modified quantity, and places it.
    /// Single-evaluation is important: re-evaluating inside the placement
    /// step would double-count the caller's own notional reservation and
    /// reject every order whose quantity was capped to the budget limit.
    /// Direction gate applies: only the active market may trade unless
    /// reduce_only. Manual orders take placeManualOrder().
    [[nodiscard]] Result<execution::OrderResponse>
    placeOrder(const execution::OrderRequest &req);

    /// Manual-order path (REPL/CLI/MCP) with the M22 relaxed direction gate.
    ///
    /// Futures and CFD orders are executable in any active direction — each
    /// market is bounded by its own notional budget (maxPositionNotional
    /// Futures/Cfd), so the sub-agent can act on signals from both markets
    /// without switching directions. Spot still requires the active
    /// direction (or reduce_only).
    [[nodiscard]] Result<execution::OrderResponse>
    placeManualOrder(const execution::OrderRequest &req);

    /// Order-completion entry point (wired to all three trackers).
    ///
    /// `market_type` is the reporting tracker's own market type, carried from
    /// the constructor wiring (see OrderUpdateFn) — it identifies the tracker
    /// that fired, not the reservation's market metadata.
    void onOrderComplete(MarketType market_type,
                         const execution::ExecutionReport &report);

    /// Record a TradFi CFD close into the shared record pipeline (completed
    /// reports, drawdown guard, SQLite). The dedicated close endpoint never
    /// emits an order fill, so close_position synthesizes the terminal report
    /// and calls this instead of onOrderComplete — that path would re-close
    /// positions and consume a reservation that never existed.
    ///
    /// `quanto_multiplier` <= 0 falls back to the symbol registry, which yields
    /// 1.0 when the registry is not wired (a 100x under-scale for 0.01-lot
    /// XAUUSD). Venue-truth callers pass the position's own multiplier.
    void recordCfdClose(const execution::ExecutionReport &report,
                        double pnl, double leverage,
                        double quanto_multiplier = 0.0,
                        const std::string &attribution_class = {},
                        const std::string &attribution_key = {});

    /// Record an EXTERNAL close (user manual close in the app, or an
    /// exchange-side stop-loss/take-profit fill) into the shared record
    /// pipeline. The engine only learns about these through hot-sync ghost
    /// pruning, so the audit trail (recentReports / trades.db / drawdown
    /// guard / execution.log) would otherwise miss the close side entirely.
    /// market_type picks the tracker; leverage/quanto come from the position.
    /// price_estimated marks avg_fill_price as a last-mark fallback rather
    /// than a venue-confirmed fill (positions/history or the paper venue).
    void recordExternalClose(const execution::ExecutionReport &report,
                             double pnl, MarketType market_type,
                             double leverage,
                             double quanto_multiplier = 0.0,
                             bool price_estimated = true,
                             const std::string &attribution_class = {},
                             const std::string &attribution_key = {});

    /// Cancel an open order; probes cfd tracker first, then futures, then spot.
    /// Must be called with the shared rest_mutex held.
    [[nodiscard]] bool cancelOrder(const std::string &order_id);

    /// Maker sweep: cancel expired post-only attempts. maker_first attempts
    /// re-issue the remainder as a market order (fresh risk evaluation);
    /// post_only attempts are cancelled only, with no taker fallback. Call
    /// every main-loop iteration WITHOUT holding rest_mutex — the sweep
    /// acquires it internally around the cancel only, and placeOrder()
    /// acquires it internally too.
    void sweepMakerAttempts();

    // --- Active trading direction (runtime-switchable) ---
    //
    // Gates strategy-originated orders (signals + maker-first fallback) and
    // spot manual orders: any non-active market is rejected with InactiveMarket
    // (3008) unless reduce_only, so old-direction positions stay closeable
    // after a switch. Futures/CFD manual orders (placeManualOrder) bypass the
    // gate — per-market notional budgets bound them instead.

    /// Set the active trading direction (atomic, lock-free).
    void setActiveMarket(MarketType mt);

    /// Read the active trading direction.
    [[nodiscard]] MarketType activeMarket() const;

    /// Cancel every open order of the given market (reconcile + cancel sweep).
    ///
    /// Bounded to 3 reconcile→cancel passes to catch orders that arrive
    /// concurrently with the switch. Must be called with the shared rest_mutex
    /// held. Returns the number of orders cancelled.
    [[nodiscard]] int cancelAllOpenOrders(MarketType mt);

  private:
    /// Reservation bookkeeping: maps a placed exchange order_id to the
    /// reservation that holds its notional budget, plus the request that was
    /// placed (needed on fill to open the position with the correct market
    /// type, leverage, and contract multiplier).
    struct ReservationEntry
    {
        std::uint64_t reservation_id{ 0 };
        execution::OrderRequest request;
    };

    /// Build an OrderRequest from a strategy signal (quantity/leverage lookup).
    /// Returns nullopt when the signal must be dropped (post_only config with
    /// no book data — the signal cannot be priced as a maker order).
    [[nodiscard]] std::optional<execution::OrderRequest>
    buildRequestFromSignal(const strategy::TradingSignal &sig) const;

    /// Place an order using a pre-computed risk evaluation. Does NOT
    /// re-evaluate — the reservation from `eval` already holds the budget.
    ///
    /// `announce_submit` selects the manual open_order path, whose placement
    /// is pushed to control-socket subscribers before tracking starts. Signal
    /// and close flows pass false.
    [[nodiscard]] Result<execution::OrderResponse>
    placeOrder(const execution::OrderRequest &req,
               const risk::RiskEvalResult &eval,
               bool announce_submit);

    /// Shared tail of the gated entry points: evaluate exactly once, then
    /// place using that evaluation. Re-evaluating after a Modified result
    /// double-counts the caller's own reservation and rejects orders whose
    /// quantity was capped to the notional budget.
    [[nodiscard]] Result<execution::OrderResponse>
    evaluateAndPlace(const execution::OrderRequest &req,
                     bool announce_submit);

    /// One in-flight maker attempt: the placed post-only request plus the
    /// deadline at which the sweep cancels it. maker_first attempts then
    /// re-issue the remainder as a taker order; plain post_only attempts are
    /// cancelled without a fallback (the operator's maker-execution policy
    /// forbids taking liquidity on entry).
    struct MakerAttempt
    {
        std::chrono::steady_clock::time_point deadline;
        execution::OrderRequest request; ///< The request actually placed (post-Modified).
        MarketType market_type;
        /// true = maker_first fallback (market re-issue); false = cancel only.
        bool fallback_to_market{ true };
    };

    /// Locate the strategy instance backing a signal (name match, then first
    /// enabled instance on the symbol). Returns nullptr if none matches.
    [[nodiscard]] const StrategyInstanceConfig *
    matchInstanceConfig(const strategy::TradingSignal &sig) const noexcept;

    /// Best bid (buy) / best ask (sell) from the given book, or nullopt when
    /// the book is null, has no snapshot, or the level set is empty.
    [[nodiscard]] std::optional<Price>
    bestBookPrice(market::OrderBookManager *book, const Symbol &symbol,
                  Side side) const noexcept;

    /// Tracker for a market type (spot/futures/cfd), matching cancelOrder's
    /// probe order. Nullable.
    [[nodiscard]] execution::IOrderTracker *
    trackerFor(MarketType mt) const noexcept;

    /// Erase a maker attempt (guarded by m_mutex).
    void eraseAttempt(const std::string &order_id);

    /// Shared SQLite record path for completed trades (onOrderComplete and
    /// recordCfdClose both end here).
    /// attribution (optional) is the order's display provenance: when set it
    /// names the strategy that caused the fill (the account mirror's source
    /// leg) and takes precedence over the client order tag, which for a
    /// mirror names the mirror, not the strategy.
    ///
    /// attribution_class / attribution_key (schema v5, requirement #27) are
    /// the recorded provenance stamped from the live opening origin. When both
    /// are empty the recorder infers them from attribution / tags / prefixes
    /// (legacy callers and tests).
    void recordCompletedTrade(const execution::ExecutionReport &report,
                              double pnl, MarketType market_type,
                              double leverage, double quanto_multiplier,
                              const std::string &attribution = {},
                              const std::string &position_id = {},
                              const std::string &attribution_class = {},
                              const std::string &attribution_key = {});

    StrategyConfig m_strategyCfg;
    const bool m_signalOnly; ///< Startup default observability flag (config [strategy]
                             ///< signal_only); the runtime per-strategy gate lives
                             ///< upstream in the strategy→aggregator wiring.
    risk::RiskManager &m_riskMgr;
    risk::PositionManager &m_positionMgr;
    risk::DrawdownGuard &m_drawdownGuard;
    execution::IOrderPlacer *m_spotPlacer;
    execution::IOrderPlacer *m_futuresPlacer;
    execution::IOrderPlacer *m_cfdPlacer;
    execution::IOrderTracker *m_spotTracker;
    execution::IOrderTracker *m_futuresTracker;
    execution::IOrderTracker *m_cfdTracker;
    market::OrderBookManager *m_spotOrderBook;
    market::OrderBookManager *m_futuresOrderBook;
    std::mutex &m_restMutex;
    std::atomic<MarketType> m_activeMarket{ MarketType::Futures };
    std::shared_ptr<const market::SymbolRegistry> m_registry;
    /// Push sink for terminal reports (nullable; see setOrderUpdateCallback).
    OrderUpdateFn m_orderUpdate;
    /// Push sink for manual-path placements (nullable; see
    /// setOrderSubmitCallback). Invoked before tracking begins.
    OrderSubmitFn m_orderSubmit;
#ifdef PULSE_ENABLE_SQLITE
    trade_recorder::TradeRecorder *m_tradeRecorder;
#endif

    std::mutex m_mutex;   ///< Guards m_reservations AND m_makerAttempts.
    std::unordered_map<std::string, ReservationEntry> m_reservations;
    std::unordered_map<std::string, MakerAttempt> m_makerAttempts;

    /// Monotonic sequence for automatic-path client order ids. Mutable
    /// because buildRequestFromSignal() is const but must consume a unique id.
    mutable std::atomic<std::uint64_t> m_orderSeq{ 0 };
};

} // namespace pulse::control
