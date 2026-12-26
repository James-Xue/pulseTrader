// paper_venue.cpp — In-process simulated exchange for paper trading
// (CFD + USDT-M futures; spot is not modelled).
//
// See PaperVenue.hpp for the two load-bearing invariants. Every monetary
// operation delegates to core/fill_math.hpp so the venue and the offline
// backtest cannot drift.

#include "execution/PaperVenue.hpp"

#include "core/PulseError.hpp"
#include "core/fill_math.hpp"
#include "logging/Logger.hpp"

#include <algorithm>
#include <chrono>

namespace pulse::execution
{

namespace
{

constexpr const char *kLogModule = "paper";

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

PaperVenue::PaperVenue(const PaperConfig &cfg, std::vector<Symbol> symbols,
                       PaperAccount &account)
    : m_cfg{ cfg }
    , m_account{ account }
    , m_symbols{ std::move(symbols) }
{
}

// ---------------------------------------------------------------------------
// Placer
// ---------------------------------------------------------------------------

Result<OrderResponse> PaperVenue::place(const OrderRequest &req)
{
    // 1. Scope + configuration gates. CFD and USDT-M futures are simulated;
    //    spot is not (no venue model yet). A symbol without a configured
    //    contract size is rejected rather than defaulted: a 100x quanto error
    //    would corrupt every notional and PnL number downstream.
    if (MarketType::Cfd != req.market_type
        && MarketType::Futures != req.market_type)
    {
        return PulseError{ ErrorCode::InvalidOrder,
                           std::string{"paper venue: only CFD and futures "
                                       "orders are simulated (got market_type "}
                               + toString(req.market_type) + ")" };
    }
    if (0 == m_cfg.contract_volume.count(req.symbol))
    {
        return PulseError{ ErrorCode::InvalidOrder,
                           "paper venue: symbol " + req.symbol
                               + " has no [paper.contract_volume] entry" };
    }
    if (req.quantity <= 0.0)
    {
        return PulseError{ ErrorCode::InvalidOrder,
                           "paper venue: quantity must be > 0" };
    }

    // 2. Price resolution: a market order needs a FRESH mark; a limit order
    //    carries its own price.
    const std::int64_t now_ms = nowMs();
    double price = req.price;
    if (OrderType::Market == req.type)
    {
        const auto mark = freshMark(req.symbol, req.market_type, now_ms);
        if (!mark.has_value())
        {
            return PulseError{ ErrorCode::InvalidOrder,
                               "paper venue: no fresh mark for " + req.symbol
                                   + " (market order refused)" };
        }
        price = mark->price;
    }
    else if (price <= 0.0)
    {
        return PulseError{ ErrorCode::InvalidOrder,
                           "paper venue: limit order needs a positive price" };
    }

    // 3. Affordability. The ledger is the venue's authoritative cash; the
    //    engine's M22 gate runs the same arithmetic against freeMargin().
    //    Reduce-only orders release margin instead of taking it, so they are
    //    never blocked here; any fee is charged by the closing fill.
    const PaperLeg leg = legFor(req.market_type);
    const double quanto = quantoFor(req.symbol);
    const double leverage = std::max(req.leverage, 1.0);
    const double notional = req.quantity * quanto * price;
    const double margin = core::fill_math::requiredMargin(notional, leverage);

    PendingOrder fee_probe;
    fee_probe.symbol = req.symbol;
    fee_probe.side = req.side;
    fee_probe.type = req.type;
    fee_probe.market_type = req.market_type;
    fee_probe.requested_qty = req.quantity;
    fee_probe.quanto = quanto;
    const double fee = feeFor(fee_probe, price);

    if (!req.reduce_only && !m_account.canAfford(leg, margin + fee))
    {
        return PulseError{ ErrorCode::InsufficientFreeMargin,
                           "paper venue: insufficient margin (need "
                               + std::to_string(margin + fee) + ", free "
                               + std::to_string(
                                     (PaperLeg::Futures == leg)
                                         ? m_account.snapshot().futures.cash_usdt
                                         : m_account.snapshot().cfd.cash_usdt)
                               + ")" };
    }

    // 4. Book the order ONLY. Filling here would run the engine's completion
    //    path before its reservation exists (see PaperVenue.hpp invariant 1).
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_seq;
    PendingOrder order;

    // Reduce-only futures orders are exits. The client's history merge keys
    // "is this leg a close" off the order-id prefix (paper_exit_*), exactly
    // like the CFD venue's TP/SL rows; without the tag a strategy close is
    // recorded as an ordinary fill and the round trip renders as open with
    // no close time (2026-12-12 ETH history report).
    std::string prefix;

    if (MarketType::Futures == req.market_type)
    {
        prefix = req.reduce_only ? "paper_exit_fut-" : "paper-fut-";
    }
    else
    {
        prefix = "paper-cfd-";
    }

    order.order_id = prefix + std::to_string(m_seq);
    order.client_order_id = req.client_order_id;
    order.attribution = req.attribution;
    order.symbol = req.symbol;
    order.side = req.side;
    order.type = req.type;
    order.requested_qty = req.quantity;
    order.limit_price = req.price;
    order.submit_mid_price = price;
    order.leverage = leverage;
    order.quanto = quanto;
    order.sl_price = req.sl_price.value_or(0.0);
    order.tp_price = req.tp_price.value_or(0.0);
    order.market_type = req.market_type;
    order.reduce_only = req.reduce_only;
    order.status = OrderStatus::Open;
    order.submit_time = std::chrono::system_clock::now();
    order.last_update_time = order.submit_time;
    m_orders[order.order_id] = order;

    OrderResponse response;
    response.order_id = order.order_id;
    response.status = OrderStatus::Open;
    response.submit_time = order.submit_time;
    return response;
}

bool PaperVenue::cancel(const std::string &order_id)
{
    CompletionCallback callback;
    ExecutionReport report;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_orders.find(order_id);
        if (it == m_orders.end())
        {
            return false;
        }
        if (it->second.terminal)
        {
            return false;
        }
        cancelOrderLocked(it->second, std::chrono::system_clock::now());
        report = buildFillReport(it->second, it->second.avg_fill_price,
                                 it->second.last_update_time);
        report.final_status = OrderStatus::Cancelled;
        m_reports.push_back(report);
        callback = m_completion;
    }
    if (callback)
    {
        callback(report);
    }
    return true;
}

Result<nlohmann::json>
PaperVenue::setLeverage(const std::string & /*contract*/, double /*leverage*/)
{
    return nlohmann::json::object();
}

// ---------------------------------------------------------------------------
// Tracker
// ---------------------------------------------------------------------------

void PaperVenue::trackOrder(const std::string &order_id,
                            const Symbol &symbol, Side side, OrderType type,
                            Quantity requested_qty, Price submit_mid_price,
                            const std::string &client_order_id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_orders.find(order_id);
    if (it == m_orders.end())
    {
        // Defensive: trackOrder must be able to describe an order the placer
        // booked under a different key only if a caller synthesizes one.
        PendingOrder order;
        order.order_id = order_id;
        order.status = OrderStatus::Open;
        order.submit_time = std::chrono::system_clock::now();
        m_orders[order_id] = order;
        return;
    }
    PendingOrder &order = it->second;
    order.symbol = symbol;
    order.side = side;
    order.type = type;
    order.requested_qty = requested_qty;
    // Keep the mark captured by place() when the caller supplies a
    // non-positive mid-price. OrderFlowExecutor forwards OrderRequest::price,
    // which is 0 for market orders; overwriting the stored mark with 0 erased
    // the slippage baseline and recorded slippage_bps == 0 for every paper
    // market fill (2026-12-24). Positive values still overwrite, so explicit
    // callers and limit orders (whose limit price is always > 0) behave as
    // before.
    if (submit_mid_price > 0.0)
    {
        order.submit_mid_price = submit_mid_price;
    }
    if (!client_order_id.empty())
    {
        order.client_order_id = client_order_id;
    }
}

std::optional<OrderStatus>
PaperVenue::getStatus(const std::string &order_id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_orders.find(order_id);
    if (it == m_orders.end())
    {
        return std::nullopt;
    }
    return it->second.status;
}

void PaperVenue::setCompletionCallback(CompletionCallback callback)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_completion = std::move(callback);
}

