// OrderFlowExecutor.cpp — see OrderFlowExecutor.hpp for the flow description

#include "control/OrderFlowExecutor.hpp"

#include "core/types.hpp"
#include "logging/Logger.hpp"
#include "trade_recorder/AttributionRules.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <utility>

namespace pulse::control
{

namespace
{

/// Recorded attribution stamp written to trades.db (schema v5, req #27).
struct AttributionStamp
{
    std::string cls;
    std::string key;
};

/// Stamp an ENTRY leg from the live opening origin (recon-27 §2.4):
///   1. explicit display attribution (mirror source / signal strategy id) —
///      wins even when the legacy origin says "manual" (CFD signal fills carry
///      an empty client_order_id);
///   2. a parsed strategy tag (team/pack/sim_mirror) on the client order id.
///      Only tags are accepted here: a plain client id (e.g. a manual
///      "grid-42") must not override the resolved strategy_name. The read
///      path prefers a plain strategy_name over a plain client id, so when no
///      tag is parsed we return an empty key and let recordCompletedTrade
///      derive it with strategyKeyFor() from the same strategy_name it stores
///      (falling back to the client id only when there is no instance name);
///   3. the computed origin: manual/hedge -> manual, strategy/external ->
///      strategy (key left to the resolved strategy name), unknown -> infer.
AttributionStamp entryStampFor(const execution::OrderRequest &request,
                               const execution::ExecutionReport &report,
                               const std::string &origin)
{
    std::string key;
    if (trade_recorder::attribution::strategyStampFromTag(request.attribution,
                                                           key))
    {
        return { "strategy", key };
    }
    const auto parsed_client_tag =
        trade_recorder::attribution::parseStrategyTag(
            report.client_order_id);
    if (parsed_client_tag.found)
    {
        return { "strategy", parsed_client_tag.key };
    }
    const std::string mapped =
        trade_recorder::attribution::classForOrigin(origin);
    if ("manual" == mapped)
    {
        return { "manual", "manual" };
    }
    if ("strategy" == mapped)
    {
        return { "strategy", {} }; // key resolved from strategy_name
    }
    return {};
}

/// Stamp an EXIT (close) leg from the position's owner, never from the exit's
/// own pattern or the closing order's client tag: a strategy position closed
/// in the app stays strategy, and an unusable owner must not borrow the
/// closer's correlation id (possibly another strategy's) as its key.
AttributionStamp exitStampFor(const std::string &owner,
                              const std::string &origin)
{
    std::string key;
    if (trade_recorder::attribution::strategyStampFromTag(owner, key))
    {
        return { "strategy", key };
    }
    const std::string mapped =
        trade_recorder::attribution::classForOrigin(origin);
    if ("manual" == mapped)
    {
        return { "manual", "manual" };
    }
    if ("strategy" == mapped)
    {
        // Class is known; the owner name is not. Stay honest rather than let
        // the closing order's tag (or an unrelated instance fallback) invent
        // a strategy key.
        return { "strategy", "unattributed" };
    }
    return {};
}
// Base-36 encoding for compact [0-9a-z]-safe ids. Gate's `text` field is
// limited to 26 bytes after the "t-" prefix, so every character counts.
std::string toBase36(std::uint64_t value)
{
    static constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (0 == value)
    {
        return "0";
    }
    std::string out;
    while (value > 0)
    {
        out.push_back(kDigits[value % 36]);
        value /= 36;
    }
    std::reverse(out.begin(), out.end());
    return out;
}
} // namespace

std::string makeClientOrderId(std::string_view strategy,
                              std::uint64_t seq,
                              std::int64_t now_ms)
{
    // 1. Sanitize the strategy name down to [a-z0-9] (max 8 chars). Names are
    //    config-defined, so anything outside that set is dropped rather than
    //    escaped — the key only needs to be recognizable, not reversible.
    std::string prefix;
    prefix.reserve(8);
    for (char c : strategy)
    {
        if (prefix.size() >= 8)
        {
            break;
        }
        const auto uc = static_cast<unsigned char>(c);
        if (0 != std::isalnum(uc))
        {
            prefix.push_back(static_cast<char>(std::tolower(uc)));
        }
    }
    if (prefix.empty())
    {
        prefix = "auto";
    }

    // 2. Compose <prefix>-<base36 ms>-<base36 seq>.
    const auto ms = static_cast<std::uint64_t>(now_ms < 0 ? 0 : now_ms);
    std::string id = prefix + "-" + toBase36(ms) + "-" + toBase36(seq);

    // 3. Hard cap at 26 chars — Gate rejects longer `text` values.
    if (id.size() > 26)
    {
        id.resize(26);
    }
    return id;
}

// ---------------------------------------------------------------------------
// ExecutorOrderPlacer
// ---------------------------------------------------------------------------
Result<execution::OrderResponse>
ExecutorOrderPlacer::place(const execution::OrderRequest &req)
{
    return m_exec.placeOrder(req);
}

bool ExecutorOrderPlacer::cancel(const std::string &order_id)
{
    return m_exec.cancelOrder(order_id);
}

Result<nlohmann::json> ExecutorOrderPlacer::setLeverage(const std::string &contract,
                                                        double leverage)
{
    return m_exec.setLeverage(contract, leverage);
}

// ---------------------------------------------------------------------------
// OrderFlowExecutor
// ---------------------------------------------------------------------------
void OrderFlowExecutor::setSymbolRegistry(
    std::shared_ptr<const market::SymbolRegistry> registry)
{
    m_registry = std::move(registry);
}

void OrderFlowExecutor::setOrderUpdateCallback(OrderUpdateFn callback)
{
    m_orderUpdate = std::move(callback);
}

void OrderFlowExecutor::setOrderSubmitCallback(OrderSubmitFn callback)
{
    m_orderSubmit = std::move(callback);
}

double OrderFlowExecutor::quantoMultiplierFor(const Symbol &symbol) const
{
    if (m_registry)
    {
        if (const auto info = m_registry->get(symbol))
        {
            return info->quanto_multiplier;
        }
    }
    return 1.0;   // Unknown/spot: 1 unit = 1 base-currency unit.
}

OrderFlowExecutor::OrderFlowExecutor(
    const StrategyConfig &strategy_cfg,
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
)
    : m_strategyCfg{ strategy_cfg }
    , m_signalOnly{ strategy_cfg.signal_only }
    , m_riskMgr{ risk_mgr }
    , m_positionMgr{ position_mgr }
    , m_drawdownGuard{ drawdown_guard }
    , m_spotPlacer{ spot_placer }
    , m_futuresPlacer{ futures_placer }
    , m_cfdPlacer{ cfd_placer }
    , m_spotTracker{ spot_tracker }
    , m_futuresTracker{ futures_tracker }
    , m_cfdTracker{ cfd_tracker }
    , m_spotOrderBook{ spot_order_book }
    , m_futuresOrderBook{ futures_order_book }
    , m_restMutex{ rest_mutex }
#ifdef PULSE_ENABLE_SQLITE
    , m_tradeRecorder{ trade_recorder }
#endif
{
    // Wire completion callbacks — the class owns the completion logic.
    //
    // Each tracker passes its OWN market type (fixed at construction) into
    // onOrderComplete: the same symbol may trade on several markets, so the
    // reporting tracker is the only reliable source for it.
    if (m_spotTracker)
    {
        m_spotTracker->setCompletionCallback(
            [this](const execution::ExecutionReport &report)
            { onOrderComplete(MarketType::Spot, report); });
    }
    if (m_futuresTracker)
    {
        m_futuresTracker->setCompletionCallback(
            [this](const execution::ExecutionReport &report)
            { onOrderComplete(MarketType::Futures, report); });
    }
    if (m_cfdTracker)
    {
        m_cfdTracker->setCompletionCallback(
            [this](const execution::ExecutionReport &report)
            { onOrderComplete(MarketType::Cfd, report); });
    }
}

void OrderFlowExecutor::setActiveMarket(MarketType mt)
{
    m_activeMarket.store(mt, std::memory_order_relaxed);
}

MarketType OrderFlowExecutor::activeMarket() const
{
    return m_activeMarket.load(std::memory_order_acquire);
}

bool OrderFlowExecutor::signalOnly() const
{
    return m_signalOnly;
}

std::optional<execution::OrderRequest>
OrderFlowExecutor::buildRequestFromSignal(const strategy::TradingSignal &sig) const
{
    execution::OrderRequest req;
    req.symbol      = sig.symbol;
    req.side        = (strategy::SignalType::Buy == sig.type) ? Side::Buy : Side::Sell;
    req.type        = OrderType::Market;
    req.price       = sig.price;
    // Market orders have no exchange price; the signal price is the risk
    // gate's reference for the notional cap (audit 2026-11-27 §4.6).
    req.reference_price = sig.price;
    req.market_type = sig.market_type;
    // Attribution for the position row and the trade recorder. An aggregated
    // signal names its strongest contributor; a raw signal names itself.
    // Without this every aggregated fill is later attributed to the first
    // instance on the symbol (2026-12-12 finding).
    req.attribution = sig.contributor_id.empty() ? sig.strategy_id
                                                  : sig.contributor_id;
    // Futures qty is in contracts: the risk gate must compute notional as
    // qty * price * quanto_multiplier, or a 1-contract order (≈6 USDT for
    // BTC_USDT) is treated as 1 BTC (≈63k USDT) and capped to a sub-contract
    // size that the exchange then rejects.
    req.quanto_multiplier = quantoMultiplierFor(sig.symbol);

    // Find strategy config for leverage/quantity settings.
    // Signal aggregator uses strategy_id "signal_aggregator" which won't
    // match any instance name — fall back to first strategy on the same symbol.
    const auto *inst = matchInstanceConfig(sig);
    req.quantity = 0.001;
    if (inst)
    {
        req.quantity    = inst->order_quantity;
        req.market_type = inst->market_type;
        req.leverage    = inst->leverage;
    }

    // For futures: convert quantity to contract_size (integer contracts).
    if (MarketType::Futures == req.market_type && 0 == req.contract_size)
    {
        req.contract_size = static_cast<int>(std::max(1.0, std::round(req.quantity)));
    }

    // Maker pricing: post_only / maker_first configs place a POST-ONLY order
    // at the exact best bid (buy) / best ask (sell) from the live book.
    //
    // No book data → behavior depends on the config: maker_first (which is
    // allowed to take liquidity) falls back to a market order; plain post_only
    // (which by definition never crosses the spread) drops the signal — a
    // stale or guessed price would be rejected by the exchange anyway.
    if (inst && OrderType::Market != inst->order_type)
    {
        if (MarketType::Cfd == req.market_type)
        {
            // Unreachable (config validator rejects non-market on CFD),
            // defensive only: keep the market order.
            logging::Logger::get("app")->debug(
                "Signal [{}]: order_type {} on cfd is unsupported — market order",
                sig.strategy_id, toString(inst->order_type));
        }
        else
        {
            auto *book = (MarketType::Futures == req.market_type)
                             ? m_futuresOrderBook
                             : m_spotOrderBook;
            const auto price = bestBookPrice(book, sig.symbol, req.side);
            if (price.has_value())
            {
                req.type  = OrderType::PostOnly;
                req.price = *price;
            }
            else if (OrderType::MakerFirst == inst->order_type)
            {
                logging::Logger::get("app")->debug(
                    "Signal [{}]: no order book for {} — falling back to "
                    "market order",
                    sig.strategy_id, sig.symbol);
            }
            else
            {
                logging::Logger::get("app")->warn(
                    "Signal [{}]: no order book for {} — post_only signal "
                    "dropped",
                    sig.strategy_id, sig.symbol);
                return std::nullopt; // Signal dropped — never take liquidity.
            }
        }
    }

    // Idempotency / reconciliation key for the automatic path.
    //
    // Gate echoes it back as `text`, so a lost response can be matched against
    // the exchange instead of blindly retried. The retry loop itself is
    // disabled for order POSTs (audit B7); this key does not make the exchange
    // reject duplicates on its own.
    //
    // CFD (MT5 schema) has no text field → deliberately left empty.
    if (MarketType::Cfd != req.market_type)
    {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        const auto seq = m_orderSeq.fetch_add(1, std::memory_order_relaxed);
        req.client_order_id = makeClientOrderId(sig.strategy_id, seq, now_ms);
    }

    return req;
}

void OrderFlowExecutor::onSignal(const strategy::TradingSignal &sig)
{
    auto log_app = logging::Logger::get("app");

    // Skip Flat signals.
    //
    // Flat is an exit intent, not a directional signal. It is routed by
    // main.cpp straight to EngineServices::closePosition (audit B1), because
    // CFD closes use a dedicated endpoint that this class cannot reach.
    // Nothing should arrive here with Flat; keep the guard as a backstop.
    if (strategy::SignalType::Flat == sig.type)
    {
        return;
    }

    // NOTE (2026-08-23): the global signal-only gate no longer lives here.
    // It moved UPSTREAM into the strategy→aggregator wiring (main.cpp): each
    // strategy carries a runtime auto_trade flag, and signals from disabled
    // strategies never enter the aggregator (so this method only ever sees
    // signals whose strategy has auto-trading on). The config [strategy]
    // signal_only flag now seeds that per-strategy flag at startup; a
    // strategy toggled on at runtime (set_strategy_trading) therefore works
    // even while the config default was signals-only. m_signalOnly remains
    // only as an observability query.

    // Direction gate: only the active market's signals may trade.
    // Skipped BEFORE risk evaluation so gated signals burn no rate-limiter
    // tokens and create no reservations.
    const MarketType active = m_activeMarket.load(std::memory_order_acquire);
    if (sig.market_type != active)
    {
        log_app->info("Signal SKIPPED [{}] {} {} — market {} not active "
                      "(active: {})",
                      sig.strategy_id,
                      sig.symbol,
                      (strategy::SignalType::Buy == sig.type) ? "BUY" : "SELL",
                      toString(sig.market_type),
                      toString(active));
        return;
    }

    auto req_opt = buildRequestFromSignal(sig);
    if (!req_opt.has_value())
    {
        // post_only signal with no book data — already logged, never trades.
        return;
    }
    auto req = *req_opt;

    // Risk evaluation.
    auto eval = m_riskMgr.evaluateOrder(req);
    if (risk::RiskDecision::Rejected == eval.decision)
    {
        log_app->warn("Signal REJECTED [{}] {} {} @ {:.2f} — {}",
                      sig.strategy_id,
                      sig.symbol,
                      (Side::Buy == req.side) ? "BUY" : "SELL",
                      sig.price,
                      eval.reason_message);
        return;
    }

    // Apply risk-modified quantity.
    if (risk::RiskDecision::Modified == eval.decision)
    {
        req.quantity = eval.approved_qty;
        log_app->info("Signal MODIFIED: qty reduced to {:.6f}",
                      eval.approved_qty);
    }

    log_app->info("Placing {} order: {} {:.6f} {} @ ~{:.2f} "
                  "(conf={:.2f}, reason={})",
                  (Side::Buy == req.side) ? "BUY" : "SELL",
                  sig.strategy_id,
                  req.quantity,
                  req.symbol,
                  sig.price,
                  sig.confidence,
                  sig.reason);

    // Pass the evaluation down: placeOrder must NOT re-evaluate, or the
    // caller's own reservation (created above) is double-counted and every
    // Modified order is rejected against its own budget. Signal orders are
    // not part of the external push contract, so they announce nothing.
    auto result = placeOrder(req, eval, /*announce_submit=*/false);
    if (!ok(result))
    {
        log_app->error("Signal order FAILED: {} (code={})",
                       error(result).message,
                       static_cast<int>(error(result).code));
        return;
    }

    // Register a maker attempt (deadline = now + timeout) when the order was
    // actually placed as post-only (i.e. the book was available):
    //   - maker_first: the sweep cancels it and re-issues the remainder as a
    //     market order;
    //   - post_only: the sweep cancels it with NO taker fallback.
    // A resting post-only order is not harmless: it holds a PositionManager
    // reservation, and the risk gate counts reservations against
    // maxOpenPositions, so one unfilled maker order can block every later
    // entry (2026-12-13 ETH paper starvation: two orders held both slots for
    // 18 hours). maker_timeout_ms > 0 opts into the expiry; 0 keeps the
    // historical rest-forever behaviour.
    if (OrderType::PostOnly == req.type)
    {
        const auto *inst = matchInstanceConfig(sig);
        if (inst && inst->maker_timeout_ms > 0)
        {
            const bool maker_first = (OrderType::MakerFirst == inst->order_type);
            if (maker_first || OrderType::PostOnly == inst->order_type)
            {
                std::lock_guard lock(m_mutex);
                m_makerAttempts[value(result).order_id] = MakerAttempt{
                    std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(inst->maker_timeout_ms),
                    req,
                    req.market_type,
                    maker_first };
                log_app->info(
                    "{} attempt registered: id={} expiry in {}ms{}",
                    maker_first ? "Maker-first" : "Post-only",
                    value(result).order_id,
                    inst->maker_timeout_ms,
                    maker_first ? "" : " (cancel only, no taker fallback)");
            }
        }
    }
}

Result<execution::OrderResponse>
OrderFlowExecutor::placeOrder(const execution::OrderRequest &req)
{
    // Direction gate (strategy-originated orders, maker-first fallback, close
    // flows): reject non-active markets unless the order is reduce_only
    // (closing old-direction positions stays possible). Manual orders take
    // placeManualOrder(), which also allows futures/CFD in any direction.
    const MarketType active = m_activeMarket.load(std::memory_order_acquire);
    if (req.market_type != active && !req.reduce_only)
    {
        return PulseError{ ErrorCode::InactiveMarket,
                           "order market_type=" + std::string(toString(req.market_type))
                               + " is not the active direction (active="
                               + toString(active) + ")" };
    }
    return evaluateAndPlace(req, /*announce_submit=*/false);
}

Result<execution::OrderResponse>
OrderFlowExecutor::placeManualOrder(const execution::OrderRequest &req)
{
    // Direction gate (manual orders, M22): futures and CFD orders are
    // executable in any active direction — per-market notional budgets
    // (maxPositionNotional{Futures,Cfd}) bound each market independently, so
    // the sub-agent can execute signals from both markets without switching
    // directions. Spot still requires the active direction (or reduce_only).
    const MarketType active = m_activeMarket.load(std::memory_order_acquire);
    if (req.market_type != active && !req.reduce_only
        && MarketType::Spot == req.market_type)
    {
        return PulseError{ ErrorCode::InactiveMarket,
                           std::string("order market_type=spot is not the active direction (active=")
                               + toString(active) + ")" };
    }
    // Manual path: announce the placement (open_order → subscribe_orders).
    return evaluateAndPlace(req, /*announce_submit=*/true);
}

Result<execution::OrderResponse>
OrderFlowExecutor::evaluateAndPlace(const execution::OrderRequest &req,
                                    bool announce_submit)
{
    // Normalize the futures contract multiplier from the symbol registry
    // BEFORE the risk gate. Control-plane close orders are built from a
    // position and carry OrderRequest's 1.0 default (EngineServices::
    // closePosition never set it); the risk gate then read one contract as
    // one ETH, computed a ~1462 USDT notional for a 1-contract close and
    // shrank it to a fractional 0.400377 — leaving the position half-open
    // and producing an untradeable contract count (2026-12-12 ETH report).
    // The registry is the source of truth: qty is in contracts, so notional
    // = qty * price * quanto_multiplier.
    execution::OrderRequest normalized = req;
    if (MarketType::Futures == normalized.market_type)
    {
        normalized.quanto_multiplier =
            quantoMultiplierFor(normalized.symbol);
    }

    // Evaluate exactly once, then place using that evaluation. Re-evaluating
    // after a Modified result double-counts the caller's own reservation and
    // rejects orders whose quantity was capped to the notional budget.
    auto eval = m_riskMgr.evaluateOrder(normalized);
    if (risk::RiskDecision::Rejected == eval.decision)
    {
        // Preserve the actual risk reason code (halt, limit hit, ...)
        // instead of flattening everything to OrderRejected.
        const auto code = (ErrorCode::Ok != eval.reason_code)
                              ? eval.reason_code : ErrorCode::OrderRejected;
        return PulseError{ code, eval.reason_message };
    }
    return placeOrder(normalized, eval, announce_submit);
}

Result<execution::OrderResponse>
OrderFlowExecutor::placeOrder(const execution::OrderRequest &req,
                              const risk::RiskEvalResult &eval,
                              bool announce_submit)
{
    auto log_app = logging::Logger::get("app");

    // 2. Apply risk-modified quantity.
    auto order_req = req;
    if (risk::RiskDecision::Modified == eval.decision)
    {
        // Defensive invariant: a caller-authoritative size must never be
        // modified — reserveNotional() rejects instead of reducing when
        // allow_shrink is false. Failing loudly here beats silently trading
        // a size the caller did not choose.
        if (req.size_authoritative)
        {
            return PulseError{ ErrorCode::OrderRejected,
                               "caller-authoritative size was modified by risk "
                               "(internal invariant violation)" };
        }
        order_req.quantity = eval.approved_qty;
        log_app->info("Order MODIFIED: qty reduced to {:.6f}",
                      eval.approved_qty);
    }

    // 3. Pick placer/tracker by market type.
    execution::IOrderPlacer *placer = m_spotPlacer;
    execution::IOrderTracker *tracker = m_spotTracker;
    switch (order_req.market_type)
    {
    case MarketType::Futures:
        placer  = m_futuresPlacer;
        tracker = m_futuresTracker;
        break;
    case MarketType::Cfd:
        placer  = m_cfdPlacer;
        tracker = m_cfdTracker;
        break;
    default:
        break; // Spot.
    }

    if (nullptr == placer)
    {
        if (eval.reservation_id > 0)
        {
            m_positionMgr.cancelReservation(eval.reservation_id);
        }
        return PulseError{ ErrorCode::InternalError,
                           "No executor for market_type="
                               + std::to_string(static_cast<int>(order_req.market_type))
                               + " — order aborted" };
    }

    // 4. Place order via REST (serialized with heartbeat/other callers).
    //    Futures leverage is applied first, in the same critical section —
    //    Gate.io sets leverage at the position level, not per order, so the
    //    account's current setting (e.g. 200x) would silently apply instead
    //    of the strategy's configured multiple.
    //
    //    Latency instrumentation (2026-12-17): time the mutex wait, the REST
    //    placement and the immediate fill poll separately so a slow
    //    open_order can be attributed without a profiler. One INFO line is
    //    emitted per placed order (orders are sparse; ticker traffic is not).
    const auto timing_start = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> rest_lock(m_restMutex);
    const auto locked_at = std::chrono::steady_clock::now();
    const auto lock_wait_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            locked_at - timing_start).count();
    if (MarketType::Futures == order_req.market_type && order_req.leverage > 0.0)
    {
        auto lev = placer->setLeverage(order_req.symbol, order_req.leverage);
        if (!ok(lev))
        {
            const auto err = error(lev);
            if (eval.reservation_id > 0)
            {
                m_positionMgr.cancelReservation(eval.reservation_id);
            }
            return PulseError{ err.code,
                               "Leverage setup failed for " + order_req.symbol
                                   + ": " + err.message };
        }
    }

