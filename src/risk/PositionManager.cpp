// positionManager.cpp — Thread-safe position tracking (Layer 7 Risk Management)

#include "risk/PositionManager.hpp"

#include "logging/Logger.hpp"

#include <algorithm>
#include <cmath>

namespace pulse::risk
{

using namespace pulse::logging;

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

PositionManager::PositionManager(const RiskConfig &config)
    : m_config{ config }
{
}

// ---------------------------------------------------------------------------
// Position lifecycle
// ---------------------------------------------------------------------------

Result<std::string> PositionManager::openPosition(
    const Symbol &symbol, Side side, Quantity qty, Price entry_price,
    const std::string &strategy_id)
{
    // Delegate to the full overload with spot defaults.
    return openPosition(symbol, side, qty, entry_price, strategy_id,
                         MarketType::Spot, 1.0, MarginMode::Cross, 1.0, 0.0);
}

void PositionManager::syncPositionFromExchange(
    const Symbol &symbol, Side side, Quantity qty, Price entry_price,
    Price mark_price, MarketType market_type, double leverage,
    MarginMode margin_mode, double quanto_multiplier, double maintenance_rate,
    Price liquidation_price, Timestamp open_time, double sl_price,
    double tp_price, const std::string &exchange_position_id,
    const std::string &attribution, const std::string &origin_override)
{
    // Startup/hot reconciliation: import positions that already exist on the
    // exchange (previous engine run, manual trading). No limit validation —
    // the exposure is real and must be visible to the risk engine.
    //
    // Dedup first by exchange_position_id: a fill-tracked CFD position
    // (e.g. "XAUUSD_Buy_1" opened via open_order) and its exchange twin
    // share the same exchange id — importing a second "_sync" entry would
    // double-count exposure in the risk engine and confuse displays.
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    std::string pos_id = symbol + "_"
        + (Side::Buy == side ? "Buy" : "Sell") + "_sync";

    if (!exchange_position_id.empty())
    {
        // Inline scan (the write lock is already held here — a helper that
        // takes its own shared lock would self-deadlock).
        bool twins_engine_entry = false;
        for (const auto &[candidate_id, candidate] : m_positions)
        {
            if (candidate.exchange_position_id == exchange_position_id)
            {
                pos_id = candidate_id; // update the fill-tracked entry in place
                twins_engine_entry = true;
                break;
            }
        }

        // Two DISTINCT exchange positions can share symbol+side: the operator
        // simply bought the same CFD twice (2026-11-18: XAUUSD1000 longs at
        // 3846.23 and 3846.84 sixteen seconds apart). The plain "_sync" id is
        // already taken by the first one, so importing the second into it
        // overwrites quantity and entry_price — the engine then tracks HALF the
        // real exposure and carries the other lot's cost basis. That armed a
        // stop at 3857.99 against a 3832.16 market, which fired 0 seconds after
        // registration and sold a lot at a loss the engine had invented.
        // Disambiguate with the exchange id so every lot keeps its own basis.
        if (!twins_engine_entry
            && m_positions.find(pos_id) != m_positions.end()
            && m_positions[pos_id].exchange_position_id != exchange_position_id)
        {
            pos_id += "_" + exchange_position_id;
        }
    }

    // Futures positions carry no exchange id: the exchange entry merges the
    // engine's own fills with any external position on the same
    // (symbol, side, market). Sync the _sync entry with only the EXTERNAL
    // remainder so fill-tracked entries + _sync sum to the exchange
    // quantity. Without this, the merged quantity is counted twice
    // (2026-08-19 UNITREE: exchange 20 vs engine view 30).
    double synced_qty = qty;
    if (exchange_position_id.empty())
    {
        double tracked_qty = 0.0;
        for (const auto &[candidate_id, candidate] : m_positions)
        {
            if (candidate_id != pos_id
                && candidate.symbol == symbol
                && candidate.side == side
                && candidate.market_type == market_type)
            {
                tracked_qty += candidate.quantity;
            }
        }
        synced_qty = std::max(0.0, qty - tracked_qty);
    }

    auto it = m_positions.find(pos_id);
    if (m_positions.end() != it)
    {
        if (synced_qty <= 0.0)
        {
            // Fully explained by engine fills (or fully closed) — keeping a
            // zero _sync entry would double-count the fill-tracked exposure.
            m_positions.erase(it);
            PULSE_LOG_INFO("risk",
                "Position sync: dropped {} ({}, {} {} — fully covered by "
                "engine fills)",
                pos_id, symbol, (Side::Buy == side ? "long" : "short"), qty);
            return;
        }
        // Re-sync: refresh prices/quantity in place; keep the original
        // position_id, strategy_id, origin (may be an engine fill) and
        // open_time.
        // entry_price stays the exchange average — the per-slice split
        // between external and engine-filled lots is unknowable from the
        // merged view (PnL of the external slice is an approximation).
        auto &pos = it->second;
        pos.side = side;
        pos.quantity = synced_qty;
        pos.entry_price = entry_price;
        pos.market_type = market_type;
        pos.leverage = leverage;
        pos.margin_mode = margin_mode;
        pos.quanto_multiplier = quanto_multiplier;
        pos.margin_used = (leverage > 0.0)
            ? synced_qty * entry_price * quanto_multiplier / leverage
            : 0.0;
        pos.liquidation_price = liquidation_price;
        pos.current_price = mark_price;
        pos.notional_value = synced_qty * mark_price * quanto_multiplier;
        pos.unrealized_pnl = calculateUnrealizedPnl(
            side, entry_price, mark_price, synced_qty, leverage,
            quanto_multiplier);
        // The row is in the exchange snapshot right now: it is confirmed and
        // no longer a suspected ghost, so excursion tracking may resume.
        pos.exchange_confirmed = true;
        pos.venue_absent = false;
        pos.mfe_usd = std::max(pos.mfe_usd, pos.unrealized_pnl);
        pos.mae_usd = std::min(pos.mae_usd, pos.unrealized_pnl);
        pos.sl_price = sl_price;
        pos.tp_price = tp_price;
        if (!exchange_position_id.empty())
        {
            pos.exchange_position_id = exchange_position_id;
        }
        // A caller that knows the source strategy (the fill-adoption path)
        // may supply it on a re-sync; never overwrite provenance the entry
        // already carries (a fill-tracked twin keeps its own attribution).
        if (!attribution.empty() && pos.attribution.empty())
        {
            pos.attribution = attribution;
        }
        return;
    }

    if (synced_qty <= 0.0)
    {
        // Nothing external to represent — the engine's fill-tracked
        // positions already account for the whole exchange position.
        return;
    }

    Position pos;
    pos.position_id = pos_id;
    pos.symbol = symbol;
    pos.side = side;
    pos.quantity = synced_qty;
    pos.entry_price = entry_price;
    pos.current_price = mark_price;
    pos.notional_value = synced_qty * mark_price * quanto_multiplier;
    pos.open_time = (Timestamp{} == open_time) ? now() : open_time;
    pos.strategy_id = ""; // Exchange-side position — no owning strategy.
    // Display provenance survives the import when the adopting caller knows
    // it (a refused fill re-adopted by exchange id): the real leg must still
    // be shown against the strategy that opened it.
    pos.attribution = attribution;
    // Restart limitation: an imported position is labelled "manual" because
    // the exchange position payload (Gate CFD in particular) carries no
    // client tag — an external (GT) position opened before an engine restart
    // is indistinguishable from a hand-opened one. It therefore becomes
    // PT-managed again until its owner re-establishes ownership. Persisting
    // or rebuilding origin across restarts is deliberately out of scope; the
    // exchange-native stop attached at entry remains the floor meanwhile.
    //
    // The exception is a registered manual hedge: the caller passes
    // "hedge" so the entry is born with the do-not-touch tag, closing the
    // window in which a supervisor could see it as PT-managed.
    pos.origin = origin_override.empty() ? "manual" : origin_override;
    pos.market_type = market_type;
    pos.leverage = leverage;
    pos.margin_mode = margin_mode;
    pos.quanto_multiplier = quanto_multiplier;
    pos.margin_used = (leverage > 0.0)
        ? synced_qty * entry_price * quanto_multiplier / leverage
        : 0.0;
    pos.liquidation_price = liquidation_price;
    pos.unrealized_pnl = calculateUnrealizedPnl(
        side, entry_price, mark_price, synced_qty, leverage, quanto_multiplier);
    // Imported from the exchange snapshot: confirmed on the venue from birth.
    pos.exchange_confirmed = true;
    pos.mfe_usd = std::max(pos.mfe_usd, pos.unrealized_pnl);
    pos.mae_usd = std::min(pos.mae_usd, pos.unrealized_pnl);
    pos.sl_price = sl_price;
    pos.tp_price = tp_price;
    pos.exchange_position_id = exchange_position_id;

    m_positions[pos_id] = pos;
    PULSE_LOG_INFO("risk",
        "Synced exchange position {}: {} {} {} @ {} (mark {}, liq {})",
        pos_id, symbol, (Side::Buy == side ? "long" : "short"), synced_qty,
        entry_price, mark_price, liquidation_price);
}

Result<std::string> PositionManager::openPosition(
    const Symbol &symbol, Side side, Quantity qty, Price entry_price,
    const std::string &strategy_id,
    MarketType market_type, double leverage, MarginMode margin_mode,
    double quanto_multiplier, double maintenance_rate,
    double sl_price, double tp_price, const std::string &attribution)
{
    // Open a new position after validating all portfolio limits:
    // 1. Acquire exclusive (write) lock
    // 2. Compute proposed notional: qty * entry_price * quanto_multiplier
    //    (for spot, quanto_multiplier=1.0 so this is just qty * entry_price)
    // 3. Check same-market notional + proposed <= per-market cap
    // 4. Check open position count < maxOpenPositions
    // 5. Check per-symbol notional + proposed <= maxSymbolNotional
    // 6. Generate unique position_id
    // 7. Create Position, insert into map, return position_id

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    const double proposed_notional = qty * entry_price * quanto_multiplier;
    const double notional_limit = notionalLimitFor(market_type);

    // 3. Check same-market total notional limit (per-market cap, so a
    //    futures position does not consume the CFD budget).
    double total_notional = 0.0;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.market_type == market_type
            && countsTowardStrategyLimits(pos))
        {
            total_notional += pos.notional_value;
        }
    }

    if (total_notional + proposed_notional > notional_limit)
    {
        PULSE_LOG_WARN("risk",
            "Position rejected: total notional {:.2f} + proposed {:.2f} exceeds limit {:.2f}",
            total_notional, proposed_notional, notional_limit);
        return PulseError{ ErrorCode::PositionLimitHit,
            "Total notional limit exceeded" };
    }

    // 4. Check open position count limit. Registered manual hedges do not
    //    consume a strategy position slot.
    int strategy_count = 0;
    for (const auto &[id, pos] : m_positions)
    {
        if (countsTowardStrategyLimits(pos))
        {
            ++strategy_count;
        }
    }
    if (strategy_count >= m_config.maxOpenPositions)
    {
        PULSE_LOG_WARN("risk",
            "Position rejected: {} strategy positions >= limit {}",
            strategy_count, m_config.maxOpenPositions);
        return PulseError{ ErrorCode::PositionLimitHit,
            "Maximum open positions reached" };
    }

    // 5. Check per-symbol notional limit.
    double sym_notional = 0.0;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.symbol == symbol && countsTowardStrategyLimits(pos))
        {
            sym_notional += pos.notional_value;
        }
    }

    if (sym_notional + proposed_notional > m_config.maxSymbolNotional)
    {
        PULSE_LOG_WARN("risk",
            "Position rejected: symbol {} notional {:.2f} + proposed {:.2f} exceeds limit {:.2f}",
            symbol, sym_notional, proposed_notional, m_config.maxSymbolNotional);
        return PulseError{ ErrorCode::SymbolLimitHit,
            "Per-symbol notional limit exceeded" };
    }

    // 6. Generate unique position ID.
    std::string pos_id = generatePositionId(symbol, side);

    // 7. Create Position and insert.
    Position pos;
    pos.position_id = pos_id;
    pos.symbol = symbol;
    pos.side = side;
    pos.quantity = qty;
    pos.entry_price = entry_price;
    pos.current_price = entry_price; // Initially mark at entry.
    pos.unrealized_pnl = 0.0;
    pos.notional_value = proposed_notional;
    pos.open_time = now();
    pos.strategy_id = strategy_id;
    // Display provenance when the client order tag is not the strategy name
    // (account mirror). Empty for every historical path.
    pos.attribution = attribution;
    // Exchange-native protective stops attached to the entry order (CFD):
    // carry them onto the tracked position so get_positions reflects the
    // protection immediately after the fill.
    pos.sl_price = sl_price;
    pos.tp_price = tp_price;

    // Futures-specific fields.
    pos.market_type = market_type;
    pos.leverage = leverage;
    pos.margin_mode = margin_mode;
    pos.quanto_multiplier = quanto_multiplier;

    // Margin calculation (futures only; spot = 0).
    if (MarketType::Futures == market_type && leverage > 0.0)
    {
        pos.margin_used = qty * entry_price * quanto_multiplier / leverage;
    }
    else
    {
        pos.margin_used = 0.0;
    }

    // Estimated liquidation price (futures only).
    if (MarketType::Futures == market_type && leverage > 1.0)
    {
        if (Side::Buy == side)
        {
            // Long: liq = entry * (1 - 1/leverage + maintenance_rate)
            pos.liquidation_price = entry_price * (1.0 - 1.0 / leverage + maintenance_rate);
        }
        else
        {
            // Short: liq = entry * (1 + 1/leverage - maintenance_rate)
            pos.liquidation_price = entry_price * (1.0 + 1.0 / leverage - maintenance_rate);
        }
    }
    else
    {
        pos.liquidation_price = 0.0;
    }

    m_positions[pos_id] = pos;

    // Auto-consume a matching pending reservation (same symbol).
    // In the normal flow, reserveNotional() creates a reservation, then
    // openPosition() is called on fill. We consume the first matching
    // reservation to keep the pending count accurate.
    for (auto it = m_pendingReservations.begin(); it != m_pendingReservations.end(); ++it)
    {
        if (it->second.symbol == symbol)
        {
            m_pendingReservations.erase(it);
            break;
        }
    }

    PULSE_LOG_INFO("risk",
        "Opened {} position {} : {} {} {} @ {:.2f} (lev={:.1f}x, strategy: {})",
        (MarketType::Futures == market_type) ? "futures"
            : (MarketType::Cfd == market_type) ? "cfd" : "spot",
        pos_id, symbol, (Side::Buy == side ? "BUY" : "SELL"),
        qty, entry_price, leverage, strategy_id);

    return pos_id;
}

