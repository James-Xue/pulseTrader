// test_cfd_close_reconcile.cpp — live CFD close/ghost fills from Gate history
//
// Before this fix, EngineServices recorded live CFD closes at the last mark
// (pos.current_price) because the close POST echoes no fill price. Tests here
// drive the real GateRestClient against a loopback HTTP mock serving
// /api/v4/tradfi/positions/history, and assert that trades.db receives the
// venue's close_price / closed_pnl / time_close — with the mark fallback
// preserved for missing history.

#include "control/EngineServices.hpp"
#include "control/ManualHedgeRegistry.hpp"
#include "control/OrderFlowExecutor.hpp"
#include "exchange/GateRestClient.hpp"
#include "execution/CfdPositionHistory.hpp"
#include "execution/OrderTracker.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/OrderRateLimiter.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"
#include "strategy/StrategyManager.hpp"
#include "strategy/signal/SignalBoard.hpp"
#include "support/HttpMockServer.hpp"
#include "trade_recorder/TradeAttribution.hpp"
#include "trade_recorder/TradeRecorder.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace pulse;
using namespace pulse::control;
using namespace pulse::exchange;
using namespace pulse::risk;
using namespace pulse::strategy;

namespace
{

constexpr const char *kTicket = "72057594058116262";
constexpr const char *kShortEntry = "xau_team:xau_supertrend_1m:000002";

/// A closed row shaped like GET /api/v4/tradfi/positions/history
/// (the 2026-12-15 09:02 short closed by its TP at 3671.87).
nlohmann::json closedHistoryRow(std::string ticket = kTicket,
                                double close_price = 3671.87,
                                double closed_pnl = 3.14,
                                std::int64_t time_close = 1797296642)
{
    return nlohmann::json{
        { "position_id", std::strtoll(ticket.c_str(), nullptr, 10) },
        { "symbol", "XAUUSD" },
        { "volume", 0.01 },
        { "price_open", 3675.01 },
        { "position_dir", "Short" },
        { "close_price", close_price },
        { "time_create", "1797296527" },
        { "time_close", std::to_string(time_close) },
        { "position_status", "1" },
        { "realized_pnl_detail",
          { { "closed_pnl", std::to_string(closed_pnl) },
            { "fee", "-0.06" } } },
    };
}

/// An open row shaped like GET /api/v4/tradfi/positions.
nlohmann::json openPositionRow(const std::string &ticket,
                               const std::string &direction,
                               double volume, double open_price,
                               double mark, std::int64_t time_create)
{
    return nlohmann::json{
        { "position_id", ticket },
        { "symbol", "XAUUSD" },
        { "position_dir", direction },
        { "volume", volume },
        { "price_open", open_price },
        { "counterparty_price", mark },
        { "leverage", 1000.0 },
        { "time_create", time_create },
        { "price_sl", 0.0 },
        { "price_tp", 0.0 },
        { "liq_price", 0.0 },
    };
}

std::string listBody(const nlohmann::json &list)
{
    return nlohmann::json{ { "data", { { "list", list } } } }.dump();
}

bool endsWith(const std::string &text, const std::string &suffix)
{
    return text.size() >= suffix.size()
           && 0 == text.compare(text.size() - suffix.size(), suffix.size(),
                                suffix);
}

} // namespace

class CfdCloseReconcileTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_exchangeCfg.apiKey = "test-key";
        m_exchangeCfg.apiSecret = "test-secret";
        m_exchangeCfg.restBaseUrl = m_server.baseUrl();
        m_exchangeCfg.maxRetries = 0;
        m_exchangeCfg.restTimeoutMs = 3000;
        // Explicit empty proxy: never inherit an ambient HTTPS_PROXY for
        // loopback requests.
        m_exchangeCfg.proxyUrl.clear();
        m_exchangeCfg.proxyUrlExplicit = true;

        m_restClient = std::make_unique<GateRestClient>(m_exchangeCfg,
                                                        MarketType::Cfd);
        m_riskCfg.maxPositionNotional = 20000.0;
        m_riskCfg.maxSymbolNotional = 20000.0;
        m_riskCfg.maxPositionNotionalCfd = 20000.0;
        m_riskCfg.maxOpenPositions = 5;

        m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
        m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
        m_rateLimiter =
            std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
        m_riskMgr = std::make_unique<RiskManager>(
            m_riskCfg, *m_positionMgr, *m_drawdownGuard, *m_rateLimiter);
        m_board = std::make_unique<SignalBoard>(
            m_strategyCfg.signal_aggregator_threshold);
        m_cfdTracker = std::make_unique<execution::OrderTracker>(
            nullptr, *m_restClient, MarketType::Cfd, false);

        auto *test_info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_dbPath = (std::filesystem::temp_directory_path()
                    / (std::string("pulse_cfd_close_") + test_info->name()
                       + ".db"))
                       .string();
        cleanupDb();
        auto recorder = trade_recorder::TradeRecorder::open(m_dbPath);
        ASSERT_TRUE(ok(recorder)) << error(recorder).message;
        m_recorder = std::make_unique<trade_recorder::TradeRecorder>(
            std::move(value(recorder)));

        m_hedgePath =
            std::filesystem::temp_directory_path()
            / (std::string("pulse_cfd_hedge_") + test_info->name() + "_"
               + std::to_string(static_cast<long long>(::getpid())) + ".json");
        std::error_code hedge_ec;
        std::filesystem::remove(m_hedgePath, hedge_ec);
        m_hedges = std::make_unique<control::ManualHedgeRegistry>(m_hedgePath);
        ASSERT_TRUE(m_hedges->load());

        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            nullptr, nullptr, nullptr,
            nullptr, nullptr, m_cfdTracker.get(),
            nullptr, nullptr, m_restMutex, m_recorder.get());

        m_services = std::make_unique<EngineServices>(
            "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
            nullptr, nullptr, nullptr,
            nullptr, nullptr, m_restClient.get(),
            nullptr, nullptr, m_cfdTracker.get(),
            *m_flow, *m_board, m_restMutex,
            nullptr, nullptr, nullptr, m_recorder.get(), nullptr,
            m_hedges.get());
    }

    void TearDown() override
    {
        m_services.reset();
        m_flow.reset();
        m_recorder.reset();
        m_hedges.reset();
        cleanupDb();
        std::error_code hedge_ec;
        std::filesystem::remove(m_hedgePath, hedge_ec);
    }

    void cleanupDb()
    {
        std::error_code ec;
        std::filesystem::remove(m_dbPath, ec);
        std::filesystem::remove(m_dbPath + "-wal", ec);
        std::filesystem::remove(m_dbPath + "-shm", ec);
    }

    /// Open a 0.01-lot XAUUSD short in the engine book with the venue ticket.
    std::string openShort(double entry, double mark)
    {
        const auto opened = m_positionMgr->openPosition(
            "XAUUSD", Side::Sell, 0.01, entry, kShortEntry, MarketType::Cfd,
            1000.0, MarginMode::Cross, 100.0, 0.0);
        EXPECT_TRUE(ok(opened)) << (ok(opened) ? "" : error(opened).message);
        const std::string code = value(opened);
        m_positionMgr->setExchangePositionId(code, kTicket);
        m_positionMgr->updatePrice(code, mark);
        return code;
    }

    /// Script the close flow: order-history empty (ticket falls back to the
    /// exchange id), the close POST succeeds, and positions/history returns
    /// `history_row` when `has_history` is true.
    void installCloseMock(const nlohmann::json &history_row,
                          bool has_history = true)
    {
        m_server.setHandler(
            [history_row, has_history](const pulse::test::HttpMockRequest &req)
                -> pulse::test::HttpMockResponse
            {
                if ("/api/v4/tradfi/orders/history" == req.path)
                {
                    return { 200, listBody(nlohmann::json::array()) };
                }
                if (endsWith(req.path, "/close") && "POST" == req.method)
                {
                    return { 200, R"({"data":{}})" };
                }
                if ("/api/v4/tradfi/positions/history" == req.path)
                {
                    nlohmann::json list = nlohmann::json::array();
                    if (has_history)
                    {
                        list.push_back(history_row);
                    }
                    return { 200, listBody(list) };
                }
                return { 404, "{}" };
            });
    }

    /// Script ghost-prune sync: the open-positions list is empty (the venue
    /// position vanished) and positions/history returns `history_row`.
    void installGhostMock(const nlohmann::json &history_row,
                          bool has_history = true)
    {
        m_server.setHandler(
            [history_row, has_history](const pulse::test::HttpMockRequest &req)
                -> pulse::test::HttpMockResponse
            {
                if ("/api/v4/tradfi/orders/history" == req.path)
                {
                    return { 200, listBody(nlohmann::json::array()) };
                }
                if ("/api/v4/tradfi/positions" == req.path)
                {
                    return { 200, listBody(nlohmann::json::array()) };
                }
                if ("/api/v4/tradfi/positions/history" == req.path)
                {
                    nlohmann::json list = nlohmann::json::array();
                    if (has_history)
                    {
                        list.push_back(history_row);
                    }
                    return { 200, listBody(list) };
                }
                return { 404, "{}" };
            });
    }

    /// Find a persisted row by order id; fails the test when absent.
    trade_recorder::TradeRecord rowByOrderId(const std::string &order_id) const
    {
        const auto trades = m_recorder->getTrades("XAUUSD");
        EXPECT_TRUE(ok(trades));
        if (ok(trades))
        {
            for (const auto &row : value(trades))
            {
                if (row.order_id == order_id)
                {
                    return row;
                }
            }
        }
        ADD_FAILURE() << "missing trade row " << order_id;
        return trade_recorder::TradeRecord{};
    }

    /// Persist an engine-style CFD entry row (fee booked on the entry leg).
    void recordEntryRow(const std::string &ticket = kTicket,
                        double entry_price = 3675.01, double qty = 0.01,
                        const std::string &client_order_id = kShortEntry)
    {
        execution::ExecutionReport entry;
        entry.order_id = ticket;
        entry.client_order_id = client_order_id;
        entry.symbol = "XAUUSD";
        entry.side = Side::Sell;
        entry.type = OrderType::Market;
        entry.requested_qty = qty;
        entry.filled_qty = qty;
        entry.avg_fill_price = entry_price;
        entry.fees = 0.06;
        entry.submit_time = execution::cfdTimestampFromMs(1797296527000LL);
        entry.fill_time = entry.submit_time;
        entry.final_status = OrderStatus::Filled;
        entry.exchange_position_id = ticket;
        const auto recorded = m_recorder->recordTrade(
            entry, 0.0, "xau_team:xau_supertrend_1m:000002", MarketType::Cfd,
            1000.0, 100.0);
        ASSERT_TRUE(ok(recorded));
    }

    /// Return all persisted rows for XAUUSD (newest first).
    std::vector<trade_recorder::TradeRecord> allTradeRows() const
    {
        const auto trades = m_recorder->getTrades("XAUUSD");
        EXPECT_TRUE(ok(trades));
        return ok(trades) ? value(trades)
                          : std::vector<trade_recorder::TradeRecord>{};
    }

    pulse::test::HttpMockServer m_server;
    ExchangeConfig m_exchangeCfg;
    PulseConfig m_cfg;
    RiskConfig m_riskCfg;
    StrategyConfig m_strategyCfg;
    StrategyManager m_strategyMgr;
    std::chrono::steady_clock::time_point m_start =
        std::chrono::steady_clock::now();
    std::mutex m_restMutex;

    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<PositionManager> m_positionMgr;
    std::unique_ptr<DrawdownGuard> m_drawdownGuard;
    std::unique_ptr<OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<RiskManager> m_riskMgr;
    std::unique_ptr<SignalBoard> m_board;
    std::unique_ptr<execution::OrderTracker> m_cfdTracker;
    std::unique_ptr<trade_recorder::TradeRecorder> m_recorder;
    std::unique_ptr<OrderFlowExecutor> m_flow;
    std::unique_ptr<EngineServices> m_services;
    std::unique_ptr<control::ManualHedgeRegistry> m_hedges;
    std::string m_dbPath;
    std::filesystem::path m_hedgePath;
};