    auto result = placer->place(order_req);
    if (!ok(result))
    {
        auto err = error(result);
        if (eval.reservation_id > 0)
        {
            m_positionMgr.cancelReservation(eval.reservation_id);
        }
        return err;
    }

    auto &resp = value(result);
    const auto placed_at = std::chrono::steady_clock::now();
    const auto place_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            placed_at - locked_at).count();
    log_app->info("Order PLACED: id={} status={}",
                  resp.order_id,
                  static_cast<int>(resp.status));

    // 4b. Announce the placement BEFORE tracking starts (manual open_order
    //     only). The tracker's immediate poll below can fill the order
    //     synchronously and publish `completed` from onOrderComplete(); if
    //     `submitted` were emitted after this call returned, a subscriber
    //     applying events in receive order would see the terminal event
    //     first. The request is the one actually sent (order_req), so the
    //     announced quantity is post-risk-adjustment.
    if (announce_submit && m_orderSubmit)
    {
        try
        {
            m_orderSubmit(order_req, resp);
        }
        catch (const std::exception &e)
        {
            log_app->warn("Order submit callback threw: {}", e.what());
        }
        catch (...)
        {
            log_app->warn("Order submit callback threw a non-std exception");
        }
    }

    // 5. Record reservation for the completion handler to consume.
    //    The placed request is stored too: on fill the position must open
    //    with the same market type, leverage, and contract multiplier.
    if (eval.reservation_id > 0)
    {
        std::lock_guard lock(m_mutex);
        m_reservations[resp.order_id] = ReservationEntry{ eval.reservation_id, order_req };
    }

    // 6. Track order lifecycle via WS + REST polling fallback.
    std::int64_t poll_ms = 0;
    if (tracker)
    {
        tracker->trackOrder(resp.order_id,
                            order_req.symbol,
                            order_req.side,
                            order_req.type,
                            order_req.quantity,
                            order_req.price,
                            order_req.client_order_id);

        // Market orders fill within the same millisecond — usually BEFORE the
        // WS private-channel subscription in trackOrder() is established, so
        // no fill event ever arrives. Compensate with an immediate REST poll
        // so the fill lands in PositionManager right away instead of staying
        // Pending until a later reconcile.
        //
        // CFD market orders: the POST response does not carry the fill, so
        // poll immediately too. pollCfdOrderStatus probes the open-positions
        // list by exact venue id first (a CFD market order fills instantly
        // and is absent from the open-orders list), skipping the guaranteed-
        // miss orders GET; a miss falls back to the orders -> positions ->
        // history state machine. The poll stays synchronous and inside the
        // REST mutex because the Python mirror calls get_positions right
        // after open_order returns and expects the fill already registered.
        // Every market order gets one immediate poll. Futures used to rely
        // on the private WS channel, but the paper venue has no WS: its
        // futures orders would stay Open forever because nothing else polls
        // a fresh order. The poll is a no-op when the order already reports
        // Filled, so the live futures path pays one cheap REST read.
        const bool needs_immediate_poll =
            (OrderStatus::Filled == resp.status)
            || (OrderType::Market == order_req.type);
        if (needs_immediate_poll)
        {
            const auto poll_start = std::chrono::steady_clock::now();
            auto poll = tracker->pollOrderStatus(resp.order_id);
            poll_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - poll_start).count();
            if (!ok(poll))
            {
                log_app->warn("Order {} filled on exchange but status poll failed: {}",
                              resp.order_id, error(poll).message);
            }
        }
    }

    // Latency summary (one line per placed order): the three components map
    // directly to the measured stalls — mutex contention (wait), REST POST
    // (place), and the synchronous fill poll (poll). total includes the
    // small bookkeeping between them.
    log_app->info(
        "Open timing: id={} wait_ms={} place_ms={} poll_ms={} total_ms={}",
        resp.order_id, lock_wait_ms, place_ms, poll_ms,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - timing_start).count());

    return result;
}

