// test_drawdown_state.cpp — persistence of the LIVE drawdown baselines.
//
// The live guard had no persisted state, so every restart re-armed the daily
// baseline on the first post-restart heartbeat (2026-12-10: 65.38 instead of
// the day's ~60). These tests pin the reader/writer contract and the
// same-day restart behaviour.

#include "risk/DrawdownGuard.hpp"
#include "risk/DrawdownStateStore.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

using namespace pulse;
using namespace pulse::risk;

namespace
{

/// Unique per-process state file with RAII cleanup (removed even when an
/// assertion fails or the test aborts early).
class TempPath
{
  public:
    explicit TempPath(const std::string &name)
    {
        static std::atomic<unsigned long> sequence{ 0 };
        const std::string unique =
            name + "-" + std::to_string(::getpid()) + "-"
            + std::to_string(sequence.fetch_add(1));
        m_path = std::filesystem::temp_directory_path() / unique;
        cleanup();
    }
    ~TempPath() { cleanup(); }
    TempPath(const TempPath &) = delete;
    TempPath &operator=(const TempPath &) = delete;

    operator const std::filesystem::path &() const noexcept { return m_path; }
    [[nodiscard]] const std::filesystem::path &path() const noexcept
    {
        return m_path;
    }

  private:
    void cleanup()
    {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
        std::filesystem::remove(m_path.string() + ".tmp", ec);
    }

    std::filesystem::path m_path;
};

RiskConfig make_config()
{
    RiskConfig cfg;
    cfg.maxDailyDrawdown = 0.20;
    cfg.maxDrawdown = 0.40;
    return cfg;
}

void writeRaw(const std::filesystem::path &path, const std::string &body)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::ofstream out(path, std::ios::trunc);
    out << body;
}

} // namespace

