// test_trade_recorder.cpp — Core tests for TradeRecorder (Phase 2)

#include "trade_recorder/TradeRecorder.hpp"

#include "execution/ExecutionReport.hpp"

#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <unistd.h>

using namespace pulse;
using namespace pulse::trade_recorder;
using namespace pulse::execution;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace
{

ExecutionReport make_report(
    const std::string &order_id = "ORD001",
    double filled_qty = 0.001,
    double avg_price = 65000.0,
    double fees = 0.26,
    OrderStatus status = OrderStatus::Filled)
{
    ExecutionReport r;
    r.order_id = order_id;
    r.client_order_id = "momentum_scalper";
    r.symbol = "BTC_USDT";
    r.side = Side::Buy;
    r.type = OrderType::Market;
    r.requested_qty = 0.001;
    r.filled_qty = filled_qty;
    r.avg_fill_price = avg_price;
    r.submit_mid_price = 64990.0;
    r.slippage_bps = 1.54;
    r.fees = fees;
    r.latency = std::chrono::milliseconds(120);
    r.submit_time = std::chrono::system_clock::now();
    r.fill_time = r.submit_time + r.latency;
    r.final_status = status;
    return r;
}

TradeRecorder open_memory_db()
{
    auto result = TradeRecorder::open(":memory:");
    EXPECT_TRUE(ok(result));
    return std::move(value(result));
}

/// Unique per-process temporary DB path with RAII cleanup (removed even when
/// an assertion fails or the test returns early).
class TempDbFile
{
  public:
    explicit TempDbFile(const std::string &name)
    {
        static std::atomic<unsigned long> sequence{ 0 };
        const std::filesystem::path target =
            std::filesystem::temp_directory_path()
            / (name + "-" + std::to_string(::getpid()) + "-"
               + std::to_string(sequence.fetch_add(1)));
        m_path = target.string();
        cleanup();
    }
    ~TempDbFile() { cleanup(); }
    TempDbFile(const TempDbFile &) = delete;
    TempDbFile &operator=(const TempDbFile &) = delete;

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

} // anonymous namespace

// ---------------------------------------------------------------------------
// 1. Open / close
// ---------------------------------------------------------------------------

TEST(TradeRecorder, OpenCreatesDatabaseFile)
{
    const std::string path = "/tmp/test_pulse_trades.db";
    std::filesystem::remove(path);

    auto result = TradeRecorder::open(path);
    ASSERT_TRUE(ok(result));
    EXPECT_TRUE(std::filesystem::exists(path));

    value(result).close();
    std::filesystem::remove(path);
}

TEST(TradeRecorder, OpenCreatesTableAndIndexes)
{
    auto recorder = open_memory_db();
    EXPECT_EQ(0, recorder.tradeCount());
}

TEST(TradeRecorder, OpenExistingDatabase)
{
    const std::string path = "/tmp/test_pulse_reopen.db";
    std::filesystem::remove(path);

    // Open, insert, close.
    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        auto &rec = value(result);
        EXPECT_TRUE(ok(rec.recordTrade(make_report(), 1.5, "test")));
    }

    // Reopen — data should persist.
    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        EXPECT_EQ(1, value(result).tradeCount());
    }

    std::filesystem::remove(path);
}

TEST(TradeRecorder, OpenInvalidPath)
{
    auto result = TradeRecorder::open("/no/such/directory/trades.db");
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::TradeRecorderDbError, error(result).code);
}

// ---------------------------------------------------------------------------
// 2. Record trades
// ---------------------------------------------------------------------------

TEST(TradeRecorder, RecordTradeFilled)
{
    auto recorder = open_memory_db();
    auto report = make_report();
    report.final_status = OrderStatus::Filled;

    auto result = recorder.recordTrade(report, 2.5, "momentum_scalper");
    ASSERT_TRUE(ok(result));
    EXPECT_EQ(1, recorder.tradeCount());
}

