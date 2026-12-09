// test_sim_seed.cpp — first-run live-balance seed parsing.
//
// The seed is permanent: it runs once, and PaperAccountStore persists the
// result. These tests pin the rule that a PARTIAL live snapshot (one REST leg
// failed) must be rejected as a whole, because seeding a missing leg as zero
// would silently open the simulated account with no money.

#include "control/SimAccountRuntime.hpp"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

using namespace pulse::control;

namespace
{

nlohmann::json fullSnapshot()
{
    return nlohmann::json{
        { "available", true },
        { "total", 12.5 }, // futures wallet (top-level, see EngineServices)
        { "spot", { { "total", 0.25 }, { "available", 0.25 } } },
        { "cfd", { { "total", 71.18 }, { "available", 71.18 } } },
    };
}

} // namespace

TEST(SimSeedTest, ReadsAllThreeLegs)
{
    const auto seed = seedBalancesFromAccountJson(fullSnapshot());

    ASSERT_TRUE(seed.has_value());
    EXPECT_DOUBLE_EQ(0.25, seed->spot_usdt);
    EXPECT_DOUBLE_EQ(12.5, seed->futures_usdt);
    EXPECT_DOUBLE_EQ(71.18, seed->cfd_usdt);
}

TEST(SimSeedTest, MissingLegIsRejectedInsteadOfSeedingZero)
{
    // CFD REST failed: account() omits the "cfd" object. Treating that as a
    // zero balance would log a successful live seed and persist it.
    auto no_cfd = fullSnapshot();
    no_cfd.erase("cfd");
    EXPECT_FALSE(seedBalancesFromAccountJson(no_cfd).has_value());

    auto no_spot = fullSnapshot();
    no_spot.erase("spot");
    EXPECT_FALSE(seedBalancesFromAccountJson(no_spot).has_value());

    // Futures REST failed: the futures fields (including top-level total and
    // the "available" flag) stay absent/false.
    auto no_futures = fullSnapshot();
    no_futures["available"] = false;
    no_futures.erase("total");
    EXPECT_FALSE(seedBalancesFromAccountJson(no_futures).has_value());
}

TEST(SimSeedTest, MalformedFieldDegradesToFallback)
{
    auto snapshot = fullSnapshot();
    snapshot["cfd"]["total"] = "not-a-number";
    EXPECT_FALSE(seedBalancesFromAccountJson(snapshot).has_value());
}

TEST(SimSeedTest, NegativeBalanceIsRejected)
{
    auto snapshot = fullSnapshot();
    snapshot["spot"]["total"] = -1.0;
    EXPECT_FALSE(seedBalancesFromAccountJson(snapshot).has_value());
}

TEST(SimSeedTest, ZeroBalancesAreLegitimate)
{
    // An empty real account mirrors as an empty simulated account; the
    // presence checks distinguish "read as zero" from "query failed".
    auto empty = fullSnapshot();
    empty["total"] = 0.0;
    empty["spot"]["total"] = 0.0;
    empty["cfd"]["total"] = 0.0;

    const auto seed = seedBalancesFromAccountJson(empty);
    ASSERT_TRUE(seed.has_value());
    EXPECT_DOUBLE_EQ(0.0, seed->spot_usdt);
    EXPECT_DOUBLE_EQ(0.0, seed->futures_usdt);
    EXPECT_DOUBLE_EQ(0.0, seed->cfd_usdt);
}