TEST_F(CfdCloseReconcileTest, ClosePositionRecordsVenueFillPrice)
{
    installCloseMock(closedHistoryRow());
    const std::string pos_id = openShort(3675.01, 3672.39);

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    EXPECT_FALSE(m_positionMgr->getPosition(pos_id).has_value());

    // The manual/synced position had no entry row: the close path now writes
    // a synthetic opening leg from the venue history, so the pair renders
    // with its true open time/price/side (2026-12-17).
    ASSERT_EQ(2u, allTradeRows().size());
    const auto row = rowByOrderId(std::string("close_") + kTicket);
    EXPECT_EQ("buy", row.side);
    // Venue close_price 3671.87, NOT the last mark 3672.39.
    EXPECT_DOUBLE_EQ(3671.87, row.avg_fill_price);
    EXPECT_NEAR(3.14, row.pnl, 1e-6);
    // The exit row still carries the venue's one-time commission.
    EXPECT_DOUBLE_EQ(0.06, row.fees);
    EXPECT_EQ(1797296642000000000LL, row.timestamp_ns);
    EXPECT_EQ(std::string(kTicket), row.exchange_position_id);
    EXPECT_EQ("filled", row.final_status);
    EXPECT_EQ("cfd", row.market_type);

    const auto entry_row = rowByOrderId(std::string("ext_open_") + kTicket);
    EXPECT_EQ("sell", entry_row.side);
    EXPECT_DOUBLE_EQ(3675.01, entry_row.avg_fill_price);
    EXPECT_DOUBLE_EQ(0.0, entry_row.fees);
    EXPECT_DOUBLE_EQ(0.0, entry_row.pnl);
    EXPECT_EQ(1797296527000000000LL, entry_row.timestamp_ns);
    EXPECT_EQ(std::string(kTicket), entry_row.exchange_position_id);
    EXPECT_EQ(std::string("close_") + kTicket, entry_row.strategy_name);
    // Requirement #27: the synced/manual opening leg and its close both
    // carry recorded manual provenance.
    EXPECT_EQ("manual", entry_row.attribution_class);
    EXPECT_EQ("manual", entry_row.attribution_key);
    EXPECT_EQ("manual", row.attribution_class);
    EXPECT_EQ("manual", row.attribution_key);

    const auto reports = m_cfdTracker->recentReports(1);
    ASSERT_EQ(1u, reports.size());
    EXPECT_DOUBLE_EQ(3671.87, reports[0].avg_fill_price);
    EXPECT_EQ(1797296642000000000LL,
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  reports[0].fill_time.time_since_epoch()).count());
}

TEST_F(CfdCloseReconcileTest, ClosePositionRetriesUntilHistoryShowsTheFill)
{
    // The history endpoint can lag the close call: first reply empty, second
    // reply carries the row. The retry loop must pick up the venue fill.
    auto history_calls = std::make_shared<std::atomic<int>>(0);
    m_server.setHandler(
        [history_calls](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 200, R"({"data":{}})" };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                nlohmann::json list = nlohmann::json::array();
                if (++(*history_calls) >= 2)
                {
                    list.push_back(closedHistoryRow());
                }
                return { 200, listBody(list) };
            }
            return { 404, "{}" };
        });
    const std::string pos_id = openShort(3675.01, 3672.39);

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    EXPECT_GE(history_calls->load(), 2);
    const auto row = rowByOrderId(std::string("close_") + kTicket);
    EXPECT_DOUBLE_EQ(3671.87, row.avg_fill_price);
    EXPECT_NEAR(3.14, row.pnl, 1e-6);
    EXPECT_DOUBLE_EQ(0.06, row.fees);
    EXPECT_EQ(2u, allTradeRows().size()); // synthetic entry + exit
}

TEST_F(CfdCloseReconcileTest, ClosePositionFallsBackToMarkWhenHistoryMissing)
{
    installCloseMock(nlohmann::json{}, /*has_history=*/false);
    const std::string pos_id = openShort(3675.01, 3672.39);

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);

    ASSERT_EQ(2u, allTradeRows().size()); // local-Position entry + mark exit
    const auto row = rowByOrderId(std::string("close_") + kTicket);
    EXPECT_DOUBLE_EQ(3672.39, row.avg_fill_price);
    EXPECT_NEAR(2.62, row.pnl, 1e-9);
    const auto entry_row = rowByOrderId(std::string("ext_open_") + kTicket);
    EXPECT_EQ("sell", entry_row.side);
    EXPECT_DOUBLE_EQ(3675.01, entry_row.avg_fill_price);

    int history_calls = 0;
    for (const auto &req : m_server.requests())
    {
        if ("/api/v4/tradfi/positions/history" == req.path)
        {
            ++history_calls;
        }
    }
    EXPECT_EQ(3, history_calls); // bounded retries before the mark fallback
}