TEST(TradeRecorder, RecordTradeCancelled)
{
    auto recorder = open_memory_db();
    auto report = make_report("ORD002", 0.0, 0.0, 0.0, OrderStatus::Cancelled);

    auto result = recorder.recordTrade(report, 0.0, "");
    ASSERT_TRUE(ok(result));
    EXPECT_EQ(1, recorder.tradeCount());
}

TEST(TradeRecorder, RecordTradeDuplicateOrderId)
{
    auto recorder = open_memory_db();
    auto report = make_report("DUP001");

    EXPECT_TRUE(ok(recorder.recordTrade(report, 1.0, "strat")));

    auto dup_result = recorder.recordTrade(report, 1.0, "strat");
    ASSERT_FALSE(ok(dup_result));
    EXPECT_EQ(ErrorCode::TradeRecorderDuplicate, error(dup_result).code);
}

TEST(TradeRecorder, RecordTradeAllFieldsPreserved)
{
    auto recorder = open_memory_db();
    auto report = make_report("FULL001", 0.005, 42000.0, 1.05);
    report.client_order_id = "my_client_id";
    report.side = Side::Sell;
    report.type = OrderType::Limit;
    report.submit_mid_price = 41990.0;
    report.slippage_bps = 2.38;
    report.latency = std::chrono::milliseconds(250);

    // M18: pass market metadata explicitly (futures, 10x, quanto 0.0001).
    EXPECT_TRUE(ok(recorder.recordTrade(report, 5.75, "orderbook_scalper",
                                        MarketType::Futures, 10.0, 0.0001)));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    auto &trades = value(query);
    ASSERT_EQ(1u, trades.size());

    const auto &t = trades[0];
    EXPECT_EQ("FULL001", t.order_id);
    EXPECT_EQ("my_client_id", t.client_order_id);
    EXPECT_EQ("BTC_USDT", t.symbol);
    EXPECT_EQ("sell", t.side);
    EXPECT_EQ("limit", t.order_type);
    EXPECT_DOUBLE_EQ(0.001, t.requested_qty);
    EXPECT_DOUBLE_EQ(0.005, t.filled_qty);
    EXPECT_DOUBLE_EQ(42000.0, t.avg_fill_price);
    EXPECT_DOUBLE_EQ(41990.0, t.submit_mid_price);
    EXPECT_NEAR(2.38, t.slippage_bps, 0.01);
    EXPECT_DOUBLE_EQ(1.05, t.fees);
    EXPECT_DOUBLE_EQ(5.75, t.pnl);
    EXPECT_EQ(250, t.latency_ms);
    EXPECT_EQ("filled", t.final_status);
    EXPECT_EQ("orderbook_scalper", t.strategy_name);
    // M18 columns.
    EXPECT_EQ("futures", t.market_type);
    EXPECT_DOUBLE_EQ(10.0, t.leverage);
    EXPECT_DOUBLE_EQ(0.0001, t.quanto_multiplier);
}

TEST(TradeRecorder, RecordTradeZeroPnl)
{
    auto recorder = open_memory_db();
    EXPECT_TRUE(ok(recorder.recordTrade(make_report(), 0.0, "")));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    EXPECT_DOUBLE_EQ(0.0, value(query)[0].pnl);
}

TEST(TradeRecorder, RecordTradeNegativePnl)
{
    auto recorder = open_memory_db();
    EXPECT_TRUE(ok(recorder.recordTrade(make_report(), -5.2, "strat")));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    EXPECT_DOUBLE_EQ(-5.2, value(query)[0].pnl);
}

TEST(TradeRecorder, RecordTradeMultiple)
{
    auto recorder = open_memory_db();

    for (int i = 0; i < 5; ++i)
    {
        EXPECT_TRUE(ok(
            recorder.recordTrade(
                make_report("MULTI" + std::to_string(i)), 1.0, "s")));
    }

    EXPECT_EQ(5, recorder.tradeCount());
}