void PositionManager::setExchangePositionId(
    const std::string &position_id, const std::string &exchange_position_id)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    auto it = m_positions.find(position_id);
    if (m_positions.end() != it)
    {
        it->second.exchange_position_id = exchange_position_id;
    }
}

void PositionManager::setOpeningTicket(const std::string &position_id,
                                       const std::string &opening_ticket)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    auto it = m_positions.find(position_id);
    if (m_positions.end() != it)
    {
        it->second.opening_ticket = opening_ticket;
    }
}

void PositionManager::setOrigin(const std::string &position_id,
                                const std::string &origin)
{
    // Label a tracked position with its provenance so the exit-owning layers
    // can honour caller ownership ("external"). No-op when the id is gone:
    // the fill's position may already have been closed or pruned.
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() == it)
    {
        return;
    }
    it->second.origin = origin;
}

std::optional<double> PositionManager::closePosition(
    const std::string &position_id, Quantity close_qty, Price exit_price,
    double *out_mfe_usd, double *out_mae_usd)
{
    // Close a position fully or partially:
    // 1. Acquire exclusive lock
    // 2. Find position by ID; return nullopt if not found
    // 3. Compute realized PnL for the closed portion
    // 4. If close_qty >= position.quantity: erase (full close)
    // 5. Else: reduce quantity, recalculate notional and unrealized PnL (partial close)
    // 6. Log and return realized PnL

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() == it)
    {
        PULSE_LOG_WARN("risk", "closePosition: position {} not found", position_id);
        return std::nullopt;
    }

    auto &pos = it->second;

    // Actual closed quantity (capped at position size for full close).
    const double closed_qty = std::min(close_qty, pos.quantity);

    // Realized PnL for the closed portion. Leverage-free (same reasoning as
    // calculateUnrealizedPnl): leverage scales margin, never PnL.
    //   long:  (exit - entry) * qty * quanto
    //   short: (entry - exit) * qty * quanto
    const double direction = (Side::Buy == pos.side) ? 1.0 : -1.0;
    const double realized_pnl =
        direction * (exit_price - pos.entry_price) * closed_qty
        * pos.quanto_multiplier;

    // The exit price is the final observed mark: fold it into the running
    // excursions before the position is reduced/removed, then publish the
    // values to the caller that writes the close trade row.
    pos.mfe_usd = std::max(pos.mfe_usd, realized_pnl);
    pos.mae_usd = std::min(pos.mae_usd, realized_pnl);
    if (nullptr != out_mfe_usd)
    {
        *out_mfe_usd = pos.mfe_usd;
    }
    if (nullptr != out_mae_usd)
    {
        *out_mae_usd = pos.mae_usd;
    }

    if (close_qty >= pos.quantity)
    {
        // Full close — remove the position.
        PULSE_LOG_INFO("risk",
            "Closed position {} : {} {} @ {:.2f} (was {} @ {:.2f}), realized PnL={:.4f}",
            position_id, pos.symbol,
            (Side::Buy == pos.side ? "BUY" : "SELL"),
            exit_price, pos.quantity, pos.entry_price, realized_pnl);

        m_positions.erase(it);
    }
    else
    {
        // Partial close — reduce quantity and recalculate.
        pos.quantity -= close_qty;
        pos.current_price = exit_price;
        pos.notional_value = std::abs(pos.quantity * pos.current_price * pos.quanto_multiplier);
        pos.unrealized_pnl = calculateUnrealizedPnl(
            pos.side, pos.entry_price, pos.current_price, pos.quantity,
            pos.leverage, pos.quanto_multiplier);
        pos.mfe_usd = std::max(pos.mfe_usd, pos.unrealized_pnl);
        pos.mae_usd = std::min(pos.mae_usd, pos.unrealized_pnl);

        // Recalculate margin for remaining quantity.
        if (MarketType::Futures == pos.market_type && pos.leverage > 0.0)
        {
            pos.margin_used = pos.quantity * pos.entry_price * pos.quanto_multiplier / pos.leverage;
        }

        PULSE_LOG_INFO("risk",
            "Partial close position {} : closed {} @ {:.2f}, remaining {} "
            "(unrealized PnL: {:.4f}, realized PnL: {:.4f})",
            position_id, close_qty, exit_price, pos.quantity,
            pos.unrealized_pnl, realized_pnl);
    }

    return realized_pnl;
}