TEST_F(CfdCloseReconcileTest, GhostPruneRecordsVenueFillPrice)
{
    installGhostMock(closedHistoryRow());
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(120), 0.0, 0.0, kTicket);

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(1, summary.value("pruned", 0));
    EXPECT_TRUE(m_positionMgr->getAllPositions().empty());

    // The ghost close writes both the synthetic opening leg (from the venue
    // history) and the exit leg, so the history pairs open and close.
    ASSERT_EQ(2u, allTradeRows().size());
    const auto row = rowByOrderId(std::string("ext_close_") + kTicket);
    EXPECT_EQ("buy", row.side);
    // Venue close_price 3671.87, NOT the last mark 3672.39.
    EXPECT_DOUBLE_EQ(3671.87, row.avg_fill_price);
    EXPECT_NEAR(3.14, row.pnl, 1e-6);
    // Exit row carries the venue commission; the entry leg is pnl/fee-free.
    EXPECT_DOUBLE_EQ(0.06, row.fees);
    EXPECT_EQ(1797296642000000000LL, row.timestamp_ns);
    EXPECT_EQ(std::string(kTicket), row.exchange_position_id);

    const auto entry_row = rowByOrderId(std::string("ext_open_") + kTicket);
    EXPECT_EQ("sell", entry_row.side);
    EXPECT_DOUBLE_EQ(3675.01, entry_row.avg_fill_price);
    EXPECT_DOUBLE_EQ(0.0, entry_row.fees);
    EXPECT_DOUBLE_EQ(0.0, entry_row.pnl);
    EXPECT_EQ(1797296527000000000LL, entry_row.timestamp_ns);
    EXPECT_EQ(std::string(kTicket), entry_row.exchange_position_id);
    EXPECT_EQ(std::string("ext_close_") + kTicket, entry_row.strategy_name);
    // Requirement #27: ghost-pruned manual position stays manual on both legs.
    EXPECT_EQ("manual", entry_row.attribution_class);
    EXPECT_EQ("manual", entry_row.attribution_key);
    EXPECT_EQ("manual", row.attribution_class);
    EXPECT_EQ("manual", row.attribution_key);
}

TEST_F(CfdCloseReconcileTest, StrategyOwnerCloseKeepsStrategyAttribution)
{
    // Requirement #27: a strategy-owned position closed through close_position
    // stays strategy — the close inherits the position owner, not the
    // synthesized close_<ticket> order id.
    installCloseMock(closedHistoryRow());
    recordEntryRow(kTicket, 3675.01);
    const std::string pos_id = openShort(3675.01, 3672.39);
    m_positionMgr->setOrigin(pos_id, "strategy");

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);

    const auto exit_row = rowByOrderId(std::string("close_") + kTicket);
    EXPECT_EQ("strategy", exit_row.attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", exit_row.attribution_key);
    // The pre-v5 entry row keeps empty recorded columns; the read-side
    // classifier derives the same strategy key from its team tag.
    const auto entry_row = rowByOrderId(kTicket);
    EXPECT_EQ("", entry_row.attribution_class);

    const auto trips =
        trade_recorder::buildTrips(allTradeRows());
    ASSERT_EQ(1u, trips.size());
    EXPECT_TRUE(trips[0].closed);
    EXPECT_EQ("strategy", trips[0].attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", trips[0].attribution_key);
    EXPECT_FALSE(trips[0].ambiguous);
    // Entry row booked the 0.06 commission; the exit carries none.
    EXPECT_NEAR(3.14, trips[0].gross, 1e-6);
    EXPECT_NEAR(3.08, trips[0].net, 1e-6);
}

TEST_F(CfdCloseReconcileTest, StrategyOwnerGhostPruneKeepsStrategyAttribution)
{
    // Ghost pruning an app/SL-closed strategy position must stamp the exit
    // strategy, not manual (the position owner decides).
    installGhostMock(closedHistoryRow());
    recordEntryRow(kTicket, 3675.01);
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(120), 0.0, 0.0, kTicket,
        std::string("xau_team:xau_supertrend_1m:000002"),
        std::string("strategy"));

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(1, summary.value("pruned", 0));

    const auto exit_row = rowByOrderId(std::string("ext_close_") + kTicket);
    EXPECT_EQ("strategy", exit_row.attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", exit_row.attribution_key);

    const auto trips =
        trade_recorder::buildTrips(allTradeRows());
    ASSERT_EQ(1u, trips.size());
    EXPECT_TRUE(trips[0].closed);
    EXPECT_EQ("strategy", trips[0].attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", trips[0].attribution_key);
    EXPECT_FALSE(trips[0].ambiguous);
}

TEST_F(CfdCloseReconcileTest, GhostPruneFallsBackToMarkWhenHistoryMissing)
{
    installGhostMock(nlohmann::json{}, /*has_history=*/false);
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(120), 0.0, 0.0, kTicket);

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(1, summary.value("pruned", 0));

    ASSERT_EQ(2u, allTradeRows().size());
    const auto row = rowByOrderId(std::string("ext_close_") + kTicket);
    EXPECT_DOUBLE_EQ(3672.39, row.avg_fill_price);
    EXPECT_NEAR(2.62, row.pnl, 1e-9);
    // Without a venue history row the opening leg falls back to the imported
    // Position's own open_time / entry_price.
    const auto entry_row = rowByOrderId(std::string("ext_open_") + kTicket);
    EXPECT_EQ("sell", entry_row.side);
    EXPECT_DOUBLE_EQ(3675.01, entry_row.avg_fill_price);
}

TEST_F(CfdCloseReconcileTest, FreshConfirmedGhostFreezesExcursionsUntilSecondOmission)
{
    // 2026-12-18 17:17:03 YSB manual short 0.05 @ 3652.78 closed at 17:17:15.
    // The 60 s open_time grace kept the ghost alive until 17:18:08 and the
    // 17:18:03 tick 3648.87 inflated its recorded MFE to 19.55 USD. A
    // venue-confirmed fresh position must freeze excursions on the first
    // omission and prune on the next snapshot instead of waiting out the
    // grace window.
    installGhostMock(closedHistoryRow());
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(5), 0.0, 0.0, kTicket);

    // First omission of the fresh venue-confirmed row: held for one more
    // snapshot, and live marks stop folding into MFE/MAE.
    auto summary = m_services->syncPositions();
    EXPECT_EQ(0, summary.value("pruned", 0));
    auto pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());
    EXPECT_TRUE(pos->exchange_confirmed);
    EXPECT_TRUE(pos->venue_absent);
    const double frozen_mfe = pos->mfe_usd;
    const double frozen_mae = pos->mae_usd;
    m_positionMgr->updatePrice("XAUUSD_Sell_sync", 3648.87);
    pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());
    EXPECT_DOUBLE_EQ(frozen_mfe, pos->mfe_usd);
    EXPECT_DOUBLE_EQ(frozen_mae, pos->mae_usd);

    // Second consecutive omission: pruned and traced from venue history.
    summary = m_services->syncPositions();
    EXPECT_EQ(1, summary.value("pruned", 0));
    EXPECT_TRUE(m_positionMgr->getAllPositions().empty());
    const auto row = rowByOrderId(std::string("ext_close_") + kTicket);
    EXPECT_DOUBLE_EQ(3671.87, row.avg_fill_price);
    ASSERT_TRUE(row.mfe_usd.has_value());
    EXPECT_LT(*row.mfe_usd, 5.0); // realized 3.14, not the 19.55 ghost mark
}

TEST_F(CfdCloseReconcileTest, FreshUnconfirmedLocalFillWaitsOutGraceWithFrozenExcursions)
{
    // A local fill the exchange has not listed yet is held through the grace
    // window, but its excursion tracking freezes on the first absent snapshot
    // so a venue close cannot inflate MFE/MAE meanwhile.
    installGhostMock(nlohmann::json{}, /*has_history=*/false);
    const std::string code = openShort(3652.78, 3652.66);
    auto pos = m_positionMgr->getPosition(code);
    ASSERT_TRUE(pos.has_value());
    EXPECT_FALSE(pos->exchange_confirmed);
    const double before_mfe = pos->mfe_usd;

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(0, summary.value("pruned", 0));
    pos = m_positionMgr->getPosition(code);
    ASSERT_TRUE(pos.has_value());
    EXPECT_TRUE(pos->venue_absent);
    m_positionMgr->updatePrice(code, 3648.87);
    pos = m_positionMgr->getPosition(code);
    ASSERT_TRUE(pos.has_value());
    EXPECT_DOUBLE_EQ(before_mfe, pos->mfe_usd);
}