TEST(DrawdownStateStore, MissingFileReturnsNullopt)
{
    const auto path = TempPath("pulse-dd-missing.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    EXPECT_FALSE(store.load().has_value());
}

TEST(DrawdownStateStore, RoundTripsTheBaselines)
{
    const auto path = TempPath("pulse-dd-roundtrip.json");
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
    const auto path = TempPath("pulse-dd-legs.json");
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
    const auto path = TempPath("pulse-dd-legacy.json");
    {
        std::ofstream out(path.path(), std::ios::trunc);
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
    const auto path = TempPath("pulse-dd-badlegs.json");
    for (const char *json :
         { R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":7})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":"spot"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":""})" })
    {
        {
            std::ofstream out(path.path(), std::ios::trunc);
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
    const auto path = TempPath("pulse-dd-invalid.json");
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
    const auto path = TempPath("pulse-dd-malformed.json");
    {
        std::ofstream out(path.path(), std::ios::trunc);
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
    const auto path = TempPath("pulse-dd-sameday.json");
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
    const auto path = TempPath("pulse-dd-staleday.json");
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

// ---------------------------------------------------------------------------
// Requirement #29 — persist halt/latch state across restarts.
// ---------------------------------------------------------------------------

TEST(DrawdownStateStore, RoundTripsHaltLatchFields)
{
    const auto path = TempPath("pulse-dd-halt-roundtrip.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    DrawdownState halted{ 20797, 87.68, 59.88, 1796910488, "futures+cfd" };
    halted.halted = true;
    halted.halt_reason = static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    halted.halted_at_s = 1796910999;
    ASSERT_TRUE(store.save(halted));

    const auto loaded = store.load();
    ASSERT_TRUE(loaded.has_value());
    EXPECT_TRUE(loaded->halted);
    EXPECT_EQ(3007u, loaded->halt_reason);
    EXPECT_EQ(1796910999, loaded->halted_at_s);
    EXPECT_TRUE(loaded->hasBaselines());
    EXPECT_DOUBLE_EQ(87.68, loaded->peak_equity);
    EXPECT_DOUBLE_EQ(59.88, loaded->daily_start_equity);
    EXPECT_EQ("futures+cfd", loaded->legs);

    // An unhalted round-trip carries canonical zero reason/timestamp.
    DrawdownState unhalted = halted;
    unhalted.halted = false;
    unhalted.halt_reason = static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    unhalted.halted_at_s = 12345;
    ASSERT_TRUE(store.save(unhalted));

    const auto loaded_clear = store.load();
    ASSERT_TRUE(loaded_clear.has_value());
    EXPECT_FALSE(loaded_clear->halted);
    EXPECT_EQ(0u, loaded_clear->halt_reason);
    EXPECT_EQ(0, loaded_clear->halted_at_s);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, LegacyFileWithoutHaltFieldsLoadsNotHalted)
{
    const auto path = TempPath("pulse-dd-legacy-v1.json");
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"flow_applied_through_s":1796910488,)"
             R"("legs":"futures+cfd"})");

    const DrawdownStateStore store(path);
    const auto result = store.loadDetailed();
    ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
    ASSERT_TRUE(result.state.has_value());
    EXPECT_FALSE(result.state->halted);
    EXPECT_EQ(0u, result.state->halt_reason);
    EXPECT_EQ(0, result.state->halted_at_s);
    EXPECT_TRUE(result.state->hasBaselines());

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, LoadDetailedDistinguishesMissingAndCorrupt)
{
    const auto missing_path = TempPath("pulse-dd-req29-missing.json");
    std::error_code ec;
    std::filesystem::remove(missing_path, ec);
    {
        const DrawdownStateStore store(missing_path);
        const auto result = store.loadDetailed();
        EXPECT_EQ(DrawdownLoadStatus::Missing, result.status);
        EXPECT_FALSE(result.state.has_value());
        EXPECT_FALSE(store.load().has_value());
    }

    const auto path = TempPath("pulse-dd-req29-corrupt.json");
    for (const char *json :
         { R"({ this is not json",
           R"([1,2,3])",
           R"({"utc_day":20797,"peak_equity":0,"daily_start_equity":0,)"
           R"("legs":"cfd"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":"spot"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halted":"yes"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halt_reason":-1})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halt_reason":"3007"})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halt_reason":3007.5})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halted_at_s":-5})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"halted_at_s":true})",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":-1})",
           R"({"utc_day":-1,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":"cfd"})",
           R"({"utc_day":-1,"peak_equity":0,"daily_start_equity":0,)"
           R"("halted":true})",
           R"({"utc_day":-1,"peak_equity":0,"daily_start_equity":0,)"
           R"("halted":true,"legs":"spot"})" })
    {
        writeRaw(path, json);
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        EXPECT_EQ(DrawdownLoadStatus::Corrupt, result.status) << json;
        EXPECT_FALSE(result.state.has_value()) << json;
        EXPECT_FALSE(store.load().has_value()) << json;
    }

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, HaltOnlyStateWithoutBaselinesRoundTrips)
{
    const auto path = TempPath("pulse-dd-halt-only.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    DrawdownState state;
    state.utc_day = -1;
    state.peak_equity = 0.0;
    state.daily_start_equity = 0.0;
    state.flow_applied_through_s = 0;
    state.legs = "cfd";
    state.halted = true;
    state.halt_reason = static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    state.halted_at_s = 1796910999;
    EXPECT_FALSE(state.hasBaselines());
    ASSERT_TRUE(store.save(state));

    const auto result = store.loadDetailed();
    ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
    ASSERT_TRUE(result.state.has_value());
    EXPECT_FALSE(result.state->hasBaselines());
    EXPECT_TRUE(result.state->halted);
    EXPECT_EQ(3007u, result.state->halt_reason);
    EXPECT_EQ(1796910999, result.state->halted_at_s);
    EXPECT_EQ(-1, result.state->utc_day);
    EXPECT_EQ("cfd", result.state->legs);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, EmptyStateWithoutBaselinesRoundTripsNotHalted)
{
    const auto path = TempPath("pulse-dd-empty-v2.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    DrawdownState state;
    state.utc_day = 20797;
    state.peak_equity = 0.0;
    state.daily_start_equity = 0.0;
    state.flow_applied_through_s = 1234;
    state.legs = "cfd";
    state.halted = false;
    ASSERT_TRUE(store.save(state));

    const auto result = store.loadDetailed();
    ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
    ASSERT_TRUE(result.state.has_value());
    EXPECT_FALSE(result.state->hasBaselines());
    EXPECT_FALSE(result.state->halted);
    EXPECT_EQ(0u, result.state->halt_reason);
    EXPECT_EQ(0, result.state->halted_at_s);
    EXPECT_EQ(20797, result.state->utc_day);
    EXPECT_EQ(1234, result.state->flow_applied_through_s);

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, NoLegHaltLatchPersistsAndRestoresAcrossRestart)
{
    // Spot-only live profile: no mark-to-market leg is wired, so the guard
    // has no baselines yet. A manual halt must still persist and survive a
    // restart — the latch is wiring-independent (requirement #29).
    const auto path = TempPath("pulse-dd-noleg-halt.json");
    const DrawdownStateStore store(path);

    DrawdownGuard guard(make_config());
    guard.manualHalt(ErrorCode::ManualHalt);
    ASSERT_TRUE(guard.isHalted());
    EXPECT_EQ(-1, guard.dayKey());
    EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
    const std::string no_legs = drawdownLegsKey(false, false);
    ASSERT_TRUE(no_legs.empty());
    const DrawdownState halted_snapshot =
        snapshotDrawdownState(guard, /*flow_applied_through_s=*/0, no_legs);
    ASSERT_FALSE(halted_snapshot.hasBaselines());
    ASSERT_TRUE(store.save(halted_snapshot));

    {
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_TRUE(result.state->halted);
        EXPECT_EQ(static_cast<std::uint32_t>(ErrorCode::ManualHalt),
                  result.state->halt_reason);
        EXPECT_TRUE(result.state->legs.empty());
        EXPECT_FALSE(result.state->hasBaselines());
    }

    // Restart: the fresh no-leg guard starts halted (fail-closed), with no
    // baselines seeded, no leg mismatch and no corrupt-file fail-closed flag.
    DrawdownGuard restarted(make_config());
    const auto restored = restoreDrawdownGuard(
        store, restarted, /*futures_enabled=*/false, /*cfd_enabled=*/false);
    EXPECT_EQ(DrawdownLoadStatus::Ok, restored.status);
    EXPECT_TRUE(restored.halt_restored);
    EXPECT_FALSE(restored.baselines_seeded);
    EXPECT_FALSE(restored.legs_mismatch);
    EXPECT_FALSE(restored.corrupt_halted);
    EXPECT_TRUE(restarted.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, restarted.haltReason());
    EXPECT_DOUBLE_EQ(0.0, restarted.peakEquity());

    // Operator resume persists the cleared latch immediately (the same hook
    // path EngineServices::resumeTrading drives) so the next restart is
    // unhalted instead of keeping the old on-disk latch.
    restarted.clearHalt();
    ASSERT_TRUE(store.save(snapshotDrawdownState(
        restarted, /*flow_applied_through_s=*/0, no_legs)));

    DrawdownGuard resumed(make_config());
    const auto after_resume = restoreDrawdownGuard(
        store, resumed, /*futures_enabled=*/false, /*cfd_enabled=*/false);
    EXPECT_EQ(DrawdownLoadStatus::Ok, after_resume.status);
    EXPECT_FALSE(after_resume.halt_restored);
    EXPECT_FALSE(after_resume.corrupt_halted);
    EXPECT_FALSE(after_resume.baselines_seeded);
    EXPECT_FALSE(resumed.isHalted());
    EXPECT_EQ(ErrorCode::Ok, resumed.haltReason());
}

TEST(DrawdownStateStore, NoLegZeroBaselineLoadsExplicitNoneToken)
{
    const auto path = TempPath("pulse-dd-noleg-none.json");
    writeRaw(path,
             R"({"utc_day":-1,"peak_equity":0,"daily_start_equity":0,)"
             R"("flow_applied_through_s":0,"legs":"none","halted":true,)"
             R"("halt_reason":3007,"halted_at_s":222})");
    const DrawdownStateStore store(path);
    const auto result = store.loadDetailed();
    ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
    ASSERT_TRUE(result.state.has_value());
    EXPECT_TRUE(result.state->legs.empty());
    EXPECT_TRUE(result.state->halted);
    EXPECT_EQ(static_cast<std::uint32_t>(ErrorCode::ManualHalt),
              result.state->halt_reason);
    EXPECT_EQ(222, result.state->halted_at_s);

    DrawdownGuard guard(make_config());
    const auto restored = restoreDrawdownGuard(store, guard, false, false);
    EXPECT_TRUE(restored.halt_restored);
    EXPECT_FALSE(restored.baselines_seeded);
    EXPECT_FALSE(restored.legs_mismatch);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_EQ(222, guard.haltedAtS());
}

TEST(DrawdownStateStore, InconsistentHaltFieldsNormalizeFailClosed)
{
    const auto path = TempPath("pulse-dd-halt-normalize.json");

    // halted=false but a reason was recorded: never drop a recorded reason.
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"legs":"cfd","halted":false,)"
             R"("halt_reason":3007,"halted_at_s":123})");
    {
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_TRUE(result.state->halted);
        EXPECT_EQ(3007u, result.state->halt_reason);
        EXPECT_EQ(123, result.state->halted_at_s);
    }

    // halted=true without a reason: normalise to DrawdownLimitHit (3001).
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"legs":"cfd","halted":true,)"
             R"("halt_reason":0,"halted_at_s":456})");
    {
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_TRUE(result.state->halted);
        EXPECT_EQ(3001u, result.state->halt_reason);
        EXPECT_EQ(456, result.state->halted_at_s);
    }

    // halted=true with no reason key at all: same normalisation.
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"legs":"cfd","halted":true})");
    {
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_TRUE(result.state->halted);
        EXPECT_EQ(3001u, result.state->halt_reason);
    }

    // Unknown numeric codes are preserved (still halted).
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"legs":"cfd","halted":true,)"
             R"("halt_reason":4242,"halted_at_s":9})");
    {
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_TRUE(result.state->halted);
        EXPECT_EQ(4242u, result.state->halt_reason);
        EXPECT_EQ(9, result.state->halted_at_s);
    }

    // Unhalted with no reason: a stray timestamp is discarded.
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":87.68,)"
             R"("daily_start_equity":59.88,"legs":"cfd","halted":false,)"
             R"("halt_reason":0,"halted_at_s":999})");
    {
        const DrawdownStateStore store(path);
        const auto result = store.loadDetailed();
        ASSERT_EQ(DrawdownLoadStatus::Ok, result.status);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_FALSE(result.state->halted);
        EXPECT_EQ(0u, result.state->halt_reason);
        EXPECT_EQ(0, result.state->halted_at_s);
    }

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, SaveCanonicalizesUnhaltedAndRejectsBadHaltFields)
{
    const auto path = TempPath("pulse-dd-halt-save.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);

    // Unhalted save strips stale halt fields.
    DrawdownState state{ 20797, 87.68, 59.88, 0, "cfd" };
    state.halted = false;
    state.halt_reason = 3007;
    state.halted_at_s = 123;
    ASSERT_TRUE(store.save(state));
    {
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_FALSE(loaded->halted);
        EXPECT_EQ(0u, loaded->halt_reason);
        EXPECT_EQ(0, loaded->halted_at_s);
    }

    // Halted save fills in the default DrawdownLimitHit reason.
    state.halted = true;
    state.halt_reason = 0;
    state.halted_at_s = 77;
    ASSERT_TRUE(store.save(state));
    {
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_TRUE(loaded->halted);
        EXPECT_EQ(3001u, loaded->halt_reason);
        EXPECT_EQ(77, loaded->halted_at_s);
    }

    std::filesystem::remove(path, ec);

    // Rejected writes: negative timestamp, invalid zero-baseline day,
    // invalid legs, and the preserved legacy baseline rules.
    DrawdownState bad = state;
    bad.halted_at_s = -1;
    EXPECT_FALSE(store.save(bad));

    DrawdownState zero_day{ -2, 0.0, 0.0, 0, "cfd" };
    EXPECT_FALSE(store.save(zero_day));

    // Zero-baseline v2 states accept no-leg wiring ("" or "none"): the halt
    // latch is wiring-independent and must persist on spot-only stacks too.
    DrawdownState zero_no_legs{ -1, 0.0, 0.0, 0, "" };
    zero_no_legs.halted = true;
    zero_no_legs.halt_reason =
        static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    EXPECT_TRUE(store.save(zero_no_legs));
    {
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_FALSE(loaded->hasBaselines());
        EXPECT_TRUE(loaded->halted);
        EXPECT_TRUE(loaded->legs.empty());
    }
    std::filesystem::remove(path, ec);

    DrawdownState zero_none_token{ -1, 0.0, 0.0, 0, "none" };
    EXPECT_TRUE(store.save(zero_none_token));
    {
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_FALSE(loaded->hasBaselines());
        EXPECT_TRUE(loaded->legs.empty());
    }
    std::filesystem::remove(path, ec);

    DrawdownState zero_spot_legs{ -1, 0.0, 0.0, 0, "spot" };
    EXPECT_FALSE(store.save(zero_spot_legs));

    EXPECT_FALSE(store.save(DrawdownState{ 20797, 0.0, 59.88, 0, "cfd" }));
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, -1.0, 0, "cfd" }));
    EXPECT_FALSE(store.save(DrawdownState{ -1, 87.68, 59.88, 0, "cfd" }));
    // Positive baselines still require a real mark-to-market leg basis.
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, 59.88, 0, "" }));
    EXPECT_FALSE(store.save(DrawdownState{ 20797, 87.68, 59.88, 0, "none" }));
}