void PositionManager::markVenueAbsent(const std::string &position_id)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() != it)
    {
        it->second.venue_absent = true;
    }
}

void PositionManager::updatePrice(const std::string &position_id, Price current_price)
{
    // Update mark price for a position:
    // 1. Acquire exclusive lock (modifying position state)
    // 2. Find position; return silently if not found
    // 3. Update current_price, recalculate unrealized_pnl and notional_value
    // 4. Fold the new unrealized PnL into MFE/MAE — unless the position is
    //    currently absent from the exchange snapshot (venue_absent): those
    //    marks may be post-close noise while a ghost waits out the prune
    //    grace window, and must not inflate the recorded excursions.

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() == it)
    {
        return;
    }

    auto &pos = it->second;
    pos.current_price = current_price;
    pos.unrealized_pnl = calculateUnrealizedPnl(
        pos.side, pos.entry_price, current_price, pos.quantity,
        pos.leverage, pos.quanto_multiplier);
    if (!pos.venue_absent)
    {
        pos.mfe_usd = std::max(pos.mfe_usd, pos.unrealized_pnl);
        pos.mae_usd = std::min(pos.mae_usd, pos.unrealized_pnl);
    }
    pos.notional_value = std::abs(pos.quantity * current_price * pos.quanto_multiplier);
}

