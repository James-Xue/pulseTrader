// test_trade_attribution.cpp — requirement #27: canonical trade/account-level
// strategy vs manual PnL attribution + DB reconciliation to the cent.
//
// Covers: AttributionRules helpers, every evidence branch of recon-27 §2.3,
// round-trip construction (scale-in, partial, multi-exit, orphan, unpaired,
// pnl-on-entry), summarize/bucket invariants, the committed attribution
// fixture DB, and v1→v5 migration + reconciliation on the legacy epoch fixture.

#include "trade_recorder/AttributionRules.hpp"
#include "trade_recorder/TradeAttribution.hpp"
#include "trade_recorder/TradeRecorder.hpp"

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <unistd.h>

namespace
{

using namespace pulse;
using namespace pulse::trade_recorder;
namespace attr = pulse::trade_recorder::attribution;

const std::filesystem::path kAttributionDir{
    PULSE_ATTRIBUTION_FIXTURE_DIR
};
const std::filesystem::path kReconciliationDir{
    PULSE_RECONCILIATION_FIXTURE_DIR
};

std::int64_t g_next_id = 1;

TradeRecord makeRow(std::string order_id,
                    std::string strategy_name,
                    std::string client_order_id,
                    std::int64_t ts,
                    std::string side = "buy",
                    double qty = 0.01,
                    double pnl = 0.0,
                    double fees = 0.0,
                    std::string exchange_position_id = {},
                    std::string attribution_class = {},
                    std::string attribution_key = {},
                    std::string position_id = {},
                    std::string final_status = "filled",
                    std::string market_type = "cfd")
{
    TradeRecord r{};
    r.id = g_next_id++;
    r.order_id = std::move(order_id);
    r.strategy_name = std::move(strategy_name);
    r.client_order_id = std::move(client_order_id);
    r.timestamp_ns = ts;
    r.side = std::move(side);
    r.filled_qty = qty;
    r.requested_qty = qty;
    r.avg_fill_price = 4000.0;
    r.pnl = pnl;
    r.fees = fees;
    r.exchange_position_id = std::move(exchange_position_id);
    r.attribution_class = std::move(attribution_class);
    r.attribution_key = std::move(attribution_key);
    r.position_id = std::move(position_id);
    r.final_status = std::move(final_status);
    r.market_type = std::move(market_type);
    r.symbol = "XAUUSD";
    r.leverage = 1000.0;
    r.quanto_multiplier = 100.0;
    return r;
}

AttributionScope unboundedScope(std::string symbol = "XAUUSD",
                                std::string market_type = "cfd")
{
    AttributionScope scope;
    scope.symbol = std::move(symbol);
    scope.market_type = std::move(market_type);
    return scope;
}

const AttributionTrip *findTrip(const std::vector<AttributionTrip> &trips,
                                const std::string &key)
{
    for (const auto &trip : trips)
    {
        if (trip.key == key)
        {
            return &trip;
        }
    }
    return nullptr;
}

/// Unique per-process copy of a read-only fixture DB with RAII cleanup
/// (removes the DB and any WAL/SHM/journal side files even on assertion
/// failure or an early return).
class TempDbFile
{
  public:
    TempDbFile(const std::filesystem::path &source, const std::string &name)
    {
        static std::atomic<unsigned long> sequence{ 0 };
        const std::filesystem::path target =
            std::filesystem::temp_directory_path()
            / ("pulse_attr_" + name + "-" + std::to_string(::getpid()) + "-"
               + std::to_string(sequence.fetch_add(1)));
        m_path = target.string();
        cleanup();
        std::filesystem::copy_file(
            source, target, std::filesystem::copy_options::overwrite_existing);
    }
    ~TempDbFile() { cleanup(); }
    TempDbFile(const TempDbFile &) = delete;
    TempDbFile &operator=(const TempDbFile &) = delete;

    operator const std::string &() const noexcept { return m_path; }
    [[nodiscard]] const std::string &str() const noexcept { return m_path; }

  private:
    void cleanup()
    {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
        std::filesystem::remove(m_path + "-wal", ec);
        std::filesystem::remove(m_path + "-shm", ec);
        std::filesystem::remove(m_path + "-journal", ec);
    }

    std::string m_path;
};

} // namespace

// ---------------------------------------------------------------------------
// 1. Pure rules (shared by write path and read path)
// ---------------------------------------------------------------------------

TEST(TradeAttributionRules, PrefixesTagsAndHelpers)
{
    EXPECT_TRUE(attr::isExitOrderId("paper_exit_pp-1_1"));
    EXPECT_TRUE(attr::isExitOrderId("close_pp-1"));
    EXPECT_TRUE(attr::isExitOrderId("ext_close_pp-1"));
    EXPECT_FALSE(attr::isExitOrderId("ext_open_pp-1"));
    EXPECT_FALSE(attr::isExitOrderId("paper-cfd-1"));

    EXPECT_TRUE(attr::isManualTrace("ext_close_T1"));
    EXPECT_TRUE(attr::isManualTrace("ext_open_T1"));
    EXPECT_TRUE(attr::isManualTrace("close_XAUUSD_Buy_sync"));
    EXPECT_FALSE(attr::isManualTrace("xau_team:m:1"));

    EXPECT_TRUE(attr::isOrderIdLike("close_pp-1"));
    EXPECT_TRUE(attr::isOrderIdLike("paper_exit_pp-1_1"));
    EXPECT_TRUE(attr::isOrderIdLike("ext_open_pp-1"));
    EXPECT_TRUE(attr::isOrderIdLike("paper-cfd-1"));
    EXPECT_TRUE(attr::isOrderIdLike("paper-fut-1"));
    EXPECT_TRUE(attr::isOrderIdLike("signalag-abc"));
    EXPECT_TRUE(attr::isOrderIdLike("gt-1"));
    EXPECT_TRUE(attr::isOrderIdLike("123456"));
    EXPECT_FALSE(attr::isOrderIdLike("momentum_scalper"));
    EXPECT_FALSE(attr::isOrderIdLike("xau_team:m:1"));

    const auto team = attr::parseStrategyTag("xau_team:supertrend_1m:000002");
    EXPECT_TRUE(team.found);
    EXPECT_EQ("xau_team:supertrend_1m", team.key);
    EXPECT_EQ("team", team.family);
    const auto eth = attr::parseStrategyTag("eth_team:leader:000001");
    EXPECT_TRUE(eth.found);
    EXPECT_EQ("eth_team:leader", eth.key);
    EXPECT_EQ("eth_team", eth.family);
    const auto pack = attr::parseStrategyTag("xau_pack:packstrat:real:7");
    EXPECT_TRUE(pack.found);
    EXPECT_EQ("xau_pack:packstrat", pack.key);
    EXPECT_EQ("pack", pack.family);
    const auto mirror = attr::parseStrategyTag("sim_mirror:pp-1");
    EXPECT_TRUE(mirror.found);
    EXPECT_EQ("sim_mirror", mirror.key);
    EXPECT_EQ("sim_mirror", mirror.family);
    EXPECT_FALSE(attr::parseStrategyTag("momentum_scalper").found);

    EXPECT_EQ("manual", attr::classForOrigin("manual"));
    EXPECT_EQ("manual", attr::classForOrigin("hedge"));
    EXPECT_EQ("strategy", attr::classForOrigin("strategy"));
    EXPECT_EQ("strategy", attr::classForOrigin("external"));
    EXPECT_EQ("", attr::classForOrigin(""));

    // Source team tag beats the sim_mirror reconciliation key.
    EXPECT_EQ("xau_team:member",
              attr::strategyKeyFor("", "xau_team:member:000001",
                                   "sim_mirror:pp-1"));
    EXPECT_EQ("sim_mirror", attr::strategyKeyFor("", "sim_mirror:pp-1", ""));
    EXPECT_EQ("momentum_scalper",
              attr::strategyKeyFor("", "momentum_scalper", "signalag-9"));
    EXPECT_EQ("unattributed",
              attr::strategyKeyFor("", "close_pp-1", "close_pp-1"));
}