TEST(TradeRecorder, CloseAndReopen)
{
    const std::string path = "/tmp/test_pulse_close_reopen.db";
    std::filesystem::remove(path);

    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        auto &rec = value(result);
        EXPECT_TRUE(ok(rec.recordTrade(make_report("P001"), 1.0, "s1")));
        EXPECT_TRUE(ok(rec.recordTrade(make_report("P002"), 2.0, "s2")));
        rec.checkpoint();
        rec.close();
    }

    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        EXPECT_EQ(2, value(result).tradeCount());
    }

    std::filesystem::remove(path);
}

TEST(TradeRecorder, CheckpointDoesNotThrow)
{
    auto recorder = open_memory_db();
    EXPECT_TRUE(ok(recorder.recordTrade(make_report(), 0.0, "")));
    recorder.checkpoint();
    EXPECT_EQ(1, recorder.tradeCount());
}

TEST(TradeRecorder, RecordTradeEmptyStrategyName)
{
    auto recorder = open_memory_db();
    EXPECT_TRUE(ok(recorder.recordTrade(make_report(), 0.0, "")));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    EXPECT_EQ("", value(query)[0].strategy_name);
}

TEST(TradeRecorder, RecordTradePartialFill)
{
    auto recorder = open_memory_db();
    auto report = make_report("PARTIAL001", 0.0005, 65000.0, 0.13);
    report.requested_qty = 0.001;  // requested 0.001 but only filled 0.0005

    EXPECT_TRUE(ok(recorder.recordTrade(report, 0.5, "strat")));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    const auto &t = value(query)[0];
    EXPECT_DOUBLE_EQ(0.001, t.requested_qty);
    EXPECT_DOUBLE_EQ(0.0005, t.filled_qty);
}

// ---------------------------------------------------------------------------
// 3. M18 columns — market metadata + schema migration
// ---------------------------------------------------------------------------

TEST(TradeRecorder, RecordTradeSpotDefaults)
{
    // 3-arg call → spot semantics (market_type=spot, leverage=1.0, quanto=1.0).
    auto recorder = open_memory_db();
    EXPECT_TRUE(ok(recorder.recordTrade(make_report("SPOT001"), 1.0, "s")));

    auto query = recorder.getTrades();
    ASSERT_TRUE(ok(query));
    const auto &t = value(query)[0];
    EXPECT_EQ("spot", t.market_type);
    EXPECT_DOUBLE_EQ(1.0, t.leverage);
    EXPECT_DOUBLE_EQ(1.0, t.quanto_multiplier);
}

TEST(TradeRecorder, FreshDatabaseSetsUserVersion)
{
    const std::string path = "/tmp/test_pulse_user_version.db";
    std::filesystem::remove(path);

    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        value(result).close();
    }

    SQLite::Database db(path, SQLite::OPEN_READONLY);
    SQLite::Statement stmt(db, "PRAGMA user_version");
    ASSERT_TRUE(stmt.executeStep());
    EXPECT_EQ(5, stmt.getColumn(0).getInt64());
}