Result<OrderStatus> PaperVenue::pollOrderStatus(const std::string &order_id)
{
    CompletionCallback callback;
    ExecutionReport report;
    OrderStatus status = OrderStatus::Pending;
    bool deliver = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_orders.find(order_id);
        if (it == m_orders.end())
        {
            return PulseError{ ErrorCode::InvalidOrder,
                               "paper venue: unknown order " + order_id };
        }
        PendingOrder &order = it->second;
        if (order.terminal)
        {
            return order.status;
        }

        const std::int64_t now_ms = nowMs();
        if (OrderType::Market == order.type)
        {
            const auto result = fillMarketOrder(order, now_ms);
            if (!ok(result))
            {
                return error(result);
            }
            status = value(result);
            if (!order.terminal)
            {
                return status; // stale mark: stay pending, retry next poll
            }
            report = buildFillReport(order, order.avg_fill_price,
                                     order.last_update_time);
            report.final_status = order.status;
            m_reports.push_back(report);
            callback = m_completion;
            deliver = true;
        }
        else
        {
            // A resting order fills only when the mark crosses its price.
            const auto mark = freshMarkLocked(order.symbol, order.market_type, now_ms);
            bool crossed = false;
            if (mark.has_value())
            {
                crossed = (Side::Buy == order.side)
                    ? mark->price <= order.limit_price
                    : mark->price >= order.limit_price;
            }
            if (!crossed)
            {
                return order.status;
            }
            const auto result = fillMarketOrder(order, now_ms);
            if (!ok(result))
            {
                return error(result);
            }
            status = value(result);
            if (order.terminal)
            {
                report = buildFillReport(order, order.avg_fill_price,
                                         order.last_update_time);
                report.final_status = order.status;
                m_reports.push_back(report);
                callback = m_completion;
                deliver = true;
            }
        }
    }
    if (deliver && callback)
    {
        callback(report);
    }
    return status;
}

void PaperVenue::reconcileAll()
{
    // The tracker contract: poll every non-terminal order once. The venue has
    // no WS channel, so this is the safety net that fills market orders when
    // the placement path did not poll immediately.
    std::vector<std::string> pending;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &entry : m_orders)
        {
            if (!entry.second.terminal)
            {
                pending.push_back(entry.first);
            }
        }
    }

    // Poll outside the lock: a terminal fill invokes the completion callback,
    // which may re-enter order-flow state and must not run under m_mutex.
    for (const auto &order_id : pending)
    {
        (void)pollOrderStatus(order_id);
    }
}