bool PositionManager::removePosition(const std::string &position_id)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    return m_positions.erase(position_id) > 0;
}

void PositionManager::updateExchangeStops(const std::string &position_id,
                                          double sl_price, double tp_price)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() == it)
    {
        return;
    }
    it->second.sl_price = sl_price;
    it->second.tp_price = tp_price;
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

std::optional<Position> PositionManager::getPosition(const std::string &position_id) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    auto it = m_positions.find(position_id);
    if (m_positions.end() == it)
    {
        return std::nullopt;
    }

    return it->second;
}

std::vector<Position> PositionManager::getAllPositions() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    std::vector<Position> result;
    result.reserve(m_positions.size());
    for (const auto &[id, pos] : m_positions)
    {
        result.push_back(pos);
    }

    return result;
}

std::vector<Position> PositionManager::getPositionsBySymbol(const Symbol &symbol) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    std::vector<Position> result;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.symbol == symbol)
        {
            result.push_back(pos);
        }
    }

    return result;
}

std::vector<Position> PositionManager::getPositionsByStrategy(const std::string &strategy_id) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    std::vector<Position> result;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.strategy_id == strategy_id)
        {
            result.push_back(pos);
        }
    }

    return result;
}

// ---------------------------------------------------------------------------
// Aggregation
// ---------------------------------------------------------------------------