TEST_F(CfdCloseReconcileTest, OfflineClosedEntryIsReconciledOnStartupSync)
{
    // The original incident (2026-12-15 08:36 XAUUSD_Sell_28): the entry row
    // was persisted, the machine rebooted, and the exchange closed the
    // position while the engine was down. The first live sync must repair the
    // missing exit from the venue's positions/history — actual fill + time,
    // not a mark estimate.
    const std::string offline_ticket = "72057594058108094";
    nlohmann::json row = closedHistoryRow(
        offline_ticket, /*close_price=*/3676.49, /*closed_pnl=*/0.71,
        /*time_close=*/1797295615);
    row["price_open"] = 3677.2;
    installGhostMock(row);

    execution::ExecutionReport entry;
    entry.order_id = offline_ticket;
    entry.client_order_id = "sim_mirror:pp-952";
    entry.symbol = "XAUUSD";
    entry.side = Side::Sell;
    entry.type = OrderType::Market;
    entry.requested_qty = 0.01;
    entry.filled_qty = 0.01;
    entry.avg_fill_price = 3677.2;
    entry.fees = 0.06;
    entry.submit_time = execution::cfdTimestampFromMs(1797294966216LL);
    entry.fill_time = entry.submit_time;
    entry.final_status = OrderStatus::Filled;
    entry.exchange_position_id = offline_ticket;
    const auto recorded = m_recorder->recordTrade(
        entry, 0.0, "xau_team:xau_supertrend_1m:000056", MarketType::Cfd,
        1000.0, 100.0);
    ASSERT_TRUE(ok(recorded));

    (void)m_services->syncPositions();

    auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades));
    ASSERT_EQ(2u, value(trades).size());
    const auto &rows = value(trades);

    // The venue close row was added with the true fill and close time.
    const auto exit_it = std::find_if(
        rows.begin(), rows.end(),
        [&offline_ticket](const trade_recorder::TradeRecord &r)
        { return r.order_id == "ext_close_" + offline_ticket; });
    ASSERT_NE(rows.end(), exit_it);
    EXPECT_EQ("buy", exit_it->side);
    EXPECT_DOUBLE_EQ(3676.49, exit_it->avg_fill_price);
    EXPECT_DOUBLE_EQ(0.71, exit_it->pnl);
    EXPECT_DOUBLE_EQ(0.0, exit_it->fees);
    EXPECT_EQ(1797295615000000000LL, exit_it->timestamp_ns);
    EXPECT_EQ(offline_ticket, exit_it->exchange_position_id);
    EXPECT_EQ("filled", exit_it->final_status);

    // The original entry row is untouched.
    const auto entry_it = std::find_if(
        rows.begin(), rows.end(),
        [&offline_ticket](const trade_recorder::TradeRecord &r)
        { return r.order_id == offline_ticket; });
    ASSERT_NE(rows.end(), entry_it);
    EXPECT_DOUBLE_EQ(0.0, entry_it->pnl);
    EXPECT_NEAR(0.06, entry_it->fees, 1e-12);

    // A later sync is a no-op: the exit row already exists.
    (void)m_services->syncPositions();
    trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades));
    EXPECT_EQ(2u, value(trades).size());
}

TEST_F(CfdCloseReconcileTest, ClosePositionWithBookedEntryLeavesExitFeeZero)
{
    installCloseMock(closedHistoryRow());
    recordEntryRow(kTicket, 3675.01);
    const std::string pos_id = openShort(3675.01, 3672.39);

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);

    const auto rows = allTradeRows();
    ASSERT_EQ(2u, rows.size());
    const auto exit_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id == std::string("close_") + kTicket; });
    ASSERT_NE(rows.end(), exit_it);
    EXPECT_NEAR(3.14, exit_it->pnl, 1e-6);
    // The entry row already booked the one-time commission; the exit must not
    // book it again.
    EXPECT_DOUBLE_EQ(0.0, exit_it->fees);
    const auto entry_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id == kTicket; });
    ASSERT_NE(rows.end(), entry_it);
    EXPECT_NEAR(0.06, entry_it->fees, 1e-12);
}

TEST_F(CfdCloseReconcileTest, GhostPruneWithBookedEntryLeavesExitFeeZero)
{
    installGhostMock(closedHistoryRow());
    recordEntryRow(kTicket, 3675.01);
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(120), 0.0, 0.0, kTicket);

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(1, summary.value("pruned", 0));

    const auto rows = allTradeRows();
    ASSERT_EQ(2u, rows.size());
    const auto exit_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id == std::string("ext_close_") + kTicket; });
    ASSERT_NE(rows.end(), exit_it);
    EXPECT_NEAR(3.14, exit_it->pnl, 1e-6);
    EXPECT_DOUBLE_EQ(0.0, exit_it->fees);
}

TEST_F(CfdCloseReconcileTest, OfflineReconcileRetriesAfterTransientFailure)
{
    auto allow_history = std::make_shared<std::atomic<bool>>(false);
    m_server.setHandler(
        [allow_history](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                if (!allow_history->load())
                {
                    return { 500, R"({"label":"Service is busy"})" };
                }
                return { 200, listBody(nlohmann::json::array(
                                      { closedHistoryRow() })) };
            }
            return { 404, "{}" };
        });
    recordEntryRow(kTicket, 3675.01);

    // First sync: the history endpoint fails, so the pass is incomplete and
    // must not be marked done. The entry row stays alone.
    (void)m_services->syncPositions();
    EXPECT_EQ(1u, allTradeRows().size());

    // Second sync: the history endpoint recovers; the one-shot pass retries
    // and records the venue close.
    allow_history->store(true);
    (void)m_services->syncPositions();
    const auto rows = allTradeRows();
    ASSERT_EQ(2u, rows.size());
    const auto exit_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id == std::string("ext_close_") + kTicket; });
    ASSERT_NE(rows.end(), exit_it);
    EXPECT_DOUBLE_EQ(3671.87, exit_it->avg_fill_price);
    EXPECT_NEAR(3.14, exit_it->pnl, 1e-6);
}

TEST_F(CfdCloseReconcileTest, OfflinePartialRemainderIsReconciled)
{
    // A prior online partial close booked 0.01 of a 0.02 entry; the remaining
    // 0.01 then closed while the engine was down. The remainder must be
    // recorded with its own PnL (3.0 loss here), not skipped or double-booked.
    recordEntryRow(kTicket, 3650.0, /*qty=*/0.02);

    execution::ExecutionReport partial;
    partial.order_id = std::string("close_") + kTicket;
    partial.client_order_id = partial.order_id;
    partial.symbol = "XAUUSD";
    partial.side = Side::Buy;
    partial.type = OrderType::Market;
    partial.requested_qty = 0.01;
    partial.filled_qty = 0.01;
    partial.avg_fill_price = 3652.0;
    partial.fees = 0.0;
    partial.submit_time = execution::cfdTimestampFromMs(1797296000000LL);
    partial.fill_time = partial.submit_time;
    partial.final_status = OrderStatus::Filled;
    partial.exchange_position_id = kTicket;
    const auto partial_rec = m_recorder->recordTrade(
        partial, -2.0, partial.order_id, MarketType::Cfd, 1000.0, 100.0);
    ASSERT_TRUE(ok(partial_rec));

    nlohmann::json row = closedHistoryRow(
        kTicket, /*close_price=*/3653.0, /*closed_pnl=*/-5.0,
        /*time_close=*/1797296642);
    row["price_open"] = 3650.0;
    row["volume"] = 0.02;
    installGhostMock(row);

    (void)m_services->syncPositions();

    const auto rows = allTradeRows();
    ASSERT_EQ(3u, rows.size()); // entry + partial exit + remainder exit
    const auto rem_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id == std::string("ext_close_") + kTicket; });
    ASSERT_NE(rows.end(), rem_it);
    EXPECT_DOUBLE_EQ(0.01, rem_it->filled_qty);
    EXPECT_DOUBLE_EQ(3653.0, rem_it->avg_fill_price);
    EXPECT_NEAR(-3.0, rem_it->pnl, 1e-6);
    EXPECT_DOUBLE_EQ(0.0, rem_it->fees);
    EXPECT_EQ(1797296642000000000LL, rem_it->timestamp_ns);
}

TEST_F(CfdCloseReconcileTest, OfflineReconcileSkipsExistingExitUnderDivergentId)
{
    // An exit row already exists under a different (position-record) id, with
    // the same venue close price/PnL/time. Startup reconciliation must not add
    // a second exit (double-counting the PnL).
    recordEntryRow(kTicket, 3675.01);

    execution::ExecutionReport existing;
    existing.order_id = "close_999999";
    existing.client_order_id = existing.order_id;
    existing.symbol = "XAUUSD";
    existing.side = Side::Buy;
    existing.type = OrderType::Market;
    existing.requested_qty = 0.01;
    existing.filled_qty = 0.01;
    existing.avg_fill_price = 3671.87;
    existing.fees = 0.0;
    existing.submit_time = execution::cfdTimestampFromMs(1797296642000LL);
    existing.fill_time = existing.submit_time;
    existing.final_status = OrderStatus::Filled;
    existing.exchange_position_id = "999999";
    const auto existing_rec = m_recorder->recordTrade(
        existing, 3.14, existing.order_id, MarketType::Cfd, 1000.0, 100.0);
    ASSERT_TRUE(ok(existing_rec));

    installGhostMock(closedHistoryRow());
    (void)m_services->syncPositions();

    const auto rows = allTradeRows();
    ASSERT_EQ(2u, rows.size()); // entry + the pre-existing exit only
    const auto ext_it = std::find_if(
        rows.begin(), rows.end(),
        [](const trade_recorder::TradeRecord &r)
        { return r.order_id.starts_with("ext_close_"); });
    EXPECT_EQ(rows.end(), ext_it);
}