void PaperVenue::reconcileAll(std::mutex & /*rest_mutex*/)
{
    // There is no REST traffic to serialize for an in-process venue; the
    // per-order lock in reconcileAll() is the only concurrency guard needed.
    reconcileAll();
}

std::vector<OrderSnapshot> PaperVenue::activeOrders() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<OrderSnapshot> out;
    for (const auto &entry : m_orders)
    {
        const PendingOrder &order = entry.second;
        if (order.terminal)
        {
            continue;
        }
        OrderSnapshot snapshot;
        snapshot.order_id = order.order_id;
        snapshot.client_order_id = order.client_order_id;
        snapshot.symbol = order.symbol;
        snapshot.side = order.side;
        snapshot.type = order.type;
        snapshot.requested_qty = order.requested_qty;
        snapshot.filled_qty = order.filled_qty;
        snapshot.status = order.status;
        snapshot.submit_time = order.submit_time;
        snapshot.last_update_time = order.last_update_time;
        out.push_back(std::move(snapshot));
    }
    return out;
}

std::vector<ExecutionReport>
PaperVenue::recentReports(std::size_t n) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::size_t begin = (m_reports.size() > n) ? (m_reports.size() - n) : 0;
    return std::vector<ExecutionReport>(m_reports.begin() + static_cast<std::ptrdiff_t>(begin),
                                        m_reports.end());
}

void PaperVenue::recordCompletedReport(const ExecutionReport &report)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_reports.push_back(report);
}

std::string PaperVenue::resolveExchangeId(const std::string &order_id) const
{
    return order_id;
}

// ---------------------------------------------------------------------------
// Venue surface
// ---------------------------------------------------------------------------

void PaperVenue::setMarkProvider(PaperMarkProvider provider)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_markProvider = std::move(provider);
}

std::optional<PaperMark> PaperVenue::markFor(const Symbol &symbol,
                                             MarketType market_type) const
{
    PaperMarkProvider provider;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        provider = m_markProvider;
    }
    if (!provider)
    {
        return std::nullopt;
    }
    return provider(symbol, market_type);
}

namespace
{

std::optional<PaperMark> validateMark(const std::optional<PaperMark> &mark,
                                      std::int64_t now_ms,
                                      std::int64_t max_age_ms)
{
    if (!mark.has_value() || mark->price <= 0.0 || mark->timestamp_ms <= 0)
    {
        return std::nullopt;
    }
    // A backwards wall-clock step yields a negative age; clamp to fresh.
    const std::int64_t age = now_ms - mark->timestamp_ms;
    if (age > max_age_ms)
    {
        return std::nullopt;
    }
    return mark;
}

} // namespace

std::optional<PaperMark> PaperVenue::freshMark(const Symbol &symbol,
                                               MarketType market_type,
                                               std::int64_t now_ms) const
{
    PaperMarkProvider provider;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        provider = m_markProvider;
    }
    if (!provider)
    {
        return std::nullopt;
    }
    return validateMark(provider(symbol, market_type), now_ms,
                        m_cfg.max_mark_age_ms);
}

std::optional<PaperMark> PaperVenue::freshMarkLocked(
    const Symbol &symbol, MarketType market_type, std::int64_t now_ms) const
{
    if (!m_markProvider)
    {
        return std::nullopt;
    }
    return validateMark(m_markProvider(symbol, market_type), now_ms,
                        m_cfg.max_mark_age_ms);
}

double PaperVenue::quantoFor(const Symbol &symbol) const
{
    const auto it = m_cfg.contract_volume.find(symbol);
    return (it != m_cfg.contract_volume.end() && it->second > 0.0)
        ? it->second
        : 1.0;
}

double PaperVenue::commissionFor(Side side, double lots) const
{
    // Gate TradFi charges the commission on the BUY leg only. Fees follow the
    // operator's ceiling rule (0.0001 USDT quantum, never rounded down).
    const double commission = (Side::Buy == side)
        ? m_cfg.cfd_commission_usdt_per_lot * lots
        : 0.0;
    return core::fill_math::ceilFee(commission);
}

double PaperVenue::feeFor(const PendingOrder &order,
                          double fill_price) const
{
    if (MarketType::Cfd == order.market_type)
    {
        return commissionFor(order.side, order.requested_qty);
    }

    // Futures fee base is the notional. Market orders cross the spread
    // (taker); resting limit-style orders are maker. The engine emits
    // PostOnly on its maker-first path, so those pay the maker rate.
    const bool maker = (OrderType::Limit == order.type
                        || OrderType::PostOnly == order.type
                        || OrderType::MakerFirst == order.type);
    const double rate = maker ? m_cfg.maker_fee_rate : m_cfg.taker_fee_rate;
    return core::fill_math::feeFor(order.requested_qty, fill_price,
                                   order.quanto, order.market_type, rate);
}

