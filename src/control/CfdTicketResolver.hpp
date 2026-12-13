#pragma once
// CfdTicketResolver.hpp — map an open CFD position to its venue ticket
//
// Gate's TradFi endpoints are inconsistent about position identity:
//   * GET /tradfi/positions          → a position-RECORD id (e.g. ...472)
//   * GET /tradfi/positions/history  → the OPENING ORDER id (e.g. ...469)
//   * POST /tradfi/positions/{id}/close → only accepts the OPENING ORDER id
//
// Sending the record id to the close endpoint returns HTTP 400
// "Record not found" even while the position is open (probed 2026-12-10: an
// engine close failed repeatedly and the exchange SL/TP closed the position
// instead). The record id still works for sync/prune and for modify.
//
// This helper recovers the ticket from the order history: the FILLED OPEN
// order with the same symbol/side/volume whose time_setup is closest to the
// position's open time. order_opt_type encodes the kind (1 = sell open,
// 2 = buy open, 4 = SL/TP trigger): trigger orders are excluded, and the
// side + open-time window select the opening order.

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <string>

namespace pulse::control
{

/// Convert a Gate CFD id field (JSON number or numeric string) to its exact
/// decimal string.
///
/// TradFi position/order ids are ~7.2e16 — above 2^53 — so they MUST NOT
/// travel through double. Two adjacent ids collapse to the same double and
/// the position sync would merge two distinct positions into one (observed
/// 2026-12-13: a long 72057594057470686 and a short 72057594057470687 both
/// became 72057594057470688, hiding the long leg). Returns "" for a missing
/// or non-numeric field.
[[nodiscard]] std::string cfdIdString(const nlohmann::json &value);

/// Resolve the venue ticket (opening order id) for one CFD position.
///
/// \param history      raw GET /tradfi/orders/history reply
///                     (`{"data":{"list":[...]}}`)
/// \param symbol       position symbol (e.g. "XAUUSD")
/// \param side         "buy" or "sell" (the engine's position side)
/// \param quantity     position volume in lots
/// \param open_time_ms position open time, epoch milliseconds
/// \param tolerance_s  max |time_setup - open_time| accepted, seconds
/// \return the opening order id as a decimal string, or "" when the history
///         holds no unambiguous match (caller should fall back).
[[nodiscard]] std::string resolveCfdOpeningTicket(
    const nlohmann::json &history, const std::string &symbol,
    const std::string &side, double quantity, std::int64_t open_time_ms,
    std::int64_t tolerance_s = 180);

} // namespace pulse::control
