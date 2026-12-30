#pragma once
// trade_record.hpp — POD structs for trade recorder query results
//
// TradeRecord mirrors one row from the trades table.
// TradeSummary is an aggregate over a set of trades.

#include <cstdint>
#include <optional>
#include <string>

namespace pulse::trade_recorder
{

// ---------------------------------------------------------------------------
// TradeRecord — one persisted trade (maps to a single row in `trades`)
// ---------------------------------------------------------------------------
struct TradeRecord
{
    std::int64_t id;
    std::string order_id;
    std::string client_order_id;
    std::int64_t timestamp_ns;   ///< Fill time as epoch nanoseconds.
    std::string symbol;
    std::string side;            ///< "buy" or "sell".
    std::string order_type;      ///< "market", "limit", or "post_only".
    double requested_qty;
    double filled_qty;
    double avg_fill_price;
    double submit_mid_price;
    double slippage_bps;
    double fees;
    double pnl;
    std::int64_t latency_ms;
    std::string final_status;    ///< "filled" or "cancelled".
    std::string strategy_name;
    std::string market_type;     ///< "spot", "futures", or "cfd".
    double leverage;             ///< 1.0 for spot / unset.
    double quanto_multiplier;
    std::string exchange_position_id; ///< Venue id ("pp-276"); v2 column.
    /// Engine-local position id ("ETH_USDT_Sell_17"); v4 column. Groups an
    /// entry with its exit when the venue exposes no position id (live
    /// futures). Empty on legacy rows. The history view uses the venue id
    /// first, then this column, then the order id.
    std::string position_id;
    /// Recorded attribution provenance (schema v5, requirement #27): the
    /// opening origin stamped at write time ("strategy" | "manual"), and the
    /// canonical per-strategy / manual key. Empty on pre-v5 rows, which the
    /// attribution classifier infers from order ids, tags and legs.
    std::string attribution_class;
    std::string attribution_key;
    std::int64_t epoch;               ///< Capital epoch; v2 column.
    /// Close-only excursions in USDT (v3 columns). Empty on entry rows,
    /// legacy rows, and closes whose source could not measure them.
    std::optional<double> mfe_usd; ///< Max favourable excursion.
    std::optional<double> mae_usd; ///< Max adverse excursion.
};

// ---------------------------------------------------------------------------
// TradeSummary — aggregate statistics over a set of trades
// ---------------------------------------------------------------------------
struct TradeSummary
{
    std::int64_t tradeCount;
    double total_pnl;
    double total_fees;
    double win_rate;             ///< Fraction of trades with pnl > 0.
    double avg_slippage_bps;
    double avg_latency_ms;
    double total_volume;         ///< Sum of filled_qty * avg_fill_price.
};

// ---------------------------------------------------------------------------
// StrategyTradeSummary — per-strategy aggregate (AI feedback / observability)
// ---------------------------------------------------------------------------
struct StrategyTradeSummary
{
    std::string strategy_name;
    std::string market_type;     ///< "spot", "futures", or "cfd".
    std::int64_t trade_count;
    double total_pnl;
    double win_rate;             ///< Fraction of trades with pnl > 0.
    double total_fees;
};

} // namespace pulse::trade_recorder