PortfolioSummary PositionManager::portfolioSummary() const
{
    // Compute aggregated portfolio snapshot:
    // 1. Acquire shared lock
    // 2. Iterate all positions, accumulate:
    //    - openPositionCount
    //    - total_notional (sum of abs notional values)
    //    - total_unrealized_pnl
    //    - net_exposure (long notional - short notional)

    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    PortfolioSummary summary;
    summary.openPositionCount = static_cast<int>(m_positions.size());

    for (const auto &[id, pos] : m_positions)
    {
        summary.total_notional += pos.notional_value;
        summary.total_unrealized_pnl += pos.unrealized_pnl;

        if (Side::Buy == pos.side)
        {
            summary.net_exposure += pos.notional_value;
        }
        else
        {
            summary.net_exposure -= pos.notional_value;
        }

        // Futures-specific aggregation.
        if (MarketType::Futures == pos.market_type)
        {
            summary.total_margin_used += pos.margin_used;
            ++summary.futures_position_count;
        }
    }

    return summary;
}

double PositionManager::symbolNotional(const Symbol &symbol) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    double total = 0.0;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.symbol == symbol)
        {
            total += pos.notional_value;
        }
    }

    return total;
}

// ---------------------------------------------------------------------------
// Limit checks
// ---------------------------------------------------------------------------

