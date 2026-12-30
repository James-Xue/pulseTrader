// test_aggregate_risk.cpp — P0 aggregate stop-risk + same-direction gate.
//
// The rule is arithmetic, so it is tested without an engine:
//   budget: sum(|entry - stop| * qty * contract_volume) + new <= equity * frac
//   stack:  same-symbol/side open positions < max_same_direction

#include "risk/AggregateRisk.hpp"

#include <cmath>
#include <limits>

#include <gtest/gtest.h>

using namespace pulse;
using namespace pulse::risk;

namespace
{

Position cfdPosition(double entry, double stop, double qty = 0.01,
                     Side side = Side::Buy,
                     const std::string &symbol = "XAUUSD")
{
    Position p;
    p.market_type = MarketType::Cfd;
    p.symbol = symbol;
    p.side = side;
    p.quantity = qty;
    p.entry_price = entry;
    p.sl_price = stop;
    p.quanto_multiplier = 100.0; // 1 lot = 100 oz
    return p;
}

constexpr double kLots = 0.01;
constexpr double kQuanto = 100.0;

// Budget tests isolate the stop-risk rule; the same-direction rule is off
// unless a test passes it explicitly.
AggregateOpenRisk evaluate(const std::vector<Position> &positions,
                           double entry, double stop, double equity,
                           double fraction = 0.05, int same_dir = 0)
{
    return evaluateAggregateOpenRisk(
        positions, MarketType::Cfd, "XAUUSD", Side::Buy, kLots, entry, stop,
        kQuanto, equity, fraction, same_dir);
}

} // namespace

TEST(AggregateRisk, ApprovesWithinTheBudget)
{
    // Existing stop risk 2 USD; new entry 2 USD; cap 5% of 100 = 5 USD.
    const std::vector<Position> book{ cfdPosition(3750.0, 3748.0) };
    const auto decision = evaluate(book, 3750.0, 3748.0, /*equity=*/100.0);

    EXPECT_TRUE(decision.approved);
    EXPECT_NEAR(2.0, decision.current_stop_risk, 1e-9);
    EXPECT_NEAR(2.0, decision.new_stop_risk, 1e-9);
    EXPECT_NEAR(5.0, decision.limit_usd, 1e-9);
}

TEST(AggregateRisk, RejectsOverTheBudget)
{
    // Existing 3 USD + new 3 USD > 5 USD cap.
    const std::vector<Position> book{ cfdPosition(3750.0, 3747.0) };
    const auto decision = evaluate(book, 3750.0, 3747.0, /*equity=*/100.0);

    EXPECT_FALSE(decision.approved);
    EXPECT_NE(decision.reason.find("aggregate stop risk"), std::string::npos);
}

TEST(AggregateRisk, RejectsAnEntryWithoutAStop)
{
    const std::vector<Position> book;
    const auto decision = evaluate(book, 3750.0, /*stop=*/0.0, /*equity=*/100.0);

    EXPECT_FALSE(decision.approved);
    EXPECT_NE(decision.reason.find("requires an attached stop-loss"),
              std::string::npos);
}

TEST(AggregateRisk, SameDirectionLimitCountsOnlyMatchingPositions)
{
    const std::vector<Position> book{
        cfdPosition(3750.0, 3748.0, kLots, Side::Buy),
        cfdPosition(3750.0, 3748.0, kLots, Side::Sell),
    };

    // One same-direction position already at the cap of 1 -> reject.
    // The stop-risk budget is disabled so this test isolates the stack rule.
    EXPECT_FALSE(evaluate(book, 3750.0, 3748.0, 100.0, /*fraction=*/0.0, 1)
                     .approved);

    // A cap of 2 allows it (the sell does not count).
    const auto two = evaluateAggregateOpenRisk(
        book, MarketType::Cfd, "XAUUSD", Side::Buy, kLots, 3750.0, 3748.0,
        kQuanto, 100.0, /*max_fraction=*/0.0, /*max_same_direction=*/2);
    EXPECT_TRUE(two.approved);
}

