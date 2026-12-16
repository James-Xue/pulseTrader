// test_manual_hedge_registry.cpp — ManualHedgeRegistry unit tests.

#include "control/ManualHedgeRegistry.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using pulse::control::ManualHedgeRegistry;
using pulse::control::VenuePositionRow;

namespace
{

std::filesystem::path tempRegistryPath()
{
    return std::filesystem::temp_directory_path()
        / ("manual-hedge-test-"
           + std::to_string(static_cast<long long>(::getpid())) + ".json");
}

class ManualHedgeRegistryTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_path = tempRegistryPath();
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }

    std::filesystem::path m_path;
};

} // namespace

TEST_F(ManualHedgeRegistryTest, MissingFileLoadsAsEmpty)
{
    ManualHedgeRegistry registry(m_path);
    EXPECT_TRUE(registry.load());
    EXPECT_TRUE(registry.empty());
    EXPECT_EQ(0, registry.list()["hedges"].size());
}

TEST_F(ManualHedgeRegistryTest, PositionIdIsPersistedAndReloaded)
{
    {
        ManualHedgeRegistry registry(m_path);
        ASSERT_TRUE(registry.load());
        const auto added = registry.add(
            { { "position_id", "17653462" },
              { "symbol", "XAUUSD" },
              { "side", "buy" },
              { "volume", 0.02 },
              { "note", "weekend hedge" } });
        ASSERT_TRUE(pulse::ok(added));
        EXPECT_EQ("position", pulse::value(added)["kind"]);
        EXPECT_EQ("17653462",
                  pulse::value(added)["exchange_position_id"]);
        EXPECT_EQ("pending", pulse::value(added)["status"]);
    }

    ManualHedgeRegistry reloaded(m_path);
    ASSERT_TRUE(reloaded.load());
    ASSERT_EQ(1, reloaded.list()["hedges"].size());
    const auto entry = reloaded.list()["hedges"][0];
    EXPECT_EQ("17653462", entry["id"]);
    EXPECT_DOUBLE_EQ(0.02, entry["volume"].get<double>());
    EXPECT_EQ("weekend hedge", entry["note"]);
    EXPECT_TRUE(reloaded.isHedgeExchangeId("17653462"));
}

TEST_F(ManualHedgeRegistryTest, BareOrderIdDefaultsToOrderKind)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    const auto added = registry.add({ { "id", "72000000000000001" } });
    ASSERT_TRUE(pulse::ok(added));
    EXPECT_EQ("order", pulse::value(added)["kind"]);
    EXPECT_EQ("72000000000000001", pulse::value(added)["order_id"]);
}

TEST_F(ManualHedgeRegistryTest, DuplicateAddIsIdempotent)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "id", "17653462" },
                                         { "kind", "position" } })));
    ASSERT_TRUE(pulse::ok(registry.add({ { "id", "17653462" },
                                         { "kind", "position" },
                                         { "note", "updated" } })));
    ASSERT_EQ(1, registry.list()["hedges"].size());
    EXPECT_EQ("updated", registry.list()["hedges"][0]["note"]);
}

TEST_F(ManualHedgeRegistryTest, PositionKindBindsWhenVenueRowAppears)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "position_id", "17653462" },
                                         { "volume", 0.02 } })));

    const std::vector<VenuePositionRow> rows{
        { "17653462", "XAUUSD", "buy", 0.02, 1'797'200'000'000LL },
    };
    EXPECT_EQ(1, registry.bindPending(rows, nlohmann::json::object()));
    EXPECT_EQ("bound", registry.list()["hedges"][0]["status"]);
    EXPECT_TRUE(registry.bindEnginePosition("17653462", "XAUUSD_Buy_sync"));

    const auto entry = registry.find("17653462");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("XAUUSD_Buy_sync", entry->engine_position_id);
}