TEST(TradeRecorder, MigrationUpgradesOldSchema)
{
    // Build a database with the pre-M18 17-column schema + one old row,
    // then open it with the current recorder: columns are added in place,
    // the old row is preserved with spot defaults, new inserts still work.
    const std::string path = "/tmp/test_pulse_old_schema.db";
    std::filesystem::remove(path);

    {
        SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec(R"(
CREATE TABLE trades (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id        TEXT    NOT NULL UNIQUE,
    client_order_id TEXT    DEFAULT '',
    timestamp       INTEGER NOT NULL,
    symbol          TEXT    NOT NULL,
    side            TEXT    NOT NULL,
    order_type      TEXT    NOT NULL,
    requested_qty   REAL    NOT NULL,
    filled_qty      REAL    NOT NULL,
    avg_fill_price  REAL    NOT NULL,
    submit_mid_price REAL   DEFAULT 0,
    slippage_bps    REAL    DEFAULT 0,
    fees            REAL    NOT NULL,
    pnl             REAL    DEFAULT 0,
    latency_ms      INTEGER NOT NULL,
    final_status    TEXT    NOT NULL,
    strategy_name   TEXT    DEFAULT ''
);
)");
        db.exec(R"(
INSERT INTO trades (order_id, client_order_id, timestamp, symbol, side,
                    order_type, requested_qty, filled_qty, avg_fill_price,
                    submit_mid_price, slippage_bps, fees, pnl, latency_ms,
                    final_status, strategy_name)
VALUES ('OLD001', '', 123, 'BTC_USDT', 'buy', 'market', 0.001, 0.001,
        65000, 64990, 1.5, 0.26, 2.5, 120, 'filled', 'old_strat');
)");
    }

    auto result = TradeRecorder::open(path);
    ASSERT_TRUE(ok(result)) << error(result).message;
    auto &rec = value(result);

    // Old row preserved with spot defaults for the new columns.
    auto query = rec.getTrades();
    ASSERT_TRUE(ok(query));
    ASSERT_EQ(1u, value(query).size());
    const auto &t = value(query)[0];
    EXPECT_EQ("OLD001", t.order_id);
    EXPECT_EQ("spot", t.market_type);
    EXPECT_DOUBLE_EQ(0.0, t.leverage);
    EXPECT_DOUBLE_EQ(1.0, t.quanto_multiplier);
    EXPECT_EQ("", t.exchange_position_id); // v2 default
    EXPECT_EQ(0, t.epoch);                 // v2 default
    EXPECT_FALSE(t.mfe_usd.has_value());   // v3: legacy rows are unknown
    EXPECT_FALSE(t.mae_usd.has_value());
    EXPECT_EQ("", t.position_id);          // v4 default
    EXPECT_EQ("", t.attribution_class);    // v5 default
    EXPECT_EQ("", t.attribution_key);      // v5 default

    // New inserts work after migration.
    EXPECT_TRUE(ok(rec.recordTrade(make_report("NEW001"), 1.0, "s")));
    EXPECT_EQ(2, rec.tradeCount());

    // Schema now has 27 columns (17 + market_type/leverage/quanto +
    // exchange_position_id/epoch + mfe_usd/mae_usd + position_id +
    // attribution_class/attribution_key).
    SQLite::Database db(path, SQLite::OPEN_READONLY);
    SQLite::Statement col_stmt(db, "PRAGMA table_info(trades)");
    int ncols = 0;
    while (col_stmt.executeStep())
    {
        ++ncols;
    }
    EXPECT_EQ(27, ncols);
}

TEST(TradeRecorder, MigrationIdempotentReopen)
{
    const std::string path = "/tmp/test_pulse_migration_reopen.db";
    std::filesystem::remove(path);

    // First open creates + migrates the schema.
    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result));
        EXPECT_TRUE(ok(value(result).recordTrade(make_report("V1A"), 1.0, "s")));
    }

    // Second open must not re-run ALTER on already-migrated columns.
    {
        auto result = TradeRecorder::open(path);
        ASSERT_TRUE(ok(result)) << error(result).message;
        auto &rec = value(result);
        EXPECT_EQ(1, rec.tradeCount());
        EXPECT_TRUE(ok(rec.recordTrade(make_report("V1B"), 2.0, "s")));
        EXPECT_EQ(2, rec.tradeCount());
    }
}

