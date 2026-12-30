// test_drawdown_guard.cpp — Unit tests for DrawdownGuard (Layer 7 Risk Management)

#include "logging/Logger.hpp"
#include "risk/DrawdownGuard.hpp"

#include <gtest/gtest.h>

#include <spdlog/sinks/base_sink.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::risk;

static RiskConfig make_config(double max_daily = 0.02, double max_dd = 0.05)
{
    RiskConfig cfg;
    cfg.maxDailyDrawdown = max_daily;
    cfg.maxDrawdown = max_dd;
    return cfg;
}

/// Profit-first transfer policy (2026-12-14 operator decision): a withdrawal
/// consumes the day's profit before it reduces principal.
static RiskConfig make_profit_first_config(double max_daily = 0.20,
                                           double max_dd = 0.40)
{
    auto cfg = make_config(max_daily, max_dd);
    cfg.drawdownFlowPolicy = DrawdownFlowPolicy::ProfitFirst;
    return cfg;
}

namespace
{

/// Captures records emitted by the shared "risk" spdlog logger while it is
/// attached, so tests can assert which halt lines were emitted and how often.
/// The logger's previous level and sink list are restored on scope exit.
class ScopedRiskLogCapture
{
  public:
    struct Entry
    {
        spdlog::level::level_enum level;
        std::string payload;
    };

    class Sink final : public spdlog::sinks::base_sink<std::mutex>
    {
      public:
        std::vector<Entry> entries;

      protected:
        void sink_it_(const spdlog::details::log_msg &msg) override
        {
            entries.push_back(Entry{ msg.level,
                std::string(msg.payload.data(), msg.payload.size()) });
        }

        void flush_() override {}
    };

    ScopedRiskLogCapture()
        : m_logger(pulse::logging::Logger::get("risk"))
        , m_sink(std::make_shared<Sink>())
        , m_previousLevel(m_logger->level())
    {
        m_logger->sinks().push_back(m_sink);
        m_logger->set_level(spdlog::level::warn);
    }

    ~ScopedRiskLogCapture()
    {
        auto &sinks = m_logger->sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), m_sink), sinks.end());
        m_logger->set_level(m_previousLevel);
    }

    ScopedRiskLogCapture(const ScopedRiskLogCapture &) = delete;
    ScopedRiskLogCapture &operator=(const ScopedRiskLogCapture &) = delete;

    void clear() { m_sink->entries.clear(); }

    void setLevel(spdlog::level::level_enum level) { m_logger->set_level(level); }

    [[nodiscard]] std::vector<Entry> warnings() const
    {
        std::vector<Entry> out;
        for (const auto &entry : m_sink->entries)
        {
            if (entry.level == spdlog::level::warn)
            {
                out.push_back(entry);
            }
        }
        return out;
    }

    [[nodiscard]] std::size_t countWarnings(const std::string &needle) const
    {
        const auto entries = warnings();
        return static_cast<std::size_t>(std::count_if(
            entries.begin(), entries.end(), [&needle](const Entry &entry)
            { return entry.payload.find(needle) != std::string::npos; }));
    }

    [[nodiscard]] std::size_t countAll(const std::string &needle) const
    {
        return static_cast<std::size_t>(std::count_if(
            m_sink->entries.begin(), m_sink->entries.end(),
            [&needle](const Entry &entry)
            { return entry.payload.find(needle) != std::string::npos; }));
    }

  private:
    std::shared_ptr<spdlog::logger> m_logger;
    std::shared_ptr<Sink> m_sink;
    spdlog::level::level_enum m_previousLevel;
};

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, DefaultNotHalted)
{
    DrawdownGuard guard(make_config());
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(ErrorCode::Ok, guard.haltReason());
}

TEST(DrawdownGuard, DefaultZeroDrawdown)
{
    DrawdownGuard guard(make_config());
    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown());
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
}

// ---------------------------------------------------------------------------
// Equity tracking
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, PeakEquityUpdatesOnNewHigh)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0);
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown()); // At peak, no drawdown.

    guard.updateEquity(11000.0);
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown()); // New peak, still no drawdown.
}

TEST(DrawdownGuard, DrawdownCalculatedFromPeak)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0); // Peak = 10000.
    guard.updateEquity(9500.0);  // DD = (10000 - 9500) / 10000 = 0.05.

    EXPECT_DOUBLE_EQ(0.05, guard.maxDrawdown());
}

TEST(DrawdownGuard, DrawdownDoesNotGoNegative)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0);
    guard.updateEquity(10500.0); // Above peak — drawdown should be 0.

    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
}

TEST(DrawdownGuard, SeedRestoresPeakAndDailyBaselines)
{
    // Paper mode persists both baselines; a restart must not reset them to
    // the first post-restart snapshot.
    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.seedEquity(10500.0, 10000.0);

    const auto day = std::chrono::duration_cast<std::chrono::hours>(
        std::chrono::system_clock::now().time_since_epoch()).count() / 24;
    guard.updateEquity(9500.0, day);

    EXPECT_NEAR(0.05, guard.dailyDrawdown(), 1e-9);
    EXPECT_NEAR((10500.0 - 9500.0) / 10500.0, guard.maxDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, SeedIgnoresInvalidValues)
{
    DrawdownGuard guard(make_config());
    guard.seedEquity(0.0, 10000.0);
    guard.seedEquity(10000.0, -1.0);

    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());
}