TEST_F(ManualHedgeRegistryTest, OrderTicketBindsThroughFilledHistory)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "order_id", "72000000000000001" },
                                         { "volume", 0.02 } })));

    constexpr std::int64_t kTicket = 72'000'000'000'000'001LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 2 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
        // A trigger order sharing the volume must be ignored.
        nlohmann::json{
            { "order_id", 72'000'000'000'000'002LL },
            { "state", 4 },
            { "order_opt_type", 4 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup + 5 },
        },
    });

    const std::vector<VenuePositionRow> rows{
        // A different position that must not be bound to the ticket.
        { "17653460", "XAUUSD", "buy", 0.01, (kSetup + 10) * 1000LL },
        // The hedge position opened 20 s after the order.
        { "17653462", "XAUUSD", "buy", 0.02, (kSetup + 20) * 1000LL },
    };
    EXPECT_EQ(1, registry.bindPending(rows, history));
    const auto entry = registry.find("72000000000000001");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653462", entry->exchange_position_id);
    EXPECT_TRUE(registry.isHedgeExchangeId("17653462"));
    EXPECT_FALSE(registry.isHedgeExchangeId("17653460"));
}

TEST_F(ManualHedgeRegistryTest, BareIdBindsWhenThePositionAppearsLater)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    // Recorded before the engine's sync imported the fill: the bare id is
    // classified as an order ticket.
    ASSERT_TRUE(pulse::ok(registry.add({ { "id", "17653462" } })));

    const std::vector<VenuePositionRow> rows{
        { "17653462", "XAUUSD", "sell", 0.02, 1'797'200'000'000LL },
    };
    EXPECT_EQ(1, registry.bindPending(rows, nlohmann::json::object()));
    const auto entry = registry.find("17653462");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653462", entry->exchange_position_id);
    EXPECT_EQ("sell", entry->side);
}

TEST_F(ManualHedgeRegistryTest, UnfilledOrderStaysPending)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "order_id", "72000000000000003" } })));

    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", 72'000'000'000'000'003LL },
            { "state", 0 }, // pending, not filled
            { "order_opt_type", 2 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", 1'797'200'000LL },
        },
    });
    EXPECT_EQ(0, registry.bindPending({}, history));
    EXPECT_EQ("pending", registry.list()["hedges"][0]["status"]);
}

TEST_F(ManualHedgeRegistryTest, RemoveMatchesAnyIdentity)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "position_id", "17653462" } })));
    ASSERT_TRUE(registry.bindEnginePosition("17653462", "XAUUSD_Buy_sync"));

    EXPECT_TRUE(registry.remove("XAUUSD_Buy_sync"));
    EXPECT_TRUE(registry.empty());
}

TEST_F(ManualHedgeRegistryTest, DuplicateIdentitiesMergeIntoOneEntry)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    constexpr std::int64_t kTicket = 72'000'000'000'000'009LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", std::to_string(kTicket) }, { "volume", 0.02 } })));
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "17653469" } })));

    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 2 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    const std::vector<VenuePositionRow> rows{
        { "17653469", "XAUUSD", "buy", 0.02, (kSetup + 10) * 1000LL },
    };
    (void)registry.bindPending(rows, history);

    // The two registrations describe one hedge: merged, not duplicated.
    ASSERT_EQ(1, registry.list()["hedges"].size());
    const auto entry = registry.find("17653469");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ(std::to_string(kTicket), entry->order_id);
}

TEST_F(ManualHedgeRegistryTest, RetargetFollowsTheSyncAdoption)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    // Recorded while the fill-created position still carried the opening
    // ticket; the sync then adopts it into the venue record id.
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "72000000000000011" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000011",
                                            "XAUUSD_Buy_1"));
    EXPECT_TRUE(registry.retargetExchangePosition(
        "72000000000000011", "17653481"));
    const auto entry = registry.find("XAUUSD_Buy_1");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("17653481", entry->exchange_position_id);
    EXPECT_EQ("bound", entry->status);
}

TEST_F(ManualHedgeRegistryTest, RetargetDoesNotFollowAStaleEngineId)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "17653462" } })));
    ASSERT_TRUE(registry.bindEnginePosition("17653462",
                                            "XAUUSD_Sell_sync"));

    // The old venue id belongs to no entry, and an empty old venue id is
    // rejected outright. The colliding engine-local id must not move this
    // registration onto another position — that is how an orphaned
    // `XAUUSD_Sell_sync` registration used to capture a restored position's
    // venue id.
    EXPECT_FALSE(registry.retargetExchangePosition("17659999",
                                                   "17659998"));
    EXPECT_FALSE(registry.retargetExchangePosition("", "17659998"));
    const auto entry = registry.find("17653462");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("17653462", entry->exchange_position_id);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
}