TEST(TradeRecorder, MigrateV1AppendsExchangePositionIdAndEpoch)
{
    // v1 -> v2 (audit 2026-11-27 #14): append every existing column keeps its
    // index, the old row is preserved, and a legacy 20-column reader still
    // works against the v2 file.
    const std::string path = "/tmp/test_pulse_v1_to_v2.db";
    std::filesystem::remove(path);
    {
        SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec(R"(
CREATE TABLE trades (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id        TEXT    NOT NULL UNIQUE,
    client_order_id TEXT    DEFAULT '',
    timestamp       INTEGER NOT NULL,
    symbol          TEXT    NOT NULL,
    side            TEXT    NOT NULL,
    order_type      TEXT    NOT NULL,
    requested_qty   REAL    NOT NULL,
    filled_qty      REAL    NOT NULL,
    avg_fill_price  REAL    NOT NULL,
    submit_mid_price REAL   DEFAULT 0,
    slippage_bps    REAL    DEFAULT 0,
    fees            REAL    NOT NULL,
    pnl             REAL    DEFAULT 0,
    latency_ms      INTEGER NOT NULL,
    final_status    TEXT    NOT NULL,
    strategy_name   TEXT    DEFAULT '',
    market_type     TEXT    NOT NULL DEFAULT 'spot',
    leverage        REAL    NOT NULL DEFAULT 0,
    quanto_multiplier REAL  NOT NULL DEFAULT 1
);
PRAGMA user_version = 1;
INSERT INTO trades (order_id, timestamp, symbol, side, order_type,
                    requested_qty, filled_qty, avg_fill_price, fees,
                    latency_ms, final_status)
VALUES ('V1ROW', 123, 'BTC_USDT', 'buy', 'market', 0.001, 0.001,
        65000, 0.26, 120, 'filled');
)");
    }

    auto result = TradeRecorder::open(path);
    ASSERT_TRUE(ok(result)) << error(result).message;
    auto &rec = value(result);

    // The legacy row keeps its data and gets the v2 defaults.
    auto query = rec.getTrades("BTC_USDT");
    ASSERT_TRUE(ok(query));
    ASSERT_EQ(1u, value(query).size());
    EXPECT_EQ("V1ROW", value(query)[0].order_id);
    EXPECT_EQ("", value(query)[0].exchange_position_id);
    EXPECT_EQ(0, value(query)[0].epoch);

    // A new row stamps the venue id and the current epoch.
    rec.setEpoch(3);
    auto report = make_report("V2ROW");
    report.exchange_position_id = "pp-276";
    ASSERT_TRUE(ok(rec.recordTrade(report, -3.77, "member")));

    auto rows = rec.getTrades("BTC_USDT");
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(2u, value(rows).size());
    ASSERT_EQ("V2ROW", value(rows)[0].order_id); // newest first
    EXPECT_EQ("pp-276", value(rows)[0].exchange_position_id);
    EXPECT_EQ(3, value(rows)[0].epoch);

    // Legacy reader: exactly the 20 v1 columns, by position.
    SQLite::Database db(path, SQLite::OPEN_READONLY);
    SQLite::Statement stmt(db,
        "SELECT id, order_id, client_order_id, timestamp, symbol, side, "
        "order_type, requested_qty, filled_qty, avg_fill_price, "
        "submit_mid_price, slippage_bps, fees, pnl, latency_ms, "
        "final_status, strategy_name, market_type, leverage, "
        "quanto_multiplier FROM trades WHERE order_id = 'V1ROW'");
    ASSERT_TRUE(stmt.executeStep());
    EXPECT_EQ("V1ROW", stmt.getColumn(1).getString());
    EXPECT_DOUBLE_EQ(1.0, stmt.getColumn(19).getDouble());
}

// ---------------------------------------------------------------------------
// v3: close excursions (MFE / MAE)
// ---------------------------------------------------------------------------

TEST(TradeRecorder, PersistsCloseExcursions)
{
    auto recorder = open_memory_db();
    auto report = make_report("CLOSE001");
    report.mfe_usd = 12.5;
    report.mae_usd = -3.75;

    ASSERT_TRUE(ok(recorder.recordTrade(report, 4.0, "xau_bouncy_1m",
                                        MarketType::Cfd, 10.0, 100.0)));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(1u, value(rows).size());
    ASSERT_TRUE(value(rows)[0].mfe_usd.has_value());
    ASSERT_TRUE(value(rows)[0].mae_usd.has_value());
    EXPECT_DOUBLE_EQ(12.5, *value(rows)[0].mfe_usd);
    EXPECT_DOUBLE_EQ(-3.75, *value(rows)[0].mae_usd);
}