// ---------------------------------------------------------------------------
// Daily drawdown
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, DailyDrawdownTriggersHalt)
{
    DrawdownGuard guard(make_config(/*max_daily=*/0.02, 0.10));

    guard.updateEquity(10000.0); // Start of day: equity = 10000.
    EXPECT_FALSE(guard.isHalted());

    // Drop to 9700 — daily DD = (10000 - 9700) / 10000 = 0.03 > 0.02.
    guard.updateEquity(9700.0);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
}

TEST(DrawdownGuard, DailyDrawdownBelowThresholdDoesNotHalt)
{
    DrawdownGuard guard(make_config(/*max_daily=*/0.05, 0.10));

    guard.updateEquity(10000.0);
    guard.updateEquity(9600.0); // DD = 0.04 < 0.05.

    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, DailyDrawdownValue)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0);
    guard.updateEquity(9800.0); // DD = (10000 - 9800) / 10000 = 0.02.

    EXPECT_DOUBLE_EQ(0.02, guard.dailyDrawdown());
}

// ---------------------------------------------------------------------------
// Peak-to-valley drawdown
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, PeakDrawdownTriggersHalt)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0); // Peak = 10000.
    guard.updateEquity(10500.0); // Peak = 10500.
    EXPECT_FALSE(guard.isHalted());

    // Drop to 9900 — DD from peak = (10500 - 9900) / 10500 ≈ 0.0571 > 0.05.
    guard.updateEquity(9900.0);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
}

TEST(DrawdownGuard, RecoveryDoesNotClearHalt)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(9400.0); // DD = 0.06 > 0.05 — halted.
    EXPECT_TRUE(guard.isHalted());

    guard.updateEquity(10200.0); // Recovery — but halt persists.
    EXPECT_TRUE(guard.isHalted());
}

TEST(DrawdownGuard, PeakDrawdownBelowThresholdDoesNotHalt)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.10));

    guard.updateEquity(10000.0);
    guard.updateEquity(9100.0); // DD = 0.09 < 0.10.

    EXPECT_FALSE(guard.isHalted());
}

// ---------------------------------------------------------------------------
// Reset / Clear
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, ResetDailyResetsCounters)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0);
    guard.updateEquity(9500.0);
    guard.recordPnl(-500.0, "s1");

    guard.resetDaily();

    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown()); // daily_start now = 9500.
}

TEST(DrawdownGuard, ClearHaltResetsFlag)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(9400.0); // Triggers halt.
    EXPECT_TRUE(guard.isHalted());

    guard.clearHalt();
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(ErrorCode::Ok, guard.haltReason());
}

// ---------------------------------------------------------------------------
// Per-strategy PnL
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, RecordPnlAccumulatesPerStrategy)
{
    DrawdownGuard guard(make_config());

    guard.recordPnl(10.0, "scalper");
    guard.recordPnl(-5.0, "scalper");
    guard.recordPnl(20.0, "swing");

    // Internal state — verified through dailyDrawdown / behavior.
    // No direct accessor for per-strategy PnL (by design — it's internal).
    // But recordPnl should not crash and should accumulate correctly.
    EXPECT_FALSE(guard.isHalted());
}

// ---------------------------------------------------------------------------
// Manual halt (CLI/MCP circuit-breaker override)
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, ManualHaltSetsHaltState)
{
    DrawdownGuard guard(make_config());
    guard.manualHalt();
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
}

TEST(DrawdownGuard, ManualHaltWithCustomReason)
{
    DrawdownGuard guard(make_config());
    guard.manualHalt(ErrorCode::StopLossTriggered);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::StopLossTriggered, guard.haltReason());
}

TEST(DrawdownGuard, ClearHaltResumesAfterManualHalt)
{
    DrawdownGuard guard(make_config());
    guard.manualHalt();
    guard.clearHalt();
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(ErrorCode::Ok, guard.haltReason());
}

TEST(DrawdownGuard, RecordPnlDoesNotClearManualHalt)
{
    DrawdownGuard guard(make_config());
    guard.updateEquity(1000.0);
    guard.manualHalt();
    guard.recordPnl(50.0);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
}

TEST(DrawdownGuard, ManualHaltOverridesAfterClear)
{
    DrawdownGuard guard(make_config());
    guard.updateEquity(1000.0);
    // Trigger an automatic drawdown halt first.
    guard.updateEquity(900.0); // 10% peak-to-valley > 5% threshold
    EXPECT_TRUE(guard.isHalted());
    guard.clearHalt();
    EXPECT_FALSE(guard.isHalted());

    // Manual halt works after clearing.
    guard.manualHalt();
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
}

// ---------------------------------------------------------------------------
// UTC day roll (audit B2, 2026-11-13): the daily baseline must reset at the
// UTC day boundary, otherwise the "daily" limit becomes "since process start".
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, NewUtcDayRebasesDailyBaseline)
{
    DrawdownGuard guard(make_config());

    // Day 20000: a 3% drop breaches the 2% daily limit.
    guard.updateEquity(10000.0, 20000);
    guard.updateEquity(9700.0, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_NEAR(0.03, guard.dailyDrawdown(), 1e-9);

    // Operator clears the halt; the next UTC day starts from the new equity.
    guard.clearHalt();
    guard.updateEquity(9700.0, 20001);
    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown());
    EXPECT_FALSE(guard.isHalted());

    // A further 1% drop on the new day is below the 2% daily limit.
    // Peak-to-valley is 3.97%, still below the 5% limit.
    guard.updateEquity(9603.0, 20001);
    EXPECT_NEAR(0.01, guard.dailyDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, SameUtcDayDoesNotRebase)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(10000.0, 20000);
    guard.updateEquity(9900.0, 20000);
    EXPECT_NEAR(0.01, guard.dailyDrawdown(), 1e-9);

    // Another snapshot on the SAME day must keep the original baseline.
    guard.updateEquity(9850.0, 20000);
    EXPECT_NEAR(0.015, guard.dailyDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted());
}