TEST_F(CfdCloseReconcileTest, GenericAdoptionDoesNotStealHedgeOwnedPosition)
{
    // A hedge fill twin still carries its opening ticket T while the registry
    // has since been bound to the live venue record P. A different venue row
    // R_u (same symbol/side/volume, close open time) must NOT adopt that
    // hedge-origin twin via the generic heuristic, nor retarget P onto R_u.
    const std::string ticket = "72000000000000101";
    const std::string hedge_venue = "72057594057609999";
    const std::string unrelated_venue = "72057594058746296";
    const auto open_time = now() - std::chrono::seconds(10);
    const std::int64_t create_secs =
        std::chrono::duration_cast<std::chrono::seconds>(
            open_time.time_since_epoch())
            .count();

    ASSERT_TRUE(ok(m_hedges->add({ { "order_id", ticket },
                                   { "symbol", "XAUUSD" },
                                   { "side", "sell" },
                                   { "volume", 0.03 } })));
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 1000.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, open_time, 0.0, 0.0, ticket,
        std::string{}, "hedge");
    const auto hedge_pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(hedge_pos.has_value());
    ASSERT_EQ("hedge", hedge_pos->origin);
    ASSERT_TRUE(m_hedges->bindEnginePosition(ticket, "XAUUSD_Sell_sync"));
    ASSERT_TRUE(m_hedges->retargetExchangePosition(ticket, hedge_venue));

    m_server.setHandler(
        [&](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          unrelated_venue, "Short", 0.03,
                                          3800.0, 3800.0, create_secs) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    (void)m_services->syncPositions();

    const auto hedge_after =
        m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(hedge_after.has_value());
    EXPECT_EQ("hedge", hedge_after->origin);
    EXPECT_EQ(ticket, hedge_after->exchange_position_id);

    const auto unrelated_id = "XAUUSD_Sell_sync_" + unrelated_venue;
    const auto unrelated_pos = m_positionMgr->getPosition(unrelated_id);
    ASSERT_TRUE(unrelated_pos.has_value());
    EXPECT_NE("hedge", unrelated_pos->origin);
    EXPECT_EQ(unrelated_venue, unrelated_pos->exchange_position_id);

    const auto entry = m_hedges->find(ticket);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(hedge_venue, entry->exchange_position_id);
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
}

TEST_F(CfdCloseReconcileTest, TicketKeyedHedgeTwinAdoptsThroughHistoryResolution)
{
    // Hedge recorded by engine-local id while the fill-created twin still
    // carried the opening ticket T as its exchange id. The venue row R has a
    // different position-record id; order history resolves T -> R, then the
    // sync adopts the twin into R instead of orphaning/duplicating it.
    const std::string ticket = "72000000000000102";
    const std::string venue = "72057594057609998";
    const auto open_time = now() - std::chrono::seconds(10);
    const std::int64_t create_secs =
        std::chrono::duration_cast<std::chrono::seconds>(
            open_time.time_since_epoch())
            .count();

    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 1000.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, open_time, 0.0, 0.0, ticket,
        std::string{}, "hedge");
    ASSERT_TRUE(m_positionMgr->getPosition("XAUUSD_Sell_sync").has_value());
    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", ticket },
                                   { "symbol", "XAUUSD" },
                                   { "side", "sell" },
                                   { "volume", 0.03 } })));
    ASSERT_TRUE(m_hedges->bindEnginePosition(ticket, "XAUUSD_Sell_sync"));

    m_server.setHandler(
        [&](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { nlohmann::json{
                                          { "order_id", ticket },
                                          { "state", 4 },
                                          { "order_opt_type", 1 },
                                          { "symbol", "XAUUSD" },
                                          { "side", 1 },
                                          { "volume", 0.03 },
                                          { "time_setup", create_secs - 2 },
                                      } })) };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          venue, "Short", 0.03, 3800.0, 3800.0,
                                          create_secs) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    (void)m_services->syncPositions();

    const auto pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ("hedge", pos->origin);
    EXPECT_EQ(venue, pos->exchange_position_id);
    EXPECT_EQ(1u, m_positionMgr->getAllPositions().size());

    const auto entry = m_hedges->find(venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ(venue, entry->exchange_position_id);
    EXPECT_EQ(ticket, entry->order_id);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
}

TEST_F(CfdCloseReconcileTest, TicketKeyedHedgeWithoutLocalTwinResolvesAfterRestart)
{
    // Position-kind ticket entry persisted across a restart: the fill twin is
    // gone, so only order history can map opening ticket T to venue record R.
    const std::string ticket = "72000000000000103";
    const std::string venue = "72057594057609997";
    const auto open_time = now() - std::chrono::seconds(10);
    const std::int64_t create_secs =
        std::chrono::duration_cast<std::chrono::seconds>(
            open_time.time_since_epoch())
            .count();

    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", ticket },
                                   { "symbol", "XAUUSD" },
                                   { "side", "sell" },
                                   { "volume", 0.03 } })));
    ASSERT_TRUE(m_hedges->bindEnginePosition(ticket, "XAUUSD_Sell_1"));
    EXPECT_TRUE(m_positionMgr->getAllPositions().empty());

    m_server.setHandler(
        [&](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { nlohmann::json{
                                          { "order_id", ticket },
                                          { "state", 4 },
                                          { "order_opt_type", 1 },
                                          { "symbol", "XAUUSD" },
                                          { "side", 1 },
                                          { "volume", 0.03 },
                                          { "time_setup", create_secs - 2 },
                                      } })) };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          venue, "Short", 0.03, 3800.0, 3800.0,
                                          create_secs) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    (void)m_services->syncPositions();

    const auto pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ("hedge", pos->origin);
    EXPECT_EQ(venue, pos->exchange_position_id);
    const auto entry = m_hedges->find(venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ(venue, entry->exchange_position_id);
    EXPECT_EQ(ticket, entry->order_id);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
}