TEST_F(ManualHedgeRegistryTest, EngineIdMatchRequiresBoundStatusAndMatchingVenue)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "17653462" },
          { "engine_position_id", "XAUUSD_Sell_sync" } })));

    // A caller-supplied engine id is ignored; the entry starts pending with
    // no process-local identity.
    const auto added = registry.find("17653462");
    ASSERT_TRUE(added.has_value());
    EXPECT_TRUE(added->engine_position_id.empty());
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Sell_sync",
                                                  "17653462"));

    ASSERT_TRUE(registry.bindEnginePosition("17653462",
                                            "XAUUSD_Sell_sync"));
    EXPECT_TRUE(registry.isHedgeEnginePositionId("XAUUSD_Sell_sync",
                                                 "17653462"));
    // A recycled `_sync` id on a different venue position, a wrong engine id
    // and a missing exchange id must all be rejected.
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Sell_sync",
                                                  "17659999"));
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Sell_1",
                                                  "17653462"));
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Sell_sync", ""));

    // Orphaning clears the process-local id but keeps the venue registration
    // alive for a reappearing row.
    EXPECT_TRUE(registry.markOrphaned("17653462"));
    const auto orphaned = registry.find("17653462");
    ASSERT_TRUE(orphaned.has_value());
    EXPECT_EQ("orphaned", orphaned->status);
    EXPECT_TRUE(orphaned->engine_position_id.empty());
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Sell_sync",
                                                  "17653462"));
    EXPECT_TRUE(registry.isHedgeExchangeId("17653462"));
}

TEST_F(ManualHedgeRegistryTest, EngineIdMatchAcceptsVenueByOpeningTicket)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000005" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000005",
                                            "XAUUSD_Buy_1"));
    EXPECT_TRUE(registry.isHedgeEnginePositionId("XAUUSD_Buy_1",
                                                 "72000000000000005"));
    EXPECT_FALSE(registry.isHedgeEnginePositionId("XAUUSD_Buy_1",
                                                  "72000000000000006"));
}

TEST_F(ManualHedgeRegistryTest, LoadClearsStaleProcessLocalEngineIds)
{
    {
        std::ofstream output(m_path);
        output << R"({"schema":1,"hedges":[
            {"id":"17653462","kind":"position","symbol":"XAUUSD","volume":0.03,"order_id":"","exchange_position_id":"17653462","engine_position_id":"XAUUSD_Sell_sync","status":"orphaned","note":"","created_at_ms":1},
            {"id":"17653463","kind":"position","symbol":"XAUUSD","volume":0.01,"order_id":"","exchange_position_id":"17653463","engine_position_id":"XAUUSD_Buy_1","status":"bound","note":"","created_at_ms":2}
        ]})";
    }

    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    const auto listed = registry.list();
    ASSERT_EQ(2, listed["hedges"].size());
    for (const auto &entry : listed["hedges"])
    {
        EXPECT_TRUE(entry["engine_position_id"].get<std::string>().empty());
    }
    // The cleaned state is written back so the next run does not reload the
    // stale ids.
    std::ifstream input(m_path);
    const auto persisted = nlohmann::json::parse(input);
    for (const auto &entry : persisted["hedges"])
    {
        EXPECT_TRUE(entry["engine_position_id"].get<std::string>().empty());
    }
}