// ---------------------------------------------------------------------------
// Drawdown equity aggregation (2026-11-17: spot cash must not feed the breaker)
// ---------------------------------------------------------------------------

TEST(DrawdownEquity, SumsEveryMarkToMarketLeg)
{
    DrawdownEquityInputs in;
    in.futures_total = 19.45;
    in.cfd_equity = 100.0;

    const auto out = computeDrawdownEquity(in);

    EXPECT_TRUE(out.complete);
    EXPECT_DOUBLE_EQ(119.45, out.total);
}

TEST(DrawdownEquity, ZeroBalanceIsAValidLegNotAMissingOne)
{
    DrawdownEquityInputs in;
    in.futures_total = 0.0;
    in.cfd_equity = 0.0;

    const auto out = computeDrawdownEquity(in);

    EXPECT_TRUE(out.complete);
    EXPECT_DOUBLE_EQ(0.0, out.total);
}

TEST(DrawdownEquity, MissingLegMakesTheSnapshotIncomplete)
{
    DrawdownEquityInputs missing_futures;
    missing_futures.cfd_equity = 100.0;
    const auto a = computeDrawdownEquity(missing_futures);
    EXPECT_FALSE(a.complete);
    EXPECT_DOUBLE_EQ(100.0, a.total);

    DrawdownEquityInputs missing_cfd;
    missing_cfd.futures_total = 19.45;
    const auto b = computeDrawdownEquity(missing_cfd);
    EXPECT_FALSE(b.complete);
    EXPECT_DOUBLE_EQ(19.45, b.total);

    const auto c = computeDrawdownEquity(DrawdownEquityInputs{});
    EXPECT_FALSE(c.complete);
    EXPECT_DOUBLE_EQ(0.0, c.total);
}

// ---------------------------------------------------------------------------
// Snapshot plausibility gate (2026-11-17: a bad 519.45 read against a 47.16
// account latched a 90.9% drawdown halt that no later snapshot could clear)
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, ImplausibleUpwardJumpDoesNotArmThePeak)
{
    DrawdownGuard guard(make_config());

    guard.updateEquity(47.16);
    EXPECT_FALSE(guard.isHalted());

    // A single snapshot 11x the real account (the observed spot-cash spike).
    guard.updateEquity(519.45);

    // Dropped, not clamped: no peak, no halt, no drawdown.
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());

    // The account returns to its real level — must still read as flat.
    guard.updateEquity(47.16);
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, RepeatedElevatedLevelIsAcceptedAsCashFlow)
{
    DrawdownGuard guard(make_config(/*max_daily=*/0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);

    // First sighting: 20000 is 100% above the peak → held back.
    guard.updateEquity(20000.0);
    EXPECT_FALSE(guard.isHalted());

    // Second sighting within the 2% confirmation band → a real deposit.
    guard.updateEquity(20100.0);
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());

    // Both baselines rebased to the deposit level: a 10% fall from 20100 is
    // measured against 20100, not against the pre-deposit 10000.
    guard.updateEquity(18090.0);
    EXPECT_NEAR(0.10, guard.maxDrawdown(), 1e-6);
    EXPECT_NEAR(0.10, guard.dailyDrawdown(), 1e-6);
}

TEST(DrawdownGuard, LargeDropGetsOneGraceSnapshot)
{
    // A >50% step between two heartbeats is far likelier a cash transfer out or
    // a bad read than a real mark-to-market loss, so it gets exactly ONE grace
    // snapshot. A level that persists is accepted on the next snapshot and
    // halts normally — a genuine crash is delayed by one heartbeat, never
    // forgiven.
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(4000.0); // -60% — first sighting is held back.
    EXPECT_FALSE(guard.isHalted());
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown()); // Snapshot dropped entirely.

    guard.updateEquity(4000.0); // Second sighting confirms it.
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_NEAR(0.60, guard.maxDrawdown(), 1e-9);
}

TEST(DrawdownGuard, TransferOutThatRevertsDoesNotHalt)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(4000.0); // Held back as an unconfirmed drop.
    guard.updateEquity(10000.0); // Cash came back — pending run cleared.
    EXPECT_FALSE(guard.isHalted());
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());

    // A later large drop must still start a FRESH grace run, not confirm the
    // stale one.
    guard.updateEquity(4000.0);
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, ModerateDropIsEvaluatedImmediately)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(6000.0); // -40% is inside the step limit — no grace.

    EXPECT_TRUE(guard.isHalted());
    EXPECT_NEAR(0.40, guard.maxDrawdown(), 1e-9);
}

TEST(DrawdownGuard, GrowthWithinTheStepLimitRaisesThePeak)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(14000.0); // +40% < 50% step limit — ordinary growth.
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());

    guard.updateEquity(13000.0); // -7.14% from the accepted peak.
    EXPECT_NEAR(1.0 - (13000.0 / 14000.0), guard.maxDrawdown(), 1e-9);
    EXPECT_TRUE(guard.isHalted());
}