TEST(TradeAttribution, BeijingDayKeyRollsAtMidnightCst)
{
    // 2026-12-15 23:59:59.999 CST is still the 15th; 00:00:00.000 is the 16th.
    EXPECT_EQ("2026-12-15",
              beijingDayKey(1797350399999000000LL));
    EXPECT_EQ("2026-12-16",
              beijingDayKey(1797350400000000000LL));
    EXPECT_EQ("2026-12-20",
              beijingDayKey(1797739200000000000LL)); // 2026-12-20 12:00 CST
}

// ---------------------------------------------------------------------------
// 2. Entry evidence precedence (recon-27 §2.3 step 1-3)
// ---------------------------------------------------------------------------

TEST(TradeAttribution, EntryEvidenceBranches)
{
    struct Case
    {
        const char *name;
        std::string entry_order_id;
        std::string entry_strategy;
        std::string entry_client;
        std::string entry_class;
        std::string entry_key;
        std::string expected_class;
        std::string expected_key;
        std::string expected_source;
        std::string expected_family;
        bool expected_ambiguous;
        bool expected_recorded;
    };
    const std::vector<Case> cases{
        { "recorded_manual_wins_over_polluted_name", "oneshot-entry", "xau_supertrend_1m", "", "manual", "manual", "manual", "manual", "recorded", "manual", false, true },
        { "recorded_strategy_empty_client", "cfd-signal-entry", "xau_team:supertrend_1m:000010", "", "strategy", "xau_team:supertrend_1m", "strategy", "xau_team:supertrend_1m", "recorded", "team", false, true },
        { "ext_open_entry_is_manual", "ext_open_pp-3", "close_pp-3", "close_pp-3", "", "", "manual", "manual", "entry_ext_open", "manual", false, false },
        { "manual_trace_in_strategy_name", "open-row", "close_XAUUSD_Buy_sync", "open-row", "", "", "manual", "manual", "entry_manual_trace", "manual", false, false },
        { "team_tag_in_strategy_name_beats_sim_client", "mirror-open", "xau_team:member:000001", "sim_mirror:pp-1", "", "", "strategy", "xau_team:member", "entry_team_tag", "team", false, false },
        { "team_tag_only_in_client", "open-row", "sim_mirror:pp-1", "eth_team:leader:000002", "", "", "strategy", "eth_team:leader", "entry_team_tag", "eth_team", false, false },
        { "pack_tag_in_strategy_name", "pack-open", "xau_pack:packstrat:real:1", "sim_mirror:pp-2", "", "", "strategy", "xau_pack:packstrat", "entry_pack_tag", "pack", false, false },
        { "early_sim_mirror_only", "sim-open", "sim_mirror:pp-3", "sim_mirror:pp-3", "", "", "strategy", "sim_mirror", "entry_sim_mirror", "sim_mirror", false, false },
        { "plain_strategy_name", "sig-open", "momentum_scalper", "signalag-123", "", "", "strategy", "momentum_scalper", "entry_strategy_name", "engine", false, false },
        { "plain_client_id", "open-row", "", "momentum-abc-1", "", "", "strategy", "momentum-abc-1", "entry_client_id", "engine", false, false },
        { "nothing_proves_origin", "open-row", "", "", "", "", "strategy", "unattributed", "legacy_unclassified", "unattributed", true, false },
    };

    for (const auto &c : cases)
    {
        SCOPED_TRACE(c.name);
        const std::int64_t t = 1000;
        const std::vector<TradeRecord> rows{
            makeRow(c.entry_order_id, c.entry_strategy, c.entry_client, t,
                    "buy", 0.01, 0.0, 0.06, "pp-1", c.entry_class,
                    c.entry_key),
            makeRow("paper_exit_pp-1_1", "", "paper_exit_pp-1_1", t + 10,
                    "sell", 0.01, 1.0, 0.0, "pp-1"),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        const auto &trip = trips[0];
        EXPECT_TRUE(trip.closed);
        EXPECT_EQ(c.expected_class, trip.attribution_class);
        EXPECT_EQ(c.expected_key, trip.attribution_key);
        EXPECT_EQ(c.expected_source, trip.attribution_source);
        EXPECT_EQ(c.expected_family, trip.attribution_family);
        EXPECT_EQ(c.expected_ambiguous, trip.ambiguous);
        EXPECT_EQ(c.expected_recorded, trip.recorded);
        EXPECT_DOUBLE_EQ(1.0 - 0.06, trip.net);
    }
}

TEST(TradeAttribution, AmbiguousEntryConfirmedByExitRecordedOrigin)
{
    const std::vector<TradeRecord> rows{
        makeRow("manual-one-shot", "", "", 1000, "buy", 0.01, 0.0, 0.06,
                "pp-5"),
        makeRow("exit-1", "", "", 1010, "sell", 0.01, 2.0, 0.0, "pp-5",
                "manual", "manual"),
    };
    const auto resolved = buildTrips(rows);
    ASSERT_EQ(1u, resolved.size());
    EXPECT_EQ("manual", resolved[0].attribution_class);
    EXPECT_EQ("manual", resolved[0].attribution_key);
    EXPECT_EQ("exit_recorded_origin", resolved[0].attribution_source);
    EXPECT_FALSE(resolved[0].ambiguous);
    EXPECT_TRUE(resolved[0].recorded);

    // Same entry with no exit provenance keeps the strategy default + flag.
    const std::vector<TradeRecord> unresolved_rows{
        makeRow("manual-one-shot", "", "", 1000, "buy", 0.01, 0.0, 0.06,
                "pp-6"),
        makeRow("paper_exit_pp-6_1", "", "paper_exit_pp-6_1", 1010, "sell",
                0.01, 2.0, 0.0, "pp-6"),
    };
    const auto unresolved = buildTrips(unresolved_rows);
    ASSERT_EQ(1u, unresolved.size());
    EXPECT_EQ("strategy", unresolved[0].attribution_class);
    EXPECT_EQ("unattributed", unresolved[0].attribution_key);
    EXPECT_EQ("legacy_unclassified", unresolved[0].attribution_source);
    EXPECT_TRUE(unresolved[0].ambiguous);
}

// ---------------------------------------------------------------------------
// 3. Orphan evidence precedence (recon-27 §2.3 step 4)
// ---------------------------------------------------------------------------

TEST(TradeAttribution, OrphanEvidenceBranches)
{
    struct Case
    {
        const char *name;
        std::string exit_order_id;
        std::string exit_strategy;
        std::string exit_client;
        std::string exit_id_pos;
        std::string exit_class;
        std::string exit_key;
        std::string expected_class;
        std::string expected_key;
        std::string expected_source;
        bool expected_ambiguous;
    };
    const std::vector<Case> cases{
        { "recorded_manual_exit", "exit-1", "xau_supertrend_1m", "", "pp-1", "manual", "manual", "manual", "manual", "orphan_recorded", false },
        { "orphan_ext_close", "ext_close_pp-2", "ext_close_pp-2", "ext_close_pp-2", "pp-2", "", "", "manual", "manual", "orphan_ext_close", false },
        { "sync_manual_trace", "close_1", "close_XAUUSD_Buy_sync", "close_XAUUSD_Buy_sync", "pp-3", "", "", "manual", "manual", "orphan_manual_trace", false },
        { "strategy_close_with_tag", "close_pp-4", "xau_team:m:000001", "close_pp-4", "pp-4", "", "", "strategy", "xau_team:m", "orphan_strategy_close", false },
        { "untagged_close_is_ambiguous_strategy", "close_pp-5", "close_pp-5", "close_pp-5", "pp-5", "", "", "strategy", "unattributed", "orphan_strategy_close", true },
        { "untagged_paper_exit_is_ambiguous", "paper_exit_pp-6_1", "", "paper_exit_pp-6_1", "pp-6", "", "", "strategy", "unattributed", "orphan_strategy_close", true },
        { "non_close_exit_with_strategy_name", "weird-exit", "m_multi", "", "pp-7", "", "", "strategy", "m_multi", "orphan_exit_strategy", false },
        { "untagged_non_close_exit", "weird-exit-2", "", "", "pp-8", "", "", "strategy", "unattributed", "legacy_orphan_untagged", true },
    };

    for (const auto &c : cases)
    {
        SCOPED_TRACE(c.name);
        const std::vector<TradeRecord> rows{ makeRow(
            c.exit_order_id, c.exit_strategy, c.exit_client, 2000, "sell",
            0.01, 1.0, 0.0, c.exit_id_pos, c.exit_class, c.exit_key) };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        const auto &trip = trips[0];
        EXPECT_TRUE(trip.orphan);
        EXPECT_TRUE(trip.closed);
        EXPECT_EQ(1u, trip.exit_count);
        EXPECT_EQ(c.expected_class, trip.attribution_class);
        EXPECT_EQ(c.expected_key, trip.attribution_key);
        EXPECT_EQ(c.expected_source, trip.attribution_source);
        EXPECT_EQ(c.expected_ambiguous, trip.ambiguous);
    }
}

// ---------------------------------------------------------------------------
// 4. Round-trip construction edge cases
// ---------------------------------------------------------------------------

TEST(TradeAttribution, RoundTripConstruction)
{
    // Scale-in: two same-side entries and one full exit.
    {
        const std::vector<TradeRecord> rows{
            makeRow("scale-1", "xau_team:v10:1", "xau_team:v10:1", 100,
                    "buy", 0.01, 0.0, 0.054, "pp-scale"),
            makeRow("scale-2", "xau_team:v10:1", "xau_team:v10:1", 105,
                    "buy", 0.01, 0.0, 0.054, "pp-scale"),
            makeRow("paper_exit_pp-scale_1", "xau_team:v10:1",
                    "xau_team:v10:1", 140, "sell", 0.02, 3.0, 0.0,
                    "pp-scale"),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        const auto &t = trips[0];
        EXPECT_TRUE(t.closed);
        EXPECT_FALSE(t.partial);
        EXPECT_TRUE(t.multi_leg);
        EXPECT_EQ(2u, t.entry_count);
        EXPECT_EQ(1u, t.exit_count);
        EXPECT_DOUBLE_EQ(0.02, t.entry_qty);
        EXPECT_DOUBLE_EQ(3.0, t.gross);
        EXPECT_NEAR(0.108, t.fees, 1e-12);
        EXPECT_NEAR(2.892, t.net, 1e-12);
        EXPECT_EQ(140, t.when_ns);
        EXPECT_EQ("xau_team:v10", t.attribution_key);
    }

    // Partial close: 4 of 10 lots -> still open, pnl stays in open_net.
    {
        const std::vector<TradeRecord> rows{
            makeRow("partial-entry", "xau_team:p:1", "xau_team:p:1", 100,
                    "buy", 10.0, 0.0, 0.0, "pp-partial"),
            makeRow("paper_exit_pp-partial_1", "xau_team:p:1",
                    "xau_team:p:1", 130, "sell", 4.0, 1.0, 0.54,
                    "pp-partial"),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        const auto &t = trips[0];
        EXPECT_FALSE(t.closed);
        EXPECT_TRUE(t.partial);
        EXPECT_DOUBLE_EQ(1.0, t.gross);
        EXPECT_DOUBLE_EQ(0.54, t.fees);
        EXPECT_NEAR(0.46, t.net, 1e-12);
        EXPECT_EQ(130, t.when_ns); // last exit, even when open/partial
    }

    // Multi-exit full close: entry 3 lots, three exits of 1.
    {
        const std::vector<TradeRecord> rows{
            makeRow("multi-entry", "m_multi", "m_multi", 100, "buy", 3.0,
                    0.0, 0.0, "pp-multi"),
            makeRow("paper_exit_pp-multi_1", "m_multi", "m_multi", 110,
                    "sell", 1.0, 0.50, 0.0, "pp-multi"),
            makeRow("paper_exit_pp-multi_2", "m_multi", "m_multi", 120,
                    "sell", 1.0, -0.20, 0.0, "pp-multi"),
            makeRow("paper_exit_pp-multi_3", "m_multi", "m_multi", 130,
                    "sell", 1.0, -0.12, 0.0, "pp-multi"),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        const auto &t = trips[0];
        EXPECT_TRUE(t.closed);
        EXPECT_TRUE(t.multi_leg);
        EXPECT_EQ(1u, t.entry_count);
        EXPECT_EQ(3u, t.exit_count);
        EXPECT_NEAR(0.18, t.net, 1e-12);
        EXPECT_EQ(130, t.when_ns);
        EXPECT_EQ("m_multi", t.attribution_key);
        EXPECT_EQ("engine", t.attribution_family);
    }

    // Legacy side inference: no close prefix, opposite-side leg is the exit.
    {
        const std::vector<TradeRecord> rows{
            makeRow("legacy-buy", "momentum_scalper", "", 100, "buy", 1.0,
                    0.0, 0.0, "pos-legacy-fut"),
            makeRow("legacy-sell", "momentum_scalper", "", 200, "sell", 1.0,
                    2.0, 0.06, "pos-legacy-fut"),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(1u, trips.size());
        EXPECT_TRUE(trips[0].closed);
        EXPECT_DOUBLE_EQ(2.0, trips[0].gross);
        EXPECT_NEAR(1.94, trips[0].net, 1e-12);
        EXPECT_EQ("momentum_scalper", trips[0].attribution_key);
    }

    // Unpaired rows: each is its own single-row trip keyed row:<order_id>.
    {
        const std::vector<TradeRecord> rows{
            makeRow("legacy-1", "", "", 100, "buy", 0.01, 0.0, 0.06),
            makeRow("legacy-2", "ext_close_x", "ext_close_x", 200, "sell",
                    0.01, 0.5, 0.0),
        };
        const auto trips = buildTrips(rows);
        ASSERT_EQ(2u, trips.size());
        for (const auto &t : trips)
        {
            EXPECT_TRUE(t.unpaired);
            EXPECT_TRUE(t.key.starts_with("row:"));
        }
    }

    // pnl on a non-exit leg folds into gross; on an open trip it is flagged.
    {
        const std::vector<TradeRecord> closed_rows{
            makeRow("old-entry", "xau_team:m:1", "xau_team:m:1", 100, "buy",
                    0.01, 5.0, 0.0, "pp-old"),
            makeRow("old-exit", "xau_team:m:1", "xau_team:m:1", 200, "sell",
                    0.01, 2.0, 0.06, "pp-old"),
        };
        const auto trips = buildTrips(closed_rows);
        ASSERT_EQ(1u, trips.size());
        EXPECT_TRUE(trips[0].closed);
        EXPECT_DOUBLE_EQ(7.0, trips[0].gross);
        EXPECT_NEAR(6.94, trips[0].net, 1e-12);
        EXPECT_FALSE(trips[0].pnl_on_open_trip);

        const std::vector<TradeRecord> open_rows{
            makeRow("open-1", "xau_team:m:2", "xau_team:m:2", 100, "buy",
                    0.01, 5.0, 0.0, "pp-open"),
            makeRow("open-2", "xau_team:m:2", "xau_team:m:2", 110, "buy",
                    0.01, 0.0, 0.06, "pp-open"),
        };
        const auto open_trips = buildTrips(open_rows);
        ASSERT_EQ(1u, open_trips.size());
        EXPECT_FALSE(open_trips[0].closed);
        EXPECT_DOUBLE_EQ(5.0, open_trips[0].gross);
        EXPECT_TRUE(open_trips[0].pnl_on_open_trip);
    }
}

// ---------------------------------------------------------------------------
// 5. summarize(): partition, window, reconciliation invariants
// ---------------------------------------------------------------------------

TEST(TradeAttribution, SummarizeInvariantsAndWindow)
{
    const std::int64_t t0 = 1797652800000000000LL; // 2026-12-19 12:00 CST
    const std::int64_t day_start = 1797696000000000000LL; // 2026-12-20 00:00 CST
    const std::int64_t t1 = 1797739200000000000LL; // 2026-12-20 12:00 CST
    const std::int64_t t2 = 1797782400000000000LL; // 2026-12-21 00:00 CST

    std::vector<TradeRecord> rows{
        // closed strategy +1.00 (fees 0.06) at t1
        makeRow("s-entry", "xau_team:m:1", "xau_team:m:1", t1, "buy", 0.01,
                0.0, 0.06, "pp-s"),
        makeRow("paper_exit_pp-s_1", "xau_team:m:1", "xau_team:m:1",
                t1 + 10, "sell", 0.01, 1.0, 0.0, "pp-s"),
        // closed manual -0.50 (fees 0.06) at t1
        makeRow("ext_open_pp-m", "ext_close_pp-m", "ext_close_pp-m", t1,
                "sell", 0.01, 0.0, 0.0, "pp-m"),
        makeRow("ext_close_pp-m", "ext_close_pp-m", "ext_close_pp-m",
                t1 + 20, "buy", 0.01, -0.50, 0.06, "pp-m"),
        // open entry at t1 with fee 0.04
        makeRow("open-e", "xau_team:m:2", "xau_team:m:2", t1 + 30, "buy",
                0.01, 0.0, 0.04, "pp-open"),
        // closed strategy at t0 (prior Beijing day)
        makeRow("early-entry", "xau_team:m:1", "xau_team:m:1", t0 + 100,
                "buy", 0.01, 0.0, 0.10, "pp-early"),
        makeRow("paper_exit_pp-early_1", "xau_team:m:1",
                "xau_team:m:1", t0 + 200, "sell", 0.01, 0.50, 0.0,
                "pp-early"),
        // cancelled row: must never be summed
        makeRow("cancel-1", "xau_team:m:1", "xau_team:m:1", t1 + 40, "buy",
                0.01, 9.0, 9.0, "pp-cancel", "", "", "", "cancelled"),
    };

    const auto trips = buildTrips(rows);
    ASSERT_EQ(4u, trips.size()); // cancelled excluded from trips

    const auto all = summarize(trips, rows, unboundedScope());
    EXPECT_EQ(8, all.totals.rows);
    EXPECT_EQ(7, all.totals.filled_rows);
    EXPECT_EQ(1, all.totals.non_filled_rows);
    EXPECT_EQ(4, all.totals.trips);
    EXPECT_EQ(3, all.totals.closed_trips);
    EXPECT_EQ(1, all.totals.open_trips);
    ASSERT_EQ(2u, all.by_class.size());
    EXPECT_EQ("strategy", all.by_class[0].cls);
    EXPECT_EQ("manual", all.by_class[1].cls);
    EXPECT_EQ(2, all.by_class[0].trips);
    EXPECT_EQ(1, all.by_class[1].trips);
    // strategy: (1.0 - 0.06) + (0.5 - 0.10) = 1.34; manual: -0.50 - 0.06.
    EXPECT_NEAR(1.34, all.by_class[0].net, 1e-12);
    EXPECT_NEAR(-0.56, all.by_class[1].net, 1e-12);
    EXPECT_NEAR(all.by_class[0].net + all.by_class[1].net,
                all.totals.closed_net, 1e-12);
    EXPECT_NEAR(all.totals.closed_net + all.totals.open_net,
                all.totals.net, 1e-12);
    EXPECT_NEAR(-0.04, all.totals.open_net, 1e-12);
    EXPECT_TRUE(all.reconciliation.ok);
    EXPECT_NEAR(0.0, all.reconciliation.residual_usd, 1e-12);
    EXPECT_EQ(0, all.reconciliation.orphan_trips);
    EXPECT_EQ(0, all.reconciliation.unpaired_trips);
    ASSERT_EQ(2u, all.by_day.size());
    EXPECT_EQ("2026-12-20", all.by_day[0].date_key); // newest first
    EXPECT_EQ("2026-12-19", all.by_day[1].date_key);
    EXPECT_EQ(2, all.by_day[0].trips);
    EXPECT_EQ(1, all.by_day[0].open);
    EXPECT_NEAR(0.38, all.by_day[0].net, 1e-12); // 0.94 - 0.56
    EXPECT_NEAR(0.94, all.by_day[0].strategy_net, 1e-12);
    EXPECT_NEAR(-0.56, all.by_day[0].manual_net, 1e-12);
    EXPECT_NEAR(0.16, all.by_day[0].fees, 1e-12); // .06 + .06 + .04
    EXPECT_EQ(1, all.by_day[1].trips);
    EXPECT_NEAR(0.40, all.by_day[1].net, 1e-12); // early strategy trip
    EXPECT_NEAR(0.10, all.by_day[1].fees, 1e-12);

    // Windowed scope: only the 12-20 trips (entry+exit of pp-s both inside,
    // pp-m both inside, open entry inside; early trip outside).
    AttributionScope one_day;
    one_day.from_ns = day_start;
    one_day.to_ns = t2 - 1;
    const auto day = summarize(trips, rows, one_day);
    EXPECT_EQ(3, day.totals.trips);
    EXPECT_EQ(2, day.totals.closed_trips);
    EXPECT_EQ(1, day.totals.open_trips);
    EXPECT_EQ(1, day.totals.non_filled_rows);
    EXPECT_EQ(5, day.totals.filled_rows);
    EXPECT_NEAR(0.94, day.by_class[0].net, 1e-12);
    EXPECT_NEAR(-0.56, day.by_class[1].net, 1e-12);
    EXPECT_NEAR(0.34, day.totals.net, 1e-12); // 0.94 - 0.56 - 0.04
    EXPECT_TRUE(day.reconciliation.ok);
    EXPECT_NEAR(0.0, day.reconciliation.residual_usd, 1e-12);
    ASSERT_EQ(1u, day.by_day.size());
    EXPECT_EQ("2026-12-20", day.by_day[0].date_key);
}

TEST(TradeAttribution, ReconciliationDetectsDroppedDuplicatedOrPerturbedTrips)
{
    const std::int64_t t = 1797739200000000000LL;
    std::vector<TradeRecord> rows{
        makeRow("recon-entry-1", "xau_team:m:1", "xau_team:m:1", t, "buy",
                0.01, 0.0, 0.06, "pp-recon-1"),
        makeRow("paper_exit_pp-recon-1_1", "xau_team:m:1", "xau_team:m:1",
                t + 10, "sell", 0.01, 1.0, 0.0, "pp-recon-1"),
        makeRow("recon-entry-2", "xau_team:m:2", "xau_team:m:2", t + 20,
                "buy", 0.01, 0.0, 0.04, "pp-recon-2"),
        makeRow("paper_exit_pp-recon-2_1", "xau_team:m:2", "xau_team:m:2",
                t + 30, "sell", 0.01, 0.5, 0.0, "pp-recon-2"),
    };
    const auto trips = buildTrips(rows);
    ASSERT_EQ(2u, trips.size());
    const auto baseline = summarize(trips, rows, unboundedScope());
    ASSERT_TRUE(baseline.reconciliation.ok);
    EXPECT_EQ(4, baseline.reconciliation.attributed_rows);
    EXPECT_EQ(4, baseline.reconciliation.db.filled_rows);
    EXPECT_EQ(0, baseline.reconciliation.unmapped_filled_rows);
    EXPECT_EQ(0, baseline.reconciliation.duplicate_filled_rows);
    EXPECT_EQ(0, baseline.reconciliation.stray_legs);
    EXPECT_EQ(0, baseline.reconciliation.misgrouped_legs);

    // 1. Drop one leg from a trip: the raw row is still on the DB side, so
    //    the grouping bug surfaces as an unmapped row, a leg-count mismatch
    //    and a nonzero residual.
    {
        auto broken = trips;
        broken[0].legs.erase(broken[0].legs.begin());
        broken[0].is_exit.erase(broken[0].is_exit.begin());
        broken[0].gross = 1.0;
        broken[0].fees = 0.0;
        broken[0].net = 1.0;
        const auto dropped = summarize(broken, rows, unboundedScope());
        EXPECT_FALSE(dropped.reconciliation.ok);
        EXPECT_EQ(1, dropped.reconciliation.unmapped_filled_rows);
        EXPECT_EQ(3, dropped.reconciliation.attributed_rows);
        EXPECT_EQ(4, dropped.reconciliation.db.filled_rows);
        EXPECT_GT(std::fabs(dropped.reconciliation.residual_usd), 0.01);
    }

    // 2. Duplicate one leg: the raw row is counted once on the DB side but
    //    twice in the trip buckets -> coverage and residual both fail.
    {
        auto broken = trips;
        const TradeRecord *dup_leg = broken[0].legs.front();
        const bool dup_exit = broken[0].is_exit.front();
        broken[0].legs.push_back(dup_leg);
        broken[0].is_exit.push_back(dup_exit);
        broken[0].fees += rows[0].fees;
        broken[0].net = broken[0].gross - broken[0].fees;
        const auto duplicated = summarize(broken, rows, unboundedScope());
        EXPECT_FALSE(duplicated.reconciliation.ok);
        EXPECT_EQ(1, duplicated.reconciliation.duplicate_filled_rows);
        EXPECT_EQ(5, duplicated.reconciliation.attributed_rows);
        EXPECT_EQ(4, duplicated.reconciliation.db.filled_rows);
        EXPECT_GT(std::fabs(duplicated.reconciliation.residual_usd), 0.01);
    }

    // 3. Duplicate a zero-pnl/zero-fee leg without changing the aggregates:
    //    the residual stays zero, so only the independent coverage check can
    //    catch the grouping bug.
    {
        auto broken = trips;
        const TradeRecord *dup_leg = broken[0].legs.front();
        const bool dup_exit = broken[0].is_exit.front();
        broken[0].legs.push_back(dup_leg);
        broken[0].is_exit.push_back(dup_exit);
        broken[0].gross = trips[0].gross;
        broken[0].fees = trips[0].fees;
        broken[0].net = trips[0].net;
        const auto duplicated = summarize(broken, rows, unboundedScope());
        EXPECT_FALSE(duplicated.reconciliation.ok);
        EXPECT_EQ(1, duplicated.reconciliation.duplicate_filled_rows);
        EXPECT_NEAR(0.0, duplicated.reconciliation.residual_usd, 1e-12);
    }

    // 4. Perturb a trip aggregate without touching raw rows: the residual
    //    check alone fails the report.
    {
        auto broken = trips;
        broken[0].gross += 0.49;
        broken[0].net += 0.49;
        const auto perturbed = summarize(broken, rows, unboundedScope());
        EXPECT_FALSE(perturbed.reconciliation.ok);
        EXPECT_NEAR(-0.49, perturbed.reconciliation.residual_usd, 1e-9);
        EXPECT_EQ(0, perturbed.reconciliation.unmapped_filled_rows);
        EXPECT_EQ(0, perturbed.reconciliation.duplicate_filled_rows);
    }

    // 5. Windowed scope: dropping a leg from a selected trip is caught even
    //    though the DB side is selected by raw row group key, because the
    //    raw rows for that key stay on the DB side.
    {
        AttributionScope window;
        window.from_ns = t;
        window.to_ns = t + 100;
        auto broken = trips;
        broken[0].legs.erase(broken[0].legs.begin());
        broken[0].is_exit.erase(broken[0].is_exit.begin());
        broken[0].gross = 0.0;
        broken[0].fees = 0.0;
        broken[0].net = 0.0;
        const auto dropped = summarize(broken, rows, window);
        EXPECT_FALSE(dropped.reconciliation.ok);
        EXPECT_EQ(4, dropped.reconciliation.db.filled_rows);
        EXPECT_EQ(3, dropped.reconciliation.attributed_rows);
        EXPECT_EQ(1, dropped.reconciliation.unmapped_filled_rows);
    }

    // 6. Swap the entry legs between the two trips: every row still appears
    //    exactly once and the totals/residual stay identical, so only the
    //    per-trip group-key check catches the cross-trip mis-grouping.
    {
        auto broken = trips;
        const TradeRecord *leg0 = broken[0].legs.front();
        const TradeRecord *leg1 = broken[1].legs.front();
        broken[0].legs.front() = leg1;
        broken[1].legs.front() = leg0;
        // Keep identical aggregates so residual stays zero (the two entries
        // differ only in fees, but totals are preserved by summing trips).
        broken[0].gross = trips[0].gross;
        broken[0].fees = trips[0].fees;
        broken[0].net = trips[0].net;
        broken[1].gross = trips[1].gross;
        broken[1].fees = trips[1].fees;
        broken[1].net = trips[1].net;
        const auto misgrouped = summarize(broken, rows, unboundedScope());
        EXPECT_FALSE(misgrouped.reconciliation.ok);
        EXPECT_EQ(2, misgrouped.reconciliation.misgrouped_legs);
        EXPECT_EQ(0, misgrouped.reconciliation.unmapped_filled_rows);
        EXPECT_EQ(0, misgrouped.reconciliation.duplicate_filled_rows);
        EXPECT_NEAR(0.0, misgrouped.reconciliation.residual_usd, 1e-12);
    }
}

TEST(TradeAttribution, UnpairedAndAmbiguousCounters)
{
    const std::vector<TradeRecord> rows{
        // unpaired orphan ext_close_: manual -0.28
        makeRow("ext_close_legacy", "ext_close_legacy", "ext_close_legacy",
                300, "sell", 0.01, -0.28, 0.0),
        // unpaired open entry with fees 0.06
        makeRow("legacy-entry", "xau_team:legacy:1", "xau_team:legacy:1",
                100, "buy", 0.01, 0.0, 0.06),
        // ambiguous orphan close_: strategy -0.20
        makeRow("close_pp-x", "close_pp-x", "close_pp-x", 400, "sell", 0.01,
                -0.20, 0.0, "pp-x"),
    };
    const auto trips = buildTrips(rows);
    const auto summary = summarize(trips, rows, unboundedScope());
    EXPECT_EQ(2, summary.reconciliation.unpaired_trips);
    EXPECT_NEAR(-0.34, summary.reconciliation.unpaired_net, 1e-12);
    EXPECT_EQ(1, summary.reconciliation.ambiguous_trips);
    EXPECT_NEAR(-0.20, summary.reconciliation.ambiguous_net, 1e-12);
    EXPECT_NEAR(-0.20, summary.by_strategy.back().net, 1e-12);
    EXPECT_EQ("unattributed", summary.by_strategy.back().key);
    EXPECT_TRUE(summary.by_strategy.back().ambiguous);
}

// ---------------------------------------------------------------------------
// 6. Committed attribution fixture: pinned sums + reconciliation to the cent
// ---------------------------------------------------------------------------

TEST(TradeAttributionFixture, ReconcilesToTheCent)
{
    const auto fixture = kAttributionDir / "trades-attribution.db";
    ASSERT_TRUE(std::filesystem::exists(fixture));
    EXPECT_EQ(36864u, std::filesystem::file_size(fixture));

    // 1. Raw SQL DB side, read-only, independent of the C++ grouper.
    {
        SQLite::Database db(fixture.string(), SQLite::OPEN_READONLY);
        SQLite::Statement stmt(db,
            "SELECT COUNT(*), "
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN 1 ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN pnl ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN fees ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN pnl-fees ELSE 0 END),0) "
            "FROM trades");
        ASSERT_TRUE(stmt.executeStep());
        EXPECT_EQ(30, stmt.getColumn(0).getInt());
        EXPECT_EQ(29, stmt.getColumn(1).getInt());
        EXPECT_NEAR(7.62, stmt.getColumn(2).getDouble(), 1e-9);
        EXPECT_NEAR(1.356, stmt.getColumn(3).getDouble(), 1e-9);
        EXPECT_NEAR(6.264, stmt.getColumn(4).getDouble(), 1e-9);
        EXPECT_EQ(5, db.execAndGet("PRAGMA user_version").getInt());
        int cols = 0;
        SQLite::Statement info(db, "PRAGMA table_info(trades)");
        while (info.executeStep())
        {
            ++cols;
        }
        EXPECT_EQ(27, cols);
    }

    // 2. Open a copy through the real recorder (never the fixture in place).
    const TempDbFile temp(fixture, "trades-attribution-copy.db");
    {
        auto opened = TradeRecorder::open(temp);
        ASSERT_TRUE(ok(opened)) << error(opened).message;
        auto &recorder = value(opened);
        auto rows_result = recorder.getTrades("", 0, 0);
        ASSERT_TRUE(ok(rows_result)) << error(rows_result).message;
        const auto &rows = value(rows_result);
        ASSERT_EQ(30u, rows.size());

        const auto trips = buildTrips(rows);
        ASSERT_EQ(16u, trips.size());
        const auto summary = summarize(trips, rows, unboundedScope());

        // Totals + identity.
        EXPECT_EQ(30, summary.totals.rows);
        EXPECT_EQ(29, summary.totals.filled_rows);
        EXPECT_EQ(1, summary.totals.non_filled_rows);
        EXPECT_EQ(16, summary.totals.trips);
        EXPECT_EQ(13, summary.totals.closed_trips);
        EXPECT_EQ(3, summary.totals.open_trips);
        EXPECT_NEAR(7.62, summary.totals.gross, 1e-9);
        EXPECT_NEAR(1.356, summary.totals.fees, 1e-9);
        EXPECT_NEAR(6.264, summary.totals.net, 1e-9);
        EXPECT_NEAR(6.62, summary.totals.closed_gross, 1e-9);
        EXPECT_NEAR(0.696, summary.totals.closed_fees, 1e-9);
        EXPECT_NEAR(5.924, summary.totals.closed_net, 1e-9);
        EXPECT_NEAR(1.00, summary.totals.open_gross, 1e-9);
        EXPECT_NEAR(0.66, summary.totals.open_fees, 1e-9);
        EXPECT_NEAR(0.34, summary.totals.open_net, 1e-9);

        // by_class: strategy + manual == closed, exact to the cent.
        ASSERT_EQ(2u, summary.by_class.size());
        EXPECT_EQ("strategy", summary.by_class[0].cls);
        EXPECT_EQ(7, summary.by_class[0].trips);
        EXPECT_NEAR(7.47, summary.by_class[0].gross, 1e-9);
        EXPECT_NEAR(0.456, summary.by_class[0].fees, 1e-9);
        EXPECT_NEAR(7.014, summary.by_class[0].net, 1e-9);
        EXPECT_EQ(5, summary.by_class[0].wins);
        EXPECT_EQ("manual", summary.by_class[1].cls);
        EXPECT_EQ(6, summary.by_class[1].trips);
        EXPECT_NEAR(-0.85, summary.by_class[1].gross, 1e-9);
        EXPECT_NEAR(0.24, summary.by_class[1].fees, 1e-9);
        EXPECT_NEAR(-1.09, summary.by_class[1].net, 1e-9);
        EXPECT_EQ(2, summary.by_class[1].wins);
        EXPECT_NEAR(summary.by_class[0].net + summary.by_class[1].net,
                    summary.totals.closed_net, 1e-9);
        EXPECT_NEAR(summary.totals.closed_net + summary.totals.open_net,
                    summary.totals.net, 1e-9);
        EXPECT_NEAR(summary.totals.net, 6.264, 1e-9);
        // No per-trip/per-bucket rounding: the class sums are raw doubles,
        // and their integer cents add up to the closed total's cents.
        EXPECT_EQ(std::llround(summary.totals.closed_net * 100.0),
                  std::llround(summary.by_class[0].net * 100.0)
                      + std::llround(summary.by_class[1].net * 100.0));
        EXPECT_EQ(592LL, std::llround(summary.totals.closed_net * 100.0));
        EXPECT_EQ(std::llround(summary.totals.net * 100.0),
                  std::llround(summary.totals.closed_net * 100.0)
                      + std::llround(summary.totals.open_net * 100.0));

        // Reconciliation block.
        EXPECT_TRUE(summary.reconciliation.ok);
        EXPECT_NEAR(0.0, summary.reconciliation.residual_usd, 1e-9);
        EXPECT_NEAR(0.01, summary.reconciliation.tolerance_usd, 1e-12);
        EXPECT_EQ(30, summary.reconciliation.db.rows);
        EXPECT_EQ(29, summary.reconciliation.db.filled_rows);
        EXPECT_EQ(1, summary.reconciliation.db.non_filled_rows);
        EXPECT_EQ(29, summary.reconciliation.attributed_rows);
        EXPECT_EQ(0, summary.reconciliation.unmapped_filled_rows);
        EXPECT_EQ(0, summary.reconciliation.duplicate_filled_rows);
        EXPECT_EQ(0, summary.reconciliation.stray_legs);
        EXPECT_EQ(0, summary.reconciliation.misgrouped_legs);
        EXPECT_EQ(0, summary.reconciliation.misgrouped_legs);
        EXPECT_NEAR(7.62, summary.reconciliation.db.gross, 1e-9);
        EXPECT_NEAR(1.356, summary.reconciliation.db.fees, 1e-9);
        EXPECT_NEAR(6.264, summary.reconciliation.db.net, 1e-9);
        EXPECT_NEAR(6.264, summary.reconciliation.attributed_net, 1e-9);
        EXPECT_NEAR(5.924, summary.reconciliation.closed_net, 1e-9);
        EXPECT_NEAR(0.34, summary.reconciliation.open_net, 1e-9);
        EXPECT_EQ(1, summary.reconciliation.ambiguous_trips);
        EXPECT_NEAR(-0.20, summary.reconciliation.ambiguous_net, 1e-9);
        EXPECT_EQ(2, summary.reconciliation.unpaired_trips);
        EXPECT_NEAR(-0.34, summary.reconciliation.unpaired_net, 1e-9);
        EXPECT_EQ(5, summary.reconciliation.orphan_trips); // #5, #6, #7, #13, #16
        EXPECT_EQ(3, summary.reconciliation.multi_leg_trips); // #1, #11, #16

        // by_strategy pins.
        std::map<std::string, AttributionStrategyBucket> by_strategy;
        for (const auto &bucket : summary.by_strategy)
        {
            by_strategy.emplace(bucket.key, bucket);
        }
        ASSERT_EQ(6u, by_strategy.size());
        EXPECT_EQ(2, by_strategy.at("xau_team:supertrend_1m").trips);
        EXPECT_NEAR(5.162, by_strategy.at("xau_team:supertrend_1m").net, 1e-9);
        EXPECT_EQ("team", by_strategy.at("xau_team:supertrend_1m").family);
        EXPECT_EQ(1, by_strategy.at("xau_team:bouncy_1m").trips);
        EXPECT_NEAR(-2.06, by_strategy.at("xau_team:bouncy_1m").net, 1e-9);
        EXPECT_EQ(1, by_strategy.at("xau_team:v10").trips);
        EXPECT_NEAR(2.892, by_strategy.at("xau_team:v10").net, 1e-9);
        EXPECT_EQ(1, by_strategy.at("m_multi").trips);
        EXPECT_NEAR(0.18, by_strategy.at("m_multi").net, 1e-9);
        EXPECT_EQ(1, by_strategy.at("sim_mirror").trips);
        EXPECT_NEAR(1.04, by_strategy.at("sim_mirror").net, 1e-9);
        EXPECT_EQ(1, by_strategy.at("unattributed").trips);
        EXPECT_NEAR(-0.20, by_strategy.at("unattributed").net, 1e-9);
        EXPECT_TRUE(by_strategy.at("unattributed").ambiguous);
        double strategy_net = 0.0;
        for (const auto &bucket : summary.by_strategy)
        {
            strategy_net += bucket.net;
        }
        EXPECT_NEAR(7.014, strategy_net, 1e-9);

        // by_manual_origin pins.
        std::map<std::string, AttributionManualBucket> origins;
        for (const auto &bucket : summary.by_manual_origin)
        {
            origins.emplace(bucket.source, bucket);
        }
        ASSERT_EQ(4u, origins.size());
        EXPECT_EQ(1, origins.at("recorded").trips);
        EXPECT_NEAR(-0.36, origins.at("recorded").net, 1e-9);
        EXPECT_EQ(2, origins.at("entry_ext_open").trips);
        EXPECT_NEAR(-0.82, origins.at("entry_ext_open").net, 1e-9);
        EXPECT_EQ(2, origins.at("orphan_ext_close").trips);
        EXPECT_NEAR(0.19, origins.at("orphan_ext_close").net, 1e-9);
        EXPECT_EQ(1, origins.at("orphan_manual_trace").trips);
        EXPECT_NEAR(-0.10, origins.at("orphan_manual_trace").net, 1e-9);

        // by_day pins (Beijing UTC+8, newest first).
        ASSERT_EQ(3u, summary.by_day.size());
        const auto &d20 = summary.by_day[0];
        EXPECT_EQ("2026-12-20", d20.date_key);
        EXPECT_EQ(11, d20.trips);
        EXPECT_EQ(0, d20.open);
        EXPECT_EQ(5, d20.wins);
        EXPECT_NEAR(3.942, d20.strategy_net, 1e-9);
        EXPECT_NEAR(-1.09, d20.manual_net, 1e-9);
        EXPECT_NEAR(2.852, d20.net, 1e-9);
        EXPECT_NEAR(0.588, d20.fees, 1e-9);
        EXPECT_NEAR(-0.20, d20.ambiguous_net, 1e-9);
        const auto &d19 = summary.by_day[1];
        EXPECT_EQ("2026-12-19", d19.date_key);
        EXPECT_EQ(1, d19.trips);
        EXPECT_EQ(3, d19.open);
        EXPECT_EQ(3, d19.open_trips);
        EXPECT_NEAR(0.18, d19.net, 1e-9);
        EXPECT_NEAR(0.66, d19.fees, 1e-9);
        EXPECT_NEAR(0.66, d19.open_fees, 1e-9);
        const auto &d18 = summary.by_day[2];
        EXPECT_EQ("2026-12-18", d18.date_key);
        EXPECT_EQ(1, d18.trips);
        EXPECT_NEAR(2.892, d18.net, 1e-9);
        EXPECT_NEAR(0.108, d18.fees, 1e-9);

        // Window over 2026-12-19 only: complete trips + cancelled count.
        AttributionScope one_day;
        one_day.from_ns = 1797609600000000000LL; // 2026-12-19 00:00 CST
        one_day.to_ns = 1797695999999999999LL;   // 2026-12-19 23:59:59.999999999 CST
        const auto day = summarize(trips, rows, one_day);
        EXPECT_EQ(4, day.totals.trips);
        EXPECT_EQ(1, day.totals.closed_trips);
        EXPECT_EQ(3, day.totals.open_trips);
        EXPECT_EQ(7, day.totals.filled_rows);
        EXPECT_EQ(1, day.totals.non_filled_rows);
        EXPECT_EQ(7, day.reconciliation.attributed_rows);
        EXPECT_EQ(0, day.reconciliation.unmapped_filled_rows);
        EXPECT_EQ(0, day.reconciliation.duplicate_filled_rows);
        EXPECT_NEAR(1.18, day.totals.gross, 1e-9);
        EXPECT_NEAR(0.66, day.totals.fees, 1e-9);
        EXPECT_NEAR(0.52, day.totals.net, 1e-9);
        EXPECT_NEAR(0.18, day.by_class[0].net, 1e-9);
        EXPECT_NEAR(0.0, day.by_class[1].net, 1e-9);
        EXPECT_TRUE(day.reconciliation.ok);
        EXPECT_NEAR(0.0, day.reconciliation.residual_usd, 1e-9);
        ASSERT_EQ(1u, day.by_day.size());
        EXPECT_EQ("2026-12-19", day.by_day[0].date_key);

        // Per-trip spot checks of the most important provenance branches.
        auto trip_by_key = [&](const std::string &key) -> const AttributionTrip *
        { return findTrip(trips, key); };
        const auto *supertrend = trip_by_key("pp-attr-1");
        ASSERT_NE(nullptr, supertrend);
        EXPECT_EQ("strategy", supertrend->attribution_class);
        EXPECT_EQ("xau_team:supertrend_1m", supertrend->attribution_key);
        EXPECT_EQ("entry_team_tag", supertrend->attribution_source);
        const auto *bouncy = trip_by_key("pp-attr-2");
        ASSERT_NE(nullptr, bouncy);
        EXPECT_EQ("strategy", bouncy->attribution_class);
        EXPECT_EQ("xau_team:bouncy_1m", bouncy->attribution_key);
        const auto *ambiguous = trip_by_key("pp-attr-6");
        ASSERT_NE(nullptr, ambiguous);
        EXPECT_EQ("strategy", ambiguous->attribution_class);
        EXPECT_EQ("unattributed", ambiguous->attribution_key);
        EXPECT_TRUE(ambiguous->ambiguous);
        EXPECT_EQ("orphan_strategy_close", ambiguous->attribution_source);
        const auto *recorded_manual = trip_by_key("pp-attr-9");
        ASSERT_NE(nullptr, recorded_manual);
        EXPECT_EQ("manual", recorded_manual->attribution_class);
        EXPECT_EQ("recorded", recorded_manual->attribution_source);
        EXPECT_TRUE(recorded_manual->recorded);
        const auto *recorded_signal = trip_by_key("pp-attr-10");
        ASSERT_NE(nullptr, recorded_signal);
        EXPECT_EQ("strategy", recorded_signal->attribution_class);
        EXPECT_EQ("xau_team:supertrend_1m", recorded_signal->attribution_key);
        EXPECT_EQ("recorded", recorded_signal->attribution_source);
        const auto *partial = trip_by_key("pp-attr-15");
        ASSERT_NE(nullptr, partial);
        EXPECT_FALSE(partial->closed);
        EXPECT_TRUE(partial->partial);
        EXPECT_NEAR(0.46, partial->net, 1e-9);
        const auto *multi = trip_by_key("pp-attr-16");
        ASSERT_NE(nullptr, multi);
        EXPECT_TRUE(multi->closed);
        EXPECT_TRUE(multi->multi_leg);
        EXPECT_NEAR(0.18, multi->net, 1e-9);

        // The committed fixture must not have grown side files.
        EXPECT_FALSE(std::filesystem::exists(fixture.string() + "-wal"));
        EXPECT_FALSE(std::filesystem::exists(fixture.string() + "-shm"));
    }
}

// ---------------------------------------------------------------------------
// 7. Legacy epoch fixture: v1 → v5 migration + honest unpaired reconciliation
// ---------------------------------------------------------------------------

TEST(TradeAttributionFixture, LegacyEpochsMigratesAndReconciles)
{
    const auto fixture = kReconciliationDir / "trades-paper-epochs.db";
    ASSERT_TRUE(std::filesystem::exists(fixture));
    const auto size_before = std::filesystem::file_size(fixture);

    const TempDbFile temp(fixture, "trades-paper-epochs-copy.db");
    {
        auto opened = TradeRecorder::open(temp);
        ASSERT_TRUE(ok(opened)) << error(opened).message;
        auto &recorder = value(opened);
        auto rows_result = recorder.getTrades("", 0, 0);
        ASSERT_TRUE(ok(rows_result)) << error(rows_result).message;
        const auto &rows = value(rows_result);
        ASSERT_EQ(210u, rows.size());
        for (const auto &row : rows)
        {
            ASSERT_EQ("filled", row.final_status);
            EXPECT_EQ("", row.attribution_class); // legacy rows stay empty
            EXPECT_EQ("", row.attribution_key);
        }

        const auto trips = buildTrips(rows);
        ASSERT_EQ(210u, trips.size());
        for (const auto &trip : trips)
        {
            EXPECT_TRUE(trip.unpaired);
            EXPECT_EQ(1u, trip.legs.size());
        }

        const auto summary = summarize(trips, rows, unboundedScope("", ""));
        EXPECT_EQ(210, summary.totals.rows);
        EXPECT_EQ(210, summary.totals.filled_rows);
        EXPECT_EQ(0, summary.totals.non_filled_rows);
        EXPECT_EQ(210, summary.totals.trips);
        EXPECT_EQ(103, summary.totals.closed_trips);
        EXPECT_EQ(107, summary.totals.open_trips);
        EXPECT_NEAR(-99.22, summary.totals.gross, 1e-6);
        EXPECT_NEAR(6.18, summary.totals.fees, 1e-6);
        EXPECT_NEAR(-105.40, summary.totals.net, 1e-6);

        ASSERT_EQ(2u, summary.by_class.size());
        EXPECT_EQ("strategy", summary.by_class[0].cls);
        EXPECT_EQ(103, summary.by_class[0].trips);
        EXPECT_EQ(0, summary.by_class[1].trips);
        EXPECT_NEAR(-99.22, summary.by_class[0].gross, 1e-6);
        EXPECT_NEAR(2.70, summary.by_class[0].fees, 1e-6);
        EXPECT_NEAR(-101.92, summary.by_class[0].net, 1e-6);
        EXPECT_NEAR(0.0, summary.by_class[1].net, 1e-9);
        EXPECT_NEAR(-99.22, summary.totals.closed_gross, 1e-6);
        EXPECT_NEAR(2.70, summary.totals.closed_fees, 1e-6);
        EXPECT_NEAR(-101.92, summary.totals.closed_net, 1e-6);
        EXPECT_NEAR(0.0, summary.totals.open_gross, 1e-9);
        EXPECT_NEAR(3.48, summary.totals.open_fees, 1e-6);
        EXPECT_NEAR(-3.48, summary.totals.open_net, 1e-6);
        EXPECT_NEAR(-105.40,
                    summary.totals.closed_net + summary.totals.open_net, 1e-6);

        EXPECT_TRUE(summary.reconciliation.ok);
        EXPECT_LE(std::fabs(summary.reconciliation.residual_usd), 0.01);
        EXPECT_NEAR(-105.40, summary.reconciliation.db.net, 1e-6);
        EXPECT_EQ(210, summary.reconciliation.db.filled_rows);
        EXPECT_EQ(210, summary.reconciliation.unpaired_trips);
        EXPECT_NEAR(-105.40, summary.reconciliation.unpaired_net, 1e-6);

        // Copy migrated to v5 with 27 columns; the committed fixture did not.
        SQLite::Database db(temp, SQLite::OPEN_READONLY);
        EXPECT_EQ(5, db.execAndGet("PRAGMA user_version").getInt());
        int cols = 0;
        SQLite::Statement info(db, "PRAGMA table_info(trades)");
        while (info.executeStep())
        {
            ++cols;
        }
        EXPECT_EQ(27, cols);
    }
    EXPECT_EQ(size_before, std::filesystem::file_size(fixture));
    EXPECT_FALSE(std::filesystem::exists(fixture.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(fixture.string() + "-shm"));
}