TEST_F(CfdCloseReconcileTest, MissingHedgeVenueRowDoesNotBlockUnrelatedAdoption)
{
    // A normal bound position-kind hedge H whose venue row P is absent from
    // this snapshot must not wildcard-block an unrelated strategy fill twin Q
    // from being adopted into its own venue row R (different open time).
    const std::string hedge_venue = "72057594057609996";
    const std::string strategy_ticket = "72000000000000104";
    const std::string strategy_venue = "72057594057609995";
    const auto now_time = now();
    const auto hedge_open = now_time - std::chrono::seconds(50);
    const auto strategy_open = now_time - std::chrono::seconds(10);
    const std::int64_t strategy_create_secs =
        std::chrono::duration_cast<std::chrono::seconds>(
            strategy_open.time_since_epoch())
            .count();

    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", hedge_venue },
                                   { "symbol", "XAUUSD" },
                                   { "side", "sell" },
                                   { "volume", 0.03 } })));
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 1000.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, hedge_open, 0.0, 0.0,
        hedge_venue, std::string{}, "hedge");
    ASSERT_TRUE(m_hedges->bindEnginePosition(hedge_venue,
                                             "XAUUSD_Sell_sync"));
    const auto strategy_id = "XAUUSD_Sell_sync_" + strategy_ticket;
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 1000.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, strategy_open, 0.0, 0.0,
        strategy_ticket, std::string{}, "strategy");
    const auto strategy_pos = m_positionMgr->getPosition(strategy_id);
    ASSERT_TRUE(strategy_pos.has_value());
    ASSERT_EQ("strategy", strategy_pos->origin);

    m_server.setHandler(
        [&](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                // The hedge's venue row P is omitted from this snapshot.
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          strategy_venue, "Short", 0.03,
                                          3800.0, 3800.0,
                                          strategy_create_secs) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    (void)m_services->syncPositions();

    const auto adopted = m_positionMgr->getPosition(strategy_id);
    ASSERT_TRUE(adopted.has_value());
    EXPECT_EQ(strategy_venue, adopted->exchange_position_id);
    EXPECT_NE("hedge", adopted->origin);

    const auto hedge_pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(hedge_pos.has_value());
    EXPECT_EQ("hedge", hedge_pos->origin);
    EXPECT_EQ(hedge_venue, hedge_pos->exchange_position_id);
    EXPECT_EQ(2u, m_positionMgr->getAllPositions().size());
    const auto entry = m_hedges->find(hedge_venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(hedge_venue, entry->exchange_position_id);
}

TEST_F(CfdCloseReconcileTest, CfdOnlyProfileSkipsFuturesAndSpotRest)
{
    // A CFD-only live profile still constructs balance-only futures/spot REST
    // clients (main.cpp), but account()/syncPositions() must not query them:
    // every call returns HTTP 403 (~0.4-0.7 s) while holding m_restMutex,
    // contending with opens and closes on the primary stack.
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/users/assets" == req.path)
            {
                return { 200,
                         R"({"data":{"equity":"60.0","margin_free":"60.0"}})" };
            }
            if ("/api/v4/tradfi/positions" == req.path
                || "/api/v4/tradfi/positions/history" == req.path
                || "/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/futures/usdt/accounts" == req.path)
            {
                return { 200,
                         R"({"currency":"USDT","total":"100","available":"100",)"
                         R"("unrealised_pnl":"0","position_margin":"0","order_margin":"0"})" };
            }
            if ("/api/v4/futures/usdt/positions" == req.path)
            {
                return { 200, "[]" };
            }
            if ("/api/v4/spot/accounts" == req.path)
            {
                return { 200,
                         R"([{"currency":"USDT","available":"100","locked":"0"}])" };
            }
            return { 404, "{}" };
        });

    auto spot_rest =
        std::make_unique<GateRestClient>(m_exchangeCfg, MarketType::Spot);
    auto futures_rest =
        std::make_unique<GateRestClient>(m_exchangeCfg, MarketType::Futures);

    PulseConfig cfd_only = m_cfg;
    cfd_only.execution.markets = { "cfd" };
    cfd_only.strategy.strategies.clear();
    cfd_only.gold_trader.enabled = false;

    EngineServices services(
        "test", m_start, cfd_only, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr, spot_rest.get(), futures_rest.get(),
        m_restClient.get(), nullptr, nullptr, m_cfdTracker.get(), *m_flow,
        *m_board, m_restMutex, nullptr, nullptr, nullptr, m_recorder.get(),
        nullptr, m_hedges.get());

    const auto acct = services.account();
    EXPECT_TRUE(acct.contains("cfd"));
    const auto summary = services.syncPositions();

    auto paths = [this]()
    {
        std::vector<std::string> out;
        for (const auto &req : m_server.requests())
        {
            out.push_back(req.path);
        }
        return out;
    }();
    const auto contains = [&paths](const std::string &path)
    { return std::find(paths.begin(), paths.end(), path) != paths.end(); };

    EXPECT_TRUE(contains("/api/v4/tradfi/users/assets"));
    EXPECT_TRUE(contains("/api/v4/tradfi/positions"));
    EXPECT_FALSE(contains("/api/v4/futures/usdt/accounts"));
    EXPECT_FALSE(contains("/api/v4/futures/usdt/positions"));
    EXPECT_FALSE(contains("/api/v4/spot/accounts"));
    EXPECT_EQ(0, summary.value("futures_synced", -1));

    // Legacy compatibility: an explicit-empty wiring keeps querying every
    // client that exists (the pre-2026-12-17 behaviour).
    m_server.clearRequests();
    PulseConfig legacy_cfg = m_cfg;
    legacy_cfg.execution.markets.clear();
    legacy_cfg.strategy.strategies.clear();
    legacy_cfg.gold_trader.enabled = false;
    EngineServices legacy(
        "test", m_start, legacy_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr, spot_rest.get(), futures_rest.get(),
        m_restClient.get(), nullptr, nullptr, m_cfdTracker.get(), *m_flow,
        *m_board, m_restMutex, nullptr, nullptr, nullptr, m_recorder.get(),
        nullptr, m_hedges.get());
    (void)legacy.account();
    const auto legacy_paths = m_server.requests();
    bool saw_futures_accounts = false;
    bool saw_spot_accounts = false;
    for (const auto &req : legacy_paths)
    {
        saw_futures_accounts =
            saw_futures_accounts
            || "/api/v4/futures/usdt/accounts" == req.path;
        saw_spot_accounts =
            saw_spot_accounts || "/api/v4/spot/accounts" == req.path;
    }
    EXPECT_TRUE(saw_futures_accounts);
    EXPECT_TRUE(saw_spot_accounts);
}

TEST_F(CfdCloseReconcileTest, NullCfdPositionsResponseIsSkipped)
{
    // Regression for the 18:39 crash: a transient 200 with {"data": null}
    // reached data.value("list") and threw nlohmann type_error.306.
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":null})" };
            }
            if ("/api/v4/tradfi/positions/history" == req.path
                || "/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    const auto summary = m_services->syncPositions();
    EXPECT_EQ(0, summary.value("cfd_synced", -1));
    EXPECT_EQ(0, summary.value("pruned", -1));
}

TEST_F(CfdCloseReconcileTest, ClosePositionUsesOpeningTicketWithoutOrderHistory)
{
    // Engine-opened positions know their opening order ticket; a close must
    // POST directly to it and skip the 0.4-0.9 s order-history lookup.
    const std::string venue_ticket = "72057594059499999";
    const std::string pos_id = openShort(3675.01, 3672.39);
    m_positionMgr->setOpeningTicket(pos_id, venue_ticket);

    m_server.setHandler(
        [venue_ticket](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 500, R"({"message":"order history must be skipped"})" };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 200, R"({"data":{}})" };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(
                    nlohmann::json::array({ closedHistoryRow(venue_ticket) })) };
            }
            return { 404, "{}" };
        });

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    EXPECT_FALSE(m_positionMgr->getPosition(pos_id).has_value());

    bool saw_order_history = false;
    std::string close_path;
    for (const auto &req : m_server.requests())
    {
        if ("/api/v4/tradfi/orders/history" == req.path)
        {
            saw_order_history = true;
        }
        if (endsWith(req.path, "/close") && "POST" == req.method)
        {
            close_path = req.path;
        }
    }
    EXPECT_FALSE(saw_order_history);
    EXPECT_NE(std::string::npos,
              close_path.find(venue_ticket + "/close"));
}

TEST_F(CfdCloseReconcileTest, ClosePositionTracesExternalCloseWhenVenueAlreadyFlat)
{
    // The venue's native TP/SL closed the position first. The close POST
    // returns 400 Record not found; the engine confirms the position is absent
    // from the open book, traces the external close from positions/history and
    // reports success instead of leaving the mirror to retry and defer 5 s.
    const std::string pos_id = openShort(3675.01, 3672.39);

    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 400,
                         R"({"data":null,"label":"","message":"Record not found","timestamp":1797502801540})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(
                    nlohmann::json::array({ closedHistoryRow() })) };
            }
            return { 404, "{}" };
        });

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    EXPECT_FALSE(m_positionMgr->getPosition(pos_id).has_value());

    int close_posts = 0;
    for (const auto &req : m_server.requests())
    {
        if (endsWith(req.path, "/close") && "POST" == req.method)
        {
            ++close_posts;
        }
    }
    EXPECT_EQ(1, close_posts);

    const auto exit_row = rowByOrderId(std::string("ext_close_") + kTicket);
    EXPECT_DOUBLE_EQ(3671.87, exit_row.avg_fill_price);
    EXPECT_NEAR(3.14, exit_row.pnl, 1e-6);
    EXPECT_DOUBLE_EQ(0.06, exit_row.fees);
    const auto entry_row = rowByOrderId(std::string("ext_open_") + kTicket);
    EXPECT_EQ("sell", entry_row.side);
    EXPECT_DOUBLE_EQ(3675.01, entry_row.avg_fill_price);
    EXPECT_DOUBLE_EQ(0.0, entry_row.fees);
}

TEST_F(CfdCloseReconcileTest, ClosePositionKeepsPositionWhenVenueStillHoldsIt)
{
    // A 400 Record not found with the position still in the open book is the
    // record-id-vs-ticket case (2026-12-10). It must NOT be mistaken for an
    // already-closed position: the local row stays and the error is returned.
    const std::string pos_id = openShort(3675.01, 3672.39);

    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 400,
                         R"({"data":null,"label":"","message":"Record not found","timestamp":1797502801540})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          kTicket, "Short", 0.01, 3675.01,
                                          3672.39, 1797296527) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            return { 404, "{}" };
        });

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    EXPECT_FALSE(ok(closed));
    EXPECT_TRUE(m_positionMgr->getPosition(pos_id).has_value());
    EXPECT_TRUE(allTradeRows().empty());
}