TEST(DrawdownGuard, PendingHighResetsAfterEquityFallsBack)
{
    // If the pending run survived a normal snapshot, two separate bad reads
    // separated by a healthy one would confirm each other and re-arm the peak —
    // exactly the 2026-11-17 failure, one snapshot later.
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(20000.0); // Held back (1/2).
    guard.updateEquity(10000.0); // Healthy read — must clear the pending run.
    guard.updateEquity(20000.0); // A fresh sighting again, still held (1/2).

    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());

    guard.updateEquity(10000.0); // Must not read as a 50% drawdown.
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, RejectedSnapshotDoesNotArmTheNewDayBaseline)
{
    // The plausibility gate must run BEFORE the UTC-day roll, otherwise a bogus
    // first heartbeat of a new day seeds the daily baseline with a level the
    // account never held and the next genuine snapshot halts.
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0, 20000);
    guard.updateEquity(20000.0, 20001); // Implausible — rejected, no day roll.
    guard.updateEquity(9700.0, 20001);  // First real snapshot of the new day.

    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown());
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, NonFiniteSnapshotNeverDisablesTheBreaker)
{
    // std::from_chars accepts "nan"/"inf", so a REST payload can deliver one.
    // Accepting it as the first snapshot makes every later ratio NaN, and
    // NaN > threshold is always false — the breaker would silently die.
    DrawdownGuard guard(make_config(/*max_daily=*/0.02, /*max_dd=*/0.05));

    guard.updateEquity(std::numeric_limits<double>::quiet_NaN());
    guard.updateEquity(std::numeric_limits<double>::infinity());

    guard.updateEquity(10000.0);
    guard.updateEquity(9700.0); // 3% daily drop > 2% limit.

    EXPECT_NEAR(0.03, guard.dailyDrawdown(), 1e-9);
    EXPECT_TRUE(guard.isHalted());
}

TEST(DrawdownGuard, NonPositiveEquityBeforeAnyBaselineIsIgnored)
{
    DrawdownGuard guard(make_config(0.02, /*max_dd=*/0.05));

    guard.updateEquity(-100.0); // No baseline yet — cannot poison it.
    EXPECT_DOUBLE_EQ(0.0, guard.dailyDrawdown());

    guard.updateEquity(10000.0);
    guard.updateEquity(9700.0);
    EXPECT_TRUE(guard.isHalted());
}

TEST(DrawdownGuard, NonPositiveEquityAfterABaselineHalts)
{
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(10000.0);
    guard.updateEquity(-5.0); // A depleted account is a maximal drawdown.

    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
}

TEST(DrawdownEquity, NonFiniteLegMakesTheSnapshotIncomplete)
{
    DrawdownEquityInputs in;
    in.futures_total = std::numeric_limits<double>::infinity();
    in.cfd_equity = 10.0;

    const auto out = computeDrawdownEquity(in);

    EXPECT_FALSE(out.complete);
}

TEST(DrawdownEquity, NonFiniteCfdLegMakesTheSnapshotIncomplete)
{
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_enabled = true;
    in.futures_total = 19.45; // disabled leg, must not rescue the snapshot
    in.cfd_equity = std::numeric_limits<double>::quiet_NaN();

    const auto out = computeDrawdownEquity(in);

    EXPECT_FALSE(out.complete);
}

TEST(DrawdownEquity, AggregateInitialisationKeepsBothLegsEnabled)
{
    // The bool flags sit AFTER the optional leg values so positional
    // initialisation written before the flags existed still means
    // futures + CFD.
    DrawdownEquityInputs in{ 19.45, 100.0 };

    const auto out = computeDrawdownEquity(in);

    EXPECT_TRUE(in.futures_enabled);
    EXPECT_TRUE(in.cfd_enabled);
    EXPECT_TRUE(out.complete);
    EXPECT_DOUBLE_EQ(119.45, out.total);
}

TEST(DrawdownEquity, EnabledCfdZeroIsCompleteUnlikeMissingCfd)
{
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_enabled = true;
    in.cfd_equity = 0.0;

    const auto zero = computeDrawdownEquity(in);
    EXPECT_TRUE(zero.complete); // A wiped account is a valid (halting) reading.
    EXPECT_DOUBLE_EQ(0.0, zero.total);

    in.cfd_equity.reset();
    const auto missing = computeDrawdownEquity(in);
    EXPECT_FALSE(missing.complete);
}

TEST(DrawdownEquity, CfdOnlyProfileRequiresOnlyTheCfdLeg)
{
    // 2026-12-16: the generated live profile is CFD-only ([execution] markets
    // = ["cfd"]) on a CFD-only API key. The futures endpoint 403s; requiring
    // that unreadable leg left the primary drawdown guard without a single
    // equity update, silently disabling the breaker.
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_enabled = true;
    in.cfd_equity = 60.268;

    const auto out = computeDrawdownEquity(in);

    EXPECT_TRUE(out.complete);
    EXPECT_DOUBLE_EQ(60.268, out.total);
}

TEST(DrawdownEquity, DisabledLegIsIgnoredEvenWhenAValueIsSupplied)
{
    // A futures wallet can be readable through the same key while the stack
    // trades CFD only: it is not part of the trading equity and must neither
    // dilute the percentage base nor make a bad value poison the snapshot.
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_enabled = true;
    in.futures_total = 500.0;
    in.cfd_equity = 60.0;

    const auto out = computeDrawdownEquity(in);

    EXPECT_TRUE(out.complete);
    EXPECT_DOUBLE_EQ(60.0, out.total);

    in.futures_total = std::numeric_limits<double>::quiet_NaN();
    const auto nan_leg = computeDrawdownEquity(in);
    EXPECT_TRUE(nan_leg.complete);
    EXPECT_DOUBLE_EQ(60.0, nan_leg.total);
}