bool PositionManager::canOpenPosition(
    const Symbol &symbol, Quantity qty, Price price,
    double quanto_multiplier, MarketType market_type) const
{
    // Pre-check whether a new position would exceed any limit:
    // 1. Acquire shared lock
    // 2. Compute proposed notional (qty * price * quanto_multiplier)
    // 3. Check same-market total notional limit (per-market cap)
    // 4. Check open position count limit
    // 5. Check per-symbol notional limit
    // 6. Return true only if all checks pass

    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    const double proposed_notional = qty * price * quanto_multiplier;
    const double notional_limit = notionalLimitFor(market_type);

    // 3. Check same-market total notional limit.
    double total_notional = 0.0;
    int strategy_count = 0;
    for (const auto &[id, pos] : m_positions)
    {
        if (!countsTowardStrategyLimits(pos))
        {
            continue;
        }
        ++strategy_count;
        if (pos.market_type == market_type)
        {
            total_notional += pos.notional_value;
        }
    }

    if (total_notional + proposed_notional > notional_limit)
    {
        return false;
    }

    // 4. Check open position count (registered manual hedges excluded).
    if (strategy_count >= m_config.maxOpenPositions)
    {
        return false;
    }

    // 5. Check per-symbol notional.
    double sym_notional = 0.0;
    for (const auto &[id, pos] : m_positions)
    {
        if (pos.symbol == symbol && countsTowardStrategyLimits(pos))
        {
            sym_notional += pos.notional_value;
        }
    }

    if (sym_notional + proposed_notional > m_config.maxSymbolNotional)
    {
        return false;
    }

    return true;
}

int PositionManager::openPositionCount() const
{
    // The TRUE book count, hedge included: this feeds get_status and the
    // dashboard's account metrics, where hiding a real position would be
    // misleading. Only the strategy LIMIT checks exclude the hedge (they use
    // countsTowardStrategyLimits() in their own loops).
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    return static_cast<int>(m_positions.size());
}

bool PositionManager::countsTowardStrategyLimits(
    const Position &pos) noexcept
{
    // A registered manual hedge is real exchange exposure but must never
    // consume the strategy budget: its ~8.8k USD notional at 0.02 lots would
    // otherwise fill the whole CFD cap by itself and block every open.
    return "hedge" != pos.origin;
}

// ---------------------------------------------------------------------------
// Atomic notional reservation (TOCTOU-safe evaluate + reserve)
// ---------------------------------------------------------------------------

