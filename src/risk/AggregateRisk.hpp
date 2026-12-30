#pragma once
// AggregateRisk.hpp — aggregate stop-risk gate for LIVE CFD entries.
//
// The per-order notional cap alone does not bound what a stop-out costs: on
// a ~60 USD account, 0.01 lot XAUUSD is ~3,750 USD notional and a 5 USD
// structural stop is 8.3% of equity. Two such entries risk 16.7% — close to
// the 20% daily breaker. This helper bounds the SUM of stop risks instead,
// and separately caps same-direction stacking on one symbol.
//
// Scope: the caller applies it to LIVE CFD opens only. The simulated account
// is the research book and must not be gated by the live account geometry.
//
// Rules (documented in docs/llm-strategy-integration.md, P0):
//   1. Same-direction: reject when the book already holds
//      `max_same_direction` positions with the same symbol and side.
//      A limit of 0 disables the rule.
//   2. Stop-risk budget: every open position of `market_type` with an
//      attached stop contributes |entry - stop| * qty * contract_volume;
//      the new entry contributes the same expression. The sum must stay
//      within `equity * max_fraction`.
//   3. The NEW entry must carry a stop. An entry without one has unbounded
//      risk and is rejected while the budget is enabled.
//   4. Positions without an attached stop contribute nothing: they belong to
//      the manual/external path the engine does not size, and blocking every
//      new entry because of an operator's untagged position would be wrong.
//      Their presence is still bounded by the notional caps.
//
// The helper is pure (no locks, no I/O) so the arithmetic can be unit-tested
// without an engine.

#include "risk/risk_types.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace pulse::risk
{

struct AggregateOpenRisk
{
    bool approved = true;            ///< False when either rule rejects.
    std::string reason;              ///< Human-readable rejection reason.
    double current_stop_risk = 0.0;  ///< USD at risk across open stops.
    double new_stop_risk = 0.0;      ///< USD at risk if this entry fills.
    double limit_usd = 0.0;          ///< equity * max_fraction.
    int same_direction_count = 0;    ///< Existing same-symbol/side positions.
};

/// Evaluate the aggregate gate for one prospective entry.
///
/// \param positions          current book (e.g. PositionManager::getAllPositions)
/// \param market_type        only positions of this market consume the budget
/// \param symbol, side       the prospective entry's symbol and direction
/// \param quantity           entry quantity (lots for CFD)
/// \param entry_price        reference/limit price; must be > 0 when the cap is on
/// \param sl_price           attached stop price; must be > 0 when the cap is on
/// \param quanto_multiplier  contract volume per lot (100 for XAUUSD)
/// \param equity             CFD account equity in USD
/// \param max_fraction       stop-risk cap as a fraction of equity (0 disables)
/// \param max_same_direction same-symbol/side position limit (0 disables)
[[nodiscard]] inline AggregateOpenRisk evaluateAggregateOpenRisk(
    const std::vector<Position> &positions, MarketType market_type,
    const Symbol &symbol, Side side, double quantity, double entry_price,
    double sl_price, double quanto_multiplier, double equity,
    double max_fraction, int max_same_direction)
{
    AggregateOpenRisk out;

    // 1. Same-direction stacking. This rule is independent of the stop-risk
    //    budget: it also applies when the operator runs without stops.
    if (max_same_direction > 0)
    {
        for (const auto &position : positions)
        {
            if (position.market_type == market_type
                && position.symbol == symbol && position.side == side)
            {
                ++out.same_direction_count;
            }
        }
        if (out.same_direction_count >= max_same_direction)
        {
            out.approved = false;
            out.reason = "same-direction position limit reached ("
                + std::to_string(out.same_direction_count) + "/"
                + std::to_string(max_same_direction) + " on " + symbol + ")";
            return out;
        }
    }

    // 2. A non-finite limit fails closed BEFORE the disabled shortcut: NaN
    //    compares false with `> 0.0`, so it would otherwise read as "budget
    //    disabled" and approve without even requiring an attached stop. +inf
    //    / -inf are equally unusable as a budget. Populate limit_usd with the
    //    non-finite product so callers/tests can see why it was rejected.
    if (!std::isfinite(max_fraction))
    {
        out.limit_usd = equity * max_fraction;
        out.approved = false;
        out.reason = "aggregate stop-risk gate received a non-finite input";
        return out;
    }

    // 3. Stop-risk budget disabled (<= 0)? Nothing more to check.
    if (!(max_fraction > 0.0))
    {
        return out;
    }

    // 4. A positive reference price and contract multiplier are required to
    //    size the risk. A market order without a reference was already
    //    rejected by the notional gate, but this helper stays fail-closed.
    if (!(entry_price > 0.0) || !(quantity > 0.0)
        || !(quanto_multiplier > 0.0))
    {
        out.approved = false;
        out.reason = "aggregate stop-risk gate needs a positive entry price, "
                     "quantity and contract multiplier";
        return out;
    }

    // 5. The new entry owns its exit: without a stop the risk is unbounded.
    if (!(sl_price > 0.0))
    {
        out.approved = false;
        out.reason = "aggregate stop-risk gate requires an attached stop-loss";
        return out;
    }

    for (const auto &position : positions)
    {
        if (position.market_type != market_type || !(position.sl_price > 0.0))
        {
            continue;
        }
        out.current_stop_risk +=
            std::abs(position.entry_price - position.sl_price)
            * position.quantity * position.quanto_multiplier;
    }
    out.new_stop_risk =
        std::abs(entry_price - sl_price) * quantity * quanto_multiplier;
    out.limit_usd = equity * max_fraction;

    if (!std::isfinite(equity) || !std::isfinite(out.current_stop_risk)
        || !std::isfinite(out.new_stop_risk) || !std::isfinite(out.limit_usd))
    {
        out.approved = false;
        out.reason = "aggregate stop-risk gate received a non-finite input";
        return out;
    }

    if (out.current_stop_risk + out.new_stop_risk > out.limit_usd + 1e-9)
    {
        out.approved = false;
        out.reason = "aggregate stop risk "
            + std::to_string(out.current_stop_risk + out.new_stop_risk)
            + " USD exceeds the cap " + std::to_string(out.limit_usd)
            + " USD (" + std::to_string(max_fraction * 100.0)
            + "% of equity " + std::to_string(equity) + ")";
        return out;
    }
    return out;
}

} // namespace pulse::risk