bool OrderFlowExecutor::cancelOrder(const std::string &order_id)
{
    if (order_id.empty())
    {
        return false;
    }

    // Order IDs are unique per market — probe cfd, then futures, then spot.
    if (m_cfdTracker && m_cfdPlacer)
    {
        if (m_cfdTracker->getStatus(order_id).has_value())
        {
            // TradFi CFD: the tracked key may be the POST's data.id while the
            // exchange carries the real order id (list-read lag — the cancel
            // would 400 on data.id). Poll once to trigger the re-anchor, then
            // cancel the resolved real id.
            (void)m_cfdTracker->pollOrderStatus(order_id);
            const std::string real_id =
                m_cfdTracker->resolveExchangeId(order_id);
            return m_cfdPlacer->cancel(real_id);
        }
    }
    if (m_futuresTracker && m_futuresPlacer)
    {
        if (m_futuresTracker->getStatus(order_id).has_value())
        {
            return m_futuresPlacer->cancel(order_id);
        }
    }
    if (m_spotTracker && m_spotPlacer)
    {
        if (m_spotTracker->getStatus(order_id).has_value())
        {
            return m_spotPlacer->cancel(order_id);
        }
    }
    return false;
}

int OrderFlowExecutor::cancelAllOpenOrders(MarketType mt)
{
    execution::IOrderTracker *tracker = m_spotTracker;
    execution::IOrderPlacer *placer = m_spotPlacer;
    switch (mt)
    {
    case MarketType::Futures:
        tracker = m_futuresTracker;
        placer  = m_futuresPlacer;
        break;
    case MarketType::Cfd:
        tracker = m_cfdTracker;
        placer  = m_cfdPlacer;
        break;
    default:
        break; // Spot.
    }

    if (nullptr == tracker || nullptr == placer)
    {
        return 0;
    }

    auto log_app = logging::Logger::get("app");
    int cancelled = 0;

    // Bounded sweep: reconcile → cancel → recheck. The direction gate already
    // closed before this runs, but a signal may have been mid-flight when the
    // switch happened — a couple of passes closes the race.
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        tracker->reconcileAll();
        const auto active = tracker->activeOrders();
        if (active.empty())
        {
            break;
        }
        for (const auto &order : active)
        {
            if (placer->cancel(order.order_id))
            {
                ++cancelled;
            }
        }
    }

    log_app->info("Direction switch: cancelled {} {} open orders",
                  cancelled, toString(mt));
    return cancelled;
}