TEST_F(CfdCloseReconcileTest, StaleOpeningTicketFallsBackToOrderHistory)
{
    // If a remembered ticket is stale while the position is still open, the
    // close must resolve the opening ticket from order history and retry once.
    const std::string stale_ticket = "72057594059400001";
    const std::string pos_id = openShort(3675.01, 3672.39);
    const auto opened = m_positionMgr->getPosition(pos_id);
    ASSERT_TRUE(opened.has_value());
    const auto open_s = std::chrono::duration_cast<std::chrono::seconds>(
        opened->open_time.time_since_epoch()).count();
    m_positionMgr->setOpeningTicket(pos_id, stale_ticket);

    m_server.setHandler(
        [&stale_ticket, open_s](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array({
                    nlohmann::json{
                        { "order_id", std::strtoll(kTicket, nullptr, 10) },
                        { "symbol", "XAUUSD" },
                        { "side", 1 },
                        { "volume", "0.01" },
                        { "time_setup", open_s },
                        { "order_opt_type", 1 },
                        { "state", 4 },
                    } })) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                if (std::string::npos != req.path.find(stale_ticket))
                {
                    return { 400,
                             R"({"data":null,"label":"","message":"Record not found","timestamp":1797502801540})" };
                }
                return { 200, R"({"data":{}})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, listBody(nlohmann::json::array(
                                      { openPositionRow(
                                          kTicket, "Short", 0.01, 3675.01,
                                          3672.39, 1797296527) })) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(
                    nlohmann::json::array({ closedHistoryRow() })) };
            }
            return { 404, "{}" };
        });

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    EXPECT_FALSE(m_positionMgr->getPosition(pos_id).has_value());
    bool retried_with_ticket = false;
    for (const auto &req : m_server.requests())
    {
        if (endsWith(req.path, "/close") && "POST" == req.method
            && std::string::npos != req.path.find(kTicket))
        {
            retried_with_ticket = true;
        }
    }
    EXPECT_TRUE(retried_with_ticket);
}

TEST(GateRestClientKeepAliveTest, TwoGetsReuseOneConnection)
{
    pulse::test::HttpMockServer server;
    server.setKeepAlive(true);
    server.setHandler(
        [](const pulse::test::HttpMockRequest &)
            -> pulse::test::HttpMockResponse
        { return { 200, R"({"data":{"equity":"60.0","margin_free":"60.0"}})" }; });

    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = server.baseUrl();
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    cfg.maxRetries = 0;
    cfg.restTimeoutMs = 3000;

    {
        GateRestClient client(cfg, MarketType::Cfd);
        const auto first = client.getCfdAssets();
        const auto second = client.getCfdAssets();
        ASSERT_TRUE(ok(first)) << error(first).message;
        ASSERT_TRUE(ok(second)) << error(second).message;
        EXPECT_EQ(2u, server.requests().size());
        EXPECT_EQ(1, server.acceptedConnections());
    }
}

TEST(GateRestClientKeepAliveTest, NonIdempotentPostAlwaysUsesFreshConnection)
{
    pulse::test::HttpMockServer server;
    server.setKeepAlive(true);
    server.setHandler(
        [](const pulse::test::HttpMockRequest &)
            -> pulse::test::HttpMockResponse
        { return { 200, R"({"data":{}})" }; });

    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = server.baseUrl();
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    cfg.maxRetries = 0;
    cfg.restTimeoutMs = 3000;

    {
        GateRestClient client(cfg, MarketType::Cfd);
        // 1. A GET opens connection #1 and leaves it warm.
        const auto first = client.getCfdAssets();
        ASSERT_TRUE(ok(first)) << error(first).message;
        ASSERT_EQ(1, server.acceptedConnections());

        // 2. A retry=false POST immediately after the GET must NOT reuse that
        //    socket: libcurl transparently resends a request that failed on a
        //    reused keep-alive connection (reproduced with curl 8.18), which
        //    would duplicate an order/partial close/transfer. It opens #2.
        const auto closed = client.postCfdPositionClose("72057594059499999", 2,
                                                        0.01);
        ASSERT_TRUE(ok(closed)) << error(closed).message;
        EXPECT_EQ(2, server.acceptedConnections());

        // 3. The read after the write reuses the fresh POST connection (#2).
        const auto second = client.getCfdAssets();
        ASSERT_TRUE(ok(second)) << error(second).message;
        EXPECT_EQ(2, server.acceptedConnections());

        // 4. The next write forces its own fresh connection (#3).
        const auto closed_again = client.postCfdPositionClose(
            "72057594059488888", 2, 0.01);
        ASSERT_TRUE(ok(closed_again)) << error(closed_again).message;
        EXPECT_EQ(3, server.acceptedConnections());

        const auto requests = server.requests();
        ASSERT_EQ(4u, requests.size());
        EXPECT_EQ("GET", requests[0].method);
        EXPECT_EQ("POST", requests[1].method);
        EXPECT_NE(std::string::npos,
                  requests[1].path.find("/positions/72057594059499999/close"));
        EXPECT_FALSE(requests[1].body.empty());
        EXPECT_EQ("GET", requests[2].method);
        EXPECT_EQ("POST", requests[3].method);
        EXPECT_NE(std::string::npos,
                  requests[3].path.find("/positions/72057594059488888/close"));
        EXPECT_FALSE(requests[3].body.empty());
    }
}

TEST_F(CfdCloseReconcileTest, AlreadyFlatRaceDoesNotDoubleBookExit)
{
    // Two close paths can race (e.g. a PT exit manager and the mirror close,
    // or a concurrent sync prune). If the other path removes the local
    // position while this request is confirming the venue, the already-closed
    // fast path must not write a second ext_close_ row with PnL 0.
    const std::string pos_id = openShort(3675.01, 3672.39);

    m_server.setHandler(
        [this, pos_id](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 400,
                         R"({"data":null,"label":"","message":"Record not found","timestamp":1797502801540})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                // Simulate the winning close removing the local position
                // before this request reaches traceExternalGhostClose.
                (void)m_positionMgr->removePosition(pos_id);
                return { 200, listBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, listBody(
                    nlohmann::json::array({ closedHistoryRow() })) };
            }
            return { 404, "{}" };
        });

    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    EXPECT_TRUE(ok(closed));
    EXPECT_TRUE(allTradeRows().empty());
}

// ---------------------------------------------------------------------------
// 2026-12-17 latency hardening: background reconcile, bounded read policy,
// shared CFD balance cache, malformed-payload guards.
// ---------------------------------------------------------------------------

