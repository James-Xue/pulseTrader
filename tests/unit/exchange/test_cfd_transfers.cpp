// test_cfd_transfers.cpp — external cash-flow parsing for the drawdown guard.
//
// The guard adjusts its baselines by the transfer delta observed between two
// equity snapshots. The window is bounded on both sides:
//   * after_s   — the last transfer already folded into the baselines
//   * through_s — conservative upper bound derived from the asset snapshot
//                 (same-second transfers are deferred to the next heartbeat)

#include "exchange/CfdTransfers.hpp"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

using namespace pulse::exchange;

namespace
{

nlohmann::json history()
{
    return nlohmann::json::parse(R"({
        "data": {
            "list": [
                {"asset": "USDT", "change": "-27.68", "time": 1796914263},
                {"asset": "USDT", "change": "5.5",    "time": 1796910488},
                {"asset": "USDT", "change": "41.18",  "time": 1796816772}
            ]
        }
    })");
}

} // namespace

TEST(CfdTransfers, SumsTheWindowInclusiveOfTheUpperBound)
{
    const auto delta = cfdTransferDelta(history(), 1796860800, 1796915000);
    ASSERT_TRUE(delta.has_value());
    EXPECT_NEAR(-22.18, delta->flow, 1e-9); // -27.68 + 5.5
    EXPECT_EQ(1796914263, delta->max_time_s);
}

TEST(CfdTransfers, ExcludesRowsAtOrBeforeTheLowerBound)
{
    // `after_s` is exclusive: the +5.5 at 1796910488 has already been applied.
    const auto delta = cfdTransferDelta(history(), 1796910488, 1796915000);
    ASSERT_TRUE(delta.has_value());
    EXPECT_NEAR(-27.68, delta->flow, 1e-9);
}

TEST(CfdTransfers, UpperBoundIsInclusive)
{
    // The +5.5 lands exactly on `through_s` and belongs to this window.
    const auto delta = cfdTransferDelta(history(), 1796860800, 1796910488);
    ASSERT_TRUE(delta.has_value());
    EXPECT_NEAR(5.5, delta->flow, 1e-9);
}

TEST(CfdTransfers, EmptyWindowYieldsZero)
{
    const auto delta = cfdTransferDelta(history(), 1796914263, 1796915000);
    ASSERT_TRUE(delta.has_value());
    EXPECT_DOUBLE_EQ(0.0, delta->flow);
    EXPECT_EQ(0, delta->max_time_s);
}

TEST(CfdTransfers, NullListIsAnEmptyHistoryNotMalformed)
{
    // Gate documents {"data":{"list":null}} for an empty TradFi list. This
    // must be a successful zero delta: treating it as malformed would make
    // the caller skip drawdown evaluation forever on an account with no
    // transfers.
    const auto reply = nlohmann::json::parse(R"({"data": {"list": null}})");
    const auto delta = cfdTransferDelta(reply, 0, 2000000000);
    ASSERT_TRUE(delta.has_value());
    EXPECT_DOUBLE_EQ(0.0, delta->flow);
}

TEST(CfdTransfers, EmptyArrayIsZero)
{
    const auto reply = nlohmann::json::parse(R"({"data": {"list": []}})");
    const auto delta = cfdTransferDelta(reply, 0, 2000000000);
    ASSERT_TRUE(delta.has_value());
    EXPECT_DOUBLE_EQ(0.0, delta->flow);
}

TEST(CfdTransfers, MissingDataOrNonArrayListReturnsNullopt)
{
    EXPECT_FALSE(cfdTransferDelta(nlohmann::json::parse("{}"), 0, 1)
                     .has_value());
    EXPECT_FALSE(cfdTransferDelta(nlohmann::json::parse(R"({"data": {}})"), 0, 1)
                     .has_value());
    EXPECT_FALSE(cfdTransferDelta(
                     nlohmann::json::parse(R"({"data": {"list": 3}})"), 0, 1)
                     .has_value());
}

TEST(CfdTransfers, AcceptsNumericChangeAndMissingAsset)
{
    const auto reply = nlohmann::json::parse(R"({
        "data": {"list": [
            {"change": 5.0,  "time": 100},
            {"change": -2.5, "time": 101}
        ]}
    })");

    const auto delta = cfdTransferDelta(reply, 0, 200);
    ASSERT_TRUE(delta.has_value());
    EXPECT_DOUBLE_EQ(2.5, delta->flow);
    EXPECT_EQ(101, delta->max_time_s);
}

TEST(CfdTransfers, IgnoresOtherAssetsAndJunkRows)
{
    const auto reply = nlohmann::json::parse(R"({
        "data": {"list": [
            {"asset": "BTC",  "change": "0.5", "time": 100},
            "not-an-object",
            {"asset": "USDT", "change": true,  "time": 100},
            {"asset": "USDT", "change": "1.5", "time": 100}
        ]}
    })");

    const auto delta = cfdTransferDelta(reply, 0, 200);
    ASSERT_TRUE(delta.has_value());
    EXPECT_DOUBLE_EQ(1.5, delta->flow);
}