void OrderFlowExecutor::onOrderComplete(
    MarketType market_type, const execution::ExecutionReport &report)
{
    auto log_app = logging::Logger::get("app");

    log_app->info("Order COMPLETED: id={} {} {} {:.6f} @ {:.2f} "
                  "fees={:.4f} slippage={:.2f}bps latency={}ms",
                  report.order_id,
                  report.symbol,
                  (Side::Buy == report.side) ? "BUY" : "SELL",
                  report.filled_qty,
                  report.avg_fill_price,
                  report.fees,
                  report.slippage_bps,
                  report.latency.count());

    // Consume the notional reservation (both buy and sell branches).
    // The placed request is kept so the position opens with the same market
    // type, leverage, and contract multiplier the order was risk-checked with.
    ReservationEntry reservation;
    {
        std::lock_guard lock(m_mutex);
        m_makerAttempts.erase(report.order_id);   // Terminal report ends any attempt.
        auto it = m_reservations.find(report.order_id);
        if (it != m_reservations.end())
        {
            reservation = it->second;
            // The reservation may already be released by the maker-first
            // fallback (sweep zeroes reservation_id but keeps the request so
            // a partial fill still opens with correct market metadata).
            if (it->second.reservation_id > 0)
            {
                m_positionMgr.consumeReservation(it->second.reservation_id);
            }
            m_reservations.erase(it);
        }
    }

    // Update position manager and compute realized PnL.
    //
    // A fill in direction D first closes opposite-direction positions
    // (realized PnL), then opens the remaining quantity in direction D.
    // The open-remainder branch matters for shorts: a SELL fill with no long
    // to close must record the short, or the risk gate stays blind to real
    // short exposure.
    // Market metadata from the reservation's request (defaults = spot). Needed
    // before the netting loop: the CFD policy below depends on it.
    const MarketType mt = reservation.request.market_type;

    double pnl = 0.0;
    double remaining = report.filled_qty;

    // One economic leg per closed position (2026-12-13 readability fix).
    // Each leg is recorded as its own trade row keyed by the engine-local
    // position id, so the history pairs an exit with its entry even when the
    // venue exposes no position id (live futures).
    struct ClosedLeg
    {
        std::string position_id;
        std::string attribution; ///< Position owner (entry strategy).
        std::string origin;      ///< Owner's origin ("strategy"/"manual"/...).
        double qty{ 0.0 };
        double pnl{ 0.0 };
    };
    std::vector<ClosedLeg> closed_legs;
    std::string opened_position_id;

    // CFD is 1:1 with venue positions (audit P2, 2026-11-27). PaperVenue — and
    // Gate's TradFi book — opens one position per order and never nets, so an
    // opposite-side fill must NOT close another member's (or an earlier) CFD
    // position. The engine's netting here was the root of the +7.58 PnL that
    // was written onto entry rows and cross-credited between members.
    //
    // Futures and spot keep the historical netting: a sell fill closes longs.
    if (MarketType::Cfd != mt)
    {
        auto positions = m_positionMgr.getPositionsBySymbol(report.symbol);
        for (const auto &pos : positions)
        {
            if (pos.side == report.side)
            {
                continue;   // Same direction — not a close.
            }
            const double closed_qty = std::min(remaining, pos.quantity);
            auto close_result = m_positionMgr.closePosition(
                pos.position_id, closed_qty, report.avg_fill_price);
            if (close_result.has_value())
            {
                pnl += close_result.value();
                remaining -= closed_qty;
                closed_legs.push_back({
                    pos.position_id,
                    // The close belongs to the position's owner, not to the
                    // strategy whose signal happened to close it — otherwise
                    // the two legs of one round trip show different names.
                    pos.attribution.empty() ? pos.strategy_id
                                            : pos.attribution,
                    pos.origin,
                    closed_qty,
                    close_result.value() });
                log_app->info("Closed position {} (realized PnL: {:.4f})",
                              pos.position_id, close_result.value());
            }
            else
            {
                log_app->warn("Failed to close position {}", pos.position_id);
            }
        }
    }

    // Origin of the OPENED remainder (recon-27 §2.4): an external runtime owns
    // its order, a client-tagged order is a strategy fill, an order with no
    // client tag is an operator/API one-shot. Computed once so the position
    // label and the recorded entry provenance always agree.
    const std::string entry_origin =
        reservation.request.size_authoritative
            ? "external"
            : (report.client_order_id.empty() ? "manual" : "strategy");

    // Open the unfilled remainder in the fill direction (long or short).
    if (remaining > 0.0)
    {
        // Leverage-backed markets (futures + CFD) record the requested
        // leverage on the position for margin/PnL math; spot uses 1.0.
        const bool leverage_market =
            (MarketType::Futures == mt || MarketType::Cfd == mt);
        auto open_result = m_positionMgr.openPosition(
            report.symbol,
            report.side,
            remaining,
            report.avg_fill_price,
            report.client_order_id,
            mt,
            leverage_market ? reservation.request.leverage : 1.0,
            MarginMode::Cross,
            reservation.request.quanto_multiplier,
            0.005,
            // Carry the exchange-native protective stops (CFD) attached to
            // the entry order onto the tracked position, so get_positions
            // reflects them immediately after the fill.
            reservation.request.sl_price.value_or(0.0),
            reservation.request.tp_price.value_or(0.0),
            // Display provenance (account mirror): names the source strategy
            // while client_order_id stays the reconciliation key stored in
            // strategy_id. Empty for every engine-internal path.
            reservation.request.attribution);
        if (!ok(open_result))
        {
            log_app->warn("Failed to open position: {}",
                          error(open_result).message);

            // The venue filled but the engine book refused the position (the
            // fill price exceeded the reservation's reference price, or the
            // reservation was consumed elsewhere). The leg is real money and
            // must not become invisible to the risk engine — audit 2026-11-27
            // §4.6 found four such legs with no engine position. Adopt it by
            // exchange id; sync is idempotent, so a later import cannot twin
            // it. No locks beyond PositionManager's are taken here.
            if (!report.exchange_position_id.empty())
            {
                m_positionMgr.syncPositionFromExchange(
                    report.symbol, report.side, report.filled_qty,
                    report.avg_fill_price, report.avg_fill_price, mt,
                    leverage_market ? reservation.request.leverage : 1.0,
                    MarginMode::Cross, reservation.request.quanto_multiplier,
                    0.005, 0.0, Timestamp::clock::now(),
                    reservation.request.sl_price.value_or(0.0),
                    reservation.request.tp_price.value_or(0.0),
                    report.exchange_position_id,
                    // The adopted real leg keeps the provenance of the order
                    // that caused it (account mirror), so the dashboard can
                    // still name the source strategy after the fallback.
                    reservation.request.attribution);
                log_app->warn("Adopted venue position {} into the engine book",
                              report.exchange_position_id);
            }
        }
        else
        {
            opened_position_id = value(open_result);

            // Label the new position with its provenance so the exit layers
            // can honour ownership. In priority order:
            //   1. size_authoritative → "external": an external runtime (GT)
            //      sized the order itself and owns the exit. PT exit logic
            //      then never touches the position; open_order already
            //      enforced the exchange-native protection floor before this
            //      order was accepted (CFD sl_price, futures exchange_stop,
            //      spot rejected), so no PT-side management is needed.
            //   2. A client order id → "strategy": the signal path always
            //      mints one, so the fill belongs to engine exit logic.
            //   3. No client tag → "manual": an operator/API one-shot.
            m_positionMgr.setOrigin(value(open_result), entry_origin);

            if (!report.exchange_position_id.empty())
            {
                // TradFi CFD: record the exchange position id on the engine
                // position so close_position can call the real close endpoint
                // (the internal position_id is engine-local).
                m_positionMgr.setExchangePositionId(
                    value(open_result), report.exchange_position_id);
            }
            if (MarketType::Cfd == mt && !report.order_id.empty()
                && !report.exchange_position_id.empty())
            {
                // The fill report's order id is the opening ticket Gate's
                // close endpoint expects. Remember it so close_position can
                // skip the 0.4-0.9 s order-history lookup; synced/manual
                // positions have no ticket and keep the resolver fallback.
                m_positionMgr.setOpeningTicket(value(open_result),
                                               report.order_id);
            }
        }
    }

    // Update drawdown guard with realized PnL.
    m_drawdownGuard.recordPnl(pnl);

    // Market metadata from the reservation's request (defaults = spot).
    const double lev = (MarketType::Spot == mt
                        || reservation.request.leverage <= 0.0)
                           ? 1.0
                           : reservation.request.leverage;

    // Record one row per economic leg:
    //   1. Each closed position becomes its own row, keyed by the engine
    //      position id, so the history pairs it with the entry that opened
    //      it. Its strategy is the position owner.
    //   2. The opened remainder becomes a separate row with pnl = 0, so a
    //      netting fill no longer shows realised PnL on what looks like an
    //      entry.
    //   3. Fees are split by quantity; the final leg absorbs the rounding
    //      remainder so the rows always sum to the report's fees.
    // A fill with one economic leg keeps the original order id; multi-leg
    // fills use <order_id>#close<N> / <order_id>#open to preserve the
    // trades table's UNIQUE(order_id) contract. Zero-fill terminals
    // (cancellations) produce no row.
    const std::size_t leg_count =
        closed_legs.size() + (remaining > 0.0 ? 1U : 0U);
    if (leg_count > 0 && report.filled_qty > 0.0)
    {
        double fee_left = report.fees;
        std::size_t leg_index = 0;
        for (const auto &leg : closed_legs)
        {
            ++leg_index;
            execution::ExecutionReport leg_report = report;
            leg_report.requested_qty = leg.qty;
            leg_report.filled_qty = leg.qty;
            // MFE/MAE describe the position close; keep them on the first
            // close leg so a split does not duplicate the excursion values.
            if (leg_index > 1)
            {
                leg_report.mfe_usd.reset();
                leg_report.mae_usd.reset();
            }
            if (leg_count > 1)
            {
                leg_report.order_id = report.order_id + "#close"
                    + std::to_string(leg_index);
            }
            const bool last_leg = (leg_index == leg_count);
            leg_report.fees = last_leg
                ? fee_left
                : report.fees * (leg.qty / report.filled_qty);
            fee_left -= leg_report.fees;
            const AttributionStamp stamp =
                exitStampFor(leg.attribution, leg.origin);
            recordCompletedTrade(leg_report, leg.pnl, mt, lev,
                                 reservation.request.quanto_multiplier,
                                 leg.attribution, leg.position_id,
                                 stamp.cls, stamp.key);
        }

        if (remaining > 0.0)
        {
            execution::ExecutionReport leg_report = report;
            leg_report.requested_qty = remaining;
            leg_report.filled_qty = remaining;
            leg_report.mfe_usd.reset();
            leg_report.mae_usd.reset();
            if (leg_count > 1)
            {
                leg_report.order_id = report.order_id + "#open";
            }
            leg_report.fees = fee_left;
            const AttributionStamp stamp =
                entryStampFor(reservation.request, report, entry_origin);
            recordCompletedTrade(leg_report, 0.0, mt, lev,
                                 reservation.request.quanto_multiplier,
                                 reservation.request.attribution,
                                 opened_position_id, stamp.cls, stamp.key);
        }
    }

    // Announce the terminal report to push subscribers (subscribe_orders →
    // order.update). This runs LAST and inside try/catch: the tracker has
    // already committed the terminal state and everything above has consumed
    // the reservation, opened/closed the position and recorded the trade. A
    // throwing or slow consumer must never roll back or interrupt that
    // bookkeeping, so a push failure is logged and swallowed.
    if (m_orderUpdate)
    {
        try
        {
            m_orderUpdate(market_type, report);
        }
        catch (const std::exception &e)
        {
            log_app->warn("Order update callback threw: {}", e.what());
        }
        catch (...)
        {
            log_app->warn("Order update callback threw a non-std exception");
        }
    }
}