TEST_F(ManualHedgeRegistryTest, MarkOrphanedMatchesOpeningTicket)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    // An order-kind entry binds to the opening ticket first; a fill-created
    // position still carrying that ticket as its exchange id must also mark
    // the entry orphaned.
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000005" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000005",
                                            "XAUUSD_Buy_1"));
    EXPECT_TRUE(registry.markOrphaned("72000000000000005"));
    const auto entry = registry.find("72000000000000005");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("orphaned", entry->status);
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(ManualHedgeRegistryTest, MarkOrphanedTicketDoesNotOrphanLiveVenueBinding)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000005" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000005",
                                            "XAUUSD_Buy_1"));
    // Bind the venue record id P while the entry keeps ticket T in order_id
    // (the normal history-resolved state).
    ASSERT_TRUE(registry.retargetExchangePosition("72000000000000005",
                                                  "17653490"));
    ASSERT_TRUE(registry.bindEnginePosition("17653490", "XAUUSD_Buy_sync"));

    // Pruning a stale fill twin that carried ticket T must NOT orphan the
    // registration now bound to the live venue id P.
    EXPECT_FALSE(registry.markOrphaned("72000000000000005"));
    auto entry = registry.find("17653490");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("XAUUSD_Buy_sync", entry->engine_position_id);

    // Losing the venue row itself does orphan it and clears the engine id.
    EXPECT_TRUE(registry.markOrphaned("17653490"));
    entry = registry.find("17653490");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("orphaned", entry->status);
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(ManualHedgeRegistryTest, BoundTicketOnlyEntryResolvesThroughHistory)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000007" },
          { "volume", 0.02 },
          { "side", "buy" } })));
    // Bound to the fill-created twin by its opening ticket: no venue record
    // id yet, so the entry must stay "unresolved" and keep retrying history.
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000007",
                                            "XAUUSD_Buy_1"));
    const VenuePositionRow row{ "17653495", "XAUUSD", "buy", 0.02,
                                1'797'200'200'000LL };
    // The narrow registry matcher stays pending-only; the engine's row loop
    // decides whether a bound ticket-only entry can claim a row via twin/time.
    EXPECT_FALSE(registry.matchesPendingOrder(row));

    constexpr std::int64_t kTicket = 72'000'000'000'000'007LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 1 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    EXPECT_EQ(1, registry.bindPending(
        { VenuePositionRow{ "17653495", "XAUUSD", "buy", 0.02,
                            (kSetup + 20) * 1000LL } },
        history));

    const auto entry = registry.find("17653495");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653495", entry->exchange_position_id);
    EXPECT_EQ(std::to_string(kTicket), entry->order_id);
    EXPECT_TRUE(entry->engine_position_id.empty());
    EXPECT_FALSE(registry.matchesPendingOrder(row));
}

TEST_F(ManualHedgeRegistryTest, OrphanedOrderTicketRetriesHistoryAndRebinds)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000009" },
          { "volume", 0.02 },
          { "side", "buy" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000009",
                                            "XAUUSD_Buy_1"));
    ASSERT_TRUE(registry.markOrphaned("72000000000000009"));
    ASSERT_TRUE(registry.list()["hedges"][0]["status"] == "orphaned");

    constexpr std::int64_t kTicket = 72'000'000'000'000'009LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 1 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    EXPECT_EQ(1, registry.bindPending(
        { VenuePositionRow{ "17653497", "XAUUSD", "buy", 0.02,
                            (kSetup + 20) * 1000LL } },
        history));
    const auto entry = registry.find("17653497");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653497", entry->exchange_position_id);
    EXPECT_EQ(std::to_string(kTicket), entry->order_id);
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(ManualHedgeRegistryTest, OrphanedPositionTicketRetriesHistoryAndRebinds)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "72000000000000010" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000010",
                                            "XAUUSD_Buy_1"));
    ASSERT_TRUE(registry.markOrphaned("72000000000000010"));

    constexpr std::int64_t kTicket = 72'000'000'000'000'010LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 1 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    EXPECT_EQ(1, registry.bindPending(
        { VenuePositionRow{ "17653498", "XAUUSD", "buy", 0.02,
                            (kSetup + 20) * 1000LL } },
        history));
    const auto entry = registry.find("17653498");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653498", entry->exchange_position_id);
    EXPECT_EQ("72000000000000010", entry->order_id);
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(ManualHedgeRegistryTest, TakeRemovesAndReturnsTheEntry)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "17653462" } })));
    const auto taken = registry.take("17653462");
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ("17653462", taken->exchange_position_id);
    EXPECT_TRUE(registry.empty());
    EXPECT_FALSE(registry.take("17653462").has_value());
}

TEST_F(ManualHedgeRegistryTest, PositionKindTicketEntryResolvesThroughHistory)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    // Added by engine-local id while the fill twin still carried the opening
    // ticket as its exchange id: the entry is position-kind with the ticket
    // in exchange_position_id and no order_id yet.
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "position_id", "72000000000000008" } })));
    ASSERT_TRUE(registry.bindEnginePosition("72000000000000008",
                                            "XAUUSD_Buy_1"));

    constexpr std::int64_t kTicket = 72'000'000'000'000'008LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 1 },
            { "symbol", "XAUUSD" },
            { "side", 2 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    EXPECT_EQ(1, registry.bindPending(
        { VenuePositionRow{ "17653496", "XAUUSD", "buy", 0.02,
                            (kSetup + 15) * 1000LL } },
        history));

    const auto entry = registry.find("17653496");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("17653496", entry->exchange_position_id);
    // The ticket is preserved for the sync adoption exact-match.
    EXPECT_EQ("72000000000000008", entry->order_id);
    EXPECT_TRUE(entry->engine_position_id.empty());
    EXPECT_TRUE(registry.isHedgeExchangeId("72000000000000008"));
}