TEST(TradeRecorder, EntryRowsLeaveExcursionsNull)
{
    auto recorder = open_memory_db();
    ASSERT_TRUE(ok(recorder.recordTrade(make_report("ENTRY001"), 0.0, "s")));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(1u, value(rows).size());
    EXPECT_FALSE(value(rows)[0].mfe_usd.has_value());
    EXPECT_FALSE(value(rows)[0].mae_usd.has_value());
}

TEST(TradeRecorder, SetExchangePositionIdBackfillsTheOpenRow)
{
    // CFD fills record the ORDER id; position sync later learns the venue
    // POSITION id and backfills the entry row so the history reader can pair
    // it with its exit (2026-12-10: entry ...741, close ...736).
    auto recorder = open_memory_db();
    auto report = make_report("ORD-OPEN");
    report.client_order_id = "sim_mirror:pp-1";
    report.exchange_position_id = "ORDER-ID-1";
    ASSERT_TRUE(ok(recorder.recordTrade(report, 0.0, "sim_mirror:pp-1",
                                        MarketType::Cfd, 1000.0, 100.0)));

    ASSERT_TRUE(ok(recorder.setExchangePositionId("sim_mirror:pp-1",
                                                  "POS-ID-9")));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(1u, value(rows).size());
    EXPECT_EQ("POS-ID-9", value(rows)[0].exchange_position_id);
}

TEST(TradeRecorder, PositionIdRoundTrips)
{
    // v4: the engine-local position id groups an entry with its exit when
    // the venue exposes no position id (live futures).
    auto recorder = open_memory_db();
    auto entry = make_report("ENTRY-POS");
    ASSERT_TRUE(ok(recorder.recordTrade(entry, 0.0, "momentum_scalper",
                                        MarketType::Futures, 200.0, 0.01,
                                        "BTC_USDT_Buy_7")));

    auto exit_report = make_report("EXIT-POS");
    exit_report.side = Side::Sell;
    ASSERT_TRUE(ok(recorder.recordTrade(exit_report, 1.5,
                                        "momentum_scalper",
                                        MarketType::Futures, 200.0, 0.01,
                                        "BTC_USDT_Buy_7")));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(2u, value(rows).size());
    for (const auto &row : value(rows))
    {
        EXPECT_EQ("BTC_USDT_Buy_7", row.position_id);
    }
}

TEST(TradeRecorder, RecordedAttributionRoundTrips)
{
    // v5 (requirement #27): recorded provenance is persisted and read back by
    // both getTrades and getTradesByStrategy; the defaulted params keep old
    // call sites compiling with empty values (legacy rows).
    auto recorder = open_memory_db();
    auto entry = make_report("ATTR-ENTRY");
    entry.exchange_position_id = "pp-attr-1";
    ASSERT_TRUE(ok(recorder.recordTrade(entry, 0.0, "xau_team:v10:000001",
                                        MarketType::Cfd, 1000.0, 100.0,
                                        "POS-ATTR-1", "strategy",
                                        "xau_team:v10")));
    auto exit = make_report("ATTR-EXIT");
    exit.side = Side::Sell;
    exit.exchange_position_id = "pp-attr-1";
    ASSERT_TRUE(ok(recorder.recordTrade(exit, 2.0, "xau_team:v10:000001",
                                        MarketType::Cfd, 1000.0, 100.0,
                                        "POS-ATTR-1", "strategy",
                                        "xau_team:v10")));
    // Defaulted call: legacy-style row keeps the empty provenance.
    ASSERT_TRUE(ok(recorder.recordTrade(make_report("ATTR-LEGACY"), 0.0,
                                        "legacy")));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(3u, value(rows).size());
    bool seen_legacy = false;
    for (const auto &row : value(rows))
    {
        if ("ATTR-LEGACY" == row.order_id)
        {
            seen_legacy = true;
            EXPECT_EQ("", row.attribution_class);
            EXPECT_EQ("", row.attribution_key);
        }
        else
        {
            EXPECT_EQ("strategy", row.attribution_class);
            EXPECT_EQ("xau_team:v10", row.attribution_key);
        }
    }
    EXPECT_TRUE(seen_legacy);

    const auto by_strategy =
        recorder.getTradesByStrategy("xau_team:v10:000001");
    ASSERT_TRUE(ok(by_strategy));
    ASSERT_EQ(2u, value(by_strategy).size());
    for (const auto &row : value(by_strategy))
    {
        EXPECT_EQ("strategy", row.attribution_class);
        EXPECT_EQ("xau_team:v10", row.attribution_key);
    }
}

