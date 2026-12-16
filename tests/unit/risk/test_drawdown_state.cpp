// test_drawdown_state.cpp — persistence of the LIVE drawdown baselines.
//
// The live guard had no persisted state, so every restart re-armed the daily
// baseline on the first post-restart heartbeat (2026-12-10: 65.38 instead of
// the day's ~60). These tests pin the reader/writer contract and the
// same-day restart behaviour.

#include "risk/DrawdownGuard.hpp"
#include "risk/DrawdownStateStore.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace pulse;
using namespace pulse::risk;

namespace
{

std::filesystem::path tempPath(const std::string &name)
{
    return std::filesystem::temp_directory_path() / name;
}

RiskConfig make_config()
{
    RiskConfig cfg;
    cfg.maxDailyDrawdown = 0.20;
    cfg.maxDrawdown = 0.40;
    return cfg;
}

} // namespace

TEST(DrawdownStateStore, MissingFileReturnsNullopt)
{
    const auto path = tempPath("pulse-dd-missing.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    EXPECT_FALSE(store.load().has_value());
}

TEST(DrawdownStateStore, RoundTripsTheBaselines)
{
    const auto path = tempPath("pulse-dd-roundtrip.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    const DrawdownState state{ 20797, 87.68, 59.88, 1796910488,
                               "futures+cfd" };
    ASSERT_TRUE(store.save(state));

    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(state.utc_day, loaded->utc_day);
    EXPECT_DOUBLE_EQ(state.peak_equity, loaded->peak_equity);
    EXPECT_DOUBLE_EQ(state.daily_start_equity, loaded->daily_start_equity);
    EXPECT_EQ(state.flow_applied_through_s,
              loaded->flow_applied_through_s);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownLegs, KeyNamesEveryWiringCombination)
{
    EXPECT_EQ("futures+cfd", drawdownLegsKey(true, true));
    EXPECT_EQ("futures", drawdownLegsKey(true, false));
    EXPECT_EQ("cfd", drawdownLegsKey(false, true));
    EXPECT_EQ("", drawdownLegsKey(false, false));
}

TEST(DrawdownLegs, MatchingKeyIsRequiredForExplicitBases)
{
    // A baseline summed from futures + CFD must not seed CFD-only equity:
    // the leg-set change would read as a sudden drop and can trip the
    // breaker on the next heartbeat.
    EXPECT_TRUE(drawdownLegsMatch(drawdownLegsKey(false, true), false, true));
    EXPECT_FALSE(drawdownLegsMatch(drawdownLegsKey(true, true), false, true));
    EXPECT_FALSE(drawdownLegsMatch(drawdownLegsKey(false, true), true, true));
    EXPECT_FALSE(drawdownLegsMatch(drawdownLegsKey(false, false), false, true));

    // Legacy files (no legs field) were written by the two-leg implementation,
    // so they match only the two-leg wiring.
    EXPECT_TRUE(drawdownLegsMatch("", true, true));
    EXPECT_FALSE(drawdownLegsMatch("", false, true));
    EXPECT_FALSE(drawdownLegsMatch("", true, false));

    // No mark-to-market leg wired: never seed from any stored basis.
    EXPECT_FALSE(drawdownLegsMatch("", false, false));
    EXPECT_FALSE(drawdownLegsMatch("futures+cfd", false, false));
}

TEST(DrawdownStateStore, RoundTripsTheLegsKey)
{
    const auto path = tempPath("pulse-dd-legs.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    ASSERT_TRUE(store.save(DrawdownState{
        20797, 60.27, 60.27, 1796910488, drawdownLegsKey(false, true) }));

    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ("cfd", loaded->legs);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, LegacyFileWithoutLegsLoadsAsUnknown)
{
    const auto path = tempPath("pulse-dd-legacy.json");
    {
        std::ofstream out(path, std::ios::trunc);
        out << R"({"utc_day":20797,"peak_equity":87.68,)"
               R"("daily_start_equity":59.88,"flow_applied_through_s":0})";
    }

    const DrawdownStateStore store(path);
    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    EXPECT_TRUE(loaded->legs.empty());
    // Legacy files were summed from both legs: they seed a two-leg wiring
    // only, never a CFD-only one.
    EXPECT_TRUE(drawdownLegsMatch(loaded->legs, true, true));
    EXPECT_FALSE(drawdownLegsMatch(loaded->legs, false, true));

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, RejectsUnknownLegsField)
{
    const auto path = tempPath("pulse-dd-badlegs.json");
    for (const char *json :
         { R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":7})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":"spot"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":""})" })
    {
        {
            std::ofstream out(path, std::ios::trunc);
            out << json;
        }
        const DrawdownStateStore store(path);
        EXPECT_FALSE(store.load().has_value()) << json;
    }

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, RejectsInvalidBaselines)
{
    const auto path = tempPath("pulse-dd-invalid.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    // Zero/negative baselines would make the next snapshot read as a total
    // loss; the writer must refuse them outright.
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 0.0, 59.88, 0, "cfd" }));
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, -1.0, 0, "cfd" }));
    EXPECT_FALSE(store.save(DrawdownState{ -1, 87.68, 59.88, 0, "cfd" }));
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, 59.88, -5, "cfd" }));
    EXPECT_FALSE(std::filesystem::exists(path));

    // The leg basis is mandatory for every new state file.
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, 59.88, 0, "" }));
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, 59.88, 0, "spot" }));
}