void OrderFlowExecutor::recordCfdClose(const execution::ExecutionReport &report,
                                       double pnl, double leverage,
                                       double quanto_multiplier,
                                       const std::string &attribution_class,
                                       const std::string &attribution_key)
{
    auto log_app = logging::Logger::get("app");

    log_app->info("CFD close recorded: id={} {} {} {:.6f} @ {:.2f} pnl={:.4f}",
                  report.order_id,
                  report.symbol,
                  (Side::Buy == report.side) ? "BUY" : "SELL",
                  report.filled_qty,
                  report.avg_fill_price,
                  pnl);

    if (m_cfdTracker)
    {
        m_cfdTracker->recordCompletedReport(report);
    }
    m_drawdownGuard.recordPnl(pnl);

    recordCompletedTrade(report, pnl, MarketType::Cfd,
                         leverage > 0.0 ? leverage : 1.0,
                         quanto_multiplier > 0.0
                             ? quanto_multiplier
                             : quantoMultiplierFor(report.symbol),
                         {}, {}, attribution_class, attribution_key);
}

void OrderFlowExecutor::recordExternalClose(const execution::ExecutionReport &report,
                                            double pnl, MarketType market_type,
                                            double leverage,
                                            double quanto_multiplier,
                                            bool price_estimated,
                                            const std::string &attribution_class,
                                            const std::string &attribution_key)
{
    auto log_app = logging::Logger::get("app");

    // A last-mark fallback must never be mistaken for a venue-confirmed fill;
    // a positions/history (or paper venue) fill is logged as the venue's own.
    if (price_estimated)
    {
        log_app->info("EXTERNAL close recorded (exit price ~estimate): id={} "
                      "{} {} {:.6f} @ ~{:.2f} pnl={:.4f}",
                      report.order_id,
                      report.symbol,
                      (Side::Buy == report.side) ? "BUY" : "SELL",
                      report.filled_qty,
                      report.avg_fill_price,
                      pnl);
    }
    else
    {
        log_app->info("EXTERNAL close recorded (venue fill): id={} "
                      "{} {} {:.6f} @ {:.2f} pnl={:.4f}",
                      report.order_id,
                      report.symbol,
                      (Side::Buy == report.side) ? "BUY" : "SELL",
                      report.filled_qty,
                      report.avg_fill_price,
                      pnl);
    }

    execution::IOrderTracker *tracker = nullptr;
    if (MarketType::Cfd == market_type)
    {
        tracker = m_cfdTracker;
    }
    else if (MarketType::Futures == market_type)
    {
        tracker = m_futuresTracker;
    }
    else
    {
        tracker = m_spotTracker;
    }
    if (tracker)
    {
        tracker->recordCompletedReport(report);
    }
    m_drawdownGuard.recordPnl(pnl);

    recordCompletedTrade(report, pnl, market_type,
                         leverage > 0.0 ? leverage : 1.0,
                         quanto_multiplier > 0.0
                             ? quanto_multiplier
                             : quantoMultiplierFor(report.symbol),
                         {}, {}, attribution_class, attribution_key);
}