TEST(AggregateRisk, PositionsOfAnotherMarketDoNotConsumeTheCfdBudget)
{
    Position futures = cfdPosition(3750.0, 3747.0);
    futures.market_type = MarketType::Futures;
    const std::vector<Position> book{ futures };
    const auto decision = evaluate(book, 3750.0, 3748.0, /*equity=*/100.0);

    EXPECT_TRUE(decision.approved);
    EXPECT_DOUBLE_EQ(0.0, decision.current_stop_risk);
}

TEST(AggregateRisk, PositionsWithoutAStopDoNotConsumeTheBudget)
{
    // An operator position without a stop is not sized by the engine; it
    // must not block a correctly stopped entry.
    const std::vector<Position> book{ cfdPosition(3750.0, /*stop=*/0.0) };
    const auto decision = evaluate(book, 3750.0, 3748.0, /*equity=*/100.0);

    EXPECT_TRUE(decision.approved);
    EXPECT_DOUBLE_EQ(0.0, decision.current_stop_risk);
}

TEST(AggregateRisk, ZeroEquityRejectsAnyStoppedEntry)
{
    const std::vector<Position> book;
    const auto decision = evaluate(book, 3750.0, 3748.0, /*equity=*/0.0);

    EXPECT_FALSE(decision.approved);
    EXPECT_DOUBLE_EQ(0.0, decision.limit_usd);
}

TEST(AggregateRisk, NonFiniteEquityFailsClosed)
{
    const std::vector<Position> book;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    for (const double equity : { nan, inf, -inf })
    {
        const auto decision = evaluate(book, 3750.0, 3748.0, equity);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.limit_usd));
    }
}

TEST(AggregateRisk, NonFiniteStopRiskInputsFailClosed)
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    // Current stop risk from a book position with a non-finite entry or qty.
    {
        std::vector<Position> book{ cfdPosition(3750.0, 3748.0) };
        book[0].entry_price = inf;
        const auto decision = evaluate(book, 3750.0, 3748.0, 100.0);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.current_stop_risk));
    }
    {
        std::vector<Position> book{ cfdPosition(3750.0, 3748.0) };
        book[0].quantity = nan;
        const auto decision = evaluate(book, 3750.0, 3748.0, 100.0);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.current_stop_risk));
    }

    // New entry with a non-finite price/stop: +inf passes the positive-price
    // guard, then produces a non-finite new_stop_risk.
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, inf, 3748.0, 100.0);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.new_stop_risk));
    }
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, 3750.0, inf, 100.0);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.new_stop_risk));
    }

    // Non-finite max_fraction makes limit_usd non-finite.
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, 3750.0, 3748.0, 100.0,
                                       /*fraction=*/inf);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.limit_usd));
    }
    // NaN max_fraction must fail closed, not take the "budget disabled"
    // shortcut (`NaN > 0.0` is false) and approve an entry without a stop.
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, 3750.0, /*stop=*/0.0, 100.0,
                                       /*fraction=*/nan);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
        EXPECT_FALSE(std::isfinite(decision.limit_usd));
    }
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, 3750.0, 3748.0, 100.0,
                                       /*fraction=*/nan);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
    }
    // -inf is non-finite too and must not become "disabled".
    {
        const std::vector<Position> book;
        const auto decision = evaluate(book, 3750.0, 3748.0, 100.0,
                                       /*fraction=*/-inf);
        EXPECT_FALSE(decision.approved);
        EXPECT_NE(decision.reason.find("non-finite"), std::string::npos);
    }
}

TEST(AggregateRisk, NegativeEquityFailsClosed)
{
    const std::vector<Position> book;
    const auto decision = evaluate(book, 3750.0, 3748.0, /*equity=*/-100.0);
    EXPECT_FALSE(decision.approved);
    EXPECT_NE(decision.reason.find("aggregate stop risk"), std::string::npos);
}

TEST(AggregateRisk, BothRulesCanBeDisabled)
{
    const std::vector<Position> book{ cfdPosition(3750.0, 3748.0) };
    const auto decision = evaluateAggregateOpenRisk(
        book, MarketType::Cfd, "XAUUSD", Side::Buy, kLots, 3750.0, 0.0,
        kQuanto, 0.0, /*fraction=*/0.0, /*same_dir=*/0);
    EXPECT_TRUE(decision.approved);
}