TEST(DrawdownStateStore, RestoreDrawdownGuardMissingAndNotHalted)
{
    const auto path = TempPath("pulse-dd-restore-missing.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    DrawdownGuard guard(make_config());
    const auto result =
        restoreDrawdownGuard(store, guard, /*futures_enabled=*/true,
                             /*cfd_enabled=*/true);

    EXPECT_EQ(DrawdownLoadStatus::Missing, result.status);
    EXPECT_FALSE(result.state.has_value());
    EXPECT_FALSE(result.baselines_seeded);
    EXPECT_FALSE(result.halt_restored);
    EXPECT_FALSE(result.corrupt_halted);
    EXPECT_FALSE(result.legs_mismatch);
    EXPECT_FALSE(guard.isHalted());
    EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
}

TEST(DrawdownStateStore, RestoreDrawdownGuardHaltedSeedsAndRestoresLatch)
{
    const auto path = TempPath("pulse-dd-restore-halted.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const auto day = utcDayNumber();
    const DrawdownStateStore store(path);
    DrawdownState state{ day, 87.68, 82.18, 1796910488, "futures+cfd" };
    state.halted = true;
    state.halt_reason = static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    state.halted_at_s = 1796910999;
    ASSERT_TRUE(store.save(state));

    DrawdownGuard guard(make_config());
    const auto result = restoreDrawdownGuard(store, guard, true, true);

    EXPECT_EQ(DrawdownLoadStatus::Ok, result.status);
    ASSERT_TRUE(result.state.has_value());
    EXPECT_TRUE(result.baselines_seeded);
    EXPECT_TRUE(result.halt_restored);
    EXPECT_FALSE(result.corrupt_halted);
    EXPECT_FALSE(result.legs_mismatch);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_EQ(1796910999, guard.haltedAtS());
    EXPECT_DOUBLE_EQ(87.68, guard.peakEquity());
    EXPECT_DOUBLE_EQ(82.18, guard.dailyStartEquity());
    EXPECT_EQ(day, guard.dayKey());

    // A non-breach snapshot after restore leaves the latch latched.
    guard.updateEquity(87.00, day);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, RestoreDrawdownGuardCorruptFileHaltsFailClosed)
{
    const auto path = TempPath("pulse-dd-restore-corrupt.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    for (const char *json :
         { R"({)", R"({ this is not json",
           R"({"utc_day":20797,"peak_equity":87.68,)"
           R"("daily_start_equity":59.88,"legs":"spot"})" })
    {
        writeRaw(path, json);
        const DrawdownStateStore store(path);
        DrawdownGuard guard(make_config());
        const auto result = restoreDrawdownGuard(store, guard, true, true);

        EXPECT_EQ(DrawdownLoadStatus::Corrupt, result.status) << json;
        EXPECT_FALSE(result.state.has_value()) << json;
        EXPECT_FALSE(result.baselines_seeded) << json;
        EXPECT_FALSE(result.halt_restored) << json;
        EXPECT_TRUE(result.corrupt_halted) << json;
        EXPECT_TRUE(guard.isHalted()) << json;
        EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason()) << json;
        EXPECT_EQ(0, guard.haltedAtS()) << json;
        EXPECT_DOUBLE_EQ(0.0, guard.peakEquity()) << json;
        EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown()) << json;
    }

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, RestoreDrawdownGuardLegsMismatchStillRestoresHalt)
{
    const auto path = TempPath("pulse-dd-restore-legs-mismatch.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    DrawdownState state{ 20797, 87.68, 59.88, 0, "futures+cfd" };
    state.halted = true;
    state.halt_reason =
        static_cast<std::uint32_t>(ErrorCode::DrawdownLimitHit);
    state.halted_at_s = 111;
    ASSERT_TRUE(store.save(state));

    DrawdownGuard guard(make_config());
    const auto result = restoreDrawdownGuard(
        store, guard, /*futures_enabled=*/false, /*cfd_enabled=*/true);

    EXPECT_EQ(DrawdownLoadStatus::Ok, result.status);
    EXPECT_FALSE(result.baselines_seeded);
    EXPECT_TRUE(result.legs_mismatch);
    EXPECT_TRUE(result.halt_restored);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_EQ(111, guard.haltedAtS());
    // Baselines were NOT seeded on a leg mismatch.
    EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
    EXPECT_DOUBLE_EQ(0.0, guard.dailyStartEquity());

    // A non-halted mismatched state restores nothing.
    state.halted = false;
    state.halt_reason = 0;
    state.halted_at_s = 0;
    ASSERT_TRUE(store.save(state));
    DrawdownGuard guard2(make_config());
    const auto result2 = restoreDrawdownGuard(
        store, guard2, /*futures_enabled=*/false, /*cfd_enabled=*/true);
    EXPECT_TRUE(result2.legs_mismatch);
    EXPECT_FALSE(result2.baselines_seeded);
    EXPECT_FALSE(result2.halt_restored);
    EXPECT_FALSE(guard2.isHalted());
    EXPECT_DOUBLE_EQ(0.0, guard2.peakEquity());

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, RestoreDrawdownGuardHaltOnlyAndLegacyFollowerCfds)
{
    const auto path = TempPath("pulse-dd-restore-haltonly.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    // Halt-only v2 state (manual halt before any baseline) restores the
    // latch on any wiring, with no baselines seeded and no leg mismatch.
    const DrawdownStateStore store(path);
    DrawdownState halt_only;
    halt_only.utc_day = -1;
    halt_only.peak_equity = 0.0;
    halt_only.daily_start_equity = 0.0;
    halt_only.legs = "cfd";
    halt_only.halted = true;
    halt_only.halt_reason =
        static_cast<std::uint32_t>(ErrorCode::ManualHalt);
    halt_only.halted_at_s = 123;
    ASSERT_TRUE(store.save(halt_only));
    {
        DrawdownGuard guard(make_config());
        const auto result = restoreDrawdownGuard(store, guard, true, true);
        EXPECT_EQ(DrawdownLoadStatus::Ok, result.status);
        EXPECT_TRUE(result.halt_restored);
        EXPECT_FALSE(result.baselines_seeded);
        EXPECT_FALSE(result.legs_mismatch);
        EXPECT_FALSE(result.corrupt_halted);
        EXPECT_TRUE(guard.isHalted());
        EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
        EXPECT_EQ(123, guard.haltedAtS());
        EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
    }

    // Legacy CFD-only follower file (no legs key): accepted by the follower
    // (accept_legacy_empty_legs=true), rejected by a CFD-only primary wiring.
    writeRaw(path,
             R"({"utc_day":20797,"peak_equity":60.27,)"
             R"("daily_start_equity":60.27,"flow_applied_through_s":0})");
    {
        DrawdownGuard follower_guard(make_config());
        const auto follower = restoreDrawdownGuard(
            store, follower_guard, /*futures_enabled=*/false,
            /*cfd_enabled=*/true, /*accept_legacy_empty_legs=*/true);
        EXPECT_TRUE(follower.baselines_seeded);
        EXPECT_FALSE(follower.legs_mismatch);
        EXPECT_FALSE(follower.halt_restored);
        EXPECT_DOUBLE_EQ(60.27, follower_guard.peakEquity());

        DrawdownGuard primary_guard(make_config());
        const auto primary = restoreDrawdownGuard(
            store, primary_guard, /*futures_enabled=*/false,
            /*cfd_enabled=*/true, /*accept_legacy_empty_legs=*/false);
        EXPECT_FALSE(primary.baselines_seeded);
        EXPECT_TRUE(primary.legs_mismatch);
        EXPECT_DOUBLE_EQ(0.0, primary_guard.peakEquity());

        DrawdownGuard two_leg_guard(make_config());
        const auto two_leg = restoreDrawdownGuard(
            store, two_leg_guard, /*futures_enabled=*/true,
            /*cfd_enabled=*/true);
        EXPECT_TRUE(two_leg.baselines_seeded);
        EXPECT_DOUBLE_EQ(60.27, two_leg_guard.peakEquity());
    }

    std::filesystem::remove(path, ec);
}

TEST(DrawdownStateStore, AutoHaltRoundTripThenResumePersists)
{
    const auto path = TempPath("pulse-dd-autohalt.json");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const DrawdownStateStore store(path);
    const auto day = utcDayNumber();

    // 1. Auto-halt on a daily drawdown breach and persist it.
    DrawdownGuard guard(make_config());
    guard.seedEquity(10000.0, 10000.0, day);
    guard.updateEquity(7500.0, day); // 25% daily DD > 20% threshold.
    ASSERT_TRUE(guard.isHalted());
    ASSERT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_GT(guard.haltedAtS(), 0);
    ASSERT_TRUE(store.save(
        snapshotDrawdownState(guard, /*flow_applied_through_s=*/0,
                              "futures+cfd")));

    // 2. Restart: a fresh guard restores the auto-halt + baselines.
    DrawdownGuard restarted(make_config());
    const auto restored = restoreDrawdownGuard(store, restarted, true, true);
    EXPECT_TRUE(restored.baselines_seeded);
    EXPECT_TRUE(restored.halt_restored);
    EXPECT_TRUE(restarted.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, restarted.haltReason());
    EXPECT_EQ(guard.haltedAtS(), restarted.haltedAtS());
    EXPECT_DOUBLE_EQ(10000.0, restarted.peakEquity());
    EXPECT_DOUBLE_EQ(10000.0, restarted.dailyStartEquity());

    // 3. Operator resume persists immediately; a second restart is unhalted
    //    and keeps the restored baselines.
    restarted.clearHalt();
    ASSERT_TRUE(store.save(
        snapshotDrawdownState(restarted, /*flow_applied_through_s=*/0,
                              "futures+cfd")));

    DrawdownGuard resumed(make_config());
    const auto after_resume = restoreDrawdownGuard(store, resumed, true, true);
    EXPECT_TRUE(after_resume.baselines_seeded);
    EXPECT_FALSE(after_resume.halt_restored);
    EXPECT_FALSE(after_resume.corrupt_halted);
    EXPECT_FALSE(resumed.isHalted());
    EXPECT_DOUBLE_EQ(10000.0, resumed.peakEquity());
    EXPECT_DOUBLE_EQ(10000.0, resumed.dailyStartEquity());

    std::filesystem::remove(path, ec);
}