void PaperVenue::tick(std::int64_t now_ms)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    // Pass 1: exchange-native protective exits for every position.
    //   1. Stop-loss gaps fill at the observed mark (gap-honest) plus adverse
    //      slippage for the closing side.
    //   2. Take-profit is a resting limit: it fills at its own price with no
    //      slippage.
    //   3. Futures keep the legacy per-position margin stop-out (pnl <=
    //      -locked_margin) so the ETH paper path is unchanged; CFD no longer
    //      stops out per position — pass 2 evaluates it cross-margin.
    for (auto it = m_positions.begin(); it != m_positions.end();)
    {
        PaperPosition &position = *it;
        const auto mark =
            freshMarkLocked(position.symbol, position.market_type, now_ms);
        if (!mark.has_value())
        {
            ++it;
            continue;
        }

        const double mark_price = mark->price;
        const double pnl = core::fill_math::positionPnl(
            position.side, position.entry_price, mark_price, position.lots,
            position.quanto);

        PaperExitReason reason = PaperExitReason::StopLoss;
        double fill_price = 0.0;
        bool exit = false;

        const bool long_side = (Side::Buy == position.side);
        const Side close_side = long_side ? Side::Sell : Side::Buy;
        if (position.sl_price > 0.0
            && ((long_side && mark_price <= position.sl_price)
                || ((!long_side) && mark_price >= position.sl_price)))
        {
            // Gap-honest: the stop fills at the observed mark, not at the
            // stop level (a weekend gap must not be forgiven).
            exit = true;
            fill_price = applySlippage(mark_price, close_side);
            reason = PaperExitReason::StopLoss;
        }
        else if (position.tp_price > 0.0
                 && ((long_side && mark_price >= position.tp_price)
                     || ((!long_side) && mark_price <= position.tp_price)))
        {
            // Take-profit is a resting limit: it fills at its own price.
            exit = true;
            fill_price = position.tp_price;
            reason = PaperExitReason::TakeProfit;
        }
        else if (MarketType::Futures == position.market_type
                 && m_cfg.stop_out_enabled && position.locked_margin > 0.0
                 && pnl <= -position.locked_margin)
        {
            // Futures leg: legacy single-position margin stop-out. CFD is
            // cross-margin and handled by checkCfdStopOutLocked() below.
            exit = true;
            fill_price = applySlippage(mark_price, close_side);
            reason = PaperExitReason::StopOut;
        }

        if (!exit)
        {
            ++it;
            continue;
        }

        closePositionLocked(position, position.lots, fill_price,
                            std::chrono::system_clock::now(),
                            /*emit_exit=*/true, reason);
        it = m_positions.erase(it);
    }

    // Pass 2: CFD cross-margin stop-out (after SL/TP, matching the venue
    // branch order: stop-loss, take-profit, then cross-margin liquidation).
    checkCfdStopOutLocked(now_ms);
}

double PaperVenue::applySlippage(double price, Side side) const
{
    if (m_cfg.slippage_bps <= 0.0 || price <= 0.0)
    {
        return price;
    }
    const double factor = m_cfg.slippage_bps / 10'000.0;
    return (Side::Buy == side) ? price * (1.0 + factor)
                               : price * (1.0 - factor);
}

void PaperVenue::checkCfdStopOutLocked(std::int64_t now_ms)
{
    // CFD cross-margin rule (2026-12-23):
    //   1. Collect every CFD position and require a fresh mark for each. A
    //      stale mark skips the whole check this tick rather than liquidating
    //      on an old quote.
    //   2. Sum locked margin and unrealized PnL across the CFD wallet.
    //   3. Equity = cash + locked + unrealized (same definition as
    //      PaperAccount, evaluated under m_mutex without re-locking).
    //   4. Liquidate ALL CFD positions only when
    //      equity <= cfd_stop_out_level * total_margin.
    //   5. Each close uses its own fresh mark plus adverse slippage for the
    //      closing side and emits a StopOut event.
    if (!m_cfg.stop_out_enabled || m_cfg.cfd_stop_out_level <= 0.0)
    {
        return;
    }

    struct MarkedCfd
    {
        std::string exchange_position_id;
        double mark_price{ 0.0 };
    };
    std::vector<MarkedCfd> marked;
    double total_margin = 0.0;
    double total_unrealized = 0.0;

    for (const PaperPosition &position : m_positions)
    {
        if (MarketType::Cfd != position.market_type)
        {
            continue;
        }
        const auto mark =
            freshMarkLocked(position.symbol, position.market_type, now_ms);
        if (!mark.has_value())
        {
            return; // stale CFD quote: never stop out on an old mark
        }
        total_margin += position.locked_margin;
        total_unrealized += core::fill_math::positionPnl(
            position.side, position.entry_price, mark->price, position.lots,
            position.quanto);
        marked.push_back(
            MarkedCfd{ position.exchange_position_id, mark->price });
    }

    if (total_margin <= 0.0 || marked.empty())
    {
        return;
    }

    const PaperAccountSnapshot snapshot =
        m_account.snapshot(0.0, 0.0, total_unrealized);
    const double cfd_equity = snapshot.cfd.cash_usdt
        + snapshot.cfd.locked_margin_usdt
        + snapshot.cfd.unrealized_pnl_usdt;
    if (cfd_equity > m_cfg.cfd_stop_out_level * total_margin)
    {
        return;
    }

    PULSE_LOG_WARN(kLogModule,
                   "paper CFD cross-margin stop-out: equity={:.2f} <= "
                   "{:.2f} x margin={:.2f}; closing {} position(s)",
                   cfd_equity, m_cfg.cfd_stop_out_level, total_margin,
                   marked.size());

    for (auto it = m_positions.begin(); it != m_positions.end();)
    {
        if (MarketType::Cfd != it->market_type)
        {
            ++it;
            continue;
        }
        const auto found = std::find_if(
            marked.begin(), marked.end(),
            [&](const MarkedCfd &entry)
            { return entry.exchange_position_id == it->exchange_position_id; });
        if (found == marked.end())
        {
            ++it;
            continue;
        }
        const Side close_side =
            (Side::Buy == it->side) ? Side::Sell : Side::Buy;
        const double fill_price = applySlippage(found->mark_price, close_side);
        closePositionLocked(*it, it->lots, fill_price,
                            std::chrono::system_clock::now(),
                            /*emit_exit=*/true, PaperExitReason::StopOut);
        it = m_positions.erase(it);
    }
}