TEST(DrawdownStateStore, MalformedFileReturnsNullopt)
{
    const auto path = tempPath("pulse-dd-malformed.json");
    {
        std::ofstream out(path, std::ios::trunc);
        out << "{ this is not json";
    }

    const DrawdownStateStore store(path);
    EXPECT_FALSE(store.load().has_value());

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, SameDayStateKeepsTheDailyBaselineAfterRestart)
{
    // A restart must not re-arm the daily baseline on the restart equity.
    // Feed a snapshot BELOW the restored daily start (70.00 vs 82.18): if the
    // seed were lost and the baseline became 70.00, the drawdown would read
    // 0; with the restored seed it must read (82.18 - 70.00) / 82.18.
    const auto path = tempPath("pulse-dd-sameday.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const auto day = utcDayNumber();
    const DrawdownStateStore store(path);
    ASSERT_TRUE(store.save(DrawdownState{ day, 87.68, 82.18, 1796910488,
                                          "futures+cfd" }));

    DrawdownGuard guard(make_config());
    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(day, loaded->utc_day);
    guard.seedEquity(loaded->peak_equity, loaded->daily_start_equity,
                     loaded->utc_day);

    guard.updateEquity(70.00, day);

    EXPECT_FALSE(guard.isHalted());
    EXPECT_NEAR((82.18 - 70.00) / 82.18, guard.dailyDrawdown(), 1e-9);
    EXPECT_NEAR((87.68 - 70.00) / 87.68, guard.maxDrawdown(), 1e-9);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, StaleDaySeedRollsTheDailyBaseline)
{
    // The peak is continuous across days; the daily baseline is not. A state
    // from yesterday must seed the peak and let the first snapshot of today
    // roll the daily start, without re-seeding or tripping the peak breaker.
    const auto path = tempPath("pulse-dd-staleday.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const auto today = utcDayNumber();
    const DrawdownStateStore store(path);
    ASSERT_TRUE(store.save(DrawdownState{ today - 1, 60.00, 90.00, 0,
                                          "futures+cfd" }));

    DrawdownGuard guard(make_config());
    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    guard.seedEquity(loaded->peak_equity, loaded->daily_start_equity,
                     loaded->utc_day);

    guard.updateEquity(60.00, today);

    EXPECT_EQ(today, guard.dayKey());
    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown());
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());

    std::filesystem::remove(path, ec);
}