TEST(TradeRecorder, MigrateV4AppendsAttributionColumns)
{
    // v4 -> v5 (requirement #27): append-only. A v4 binary reading the first
    // 25 columns by position keeps working; new inserts carry the v5 columns.
    const TempDbFile temp_db("test_pulse_v4_to_v5.db");
    const std::string &path = temp_db.str();
    {
        SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec(R"(
CREATE TABLE trades (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id        TEXT    NOT NULL UNIQUE,
    client_order_id TEXT    DEFAULT '',
    timestamp       INTEGER NOT NULL,
    symbol          TEXT    NOT NULL,
    side            TEXT    NOT NULL,
    order_type      TEXT    NOT NULL,
    requested_qty   REAL    NOT NULL,
    filled_qty      REAL    NOT NULL,
    avg_fill_price  REAL    NOT NULL,
    submit_mid_price REAL   DEFAULT 0,
    slippage_bps    REAL    DEFAULT 0,
    fees            REAL    NOT NULL,
    pnl             REAL    DEFAULT 0,
    latency_ms      INTEGER NOT NULL,
    final_status    TEXT    NOT NULL,
    strategy_name   TEXT    DEFAULT '',
    market_type     TEXT    NOT NULL DEFAULT 'spot',
    leverage        REAL    NOT NULL DEFAULT 0,
    quanto_multiplier REAL  NOT NULL DEFAULT 1,
    exchange_position_id TEXT DEFAULT '',
    epoch           INTEGER NOT NULL DEFAULT 0,
    mfe_usd         REAL DEFAULT NULL,
    mae_usd         REAL DEFAULT NULL,
    position_id     TEXT DEFAULT ''
);
PRAGMA user_version = 4;
INSERT INTO trades (order_id, timestamp, symbol, side, order_type,
                    requested_qty, filled_qty, avg_fill_price, fees,
                    latency_ms, final_status, strategy_name, market_type)
VALUES ('V4ROW', 123, 'XAUUSD', 'buy', 'market', 0.01, 0.01,
        4000, 0.06, 120, 'filled', 'xau_team:v10:000001', 'cfd');
)");
    }

    auto result = TradeRecorder::open(path);
    ASSERT_TRUE(ok(result)) << error(result).message;
    auto &rec = value(result);

    auto query = rec.getTrades("XAUUSD");
    ASSERT_TRUE(ok(query));
    ASSERT_EQ(1u, value(query).size());
    EXPECT_EQ("V4ROW", value(query)[0].order_id);
    EXPECT_EQ("", value(query)[0].attribution_class);
    EXPECT_EQ("", value(query)[0].attribution_key);

    auto report = make_report("V5ROW");
    report.symbol = "XAUUSD";
    report.exchange_position_id = "pp-v5";
    ASSERT_TRUE(ok(rec.recordTrade(report, 1.0, "xau_team:v10:000001",
                                   MarketType::Cfd, 1000.0, 100.0,
                                   "POS-V5", "strategy", "xau_team:v10")));
    auto rows = rec.getTrades("XAUUSD");
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(2u, value(rows).size());
    ASSERT_EQ("V5ROW", value(rows)[0].order_id);
    EXPECT_EQ("strategy", value(rows)[0].attribution_class);
    EXPECT_EQ("xau_team:v10", value(rows)[0].attribution_key);

    SQLite::Database db(path, SQLite::OPEN_READWRITE);
    EXPECT_EQ(5, db.execAndGet("PRAGMA user_version").getInt());
    // The v4 binary's explicit 25-column INSERT still succeeds after the
    // append-only migration; the two new v5 columns take their '' defaults.
    db.exec(R"(
INSERT INTO trades (
    id, order_id, client_order_id, timestamp, symbol, side, order_type,
    requested_qty, filled_qty, avg_fill_price, submit_mid_price,
    slippage_bps, fees, pnl, latency_ms, final_status, strategy_name,
    market_type, leverage, quanto_multiplier, exchange_position_id, epoch,
    mfe_usd, mae_usd, position_id)
VALUES (
    100, 'V4OLDINS', 'momentum_scalper', 124, 'XAUUSD', 'buy', 'market',
    0.01, 0.01, 4000.0, 0.0, 0.0, 0.06, 0.0, 120, 'filled',
    'xau_team:v10:000001', 'cfd', 1000.0, 100.0, 'pp-old', 0,
    NULL, NULL, '')
)");
    auto all_rows = rec.getTrades("XAUUSD");
    ASSERT_TRUE(ok(all_rows)) << error(all_rows).message;
    ASSERT_EQ(3u, value(all_rows).size());
    bool seen_old_insert = false;
    for (const auto &row : value(all_rows))
    {
        if ("V4OLDINS" == row.order_id)
        {
            seen_old_insert = true;
            EXPECT_EQ("", row.attribution_class);
            EXPECT_EQ("", row.attribution_key);
            EXPECT_EQ("momentum_scalper", row.client_order_id);
            EXPECT_EQ("xau_team:v10:000001", row.strategy_name);
        }
    }
    EXPECT_TRUE(seen_old_insert);

    // Old binary reading the first 25 columns by position still works.
    SQLite::Statement legacy(db,
        "SELECT id, order_id, client_order_id, timestamp, symbol, side, "
        "order_type, requested_qty, filled_qty, avg_fill_price, "
        "submit_mid_price, slippage_bps, fees, pnl, latency_ms, "
        "final_status, strategy_name, market_type, leverage, "
        "quanto_multiplier, exchange_position_id, epoch, mfe_usd, mae_usd, "
        "position_id FROM trades WHERE order_id = 'V4ROW'");
    ASSERT_TRUE(legacy.executeStep());
    EXPECT_EQ("V4ROW", legacy.getColumn(1).getString());
    EXPECT_EQ("xau_team:v10:000001", legacy.getColumn(16).getString());
}

TEST(TradeRecorder, SetExchangePositionIdLeavesCloseRowsAlone)
{
    // Only the pnl == 0 entry row may be relinked; a finished close keeps
    // the venue position id it was recorded with.
    auto recorder = open_memory_db();
    auto report = make_report("ORD-CLOSE");
    report.exchange_position_id = "POS-ID-1";
    ASSERT_TRUE(ok(recorder.recordTrade(report, 3.5, "close",
                                        MarketType::Cfd, 1000.0, 100.0)));

    ASSERT_TRUE(ok(recorder.setExchangePositionId("momentum_scalper",
                                                  "POS-ID-NEW")));

    const auto rows = recorder.getTrades();
    ASSERT_TRUE(ok(rows));
    ASSERT_EQ(1u, value(rows).size());
    EXPECT_EQ("POS-ID-1", value(rows)[0].exchange_position_id);
}