double PaperVenue::freeMargin(PaperLeg leg) const
{
    const PaperAccountSnapshot snapshot = m_account.snapshot();
    switch (leg)
    {
    case PaperLeg::Futures:
        return snapshot.futures.cash_usdt;
    case PaperLeg::Cfd:
        return snapshot.cfd.cash_usdt;
    default:
        return snapshot.spot.cash_usdt;
    }
}

double PaperVenue::unrealizedPnl(PaperLeg leg) const
{
    // pull-based provider reads; no callbacks, so holding the venue lock is
    // safe (and keeps the position list stable).
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::int64_t now_ms = nowMs();
    double total = 0.0;
    for (const PaperPosition &position : m_positions)
    {
        if (legFor(position.market_type) != leg)
        {
            continue;
        }
        auto mark =
            freshMarkLocked(position.symbol, position.market_type, now_ms);
        const double price = mark.has_value() ? mark->price : position.entry_price;
        total += core::fill_math::positionPnl(
            position.side, position.entry_price, price, position.lots,
            position.quanto);
    }
    return total;
}

double PaperVenue::unrealizedPnlTotal() const
{
    return unrealizedPnl(PaperLeg::Spot) + unrealizedPnl(PaperLeg::Futures)
        + unrealizedPnl(PaperLeg::Cfd);
}

PaperAccountSnapshot PaperVenue::accountSnapshot() const
{
    return m_account.snapshot(unrealizedPnl(PaperLeg::Spot),
                              unrealizedPnl(PaperLeg::Futures),
                              unrealizedPnl(PaperLeg::Cfd));
}

std::vector<PaperPositionRow>
PaperVenue::openPositions(MarketType market_type) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::int64_t now_ms = nowMs();
    std::vector<PaperPositionRow> out;
    for (const PaperPosition &position : m_positions)
    {
        if (position.market_type != market_type)
        {
            continue;
        }
        PaperPositionRow row;
        row.symbol = position.symbol;
        row.exchange_position_id = position.exchange_position_id;
        row.side = position.side;
        row.lots = position.lots;
        row.entry_price = position.entry_price;
        const auto mark = freshMarkLocked(position.symbol, market_type, now_ms);
        row.mark_price = mark.has_value() ? mark->price : position.entry_price;
        row.leverage = position.leverage;
        row.locked_margin = position.locked_margin;
        row.quanto = position.quanto;
        row.sl_price = position.sl_price;
        row.tp_price = position.tp_price;
        row.open_time = position.open_time;
        row.client_order_id = position.client_order_id;
        row.attribution = position.attribution;
        out.push_back(std::move(row));
    }
    return out;
}

std::optional<PaperStopState>
PaperVenue::cfdStopState(const std::string &exchange_position_id) const
{
    return stopState(exchange_position_id);
}

std::optional<PaperStopState>
PaperVenue::stopState(const std::string &exchange_position_id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const PaperPosition &position : m_positions)
    {
        if (position.exchange_position_id == exchange_position_id)
        {
            PaperStopState state;
            state.sl_price = position.sl_price;
            state.tp_price = position.tp_price;
            return state;
        }
    }
    return std::nullopt;
}

Result<PaperCfdClose>
PaperVenue::closeCfdPosition(const std::string &exchange_position_id,
                             double lots, double requested_qty_total)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_positions.begin(); it != m_positions.end(); ++it)
    {
        if (it->exchange_position_id != exchange_position_id)
        {
            continue;
        }
        // This surface is the CFD close endpoint; futures closes go through
        // reduce-only orders instead.
        if (MarketType::Cfd != it->market_type)
        {
            continue;
        }
        PaperPosition &position = *it;
        const double close_lots =
            std::min(lots > 0.0 ? lots : position.lots, position.lots);
        const auto mark =
            freshMarkLocked(position.symbol, position.market_type, nowMs());
        if (!mark.has_value())
        {
            return PulseError{ ErrorCode::InvalidOrder,
                               "paper venue: no fresh mark to close "
                                   + position.symbol };
        }

        const double margin_before = position.locked_margin;
        const double fee_before = m_account.snapshot().cfd.fees_paid_usdt;
        // Engine-initiated close crosses the spread: closing a long is a SELL
        // (lower fill), closing a short is a BUY (higher fill).
        const Side close_side =
            (Side::Buy == position.side) ? Side::Sell : Side::Buy;
        const double fill_price = applySlippage(mark->price, close_side);
        const double realized = closePositionLocked(
            position, close_lots, fill_price,
            std::chrono::system_clock::now(), /*emit_exit=*/false,
            PaperExitReason::StopLoss);

        PaperCfdClose result;
        result.exit_price = fill_price;
        result.realized_pnl = realized;
        result.margin_released = margin_before - position.locked_margin;
        result.fee =
            m_account.snapshot().cfd.fees_paid_usdt - fee_before;

        if (position.lots <= 1e-9)
        {
            m_positions.erase(it);
        }

        PULSE_LOG_INFO(kLogModule,
                       "paper close {} lots={:.2f} @ {:.2f} pnl={:.2f} "
                       "margin_released={:.2f} fee={:.2f}",
                       exchange_position_id, close_lots, result.exit_price,
                       result.realized_pnl, result.margin_released,
                       result.fee);
        return result;
    }

    return PulseError{ ErrorCode::InvalidOrder,
                       "paper venue: position not found: "
                           + exchange_position_id };
}