NotionalReservation PositionManager::reserveNotional(
    const Symbol &symbol, Quantity qty, Price price, double quanto_multiplier,
    MarketType market_type, bool reduce_only, Side side, bool allow_shrink,
    Price reference_price)
{
    // Atomically check all limits and reserve notional budget under a single
    // exclusive lock. This prevents the TOCTOU race where two concurrent
    // evaluateOrder() calls see stale portfolio data and both approve orders
    // that together exceed the limit.
    //
    // The reserved notional is added to m_pendingReservations, so subsequent
    // reserveNotional() calls see it and won't double-spend.
    //
    // Notional = qty * price * quanto_multiplier. Futures qty is in contracts
    // (e.g. 1 BTC_USDT contract = 0.0001 BTC), so the contract multiplier
    // converts to true notional value; spot uses quanto_multiplier = 1.0.
    //
    // The notional cap is PER MARKET TYPE: totals are filtered by market_type
    // and compared against the per-market cap, so a futures position does not
    // consume the CFD budget. Position count and per-symbol caps stay global.

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    // Market orders carry no exchange price, so qty * price * quanto is 0 and
    // every notional check would pass trivially (audit 2026-11-27 finding #11:
    // four venue legs opened with no engine position). A non-reduce-only order
    // with neither a price nor a reference price fails closed here.
    //
    // reduce_only is exempt on purpose: it cannot add exposure, and a missing
    // reference must never trap a close. Its 0 notional then reads as "fully
    // covered by existing exposure" below, which is the safe direction.
    if (price <= 0.0)
    {
        price = reference_price;
    }
    if (price <= 0.0 && !reduce_only)
    {
        NotionalReservation rejected;
        rejected.decision = RiskDecision::Rejected;
        rejected.reason_code = ErrorCode::OrderRejected;
        rejected.reason_message =
            "market order has no reference price: the notional cap cannot be "
            "evaluated";
        PULSE_LOG_WARN("risk",
                       "Order rejected: no reference price for {} {} (market "
                       "order without a mark)",
                       symbol, qty);
        return rejected;
    }

    NotionalReservation res;
    res.reservation_id = m_nextReservationId++;

    const double notional_per_unit = price * quanto_multiplier;
    const double proposed_notional = qty * notional_per_unit;
    const double notional_limit = notionalLimitFor(market_type);

    // Compute current totals under the lock (same-market only for the cap).
    double total_notional = 0.0;
    double sym_notional = 0.0;
    int strategy_count = 0;
    for (const auto &[id, pos] : m_positions)
    {
        if (!countsTowardStrategyLimits(pos))
        {
            // Registered manual hedge: real exposure, but outside the
            // strategy budget the operator asked us to ignore it from.
            continue;
        }
        ++strategy_count;
        if (pos.market_type == market_type)
        {
            total_notional += pos.notional_value;
        }
        if (pos.symbol == symbol)
        {
            sym_notional += pos.notional_value;
        }
    }

    // Add pending reservations to totals (prevents double-spend).
    for (const auto &[id, pend] : m_pendingReservations)
    {
        if (pend.market_type == market_type)
        {
            total_notional += pend.notional;
        }
        if (pend.symbol == symbol)
        {
            sym_notional += pend.notional;
        }
    }

    // M27 reduce_only semantics: a close order is offset against the
    // same-symbol opposite-side exposure — only the excess over that
    // exposure consumes budget, and the position-count limit is skipped
    // entirely (closing can never make the account MORE exposed).
    double budgeted_notional = proposed_notional; // notional that must fit
    double reverse_qty = 0.0;                     // qty covered by exposure
    if (reduce_only)
    {
        // A reduce-only order closes the OPPOSITE side of the position
        // (a reduce-only buy closes sells; a reduce-only sell closes buys).
        double reverse_notional = 0.0;
        for (const auto &[id, pos] : m_positions)
        {
            if (pos.symbol != symbol || pos.market_type != market_type
                || !countsTowardStrategyLimits(pos))
            {
                continue;
            }
            if (opposite(pos.side) == side)
            {
                reverse_notional += pos.notional_value;
            }
        }
        const double excess = std::max(0.0, proposed_notional - reverse_notional);
        budgeted_notional = excess;
        reverse_qty = (notional_per_unit > 0.0)
                          ? std::min(qty, reverse_notional / notional_per_unit)
                          : 0.0;
        if (excess <= 0.0)
        {
            // Fully covered by existing exposure — approve as-is. NEVER
            // Modified: shrinking a close order would leave the position
            // half-uncovered (the 9103 grid freeze root cause).
            res.approved = true;
            res.decision = RiskDecision::Approved;
            res.approved_qty = qty;
            res.reserved_notional = proposed_notional;
            res.reason_code = ErrorCode::Ok;
            res.reason_message = "";
            m_pendingReservations[res.reservation_id] = {
                symbol, res.reserved_notional, res.approved_qty, market_type,
                reduce_only };
            return res;
        }
    }

    const int open_count = strategy_count
                         + static_cast<int>(m_pendingReservations.size());

    const bool slot_ok = reduce_only || open_count < m_config.maxOpenPositions;

    // Check if the full order fits within all limits.
    if (slot_ok
        && total_notional + budgeted_notional <= notional_limit
        && sym_notional + budgeted_notional <= m_config.maxSymbolNotional)
    {
        res.approved = true;
        res.decision = RiskDecision::Approved;
        res.approved_qty = qty;
        res.reserved_notional = proposed_notional;
        res.reason_code = ErrorCode::Ok;
        res.reason_message = "";
    }
    else if (!slot_ok)
    {
        // Hard reject: position count limit reached.
        res.approved = false;
        res.decision = RiskDecision::Rejected;
        res.approved_qty = 0.0;
        res.reserved_notional = 0.0;
        res.reason_code = ErrorCode::PositionLimitHit;
        res.reason_message = "Maximum open positions reached";
    }
    else if (!allow_shrink)
    {
        // Caller-authoritative sizing (2026-11-14): the requested quantity
        // does not fit the budget and must NOT be silently reduced. Reject
        // with the same reason a hard limit produces, so the caller learns
        // the order was vetoed rather than resized. This is the opposite of
        // the historical behaviour, where a 0.01-lot CFD order was rewritten
        // to a below-minimum quantity and rejected by the exchange instead.
        res.approved = false;
        res.decision = RiskDecision::Rejected;
        res.approved_qty = 0.0;
        res.reserved_notional = 0.0;
        res.reason_code = ErrorCode::PositionLimitHit;
        res.reason_message = "Requested quantity exceeds the notional limit "
                             "and allow_shrink=false forbids reduction";
    }
    else
    {
        // Try reduced quantity (same-market budget for the position cap).
        const double remaining_pos = notional_limit - total_notional;
        const double remaining_sym = m_config.maxSymbolNotional - sym_notional;
        const double budget = std::min(remaining_pos, remaining_sym);

        if (budget > 0.0 && notional_per_unit > 0.0)
        {
            // reduce_only: the reverse-covered qty is always granted; only
            // the excess gets shrunk to the remaining budget.
            const double excess_budget = std::max(0.0, budget - reverse_qty * notional_per_unit);
            const double reduced_qty = reduce_only
                                           ? reverse_qty + excess_budget / notional_per_unit
                                           : budget / notional_per_unit;
            if (reduced_qty > 0.0 && reduced_qty < qty)
            {
                res.approved = true;
                res.decision = RiskDecision::Modified;
                res.approved_qty = reduced_qty;
                // Clamp to the granted budget: qty * price * quanto can exceed
                // the limit by one ULP of floating point, which previously made
                // subsequent reserveNotional() calls see a negative remaining
                // budget and reject every later order (3002 reject loop).
                res.reserved_notional = std::min(
                    reduced_qty * notional_per_unit, budget + reverse_qty * notional_per_unit);
                res.reason_code = ErrorCode::Ok;
                res.reason_message = reduce_only
                                         ? "Reduce-only excess quantity reduced to fit position limit"
                                         : "Quantity reduced to fit position limit";
            }
            else
            {
                res.approved = false;
                res.decision = RiskDecision::Rejected;
                res.approved_qty = 0.0;
                res.reserved_notional = 0.0;
                res.reason_code = ErrorCode::PositionLimitHit;
                res.reason_message = "No remaining notional budget";
            }
        }
        else
        {
            res.approved = false;
            res.decision = RiskDecision::Rejected;
            res.approved_qty = 0.0;
            res.reserved_notional = 0.0;
            res.reason_code = ErrorCode::PositionLimitHit;
            res.reason_message = "Position notional limit reached";
        }
    }

    // Store the reservation so subsequent checks see it.
    if (res.approved)
    {
        m_pendingReservations[res.reservation_id] = {
            symbol, res.reserved_notional, res.approved_qty, market_type,
            reduce_only };

        PULSE_LOG_INFO("risk",
            "Reserved notional: id={} {} qty={} notional={:.2f} (decision: {})",
            res.reservation_id, symbol, res.approved_qty,
            res.reserved_notional,
            res.decision == RiskDecision::Modified ? "Modified" : "Approved");
    }
    else
    {
        PULSE_LOG_WARN("risk",
            "Reservation rejected: id={} {} reason={}",
            res.reservation_id, symbol, res.reason_message);
    }

    return res;
}