TEST_F(ManualHedgeRegistryTest, PendingOrderMatchesVenueRowsForAdoptionGuard)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add(
        { { "order_id", "72000000000000012" }, { "volume", 0.02 },
          { "side", "sell" } })));

    EXPECT_TRUE(registry.matchesPendingOrder(
        VenuePositionRow{ "17653482", "XAUUSD", "sell", 0.02, 0 }));
    EXPECT_FALSE(registry.matchesPendingOrder(
        VenuePositionRow{ "17653483", "XAUUSD", "buy", 0.02, 0 }));
    EXPECT_FALSE(registry.matchesPendingOrder(
        VenuePositionRow{ "17653484", "XAUUSD", "sell", 0.01, 0 }));

    // Once bound through the order history, the row is no longer "pending":
    // the adoption guard stops firing for it.
    constexpr std::int64_t kTicket = 72'000'000'000'000'012LL;
    constexpr std::int64_t kSetup = 1'797'200'000LL;
    nlohmann::json history;
    history["data"]["list"] = nlohmann::json::array({
        nlohmann::json{
            { "order_id", kTicket },
            { "state", 4 },
            { "order_opt_type", 1 },
            { "symbol", "XAUUSD" },
            { "side", 1 },
            { "volume", 0.02 },
            { "time_setup", kSetup },
        },
    });
    (void)registry.bindPending(
        { VenuePositionRow{ "17653482", "XAUUSD", "sell", 0.02,
                            (kSetup + 5) * 1000LL } },
        history);
    EXPECT_FALSE(registry.matchesPendingOrder(
        VenuePositionRow{ "17653482", "XAUUSD", "sell", 0.02, 0 }));
}

TEST_F(ManualHedgeRegistryTest, OrphanedRegistrationSurvivesAndPromotes)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    ASSERT_TRUE(pulse::ok(registry.add({ { "position_id", "17653470" } })));

    EXPECT_TRUE(registry.markOrphaned("17653470"));
    EXPECT_EQ("orphaned", registry.list()["hedges"][0]["status"]);
    // The id match stays alive so a reappearing row is recognised.
    EXPECT_TRUE(registry.isHedgeExchangeId("17653470"));

    EXPECT_TRUE(registry.bindEnginePosition("17653470", "XAUUSD_Buy_sync"));
    EXPECT_EQ("bound", registry.list()["hedges"][0]["status"]);
}

TEST_F(ManualHedgeRegistryTest, CorruptFileLoadsEmptyAndReportsFailure)
{
    {
        std::ofstream output(m_path);
        output << "this is not json";
    }
    ManualHedgeRegistry registry(m_path);
    EXPECT_FALSE(registry.load());
    EXPECT_TRUE(registry.empty());
}

TEST_F(ManualHedgeRegistryTest, TypeMismatchedFieldsLoadEmptyWithoutThrowing)
{
    // nlohmann value<T>() throws on a wrong field type; load() must catch it
    // and fail closed instead of aborting the engine at startup.
    {
        std::ofstream output(m_path);
        output << R"({"schema":"1","hedges":[]})";
    }
    {
        ManualHedgeRegistry registry(m_path);
        EXPECT_FALSE(registry.load());
        EXPECT_TRUE(registry.empty());
    }
    {
        std::ofstream output(m_path);
        output << R"({"schema":1,"hedges":[{"id":"1","kind":"position","volume":"0.02"}]})";
    }
    {
        ManualHedgeRegistry registry(m_path);
        EXPECT_FALSE(registry.load());
        EXPECT_TRUE(registry.empty());
    }
}

TEST_F(ManualHedgeRegistryTest, InvalidKindAndNegativeVolumeAreRejected)
{
    ManualHedgeRegistry registry(m_path);
    ASSERT_TRUE(registry.load());
    EXPECT_FALSE(pulse::ok(registry.add({ { "order_id", "1" },
                                           { "kind", "sideways" } })));
    EXPECT_FALSE(pulse::ok(registry.add({ { "order_id", "1" },
                                           { "volume", -0.01 } })));
    EXPECT_TRUE(registry.empty());
}
