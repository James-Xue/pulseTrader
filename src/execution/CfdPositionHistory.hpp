#pragma once
// CfdPositionHistory.hpp — parse Gate TradFi `/tradfi/positions/history` rows.
//
// The CFD close endpoint returns no fill price. Live exits used to fall back
// to the last mark price (pos.current_price), so trades.db recorded estimates
// instead of the venue's actual fills (verified 2026-12-15 against Gate:
// 64 of 69 matched closes differed from the exchange close_price).
//
// The venue's position history is the authoritative close record:
//   * price_open / close_price
//   * realized_pnl_detail.closed_pnl (gross PnL) and fee (commission, signed
//     negative by Gate — exposed here as a positive cost)
//   * time_create / time_close (epoch seconds)
//
// These pure helpers are shared by:
//   1. EngineServices::closePosition — engine-initiated live CFD closes
//   2. EngineServices::traceExternalGhostClose — manual / exchange-SL exits
//   3. OrderTracker::pollCfdOrderStatus — quick fills that open and close
//      between two polls and never appear in the open-positions list

#include "core/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>

namespace pulse::execution
{

/// Convert a Gate CFD id field (JSON string or integer) to its exact decimal
/// text. Returns "" for missing, null, non-numeric or float-encoded values.
///
/// CFD ids are ~7.2e16 (above 2^53), so a float has already lost low bits and
/// is refused instead of rounding to a neighbouring position. Shared by the
/// history parser and the tracker's positions-first fill matcher.
[[nodiscard]] std::string cfdIdText(const nlohmann::json &value);

/// One parsed row of GET /api/v4/tradfi/positions/history (`data.list[]`).
struct CfdPositionHistoryRow
{
    std::string position_id; ///< Opening ticket / venue position id (exact decimal text).
    std::string symbol;      ///< e.g. "XAUUSD".
    Side side{ Side::Buy };  ///< Entry side (Long -> Buy, Short -> Sell).
    double volume{ 0.0 };    ///< Position volume in lots.
    double price_open{ 0.0 };
    double price_close{ 0.0 }; ///< Venue close price (0 while still open).
    double closed_pnl{ 0.0 };  ///< Gross realised PnL (fee excluded).
    double fee{ 0.0 };         ///< Commission as a positive cost.
    std::int64_t time_create_ms{ 0 };
    std::int64_t time_close_ms{ 0 }; ///< 0 while still open.
    /// position_status == 1 (closed normally) or 2 (stop-out/liquidation);
    /// falls back to time_close_ms > 0 when the status is missing.
    bool closed{ false };
};

/// Parse one history row; nullopt when it is not an object, has no usable id,
/// no Long/Short direction, or no positive volume. Pure function.
[[nodiscard]] std::optional<CfdPositionHistoryRow>
parseCfdPositionHistoryRow(const nlohmann::json &row);

/// Find a history row by exact venue position id (opening ticket).
///
/// Ids are compared as exact decimal strings — they are above 2^53 and must
/// never travel through double (see CfdTicketResolver::cfdIdString). Pure.
[[nodiscard]] std::optional<CfdPositionHistoryRow>
findCfdPositionHistoryRow(const nlohmann::json &history,
                          const std::string &position_id);

/// Find a history row by symbol + entry side + volume + open-time window.
///
/// Used when the tracked order id is the POST's internal submission id rather
/// than the opening ticket. The window mirrors the open-positions fallback
/// ([open_time - before_slack_s, open_time + after_slack_s]); the closest
/// time_create wins. Rows whose position_id appears in
/// `excluded_position_ids` are skipped (a venue fill must never be claimed by
/// two engine orders). Pure.
[[nodiscard]] std::optional<CfdPositionHistoryRow>
findCfdPositionHistoryByKey(
    const nlohmann::json &history, const std::string &symbol,
    Side entry_side, double volume, std::int64_t open_time_ms,
    std::int64_t before_slack_s = 5, std::int64_t after_slack_s = 120,
    const std::unordered_set<std::string> *excluded_position_ids = nullptr);

/// Build the synthetic fill update OrderTracker applies for a history row.
///
/// Same shape as the open-positions fallback: state=2/finished=1 plus
/// filled_volume, fill_price, fee and exchange_position_id. `order_id` is the
/// track key (the report/log id), while exchange_position_id is the venue
/// position id (the opening ticket). Pure.
[[nodiscard]] nlohmann::json
cfdPositionHistoryFillUpdate(const CfdPositionHistoryRow &row,
                             const std::string &order_id);

/// Convert epoch milliseconds to the engine's Timestamp (system_clock ns).
[[nodiscard]] Timestamp cfdTimestampFromMs(std::int64_t ms);

} // namespace pulse::execution