Result<nlohmann::json>
PaperVenue::modifyCfdStops(const std::string &exchange_position_id,
                           double sl_price, double tp_price)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (PaperPosition &position : m_positions)
    {
        if (position.exchange_position_id != exchange_position_id)
        {
            continue;
        }
        position.sl_price = sl_price;
        position.tp_price = tp_price;
        return nlohmann::json{ { "result", "ok" },
                               { "position_id", exchange_position_id },
                               { "price_sl", sl_price },
                               { "price_tp", tp_price } };
    }
    return PulseError{ ErrorCode::InvalidOrder,
                       "paper venue: position not found: "
                           + exchange_position_id };
}

std::vector<PaperExitEvent> PaperVenue::drainExitEvents()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<PaperExitEvent> out;
    out.swap(m_exits);
    return out;
}

std::size_t PaperVenue::openPositionCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_positions.size();
}

PaperAccount &PaperVenue::account() noexcept
{
    return m_account;
}

nlohmann::json PaperVenue::toJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json positions = nlohmann::json::array();
    for (const PaperPosition &position : m_positions)
    {
        positions.push_back(nlohmann::json{
            { "exchange_position_id", position.exchange_position_id },
            { "symbol", position.symbol },
            { "side", (Side::Buy == position.side) ? "buy" : "sell" },
            { "lots", position.lots },
            { "entry_price", position.entry_price },
            { "leverage", position.leverage },
            { "quanto", position.quanto },
            { "locked_margin", position.locked_margin },
            { "sl_price", position.sl_price },
            { "tp_price", position.tp_price },
            { "market_type", toString(position.market_type) },
            { "open_time_ms",
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  position.open_time.time_since_epoch())
                  .count() },
            { "client_order_id", position.client_order_id },
            { "attribution", position.attribution },
        });
    }
    return nlohmann::json{ { "seq", m_seq }, { "positions", positions } };
}