void OrderFlowExecutor::recordCompletedTrade(
    const execution::ExecutionReport &report, double pnl, MarketType market_type,
    double leverage, double quanto_multiplier,
    const std::string &attribution, const std::string &position_id,
    const std::string &attribution_class, const std::string &attribution_key)
{
#ifdef PULSE_ENABLE_SQLITE
    if (!m_tradeRecorder)
    {
        return;
    }
    auto log_app = logging::Logger::get("app");

    // Strategy name: prefer the matched instance (signals usually carry an
    // empty client_order_id); then the order's display attribution (the
    // account mirror names its source strategy there while client_order_id
    // stays the mirror's reconciliation key); fall back to the client id.
    strategy::TradingSignal sig;
    sig.symbol = report.symbol;
    const auto *inst = matchInstanceConfig(sig);
    // Attribution wins over the symbol fallback: an aggregated signal names
    // its dominant contributor and a mirror order names its member. The old
    // order attributed every aggregated fill to the first instance on the
    // symbol (2026-12-12 finding).
    const std::string strategy_name =
        !attribution.empty()
            ? attribution
            : (inst ? inst->name : report.client_order_id);

    // Recorded attribution provenance (schema v5, requirement #27). Explicit
    // stamps come from the live opening origin; legacy callers that pass none
    // are inferred from attribution / tags / prefixes.
    namespace attr = trade_recorder::attribution;
    std::string recorded_class = attr::normalizeClass(attribution_class);
    std::string recorded_key;
    if (!recorded_class.empty())
    {
        if ("manual" == recorded_class)
        {
            recorded_key = "manual";
        }
        else if (attr::isUsableStrategyTag(attribution_key))
        {
            const auto parsed = attr::parseStrategyTag(attribution_key);
            recorded_key = parsed.found ? parsed.key : attribution_key;
        }
        else
        {
            recorded_key =
                attr::strategyKeyFor(attribution, strategy_name,
                                     report.client_order_id);
        }
    }
    else if (attr::isManualTrace(attribution)
             || report.order_id.starts_with("ext_open_")
             || attr::isManualTrace(report.client_order_id)
             || attr::isManualTrace(strategy_name))
    {
        recorded_class = "manual";
        recorded_key = "manual";
    }
    else
    {
        recorded_class = "strategy";
        recorded_key = attr::strategyKeyFor(attribution, strategy_name,
                                            report.client_order_id);
    }
    if ("strategy" == recorded_class && !attr::isUsableStrategyTag(recorded_key))
    {
        recorded_key = "unattributed";
    }

    auto rec_result = m_tradeRecorder->recordTrade(
        report, pnl, strategy_name, market_type, leverage, quanto_multiplier,
        position_id, recorded_class, recorded_key);
    if (!ok(rec_result))
    {
        log_app->warn("Trade recorder INSERT failed: {}",
                      error(rec_result).message);
    }
#else
    (void)report;
    (void)pnl;
    (void)market_type;
    (void)leverage;
    (void)quanto_multiplier;
    (void)attribution;
    (void)position_id;
    (void)attribution_class;
    (void)attribution_key;
#endif
}