void PositionManager::consumeReservation(std::uint64_t reservation_id)
{
    // Called when an order is filled. Removes the pending reservation so the
    // budget is freed. openPosition() will record the actual position.
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    auto it = m_pendingReservations.find(reservation_id);
    if (it != m_pendingReservations.end())
    {
        PULSE_LOG_DEBUG("risk",
            "Consumed reservation: id={} symbol={} notional={:.2f}",
            reservation_id, it->second.symbol, it->second.notional);
        m_pendingReservations.erase(it);
    }
}

void PositionManager::cancelReservation(std::uint64_t reservation_id)
{
    // Called when an order fails or is rejected after reserveNotional().
    // Releases the reserved budget back to the available pool.
    if (0 == reservation_id)
    {
        return; // No reservation to cancel.
    }

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    auto it = m_pendingReservations.find(reservation_id);
    if (it != m_pendingReservations.end())
    {
        PULSE_LOG_INFO("risk",
            "Cancelled reservation: id={} symbol={} notional={:.2f}",
            reservation_id, it->second.symbol, it->second.notional);
        m_pendingReservations.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

double PositionManager::notionalLimitFor(MarketType market_type) const noexcept
{
    // Per-market override when set, else the global fallback cap. Keeps the
    // cap per market type: a futures position never consumes the CFD budget.
    switch (market_type)
    {
    case MarketType::Futures:
        if (m_config.maxPositionNotionalFutures.has_value())
        {
            return m_config.maxPositionNotionalFutures.value();
        }
        break;
    case MarketType::Cfd:
        if (m_config.maxPositionNotionalCfd.has_value())
        {
            return m_config.maxPositionNotionalCfd.value();
        }
        break;
    case MarketType::Spot:
        if (m_config.maxPositionNotionalSpot.has_value())
        {
            return m_config.maxPositionNotionalSpot.value();
        }
        break;
    }
    return m_config.maxPositionNotional;
}

std::string PositionManager::generatePositionId(const Symbol &symbol, Side side)
{
    ++m_nextPositionId;
    return symbol + "_" + (Side::Buy == side ? "Buy" : "Sell") + "_"
        + std::to_string(m_nextPositionId);
}

double PositionManager::calculateUnrealizedPnl(
    Side side, Price entry, Price current, Quantity qty,
    double leverage, double quanto_multiplier)
{
    // Buy: profit when current > entry -> (current - entry) * qty * quanto
    // Sell: profit when current < entry -> (entry - current) * qty * quanto
    // Leverage is deliberately excluded: it scales MARGIN, not PnL. The
    // quanto_multiplier carries the contract-size conversion (e.g. 100 oz per
    // XAUUSD lot, BTC per futures contract), so the result is real USD.
    // (leverage is accepted for source compatibility; spot passes 1.0/1.0
    // which reduces to the original formula.)
    (void)leverage;
    if (Side::Buy == side)
    {
        return (current - entry) * qty * quanto_multiplier;
    }
    else
    {
        return (entry - current) * qty * quanto_multiplier;
    }
}

} // namespace pulse::risk