TEST(DrawdownEquity, FuturesOnlyProfileRequiresOnlyTheFuturesLeg)
{
    DrawdownEquityInputs in;
    in.futures_enabled = true;
    in.cfd_enabled = false;
    in.futures_total = 19.45;
    // cfd_equity absent: a futures-only key may not have CFD permission.

    const auto ok_snapshot = computeDrawdownEquity(in);
    EXPECT_TRUE(ok_snapshot.complete);
    EXPECT_DOUBLE_EQ(19.45, ok_snapshot.total);

    // An ENABLED futures leg that is missing still makes the snapshot
    // incomplete, even when the disabled CFD leg carries a value.
    in.futures_total.reset();
    in.cfd_equity = 100.0;
    EXPECT_FALSE(computeDrawdownEquity(in).complete);
}

TEST(DrawdownEquity, NoEnabledLegsIsIncompleteRatherThanZero)
{
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_enabled = false;
    in.futures_total = 19.45;
    in.cfd_equity = 100.0;

    const auto out = computeDrawdownEquity(in);

    // No trading leg to measure: never feed a fabricated zero snapshot (with
    // a baseline armed, zero reads as a depleted account and halts).
    EXPECT_FALSE(out.complete);
    EXPECT_DOUBLE_EQ(0.0, out.total);
}

TEST(DrawdownEquity, CfdOnlySnapshotDrivesTheGuard)
{
    DrawdownEquityInputs in;
    in.futures_enabled = false;
    in.cfd_equity = 60.0;

    DrawdownGuard guard(make_config(/*max_daily=*/0.20, /*max_dd=*/0.40));
    const auto first = computeDrawdownEquity(in);
    ASSERT_TRUE(first.complete);
    guard.updateEquity(first.total);
    EXPECT_DOUBLE_EQ(60.0, guard.peakEquity());

    in.cfd_equity = 52.8; // -12% from the peak.
    const auto second = computeDrawdownEquity(in);
    ASSERT_TRUE(second.complete);
    guard.updateEquity(second.total);
    EXPECT_NEAR(0.12, guard.maxDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted());
}


// ---------------------------------------------------------------------------
// External cash flows (2026-12-10: a withdrawal must not halt trading)
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, ExternalWithdrawalShiftsBaselinesNotEquity)
{
    // 2026-12-10: an 87.68 account, then a 27.68 withdrawal (raw 60.00).
    // Shifting BOTH baselines keeps every ratio flat; subtracting the flow
    // from the equity instead would only work within one UTC day.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.updateEquity(87.68, day);
    guard.applyExternalFlow(-27.68);
    guard.updateEquity(60.00, day);

    EXPECT_FALSE(guard.isHalted());
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-12);
    EXPECT_NEAR(0.0, guard.maxDrawdown(), 1e-12);
    EXPECT_NEAR(60.00, guard.peakEquity(), 1e-9);
    EXPECT_NEAR(60.00, guard.dailyStartEquity(), 1e-9);

    // Contrast: without the adjustment the raw drop trips the breaker.
    DrawdownGuard raw(make_config(0.20, 0.40));
    raw.updateEquity(87.68, day);
    raw.updateEquity(60.00, day);
    EXPECT_TRUE(raw.isHalted());
}

TEST(DrawdownGuard, ExternalDepositRaisesTheCapitalBase)
{
    // A deposit must be capitalized, not ignored: a loss after the deposit is
    // measured against the post-deposit baseline (without the shift the old
    // 60 baseline would mask the first 27.68 of any loss).
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.updateEquity(60.00, day);
    guard.applyExternalFlow(27.68);
    guard.updateEquity(87.68, day);
    guard.updateEquity(79.00, day); // ~10% below the post-deposit level

    EXPECT_NEAR((87.68 - 79.00) / 87.68, guard.dailyDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted()); // 10% < 20% daily limit
}

TEST(DrawdownGuard, WithdrawalAcrossUtcMidnightDoesNotHalt)
{
    // Critical review finding: a day-scoped flow window reset at 00:00 UTC
    // while the peak kept the pre-withdrawal level, so the first heartbeat of
    // the next day read the raw 60.00 as a 31.6% peak loss. With baseline
    // shifting the series is continuous and the day roll only resets the
    // daily baseline.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.updateEquity(87.68, day);
    guard.applyExternalFlow(-27.68);
    guard.updateEquity(60.00, day);

    guard.updateEquity(60.00, day + 1);

    EXPECT_FALSE(guard.isHalted());
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-12);
    EXPECT_NEAR(0.0, guard.maxDrawdown(), 1e-12);
    EXPECT_DOUBLE_EQ(day + 1, guard.dayKey());
}