TEST_F(CfdCloseReconcileTest, PositionsReturnsImmediatelyWhileReconcileRestIsBlocked)
{
    // get_positions/get_orders schedule the tracker reconcile on the shared
    // worker. A blocked REST poll must no longer stall the control RPC (the
    // old synchronous path blocked a sample for 10.5 s), and rapid polls stay
    // single-flight.
    std::atomic<bool> release{ false };
    std::atomic<bool> entered{ false };
    std::atomic<int> order_hits{ 0 };
    m_server.setHandler(
        [&](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders" == req.path)
            {
                order_hits.fetch_add(1);
                entered.store(true);
                // Bounded wait so a failed assertion can never deadlock the
                // worker/TearDown forever.
                for (int i = 0; i < 100 && !release.load(); ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                return { 200, R"({"data":{"list":[]}})" };
            }
            if ("/api/v4/tradfi/positions" == req.path
                || "/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            return { 404, "{}" };
        });
    m_cfdTracker->trackOrder("slow-1", "XAUUSD", Side::Buy, OrderType::Limit,
                             0.01, 4400.0, "slow-client");

    const auto start = std::chrono::steady_clock::now();
    const auto snapshot = m_services->positions();
    const auto first_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
    EXPECT_EQ(0u, snapshot["positions"].size());
    EXPECT_LT(first_ms, 250);

    for (int i = 0; i < 200 && !entered.load(); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(entered.load());

    // While the worker is blocked in the poll, further snapshots return at
    // once and do not start a second round.
    const auto second_start = std::chrono::steady_clock::now();
    (void)m_services->positions();
    (void)m_services->orders();
    const auto second_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - second_start)
            .count();
    EXPECT_LT(second_ms, 250);
    EXPECT_EQ(1, order_hits.load());

    release.store(true);
    m_services->stopReconcileWorker();
}

TEST(GateRestClientKeepAliveTest, BoundedReadCapsAttemptsAndWriteStaysSingle)
{
    pulse::test::HttpMockServer server;
    server.setKeepAlive(true);
    server.setHandler(
        [](const pulse::test::HttpMockRequest &)
            -> pulse::test::HttpMockResponse
        { return { 500, R"({"label":"Service is busy"})" }; });

    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = server.baseUrl();
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    cfg.maxRetries = 6; // legacy default would try 7 attempts
    cfg.restTimeoutMs = 3000;

    {
        GateRestClient client(cfg, MarketType::Cfd);
        // boundedRead: two attempts regardless of config.maxRetries.
        const auto bounded = client.getCfdAssets(/*bounded_read=*/true);
        EXPECT_FALSE(ok(bounded));
        EXPECT_EQ(2u, server.requests().size());

        // A retry=false POST is clamped to exactly one attempt even if the
        // policy asks for more (audit B7 write safety).
        server.clearRequests();
        GateRestClient::RequestPolicy policy =
            GateRestClient::RequestPolicy::boundedRead();
        policy.retry = false;
        policy.maxAttempts = 5;
        const auto write = client.request(
            "POST", "/api/v4/tradfi/orders", "", "{}", policy);
        EXPECT_FALSE(ok(write));
        EXPECT_EQ(1u, server.requests().size());
    }
}

TEST_F(CfdCloseReconcileTest, AccountSharesCfdBalanceCacheWithPreflight)
{
    // account() and the open preflight share one 5 s CFD balance snapshot, so
    // at most one asset GET per 5 s serves both. The second account snapshot
    // must come from cache.
    std::atomic<int> asset_hits{ 0 };
    m_server.setHandler(
        [&asset_hits](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/users/assets" == req.path)
            {
                asset_hits.fetch_add(1);
                return { 200,
                         R"({"data":{"equity":"52.5","margin_free":"40.0","margin":"12.5","unrealized_pnl":"1.5"}})" };
            }
            return { 404, "{}" };
        });
    const auto first = m_services->account();
    ASSERT_TRUE(first.contains("cfd"));
    EXPECT_DOUBLE_EQ(52.5, first["cfd"]["total"].get<double>());
    EXPECT_DOUBLE_EQ(40.0, first["cfd"]["available"].get<double>());
    EXPECT_DOUBLE_EQ(12.5, first["cfd"]["margin"].get<double>());
    EXPECT_DOUBLE_EQ(1.5, first["cfd"]["unrealised_pnl"].get<double>());

    const auto second = m_services->account();
    ASSERT_TRUE(second.contains("cfd"));
    EXPECT_EQ(1, asset_hits.load());
}

TEST_F(CfdCloseReconcileTest, AccountToleratesNullCfdAssetsPayload)
{
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/users/assets" == req.path)
            {
                return { 200, R"({"data":null})" };
            }
            return { 404, "{}" };
        });
    const auto acct = m_services->account();
    EXPECT_FALSE(acct.contains("cfd"));
}

TEST_F(CfdCloseReconcileTest, AccountRejectsMissingNegativeOrNonFiniteCfdBalance)
{
    const std::vector<std::string> payloads{
        R"({"data":{}})",
        R"({"data":{"equity":"52.5"}})",
        R"({"data":{"margin_free":"40.0"}})",
        R"({"data":{"equity":"","margin_free":"40.0"}})",
        R"({"data":{"equity":null,"margin_free":"40.0"}})",
        R"({"data":{"equity":"nan","margin_free":"40.0"}})",
        R"({"data":{"equity":"inf","margin_free":"40.0"}})",
        R"({"data":{"equity":"-inf","margin_free":"40.0"}})",
        R"({"data":{"equity":"52.5","margin_free":"nan"}})",
        R"({"data":{"equity":"52.5","margin_free":"inf"}})",
        R"({"data":{"equity":"-1.0","margin_free":"40.0"}})",
        R"({"data":{"equity":"52.5","margin_free":"-0.01"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0","margin":"nan"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0","margin":"inf"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0","margin":"-1.0"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0",)"
        R"("unrealized_pnl":"nan"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0",)"
        R"("unrealized_pnl":"inf"}})",
        R"({"data":{"equity":"52.5","margin_free":"40.0",)"
        R"("unrealized_pnl":"-inf"}})",
    };
    std::atomic<int> asset_hits{ 0 };
    for (const auto &payload : payloads)
    {
        m_server.setHandler(
            [&asset_hits, payload](const pulse::test::HttpMockRequest &req)
                -> pulse::test::HttpMockResponse
            {
                if ("/api/v4/tradfi/users/assets" == req.path)
                {
                    asset_hits.fetch_add(1);
                    return { 200, payload };
                }
                return { 404, "{}" };
            });
        const auto acct = m_services->account();
        EXPECT_FALSE(acct.contains("cfd")) << payload;
    }
    EXPECT_EQ(static_cast<int>(payloads.size()), asset_hits.load());
}

TEST_F(CfdCloseReconcileTest, AccountAcceptsZeroCfdBalance)
{
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/users/assets" == req.path)
            {
                return { 200,
                         R"({"data":{"equity":"0","margin_free":"0"}})" };
            }
            return { 404, "{}" };
        });
    const auto acct = m_services->account();
    ASSERT_TRUE(acct.contains("cfd"));
    EXPECT_DOUBLE_EQ(0.0, acct["cfd"]["total"].get<double>());
    EXPECT_DOUBLE_EQ(0.0, acct["cfd"]["available"].get<double>());
}

TEST_F(CfdCloseReconcileTest, AccountAcceptsNumericCfdBalance)
{
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/users/assets" == req.path)
            {
                return { 200,
                         R"({"data":{"equity":52.5,"margin_free":40.0,)"
                         R"("margin":12.5,"unrealized_pnl":1.5}})" };
            }
            return { 404, "{}" };
        });
    const auto acct = m_services->account();
    ASSERT_TRUE(acct.contains("cfd"));
    EXPECT_DOUBLE_EQ(52.5, acct["cfd"]["total"].get<double>());
    EXPECT_DOUBLE_EQ(40.0, acct["cfd"]["available"].get<double>());
    EXPECT_DOUBLE_EQ(12.5, acct["cfd"]["margin"].get<double>());
    EXPECT_DOUBLE_EQ(1.5, acct["cfd"]["unrealised_pnl"].get<double>());
}

TEST_F(CfdCloseReconcileTest, MalformedPositionsPayloadDoesNotPruneOldPosition)
{
    // A 200 with {"data":{}} or list:null + total>0 is malformed/incomplete,
    // NOT "the venue holds nothing": the old position must survive and no
    // synthetic external-close row may be written.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.01, 3675.01, 3672.39, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.0, 0.0,
        now() - std::chrono::seconds(120), 0.0, 0.0, kTicket);

    const std::vector<std::string> payloads{
        R"({"data":{}})",
        R"({"data":{"list":null,"total":3}})",
    };
    for (const auto &payload : payloads)
    {
        m_server.setHandler(
            [payload](const pulse::test::HttpMockRequest &req)
                -> pulse::test::HttpMockResponse
            {
                if ("/api/v4/tradfi/positions" == req.path)
                {
                    return { 200, payload };
                }
                if ("/api/v4/tradfi/positions/history" == req.path
                    || "/api/v4/tradfi/orders/history" == req.path)
                {
                    return { 200,
                             listBody(nlohmann::json::array(
                                 { closedHistoryRow() })) };
                }
                return { 404, "{}" };
            });
        const auto summary = m_services->syncPositions();
        EXPECT_EQ(0, summary.value("pruned", -1)) << payload;
        EXPECT_EQ(1u, m_positionMgr->getAllPositions().size()) << payload;
        EXPECT_TRUE(allTradeRows().empty()) << payload;
    }
}

TEST_F(CfdCloseReconcileTest, ClosePositionDoesNotTraceOnTruncatedVenueBook)
{
    // The close POST returns "Record not found" and the open-book reply
    // declares total=2 but returns no rows: presence is UNKNOWN, so the engine
    // must not conclude the venue is flat and trace an external close.
    const std::string pos_id = openShort(3675.01, 3672.39);
    m_server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders/history" == req.path)
            {
                return { 200, listBody(nlohmann::json::array()) };
            }
            if (endsWith(req.path, "/close") && "POST" == req.method)
            {
                return { 400,
                         R"({"data":null,"label":"","message":"Record not found","timestamp":1797502801540})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":{"list":[],"total":2}})" };
            }
            return { 404, "{}" };
        });
    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", pos_id } });
    EXPECT_FALSE(ok(closed));
    EXPECT_TRUE(m_positionMgr->getPosition(pos_id).has_value());
    EXPECT_TRUE(allTradeRows().empty());
}