// ---------------------------------------------------------------------------
// Maker-first helpers
// ---------------------------------------------------------------------------

const StrategyInstanceConfig *
OrderFlowExecutor::matchInstanceConfig(const strategy::TradingSignal &sig) const noexcept
{
    // Runtime strategy ids are "<name>_<symbol>" (UnifiedScalper::id()) while
    // the config keeps name and symbol separate. Match both forms; an
    // aggregated signal carries its dominant contributor in contributor_id,
    // which is also an instance id.
    const std::string &wanted = sig.contributor_id.empty()
                                    ? sig.strategy_id
                                    : sig.contributor_id;

    for (const auto &inst : m_strategyCfg.strategies)
    {
        if (inst.name == wanted
            || (inst.name + "_" + inst.symbol) == wanted)
        {
            return &inst;
        }
    }
    for (const auto &inst : m_strategyCfg.strategies)
    {
        if (inst.enabled && inst.symbol == sig.symbol)
        {
            return &inst;
        }
    }
    return nullptr;
}

std::optional<Price>
OrderFlowExecutor::bestBookPrice(market::OrderBookManager *book,
                                 const Symbol &symbol,
                                 Side side) const noexcept
{
    if (nullptr == book)
    {
        return std::nullopt;
    }
    if (Side::Buy == side)
    {
        const auto levels = book->topBids(symbol, 1);
        if (levels.empty())
        {
            return std::nullopt;
        }
        return levels.front().price;
    }
    const auto levels = book->topAsks(symbol, 1);
    if (levels.empty())
    {
        return std::nullopt;
    }
    return levels.front().price;
}