TEST(DrawdownGuard, FullWithdrawalFloorsTheBaselines)
{
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.updateEquity(87.68, day);
    guard.applyExternalFlow(-100.0); // more than the whole account

    EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
    EXPECT_DOUBLE_EQ(0.0, guard.dailyStartEquity());

    // Re-funded: the next snapshot re-arms the peak at the new level.
    guard.updateEquity(10.0, day);
    EXPECT_DOUBLE_EQ(10.0, guard.peakEquity());
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, ProfitFirstWithdrawalSpendsProfitBeforePrincipal)
{
    // Principal 100, equity 120 (profit 20). Withdrawing the profit must not
    // shrink the principal: a drop back to 90 reads 10%, while the shift
    // policy would read 0% because the withdrawn profit became a fresh
    // loss buffer.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_profit_first_config());
    guard.updateEquity(100.0, day);
    guard.updateEquity(120.0, day);
    guard.applyExternalFlow(-20.0);

    EXPECT_NEAR(100.0, guard.dailyStartEquity(), 1e-9);
    EXPECT_NEAR(100.0, guard.peakEquity(), 1e-9);

    guard.updateEquity(100.0, day);
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-9);

    guard.updateEquity(90.0, day);
    EXPECT_NEAR(0.10, guard.dailyDrawdown(), 1e-9);
    EXPECT_FALSE(guard.isHalted());
}

TEST(DrawdownGuard, ProfitFirstWithdrawalBeyondProfitReducesPrincipal)
{
    // Profit 20, withdraw 30: 20 comes out of profit, 10 out of principal.
    // Baselines: peak 120 - 30 = 90, daily start 100 - 10 = 90.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_profit_first_config());
    guard.updateEquity(100.0, day);
    guard.updateEquity(120.0, day);
    guard.applyExternalFlow(-30.0);

    EXPECT_NEAR(90.0, guard.dailyStartEquity(), 1e-9);
    EXPECT_NEAR(90.0, guard.peakEquity(), 1e-9);

    guard.updateEquity(90.0, day);
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-9);

    guard.updateEquity(81.0, day);
    EXPECT_NEAR(0.10, guard.dailyDrawdown(), 1e-9);
}

TEST(DrawdownGuard, ProfitFirstWithdrawalUnderWaterReducesPrincipalInFull)
{
    // No profit to spend: the full withdrawal leaves the principal base and
    // the same absolute loss now reads larger against the remaining capital.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_profit_first_config());
    guard.updateEquity(100.0, day);
    guard.updateEquity(90.0, day); // 10% daily drawdown
    guard.applyExternalFlow(-10.0);

    EXPECT_NEAR(90.0, guard.dailyStartEquity(), 1e-9);
    EXPECT_NEAR(90.0, guard.peakEquity(), 1e-9);

    guard.updateEquity(80.0, day);
    EXPECT_NEAR(10.0 / 90.0, guard.dailyDrawdown(), 1e-9);
}

TEST(DrawdownGuard, ProfitFirstDepositStillAddsPrincipal)
{
    // A deposit is capital, not profit: both baselines rise by the flow.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_profit_first_config());
    guard.updateEquity(100.0, day);
    guard.applyExternalFlow(50.0);
    guard.updateEquity(150.0, day);

    EXPECT_NEAR(150.0, guard.dailyStartEquity(), 1e-9);
    EXPECT_NEAR(150.0, guard.peakEquity(), 1e-9);
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-9);

    guard.updateEquity(120.0, day);
    EXPECT_NEAR(30.0 / 150.0, guard.dailyDrawdown(), 1e-9);
}

TEST(DrawdownGuard, ShiftPolicyRemainsTheDefault)
{
    // Backward compatibility: the historical policy still shrinks the
    // principal base by the full withdrawal.
    const auto day = utcDayNumber();

    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.updateEquity(100.0, day);
    guard.updateEquity(120.0, day);
    guard.applyExternalFlow(-20.0);

    EXPECT_NEAR(80.0, guard.dailyStartEquity(), 1e-9);
    EXPECT_NEAR(100.0, guard.peakEquity(), 1e-9);

    // The withdrawn profit is reborn as a loss buffer: equity 90 against the
    // 80 base still reads as no drawdown (the profit can be lost twice).
    guard.updateEquity(90.0, day);
    EXPECT_NEAR(0.0, guard.dailyDrawdown(), 1e-9);

    guard.updateEquity(70.0, day);
    EXPECT_NEAR(10.0 / 80.0, guard.dailyDrawdown(), 1e-9);
}

TEST(DrawdownGuard, GetBaselinesExposePersistableValues)
{
    DrawdownGuard guard(make_config(0.20, 0.40));
    guard.seedEquity(87.68, 59.88);

    EXPECT_DOUBLE_EQ(87.68, guard.peakEquity());
    EXPECT_DOUBLE_EQ(59.88, guard.dailyStartEquity());
    EXPECT_EQ(utcDayNumber(), guard.dayKey());
}