bool PaperVenue::restore(const nlohmann::json &j)
{
    if (!j.is_object() || !j.contains("positions")
        || !j["positions"].is_array())
    {
        return false;
    }

    std::vector<PaperPosition> restored;
    for (const auto &row : j["positions"])
    {
        if (!row.is_object())
        {
            return false;
        }
        PaperPosition position;
        position.exchange_position_id =
            row.value("exchange_position_id", std::string{});
        position.symbol = row.value("symbol", std::string{});
        position.side = ("buy" == row.value("side", std::string{}))
            ? Side::Buy
            : Side::Sell;
        position.lots = row.value("lots", 0.0);
        position.entry_price = row.value("entry_price", 0.0);
        position.leverage = row.value("leverage", 1.0);
        position.quanto = row.value("quanto", 1.0);
        position.locked_margin = row.value("locked_margin", 0.0);
        position.sl_price = row.value("sl_price", 0.0);
        position.tp_price = row.value("tp_price", 0.0);
        // State files written before futures support carry no market_type;
        // they are CFD positions by construction, so default to Cfd.
        position.market_type =
            ("futures" == row.value("market_type", std::string{ "cfd" }))
                ? MarketType::Futures
                : MarketType::Cfd;
        position.open_time = Timestamp{ std::chrono::milliseconds{
            row.value("open_time_ms", std::int64_t{ 0 }) } };
        position.client_order_id =
            row.value("client_order_id", std::string{});
        position.attribution = row.value("attribution", std::string{});

        if (position.exchange_position_id.empty() || position.symbol.empty()
            || position.lots <= 0.0 || position.entry_price <= 0.0)
        {
            return false;
        }
        restored.push_back(std::move(position));
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_positions = std::move(restored);
    m_seq = j.value("seq", m_seq);
    return true;
}

// ---------------------------------------------------------------------------
// Fill helpers (all callers hold m_mutex)
// ---------------------------------------------------------------------------

Result<OrderStatus> PaperVenue::fillMarketOrder(PendingOrder &order,
                                                std::int64_t now_ms)
{
    const auto mark = freshMarkLocked(order.symbol, order.market_type, now_ms);
    if (!mark.has_value())
    {
        return OrderStatus::Pending; // stale: caller retries next poll
    }

    double fill_price = (OrderType::Market == order.type)
        ? mark->price
        : order.limit_price;
    if (fill_price <= 0.0)
    {
        return PulseError{ ErrorCode::InvalidOrder,
                           "paper venue: non-positive fill price" };
    }

    // Directional slippage, in basis points. Limit/post-only fills keep
    // their resting price; only marketable orders cross the spread.
    if (OrderType::Market == order.type)
    {
        fill_price = applySlippage(fill_price, order.side);
    }

    // A reduce-only order is a close, not a new position. It is the futures
    // close path (the engine sends it through OrderFlowExecutor); CFD closes
    // keep using closeCfdPosition().
    if (order.reduce_only)
    {
        return fillReduceOnlyOrder(order, fill_price,
                                   std::chrono::system_clock::now());
    }

    const Timestamp now = std::chrono::system_clock::now();

    // Futures one-way netting. Gate's USDT-M account nets, and the engine's
    // completion handler nets the same way: an opposite fill first closes
    // existing positions, then opens only the remainder. A hedge-style venue
    // would leave the engine book flat while the venue held two positions
    // (2026-12-12 smoke finding).
    double close_fees = 0.0;
    std::string closed_position_id;
    double open_qty = order.requested_qty;

    if (MarketType::Futures == order.market_type)
    {
        open_qty = closeOppositePositionsLocked(
            order, order.requested_qty, fill_price, now, close_fees,
            closed_position_id);
    }

    const PaperLeg leg = legFor(order.market_type);

    // The fill only reduced existing exposure: there is nothing to open.
    if (open_qty <= 1e-9)
    {
        order.filled_qty = order.requested_qty;
        order.avg_fill_price = fill_price;
        order.fees = close_fees;
        order.exchange_position_id = closed_position_id;
        order.last_update_time = now;
        order.status = OrderStatus::Filled;
        order.terminal = true;
        return OrderStatus::Filled;
    }

    const double notional = open_qty * order.quanto * fill_price;
    const double margin =
        core::fill_math::requiredMargin(notional, order.leverage);

    // The open leg pays its own fee; the closed leg already paid its close
    // fee inside closePositionLocked().
    PendingOrder open_leg = order;
    open_leg.requested_qty = open_qty;
    const double open_fee = feeFor(open_leg, fill_price);

    if (!m_account.canAfford(leg, margin + open_fee))
    {
        // The close already happened; report the reduction as a Filled order
        // so the engine book stays in sync, and skip the unaffordable open.
        order.filled_qty = order.requested_qty - open_qty;
        order.avg_fill_price = fill_price;
        order.fees = close_fees;
        order.exchange_position_id = closed_position_id;
        order.last_update_time = now;
        order.status = OrderStatus::Filled;
        order.terminal = true;
        return OrderStatus::Filled;
    }

    if (!m_account.lockMargin(leg, margin))
    {
        order.filled_qty = order.requested_qty - open_qty;
        order.avg_fill_price = fill_price;
        order.fees = close_fees;
        order.exchange_position_id = closed_position_id;
        order.last_update_time = now;
        order.status = OrderStatus::Filled;
        order.terminal = true;
        return OrderStatus::Filled;
    }

    m_account.chargeFee(leg, open_fee);

    // openPositionFromOrder() sizes the venue position from filled_qty, so
    // stage the OPENED remainder there; the report still describes the whole
    // fill (close + open) after the call.
    order.filled_qty = open_qty;
    order.avg_fill_price = fill_price;
    order.fees = close_fees + open_fee;
    order.last_update_time = now;
    openPositionFromOrder(order, fill_price);
    order.filled_qty = order.requested_qty;
    order.status = OrderStatus::Filled;
    order.terminal = true;
    return OrderStatus::Filled;
}

double PaperVenue::closeOppositePositionsLocked(const PendingOrder &order,
                                                double quantity,
                                                double fill_price,
                                                Timestamp now,
                                                double &fees_out,
                                                std::string &first_position_id)
{
    double remaining = quantity;
    const PaperLeg leg = legFor(order.market_type);

    const auto feesNow = [this, leg]()
    {
        const auto snapshot = m_account.snapshot();
        return (PaperLeg::Futures == leg) ? snapshot.futures.fees_paid_usdt
                                          : snapshot.cfd.fees_paid_usdt;
    };
    const double fee_before = feesNow();

    for (auto it = m_positions.begin();
         it != m_positions.end() && remaining > 1e-9;)
    {
        PaperPosition &position = *it;

        if (position.symbol != order.symbol
            || position.market_type != order.market_type
            || position.side == order.side)
        {
            ++it;
            continue;
        }

        const double close_qty = std::min(remaining, position.lots);

        if (first_position_id.empty())
        {
            first_position_id = position.exchange_position_id;
        }

        closePositionLocked(position, close_qty, fill_price, now,
                            /*emit_exit=*/false, PaperExitReason::StopLoss);
        remaining -= close_qty;

        if (position.lots <= 1e-9)
        {
            it = m_positions.erase(it);
        }
        else
        {
            ++it;
        }
    }

    fees_out += feesNow() - fee_before;
    return remaining;
}

OrderStatus PaperVenue::fillReduceOnlyOrder(PendingOrder &order,
                                            double fill_price,
                                            Timestamp now)
{
    // A reduce-only order can never open exposure: its quantity is capped by
    // the venue's actual opposite-side book.
    double fees_total = 0.0;
    std::string first_position_id;
    const double remaining = closeOppositePositionsLocked(
        order, order.requested_qty, fill_price, now, fees_total,
        first_position_id);
    const double closed_total = order.requested_qty - remaining;

    // No matching position: the exchange would reject the order. Report a
    // terminal Cancelled so the engine releases the reservation.
    if (closed_total <= 1e-9)
    {
        cancelOrderLocked(order, now);
        return OrderStatus::Cancelled;
    }

    // A partial close (venue book smaller than the request) still reports
    // Filled for the closed quantity; the engine only sends exact
    // position-size closes, so this is defensive.
    order.filled_qty = closed_total;
    order.avg_fill_price = fill_price;
    order.fees = fees_total;
    order.last_update_time = now;
    order.exchange_position_id = first_position_id;
    order.status = OrderStatus::Filled;
    order.terminal = true;
    return OrderStatus::Filled;
}

void PaperVenue::openPositionFromOrder(PendingOrder &order, double fill_price)
{
    ++m_seq;
    PaperPosition position;
    position.exchange_position_id = "pp-" + std::to_string(m_seq);
    position.symbol = order.symbol;
    position.side = order.side;
    position.lots = order.filled_qty;
    position.entry_price = fill_price;
    position.leverage = order.leverage;
    position.quanto = order.quanto;
    position.market_type = order.market_type;
    position.locked_margin =
        core::fill_math::requiredMargin(order.filled_qty * order.quanto
                                            * fill_price,
                                        order.leverage);
    position.sl_price = order.sl_price;
    position.tp_price = order.tp_price;

    // Futures floor. The paper venue cannot place exchange trigger orders,
    // so the configured catastrophe stop becomes the position's stop when the
    // entry order carries none. It is modelled by tick() exactly like a CFD
    // stop: gap-honest fill at the observed mark.
    if (MarketType::Futures == position.market_type
        && position.sl_price <= 0.0
        && m_cfg.futures_catastrophe_stop_pct > 0.0)
    {
        const double pct = m_cfg.futures_catastrophe_stop_pct;
        position.sl_price = (Side::Buy == position.side)
                                ? fill_price * (1.0 - pct)
                                : fill_price * (1.0 + pct);
    }

    position.open_time = std::chrono::system_clock::now();
    position.client_order_id = order.client_order_id;
    position.attribution = order.attribution;
    order.exchange_position_id = position.exchange_position_id;
    m_positions.push_back(std::move(position));
}

void PaperVenue::cancelOrderLocked(PendingOrder &order, Timestamp now)
{
    order.status = OrderStatus::Cancelled;
    order.terminal = true;
    order.last_update_time = now;
}

ExecutionReport PaperVenue::buildFillReport(PendingOrder &order,
                                            double fill_price,
                                            Timestamp now) const
{
    ExecutionReport report;
    report.order_id = order.order_id;
    report.client_order_id = order.client_order_id;
    report.symbol = order.symbol;
    report.side = order.side;
    report.type = order.type;
    report.requested_qty = order.requested_qty;
    report.filled_qty = order.filled_qty;
    report.avg_fill_price = fill_price;
    report.submit_mid_price = order.submit_mid_price;
    report.slippage_bps =
        (order.submit_mid_price > 0.0 && fill_price > 0.0)
        ? ExecutionReport::calculateSlippageBps(fill_price,
                                                order.submit_mid_price,
                                                order.side)
        : 0.0;
    report.fees = order.fees;
    report.submit_time = order.submit_time;
    report.fill_time = now;
    report.final_status = order.status;
    report.exchange_position_id = order.exchange_position_id;
    return report;
}

double PaperVenue::closePositionLocked(PaperPosition &position, double lots,
                                       double fill_price, Timestamp now,
                                       bool emit_exit, PaperExitReason reason)
{
    const double realized = core::fill_math::positionPnl(
        position.side, position.entry_price, fill_price, lots, position.quanto);

    const double margin_part = (position.lots > 0.0)
        ? position.locked_margin * (lots / position.lots)
        : 0.0;
    const PaperLeg leg = legFor(position.market_type);

    // Fees follow the position's market:
    //   1. CFD     — flat commission on the buy leg (existing model).
    //   2. Futures — taker rate on the close notional. Venue-initiated
    //                exits and engine closes both cross the spread here;
    //                treating them as taker is the conservative choice.
    double fee = 0.0;

    if (MarketType::Cfd == position.market_type)
    {
        // Closing a short is a BUY leg and pays the CFD commission.
        fee = commissionFor(Side::Sell == position.side ? Side::Buy
                                                        : Side::Sell,
                            lots);
    }
    else
    {
        fee = core::fill_math::feeFor(lots, fill_price, position.quanto,
                                      MarketType::Futures,
                                      m_cfg.taker_fee_rate);
    }

    m_account.releaseMargin(leg, margin_part, realized);
    m_account.chargeFee(leg, fee);

    position.lots -= lots;
    position.locked_margin -= margin_part;
    if (position.lots < 1e-9)
    {
        position.lots = 0.0;
        position.locked_margin = 0.0;
    }

    if (emit_exit)
    {
        PaperExitEvent event;
        event.exchange_position_id = position.exchange_position_id;
        event.symbol = position.symbol;
        event.position_side = position.side;
        event.closed_qty = lots;
        event.fill_price = fill_price;
        event.fee = fee;
        event.fill_time = now;
        event.reason = reason;
        // Economics must be copied here: tick() erases the position right after
        // this call returns, so a downstream reader has nothing left to ask.
        event.realized_pnl = realized;
        event.entry_price = position.entry_price;
        event.client_order_id = position.client_order_id;
        event.market_type = position.market_type;
        event.leverage = position.leverage;
        event.quanto = position.quanto;
        m_exits.push_back(std::move(event));
    }

    return realized;
}

} // namespace pulse::execution