execution::IOrderTracker *
OrderFlowExecutor::trackerFor(MarketType mt) const noexcept
{
    switch (mt)
    {
    case MarketType::Futures:
        return m_futuresTracker;
    case MarketType::Cfd:
        return m_cfdTracker;
    default:
        return m_spotTracker;
    }
}

void OrderFlowExecutor::eraseAttempt(const std::string &order_id)
{
    std::lock_guard lock(m_mutex);
    m_makerAttempts.erase(order_id);
}

// ---------------------------------------------------------------------------
// Maker-first sweep — cancel expired post-only attempts, fall back to market
//
// Lock order is strictly rest_mutex → m_mutex (matching placeOrder): the
// sweep holds rest_mutex ONLY around cancelOrder, takes m_mutex only after
// releasing it, and calls placeOrder (which locks rest_mutex internally)
// with no locks held.
// ---------------------------------------------------------------------------
void OrderFlowExecutor::sweepMakerAttempts()
{
    auto log_app = logging::Logger::get("app");

    // Phase 1 — snapshot expired attempts (no erasure yet: a failed cancel
    // must keep the attempt alive for the next sweep).
    struct Expired
    {
        std::string order_id;
        MakerAttempt attempt;
    };
    std::vector<Expired> expired;
    {
        std::lock_guard lock(m_mutex);
        if (m_makerAttempts.empty())
        {
            return;   // Fast path.
        }
        const auto now = std::chrono::steady_clock::now();
        for (const auto &[id, att] : m_makerAttempts)
        {
            if (now >= att.deadline)
            {
                expired.push_back({ id, att });
            }
        }
    }
    if (expired.empty())
    {
        return;
    }

    for (auto &e : expired)
    {
        // Phase 2 — is the order still live, and how much has filled?
        // activeOrders() is a shared-lock snapshot; filled_qty is kept live
        // by WS updates + REST polls. No REST traffic here.
        auto *tracker = trackerFor(e.attempt.market_type);
        if (nullptr == tracker)
        {
            eraseAttempt(e.order_id);
            continue;
        }
        const auto live = tracker->activeOrders();
        double filled = 0.0;
        bool found = false;
        for (const auto &snap : live)
        {
            if (snap.order_id == e.order_id)
            {
                found = true;
                filled = snap.filled_qty;
                break;
            }
        }
        if (!found)
        {
            // Terminal already (fill or exchange-side cancel) — the report
            // path (onOrderComplete) owns cleanup; just drop the attempt.
            eraseAttempt(e.order_id);
            continue;
        }
        const double remaining = e.attempt.request.quantity - filled;
        if (remaining <= 1e-9)
        {
            // Fully filled — the Filled report will handle it.
            eraseAttempt(e.order_id);
            continue;
        }

        // Phase 3 — cancel under rest_mutex (cancelOrder's contract). A
        // cancel the exchange refuses (already filled / rejected) means do
        // NOT fall back — chasing a filled order would double-open. The
        // attempt stays alive; the next sweep either sees it gone (terminal
        // report arrived) or retries the cancel.
        bool cancel_ok;
        {
            std::lock_guard rest_lock(m_restMutex);
            cancel_ok = cancelOrder(e.order_id);
        }
        if (!cancel_ok)
        {
            continue;
        }

        // Phase 4 — release the old reservation but KEEP the entry with
        // reservation_id = 0: the Cancelled report for this order is on its
        // way, and it still needs the request metadata to open any partial
        // fill with the correct market type / leverage / multiplier.
        // consumeReservation(0) is a no-op (ids start at 1).
        {
            std::lock_guard lock(m_mutex);
            auto it = m_reservations.find(e.order_id);
            if (it != m_reservations.end())
            {
                if (it->second.reservation_id > 0)
                {
                    m_positionMgr.cancelReservation(it->second.reservation_id);
                }
                it->second.reservation_id = 0;
            }
            m_makerAttempts.erase(e.order_id);
        }

        // Post-only expiry — cancel only, never take liquidity. The operator's
        // maker-execution policy forbids a taker entry, so the remainder is
        // simply not entered; the next signal re-quotes. Phase 4 already
        // released the reservation (id zeroed), and the Cancelled report owns
        // the m_reservations cleanup from here.
        if (!e.attempt.fallback_to_market)
        {
            log_app->info("Post-only expired: cancelled {} (no taker fallback)",
                          e.order_id);
            continue;
        }

        // Phase 5 — fresh market fallback for the REMAINDER. Full re-eval:
        // new rate-limiter token, new notional reservation. No locks held
        // here — placeOrder(req) locks rest_mutex (then m_mutex) internally.
        auto fallback = e.attempt.request;
        fallback.type     = OrderType::Market;
        fallback.price    = 0.0;
        fallback.quantity = remaining;
        auto res = placeOrder(fallback);
        if (!ok(res))
        {
            log_app->warn(
                "Maker-first fallback FAILED for {}: {} (code={}) — partial "
                "maker fill (if any) stands, remainder not entered",
                e.order_id, error(res).message,
                static_cast<int>(error(res).code));
        }
        else
        {
            log_app->info("Maker-first fallback: cancelled {}, re-issued "
                          "market {:.6f} {} -> {}",
                          e.order_id, remaining, fallback.symbol,
                          value(res).order_id);
        }
    }
}

} // namespace pulse::control