// ---------------------------------------------------------------------------
// Dust-equity depletion + idempotent halt logging (2026-12-29 incident:
// 0.002 USD equity printed "0.00" against a 206.48 peak and re-logged the
// grace/confirm/halt warnings on every heartbeat)
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, DustPositiveEquityAfterPeakLatchesDepletedOnce)
{
    ScopedRiskLogCapture logs;
    DrawdownGuard guard(make_config(0.10, /*max_dd=*/0.05));

    guard.updateEquity(206.476, 20000);
    logs.clear();

    guard.updateEquity(0.002, 20000); // Dust — depleted, not a normal drop.

    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    // The rejected snapshot never becomes the current equity or the peak
    // (same state-machine path as the pre-existing equity <= 0 branch).
    EXPECT_DOUBLE_EQ(206.476, guard.peakEquity());
    EXPECT_DOUBLE_EQ(0.0, guard.maxDrawdown());

    EXPECT_EQ(1u, logs.countWarnings("account depleted"));
    EXPECT_EQ(0u, logs.countWarnings("Confirmed equity drop"));
    EXPECT_EQ(0u, logs.countWarnings("halting trading"));
    const auto first = logs.warnings();
    ASSERT_EQ(1u, first.size());
    // {:.6g} keeps the dust balance visible instead of printing 0.00.
    EXPECT_NE(std::string::npos, first.front().payload.find("0.002"));

    // Repeated dust heartbeats keep the state latched without new warnings.
    logs.clear();
    for (int i = 0; i < 5; ++i)
    {
        guard.updateEquity(0.002, 20000);
        EXPECT_TRUE(guard.isHalted());
        EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    }
    EXPECT_TRUE(logs.warnings().empty());

    // The latched repeat is demoted to debug, not dropped.
    logs.clear();
    logs.setLevel(spdlog::level::debug);
    guard.updateEquity(0.002, 20000);
    EXPECT_TRUE(logs.warnings().empty());
    EXPECT_GE(logs.countAll("halt already latched"), 1u);
    logs.setLevel(spdlog::level::warn);

    // A later healthy snapshot does not clear the halt, and dust afterwards
    // stays silent because the guard is already latched.
    logs.clear();
    guard.updateEquity(206.476, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_DOUBLE_EQ(206.476, guard.peakEquity());
    EXPECT_TRUE(logs.warnings().empty());

    guard.updateEquity(0.002, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_TRUE(logs.warnings().empty());
}

TEST(DrawdownGuard, RepeatedSnapshotsAfterHaltDoNotRepeatConfirmOrHaltWarnings)
{
    ScopedRiskLogCapture logs;
    DrawdownGuard guard(make_config(/*max_daily=*/0.99, /*max_dd=*/0.05));

    guard.updateEquity(10000.0, 20000);
    logs.clear();

    guard.updateEquity(4000.0, 20000); // First sighting — one grace warning.
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(1u, logs.countWarnings("Ignoring implausible equity drop"));
    EXPECT_EQ(0u, logs.countWarnings("Confirmed equity drop"));
    EXPECT_EQ(0u, logs.countWarnings("halting trading"));

    guard.updateEquity(4000.0, 20000); // Confirms and halts — each line once.
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_NEAR(0.60, guard.maxDrawdown(), 1e-9);
    EXPECT_EQ(1u, logs.countWarnings("Ignoring implausible equity drop"));
    EXPECT_EQ(1u, logs.countWarnings("Confirmed equity drop"));
    EXPECT_EQ(1u, logs.countWarnings("halting trading"));

    // The grace/confirm state machine keeps running (pending steps are still
    // counted and cleared), but repeats while already halted are debug only.
    logs.clear();
    for (int i = 0; i < 6; ++i)
    {
        guard.updateEquity(4000.0, 20000);
        EXPECT_TRUE(guard.isHalted());
        EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    }
    EXPECT_NEAR(0.60, guard.maxDrawdown(), 1e-9);
    EXPECT_TRUE(logs.warnings().empty());

    logs.clear();
    logs.setLevel(spdlog::level::debug);
    guard.updateEquity(4000.0, 20000); // Grace repeat.
    guard.updateEquity(4000.0, 20000); // Confirm + drawdown repeat.
    EXPECT_TRUE(logs.warnings().empty());
    EXPECT_GE(logs.countAll("halt already latched"), 3u);
    logs.setLevel(spdlog::level::warn);

    // Clearing the halt re-arms warnings and the latch (fail-closed).
    guard.clearHalt();
    EXPECT_FALSE(guard.isHalted());
    logs.clear();
    guard.updateEquity(4000.0, 20000); // Fresh grace snapshot.
    EXPECT_FALSE(guard.isHalted());
    guard.updateEquity(4000.0, 20000); // Confirms again and halts again.
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_EQ(1u, logs.countWarnings("Confirmed equity drop"));
    EXPECT_EQ(1u, logs.countWarnings("halting trading"));
}

TEST(DrawdownGuard, RepeatedDailyDrawdownSnapshotsAfterHaltLogOnce)
{
    ScopedRiskLogCapture logs;
    DrawdownGuard guard(make_config(/*max_daily=*/0.02, /*max_dd=*/0.40));

    guard.updateEquity(10000.0, 20000);
    logs.clear();

    guard.updateEquity(9700.0, 20000); // -3% daily, inside the 50% step band.
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_EQ(1u, logs.countWarnings("Daily drawdown"));
    EXPECT_EQ(1u, logs.countWarnings("halting trading"));

    logs.clear();
    for (int i = 0; i < 4; ++i)
    {
        guard.updateEquity(9700.0, 20000);
        EXPECT_TRUE(guard.isHalted());
        EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    }
    EXPECT_TRUE(logs.warnings().empty());
}

TEST(DrawdownGuard, DustEquityBeforeAnyBaselineIsIgnored)
{
    ScopedRiskLogCapture logs;
    DrawdownGuard guard(make_config(0.02, /*max_dd=*/0.05));

    guard.updateEquity(0.002, 20000); // Dust with no baseline — must not arm it.
    EXPECT_FALSE(guard.isHalted());
    EXPECT_DOUBLE_EQ(0.0, guard.peakEquity());
    EXPECT_EQ(0u, logs.countWarnings("account depleted"));

    guard.updateEquity(10000.0, 20000);
    guard.updateEquity(9700.0, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_NEAR(0.03, guard.dailyDrawdown(), 1e-9);
}

TEST(DrawdownGuard, EquityAboveDepletionFloorUsesNormalDrawdownPath)
{
    ScopedRiskLogCapture logs;
    DrawdownGuard guard(make_config(/*max_daily=*/0.99, /*max_dd=*/0.05));

    guard.updateEquity(1.0, 20000);
    logs.clear();

    // 0.02 is above the 0.01 dust floor: it stays on the normal implausible-
    // drop path (grace, then confirm + peak drawdown halt), not depleted.
    guard.updateEquity(0.02, 20000);
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(0u, logs.countWarnings("account depleted"));

    guard.updateEquity(0.02, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, guard.haltReason());
    EXPECT_EQ(0u, logs.countWarnings("account depleted"));
    EXPECT_EQ(1u, logs.countWarnings("Confirmed equity drop"));
    EXPECT_EQ(1u, logs.countWarnings("halting trading"));
}

// ---------------------------------------------------------------------------
// Requirement #29 — persisted halt latch restore + timestamp tracking.
// ---------------------------------------------------------------------------

TEST(DrawdownGuard, RestoreHaltSetsLatchReasonAndTimestamp)
{
    DrawdownGuard guard(make_config());
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(0, guard.haltedAtS());

    guard.restoreHalt(ErrorCode::ManualHalt, 1796910999);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_EQ(1796910999, guard.haltedAtS());

    // Ok is never a valid halt reason: fall back to DrawdownLimitHit, and a
    // negative timestamp is clamped to 0.
    DrawdownGuard ok_guard(make_config());
    ok_guard.restoreHalt(ErrorCode::Ok, -5);
    EXPECT_TRUE(ok_guard.isHalted());
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, ok_guard.haltReason());
    EXPECT_EQ(0, ok_guard.haltedAtS());

    // Custom codes are preserved (still halted).
    DrawdownGuard custom_guard(make_config());
    custom_guard.restoreHalt(static_cast<ErrorCode>(4242), 42);
    EXPECT_TRUE(custom_guard.isHalted());
    EXPECT_EQ(static_cast<ErrorCode>(4242), custom_guard.haltReason());
    EXPECT_EQ(42, custom_guard.haltedAtS());
}

TEST(DrawdownGuard, ManualHaltRecordsTimestampAndClearResetsIt)
{
    const auto nowSeconds = []()
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    };

    DrawdownGuard guard(make_config());
    const auto before = nowSeconds();
    guard.manualHalt();
    const auto after = nowSeconds();

    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_GT(guard.haltedAtS(), 0);
    EXPECT_GE(guard.haltedAtS(), before);
    EXPECT_LE(guard.haltedAtS(), after);

    // A repeated manual halt keeps the original timestamp.
    const auto first = guard.haltedAtS();
    guard.manualHalt();
    EXPECT_EQ(first, guard.haltedAtS());

    // clearHalt (operator resume) resets the timestamp.
    guard.clearHalt();
    EXPECT_FALSE(guard.isHalted());
    EXPECT_EQ(ErrorCode::Ok, guard.haltReason());
    EXPECT_EQ(0, guard.haltedAtS());

    // A subsequent halt arms a fresh, non-zero timestamp.
    guard.manualHalt();
    EXPECT_TRUE(guard.isHalted());
    EXPECT_GT(guard.haltedAtS(), 0);
    EXPECT_GE(guard.haltedAtS(), first);
}

TEST(DrawdownGuard, RestoreHaltDoesNotTouchBaselinesOrPendingSteps)
{
    DrawdownGuard guard(make_config(0.02, 0.05));
    guard.seedEquity(10000.0, 10000.0, 20000);

    guard.restoreHalt(ErrorCode::ManualHalt, 1234);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_EQ(1234, guard.haltedAtS());
    EXPECT_DOUBLE_EQ(10000.0, guard.peakEquity());
    EXPECT_DOUBLE_EQ(10000.0, guard.dailyStartEquity());
    EXPECT_EQ(20000, guard.dayKey());

    // A non-breach snapshot keeps the latch, its reason, timestamp and
    // baselines untouched.
    guard.updateEquity(9900.0, 20000);
    EXPECT_TRUE(guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, guard.haltReason());
    EXPECT_EQ(1234, guard.haltedAtS());
    EXPECT_DOUBLE_EQ(10000.0, guard.peakEquity());
    EXPECT_DOUBLE_EQ(10000.0, guard.dailyStartEquity());

    // Pending plausibility steps survive restoreHalt: an unconfirmed upward
    // jump still needs its second snapshot to rebase.
    DrawdownGuard pending_guard(make_config(0.99, 0.99));
    pending_guard.seedEquity(10000.0, 10000.0, 20000);
    pending_guard.updateEquity(20000.0, 20000); // pending high (1/2)
    EXPECT_DOUBLE_EQ(10000.0, pending_guard.peakEquity());

    pending_guard.restoreHalt(ErrorCode::ManualHalt, 1234);
    EXPECT_TRUE(pending_guard.isHalted());

    pending_guard.updateEquity(20000.0, 20000); // confirmed: rebase both
    EXPECT_DOUBLE_EQ(20000.0, pending_guard.peakEquity());
    EXPECT_DOUBLE_EQ(20000.0, pending_guard.dailyStartEquity());
    EXPECT_TRUE(pending_guard.isHalted());
    EXPECT_EQ(ErrorCode::ManualHalt, pending_guard.haltReason());
}
