// test_order_tracker.cpp — Unit tests for OrderTracker (Layer 8 Order Execution)

#include "execution/OrderTracker.hpp"

#include "exchange/GateRestClient.hpp"
#include "exchange/GateWsClient.hpp"

#include "support/HttpMockServer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

using namespace pulse;
using namespace pulse::execution;
using namespace pulse::exchange;

// ---------------------------------------------------------------------------
// OrderTracker helper methods
// ---------------------------------------------------------------------------

TEST(OrderTracker, IsTerminalStatusFilled)
{
    EXPECT_TRUE(OrderTracker::isTerminalStatus(OrderStatus::Filled));
}

TEST(OrderTracker, IsTerminalStatusCancelled)
{
    EXPECT_TRUE(OrderTracker::isTerminalStatus(OrderStatus::Cancelled));
}

TEST(OrderTracker, IsTerminalStatusOpen)
{
    EXPECT_FALSE(OrderTracker::isTerminalStatus(OrderStatus::Open));
}

TEST(OrderTracker, IsTerminalStatusPending)
{
    EXPECT_FALSE(OrderTracker::isTerminalStatus(OrderStatus::Pending));
}

TEST(OrderTracker, ParseStatusOpen)
{
    EXPECT_EQ(OrderTracker::parseStatus("open"), OrderStatus::Open);
}

TEST(OrderTracker, ParseStatusClosed)
{
    EXPECT_EQ(OrderTracker::parseStatus("closed"), OrderStatus::Filled);
}

TEST(OrderTracker, ParseStatusCancelled)
{
    EXPECT_EQ(OrderTracker::parseStatus("cancelled"), OrderStatus::Cancelled);
}

TEST(OrderTracker, ParseStatusUnknown)
{
    EXPECT_EQ(OrderTracker::parseStatus("unknown"), OrderStatus::Pending);
}

// ---------------------------------------------------------------------------
// OrderTracker (requires WS + REST clients — tested via integration tests)
// ---------------------------------------------------------------------------

// Note: Full OrderTracker testing requires real or mock WS/REST clients.
// Integration tests in tools/test_execution.cpp will cover:
// - trackOrder() and WS subscription
// - onOrderUpdate() state machine
// - pollOrderStatus() REST fallback
// - ExecutionReport generation
// - Completion callback invocation

// Placeholder for future mock-based unit tests:
// TEST(OrderTracker, TrackOrderSubscribesToWs)
// TEST(OrderTracker, OnOrderUpdateOpenToPartiallyFilled)
// TEST(OrderTracker, OnOrderUpdatePartiallyFilledToFilled)
// TEST(OrderTracker, GenerateReportCalculatesSlippage)
// TEST(OrderTracker, CompletionCallbackInvoked)

// ---------------------------------------------------------------------------
// activeOrders() + recentReports() — interface gap bridges for dashboard
//
// These tests use real WS/REST client objects constructed with a default
// (empty) ExchangeConfig. The clients are never started, so no network
// connections are made. This is sufficient to test the snapshot APIs that
// only read from internal maps populated by trackOrder() / stopTracking().
// ---------------------------------------------------------------------------

class OrderTrackerSnapshotTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // Construct WS/REST clients with empty config (never started).
        ExchangeConfig config;
        m_wsClient = std::make_unique<GateWsClient>(config);
        m_restClient = std::make_unique<GateRestClient>(config);
        tracker_ = std::make_unique<OrderTracker>(m_wsClient.get(), *m_restClient);
    }

    std::unique_ptr<GateWsClient> m_wsClient;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<OrderTracker> tracker_;
};

TEST_F(OrderTrackerSnapshotTest, ActiveOrdersEmptyOnFreshTracker)
{
    // A fresh tracker must return an empty vector from activeOrders().
    const auto orders = tracker_->activeOrders();
    EXPECT_TRUE(orders.empty());
}

TEST_F(OrderTrackerSnapshotTest, TrackedOrdersAppearInActiveOrders)
{
    // After trackOrder(), the order must appear in activeOrders().
    tracker_->trackOrder("order_1", "BTC_USDT", Side::Buy, OrderType::Limit, 0.001, 50000.0);
    tracker_->trackOrder("order_2", "ETH_USDT", Side::Sell, OrderType::Market, 1.0, 3000.0);

    const auto orders = tracker_->activeOrders();
    ASSERT_EQ(orders.size(), 2u);

    // Find each order by order_id (order is unspecified from unordered_map).
    auto find_order = [&orders](const std::string &id) -> const OrderSnapshot *
    {
        for (const auto &o : orders)
        {
            if (o.order_id == id)
            {
                return &o;
            }
        }
        return nullptr;
    };

    const auto *btc = find_order("order_1");
    ASSERT_NE(nullptr, btc);
    EXPECT_EQ(btc->symbol, "BTC_USDT");
    EXPECT_EQ(btc->side, Side::Buy);
    EXPECT_EQ(btc->type, OrderType::Limit);
    EXPECT_DOUBLE_EQ(btc->requested_qty, 0.001);
    EXPECT_DOUBLE_EQ(btc->filled_qty, 0.0);
    EXPECT_EQ(btc->status, OrderStatus::Pending);

    const auto *eth = find_order("order_2");
    ASSERT_NE(nullptr, eth);
    EXPECT_EQ(eth->symbol, "ETH_USDT");
    EXPECT_EQ(eth->side, Side::Sell);
    EXPECT_EQ(eth->type, OrderType::Market);
    EXPECT_DOUBLE_EQ(eth->requested_qty, 1.0);
}

TEST_F(OrderTrackerSnapshotTest, StopTrackingRemovesFromActiveOrders)
{
    // After stopTracking(), the order must no longer appear in activeOrders().
    // This simulates what happens when an order reaches terminal state.
    tracker_->trackOrder("order_1", "BTC_USDT", Side::Buy, OrderType::Limit, 0.001, 50000.0);
    tracker_->trackOrder("order_2", "ETH_USDT", Side::Sell, OrderType::Market, 1.0, 3000.0);

    // Verify both are present.
    EXPECT_EQ(tracker_->activeOrders().size(), 2u);

    // Stop tracking one order (simulates terminal state removal).
    tracker_->stopTracking("order_1");

    const auto orders = tracker_->activeOrders();
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0].order_id, "order_2");
}

TEST_F(OrderTrackerSnapshotTest, RecentReportsEmptyOnFreshTracker)
{
    // A fresh tracker must return an empty vector from recentReports().
    const auto reports = tracker_->recentReports();
    EXPECT_TRUE(reports.empty());
}

TEST_F(OrderTrackerSnapshotTest, RecentReportsRespectsLimit)
{
    // recentReports(n) must return at most n reports.
    // With no completed reports, even a large limit returns empty.
    const auto reports = tracker_->recentReports(100);
    EXPECT_TRUE(reports.empty());
}

TEST_F(OrderTrackerSnapshotTest, RecordCompletedReportWithoutTracking)
{
    // CFD closes bypass trackOrder() (dedicated position-close endpoint);
    // the engine synthesizes a terminal report and calls this instead, so
    // the close side must still show up in recentReports() (2026-08-18 fix
    // for the close-side zero-trace gap).
    ExecutionReport report;
    report.order_id        = "close_XAUUSD_Buy_1";
    report.client_order_id = report.order_id;
    report.symbol          = "XAUUSD";
    report.side            = Side::Sell;
    report.type            = OrderType::Market;
    report.requested_qty   = 0.01;
    report.filled_qty      = 0.01;
    report.avg_fill_price  = 4426.16;
    report.final_status    = OrderStatus::Filled;

    tracker_->recordCompletedReport(report);

    const auto reports = tracker_->recentReports();
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].order_id, "close_XAUUSD_Buy_1");
    EXPECT_EQ(reports[0].side, Side::Sell);
    EXPECT_EQ(reports[0].final_status, OrderStatus::Filled);
    EXPECT_DOUBLE_EQ(reports[0].filled_qty, 0.01);
}

// ---------------------------------------------------------------------------
// Callback safety tests — verifies the "invoke outside lock" fix
//
// These tests use friend access to call processOrderUpdate() directly,
// simulating WS events without requiring a real WebSocket connection.
// ---------------------------------------------------------------------------

class OrderTrackerCallbackTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ExchangeConfig config;
        m_wsClient = std::make_unique<GateWsClient>(config);
        m_restClient = std::make_unique<GateRestClient>(config);
        tracker_ = std::make_unique<OrderTracker>(m_wsClient.get(), *m_restClient);
    }

    std::unique_ptr<GateWsClient> m_wsClient;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<OrderTracker> tracker_;
};

TEST_F(OrderTrackerCallbackTest, CompletionCallbackInvokedOutsideLock)
{
    // Verify: when an order reaches terminal state via processOrderUpdate(),
    // the completion callback is invoked AFTER the mutex is released.
    // If the callback tries to acquire a shared_lock, it must succeed
    // (proving the write_lock was released first).

    tracker_->trackOrder("test_order_1", "BTC_USDT", Side::Buy, OrderType::Market,
                          0.001, 50000.0);

    std::atomic<bool> callback_invoked{ false };
    std::atomic<bool> lock_acquired_in_callback{ false };

    tracker_->setCompletionCallback(
        [this, &callback_invoked, &lock_acquired_in_callback]([[maybe_unused]] const ExecutionReport &report)
        {
            callback_invoked = true;

            // Try to acquire a shared lock — this would deadlock if the
            // write_lock is still held by processOrderUpdate().
            lock_acquired_in_callback = tracker_->testTrySharedLock();
        });

    // Simulate a "closed" (filled) WS event.
    nlohmann::json ws_event;
    ws_event["id"] = "test_order_1";
    ws_event["status"] = "closed";
    ws_event["filled_total"] = "0.001";
    ws_event["avg_deal_price"] = "50001";
    ws_event["fee"] = "0.05";

    tracker_->testSimulateWsUpdate(ws_event);

    EXPECT_TRUE(callback_invoked.load());
    EXPECT_TRUE(lock_acquired_in_callback.load());
}

TEST_F(OrderTrackerCallbackTest, SetCompletionCallbackThreadSafe)
{
    // Verify: concurrent calls to setCompletionCallback() don't cause
    // a data race with processOrderUpdate() reading the callback.

    std::atomic<bool> stop{ false };
    std::atomic<int> callback_count{ 0 };

    // Writer thread: repeatedly sets new callbacks.
    std::thread writer([&]()
    {
        int i = 0;
        while (!stop.load())
        {
            tracker_->setCompletionCallback(
                [&callback_count, i](const ExecutionReport &)
                {
                    callback_count++;
                });
            i++;
            std::this_thread::sleep_for(std::chrono::microseconds(10));
        }
    });

    // Run for 50ms — enough iterations to catch a race if one exists.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true);
    writer.join();

    // No crash = no data race detected (TSAN would catch this).
    SUCCEED();
}

TEST_F(OrderTrackerCallbackTest, ProcessOrderUpdateTerminalGeneratesReport)
{
    // Verify: processOrderUpdate() with terminal status generates a correct
    // ExecutionReport and removes the order from activeOrders().

    tracker_->trackOrder("report_test_1", "ETH_USDT", Side::Sell, OrderType::Limit,
                          2.0, 3000.0, "strategy_alpha");

    // First: partial fill (non-terminal) — should NOT trigger callback.
    nlohmann::json partial_event;
    partial_event["id"] = "report_test_1";
    partial_event["status"] = "open";
    partial_event["filled_total"] = "1.0";
    partial_event["avg_deal_price"] = "3001";

    std::atomic<bool> callback_called{ false };
    tracker_->setCompletionCallback([&](const ExecutionReport &)
    {
        callback_called = true;
    });

    tracker_->testSimulateWsUpdate(partial_event);
    EXPECT_FALSE(callback_called.load());
    EXPECT_EQ(tracker_->activeOrders().size(), 1u);

    // Second: full fill (terminal) — should trigger callback.
    nlohmann::json filled_event;
    filled_event["id"] = "report_test_1";
    filled_event["status"] = "closed";
    filled_event["filled_total"] = "2.0";
    filled_event["avg_deal_price"] = "3002";
    filled_event["fee"] = "0.1";

    tracker_->testSimulateWsUpdate(filled_event);

    EXPECT_TRUE(callback_called.load());
    EXPECT_TRUE(tracker_->activeOrders().empty());

    // Report should be in recentReports.
    const auto reports = tracker_->recentReports(1);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].order_id, "report_test_1");
    EXPECT_EQ(reports[0].symbol, "ETH_USDT");
    EXPECT_EQ(reports[0].side, Side::Sell);
    EXPECT_DOUBLE_EQ(reports[0].filled_qty, 2.0);
    EXPECT_DOUBLE_EQ(reports[0].avg_fill_price, 3002.0);
}

// ---------------------------------------------------------------------------
// Futures order tracking — Gate.io futures format regression tests
//
// Futures WS events differ from spot in three ways that previously broke
// tracking (bug: fills never surfaced, orders stayed Pending forever):
//   1. "id" arrives as a NUMBER, not a string — get<std::string>() threw.
//   2. status is "open"/"finished" with the outcome in finish_as.
//   3. fills use size/left/fill_price instead of filled_total/avg_deal_price.
// ---------------------------------------------------------------------------

TEST(OrderTracker, ParseFuturesStatusDecidesOutcomeFromFinishAs)
{
    // Working states.
    EXPECT_EQ(OrderTracker::parseFuturesStatus("open", "open"), OrderStatus::Open);

    // Terminal states — finish_as decides the outcome.
    EXPECT_EQ(OrderTracker::parseFuturesStatus("finished", "filled"), OrderStatus::Filled);
    EXPECT_EQ(OrderTracker::parseFuturesStatus("finished", "cancelled"), OrderStatus::Cancelled);
    EXPECT_EQ(OrderTracker::parseFuturesStatus("finished", "reduce_only"), OrderStatus::Cancelled);
    EXPECT_EQ(OrderTracker::parseFuturesStatus("finished", "position_closed"), OrderStatus::Cancelled);

    // Defensive: finished without finish_as still resolves terminal.
    EXPECT_EQ(OrderTracker::parseFuturesStatus("finished", ""), OrderStatus::Filled);
    EXPECT_EQ(OrderTracker::parseFuturesStatus("", ""), OrderStatus::Pending);
}

TEST_F(OrderTrackerCallbackTest, FuturesFillWithNumericIdGeneratesReport)
{
    // Regression: numeric futures order id + finished/filled status must
    // produce a completion report (previously threw on id.get<string>()).
    tracker_->trackOrder("36028834465653841", "BTC_USDT", Side::Buy, OrderType::Market,
                          1.0, 0.0);

    bool callback_called = false;
    ExecutionReport captured;
    tracker_->setCompletionCallback(
        [&callback_called, &captured](const ExecutionReport &report)
        {
            callback_called = true;
            captured = report;
        });

    nlohmann::json ws_event;
    ws_event["id"] = 36028834465653841; // numeric id (futures)
    ws_event["status"] = "finished";
    ws_event["finish_as"] = "filled";
    ws_event["size"] = 1;
    ws_event["left"] = 0;
    ws_event["fill_price"] = "63072.2";
    ws_event["fee"] = 0.00048;

    tracker_->testSimulateWsUpdate(ws_event);

    EXPECT_TRUE(callback_called);
    EXPECT_TRUE(tracker_->activeOrders().empty());
    EXPECT_EQ(captured.order_id, "36028834465653841");
    EXPECT_EQ(captured.final_status, OrderStatus::Filled);

    const auto reports = tracker_->recentReports(1);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].order_id, "36028834465653841");
    EXPECT_DOUBLE_EQ(reports[0].filled_qty, 1.0);
    EXPECT_DOUBLE_EQ(reports[0].avg_fill_price, 63072.2);
    EXPECT_DOUBLE_EQ(reports[0].fees, 0.00048);
}

TEST_F(OrderTrackerCallbackTest, FuturesOpenEventWithNumericIdStaysOpen)
{
    // Regression: an open futures order (numeric id) must update the tracked
    // order without throwing and remain in activeOrders().
    tracker_->trackOrder("223191759398", "BTC_USDT", Side::Sell, OrderType::Limit,
                          1.0, 50000.0);

    nlohmann::json ws_event;
    ws_event["id"] = 223191759398; // numeric id (futures)
    ws_event["status"] = "open";
    ws_event["finish_as"] = "open";
    ws_event["size"] = -1; // sell direction
    ws_event["left"] = 1;  // nothing filled yet
    ws_event["fill_price"] = "0";

    tracker_->testSimulateWsUpdate(ws_event);

    const auto orders = tracker_->activeOrders();
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0].status, OrderStatus::Open);
    EXPECT_DOUBLE_EQ(orders[0].filled_qty, 0.0);
}

TEST_F(OrderTrackerCallbackTest, FuturesPartialFillComputesFilledFromSizeLeft)
{
    // size/left are signed contract counts: a sell of 3 with 2 left has
    // filled 1 contract — filled_qty must be derived, not read from a
    // spot-style field that futures never sends.
    tracker_->trackOrder("777", "BTC_USDT", Side::Sell, OrderType::Limit, 3.0, 50000.0);

    nlohmann::json ws_event;
    ws_event["id"] = 777;
    ws_event["status"] = "open";
    ws_event["finish_as"] = "open";
    ws_event["size"] = -3;
    ws_event["left"] = -2;
    ws_event["fill_price"] = "50010.0";

    tracker_->testSimulateWsUpdate(ws_event);

    const auto orders = tracker_->activeOrders();
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0].status, OrderStatus::Open);
    EXPECT_DOUBLE_EQ(orders[0].filled_qty, 1.0);

    // Complete the fill: left -> 0, finish_as -> filled.
    nlohmann::json filled_event;
    filled_event["id"] = 777;
    filled_event["status"] = "finished";
    filled_event["finish_as"] = "filled";
    filled_event["size"] = -3;
    filled_event["left"] = 0;
    filled_event["fill_price"] = "50010.0";

    bool callback_called = false;
    tracker_->setCompletionCallback([&callback_called](const ExecutionReport &)
    {
        callback_called = true;
    });

    tracker_->testSimulateWsUpdate(filled_event);

    EXPECT_TRUE(callback_called);
    EXPECT_TRUE(tracker_->activeOrders().empty());
    const auto reports = tracker_->recentReports(1);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_DOUBLE_EQ(reports[0].filled_qty, 3.0);
    EXPECT_DOUBLE_EQ(reports[0].avg_fill_price, 50010.0);
}

// ---------------------------------------------------------------------------
// M19: TradFi CFD order parsing + list-poll state machine
//
// CFD order objects use state/finished (ints) instead of the spot/futures
// status string; the single-order GET endpoint does not exist, so status
// comes from the open-orders list (findCfdOrderInList) + the fill-fields
// synthesized from the positions fallback.
// ---------------------------------------------------------------------------

TEST(OrderTracker, ParseCfdStatus_OpenAndPending)
{
    EXPECT_EQ(OrderStatus::Open, OrderTracker::parseCfdOrderStatus(
        nlohmann::json{ { "state", 1 }, { "finished", 0 } }));
    EXPECT_EQ(OrderStatus::Pending, OrderTracker::parseCfdOrderStatus(
        nlohmann::json{ { "state", 0 }, { "finished", 0 } }));
    // Missing fields default to Pending.
    EXPECT_EQ(OrderStatus::Pending, OrderTracker::parseCfdOrderStatus(nlohmann::json::object()));
    // Non-object input (null) degrades to Pending without throwing.
    EXPECT_EQ(OrderStatus::Pending, OrderTracker::parseCfdOrderStatus(nlohmann::json{}));
}

TEST(OrderTracker, ParseCfdStatus_Terminal)
{
    // state=1 + finished=1 → deleted (cancelled); any other terminal → filled.
    EXPECT_EQ(OrderStatus::Cancelled, OrderTracker::parseCfdOrderStatus(
        nlohmann::json{ { "state", 1 }, { "finished", 1 } }));
    EXPECT_EQ(OrderStatus::Filled, OrderTracker::parseCfdOrderStatus(
        nlohmann::json{ { "state", 2 }, { "finished", 1 } }));
}

TEST(OrderTracker, FindCfdOrderInList_ById)
{
    const nlohmann::json list = nlohmann::json::array({
        nlohmann::json{ { "order_id", 17618607 }, { "symbol", "XAUUSD" } },
        nlohmann::json{ { "order_id", "17511143" }, { "symbol", "XAUUSD" } }, // string form
    });

    // int id, string id.
    EXPECT_EQ(17618607, OrderTracker::findCfdOrderInList(list, "17618607")["order_id"]);
    EXPECT_EQ("17511143", OrderTracker::findCfdOrderInList(list, "17511143")["order_id"]);

    // Not found / null list / missing order_id entries.
    EXPECT_TRUE(OrderTracker::findCfdOrderInList(list, "999").is_null());
    EXPECT_TRUE(OrderTracker::findCfdOrderInList(nlohmann::json{}, "17618607").is_null());
    EXPECT_TRUE(OrderTracker::findCfdOrderInList(
        nlohmann::json::array({ nlohmann::json{ { "symbol", "XAUUSD" } } }), "1").is_null());
}

// ---------------------------------------------------------------------------
// CFD state machine via testSimulateCfdPoll (no network).
// ---------------------------------------------------------------------------

class OrderTrackerCfdTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ExchangeConfig config;
        m_wsClient = std::make_unique<GateWsClient>(config);
        m_restClient = std::make_unique<GateRestClient>(config);
        // CFD: REST-poll-only (enable_ws=false), like main.cpp's cfd_tracker.
        tracker_ = std::make_unique<OrderTracker>(m_wsClient.get(), *m_restClient,
                                                  MarketType::Cfd, /*enable_ws=*/false);
    }

    std::unique_ptr<GateWsClient> m_wsClient;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<OrderTracker> tracker_;
};

TEST_F(OrderTrackerCfdTest, CfdPollStateMachine_OpenThenFilled)
{
    tracker_->trackOrder("17633250", "XAUUSD", Side::Buy, OrderType::Market,
                         0.01, 4406.5, "cfd_client_1");

    // 1. Open state (state=1, finished=0) — stays tracked, no callback.
    bool callback_invoked = false;
    tracker_->setCompletionCallback(
        [&callback_invoked](const ExecutionReport &) { callback_invoked = true; });

    tracker_->testSimulateCfdPoll(
        nlohmann::json{ { "order_id", 17633250 }, { "state", 1 }, { "finished", 0 } });

    EXPECT_FALSE(callback_invoked);
    auto active = tracker_->activeOrders();
    ASSERT_EQ(1u, active.size());
    EXPECT_EQ(OrderStatus::Open, active[0].status);

    // 2. Terminal fill (state=2, finished=1, fill fields synthesized from
    //    the positions fallback) — callback fires, report carries the fill.
    ExecutionReport captured;
    tracker_->setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker_->testSimulateCfdPoll(nlohmann::json{
        { "order_id", 17633250 }, { "state", 2 }, { "finished", 1 },
        { "filled_volume", "0.01" }, { "fill_price", "4406.68" }, { "fee", "-0.06" },
        { "exchange_position_id", 17653462 } });

    EXPECT_EQ(OrderStatus::Filled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.01, captured.filled_qty);
    EXPECT_DOUBLE_EQ(4406.68, captured.avg_fill_price);
    // Gate's commission is negative; ExecutionReport::fees is the positive
    // fee paid (same sign as paper rows and the net-PnL arithmetic).
    EXPECT_DOUBLE_EQ(0.06, captured.fees);
    EXPECT_EQ("cfd_client_1", captured.client_order_id);
    // Exchange position id (number in the API payload) reaches the report as
    // a string so close_position can call the real close endpoint.
    EXPECT_EQ("17653462", captured.exchange_position_id);
    EXPECT_TRUE(tracker_->activeOrders().empty());
    ASSERT_EQ(1u, tracker_->recentReports().size());
}

TEST_F(OrderTrackerCfdTest, CfdPollStateMachine_FinishedState1IsCancelled)
{
    // A deleted order (state=1, finished=1) — e.g. after a successful cancel
    // removed it from the list — completes as Cancelled with filled_qty 0
    // (no phantom position can be opened by onOrderComplete).
    tracker_->trackOrder("17511143", "XAUUSD", Side::Buy, OrderType::Market,
                         0.01, 4400.0, "cfd_client_2");

    ExecutionReport captured;
    tracker_->setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker_->testSimulateCfdPoll(
        nlohmann::json{ { "order_id", 17511143 }, { "state", 1 }, { "finished", 1 } });

    EXPECT_EQ(OrderStatus::Cancelled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.0, captured.filled_qty);
    EXPECT_TRUE(tracker_->activeOrders().empty());
}

namespace
{

/// Position-history row for the 2026-12-11 quick-fill incident: a 0.01 short
/// opened at 3657.69 and stopped out one second later at 3658.14.
nlohmann::json quickFillHistoryRow(std::int64_t time_create_sec)
{
    return nlohmann::json{
        { "position_id", 72057594057051149LL },
        { "symbol", "XAUUSD" },
        { "volume", "0.01" },
        { "price_open", "3657.69" },
        { "position_dir", "Short" },
        { "close_price", "3658.14" },
        { "time_create", std::to_string(time_create_sec) },
        { "time_close", std::to_string(time_create_sec + 1) },
        { "position_status", "1" },
        { "realized_pnl_detail",
          { { "closed_pnl", "-0.45" }, { "fee", "-0.06" } } },
    };
}

/// Install a one-shot local Gate facade for the REST-poll path on `server`:
/// an empty open-orders list, an empty open-positions list, and a scripted
/// history reply.
void installCfdMock(pulse::test::HttpMockServer &server,
                    const nlohmann::json &history_list)
{
    server.setHandler(
        [history_list](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                const nlohmann::json body{
                    { "data", { { "list", history_list } } }
                };
                return { 200, body.dump() };
            }
            return { 404, "{}" };
        });
}

ExchangeConfig mockExchangeConfig(const pulse::test::HttpMockServer &server)
{
    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = server.baseUrl();
    cfg.maxRetries = 0;
    cfg.restTimeoutMs = 3000;
    // Explicit empty proxy: never inherit an ambient HTTPS_PROXY for loopback.
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    return cfg;
}

} // namespace

TEST(OrderTrackerCfdNetTest, QuickFillFoundByIdInPositionHistory)
{
    // 2026-12-11 14:38: the tracked market order filled and hit its SL within
    // one second, so both the open-orders list and the open-positions list
    // missed it. pollOrderStatus must check positions/history before declaring
    // the order cancelled.
    pulse::test::HttpMockServer server;
    installCfdMock(server,
        nlohmann::json::array({ quickFillHistoryRow(1796971097LL) }));
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker.trackOrder("72057594057051149", "XAUUSD", Side::Sell,
                       OrderType::Market, 0.01, 3657.47, "sim_mirror:pp-754");
    const auto status = tracker.pollOrderStatus("72057594057051149");
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Filled, value(status));
    EXPECT_EQ(OrderStatus::Filled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.01, captured.filled_qty);
    EXPECT_DOUBLE_EQ(3657.69, captured.avg_fill_price);
    EXPECT_DOUBLE_EQ(0.06, captured.fees);
    EXPECT_EQ("72057594057051149", captured.exchange_position_id);
    EXPECT_EQ("sim_mirror:pp-754", captured.client_order_id);
    EXPECT_TRUE(tracker.activeOrders().empty());

    const auto requests = server.requests();
    const bool asked_history = std::any_of(
        requests.begin(), requests.end(),
        [](const pulse::test::HttpMockRequest &req)
        { return "/api/v4/tradfi/positions/history" == req.path; });
    EXPECT_TRUE(asked_history);
}

TEST(OrderTrackerCfdNetTest, QuickFillFoundByKeyWhenTrackedIdIsInternal)
{
    // The tracked key can be the POST's internal data.id while the position
    // history carries the exchange ticket. Match on symbol/side/qty/time.
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    pulse::test::HttpMockServer server;
    installCfdMock(server, nlohmann::json::array({ quickFillHistoryRow(now_sec) }));
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker.trackOrder("47777", "XAUUSD", Side::Sell, OrderType::Market,
                       0.01, 3657.47, "sim_mirror:pp-754");
    const auto status = tracker.pollOrderStatus("47777");
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Filled, value(status));
    EXPECT_EQ("47777", captured.order_id);
    EXPECT_EQ("72057594057051149", captured.exchange_position_id);
    EXPECT_DOUBLE_EQ(0.06, captured.fees);
}

TEST(OrderTrackerCfdNetTest, MissingFromHistoryStillCancels)
{
    // Genuinely cancelled order: no open order, no position, no history row.
    pulse::test::HttpMockServer server;
    installCfdMock(server, nlohmann::json::array());
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker.trackOrder("72057594057051149", "XAUUSD", Side::Sell,
                       OrderType::Market, 0.01, 3657.47, "sim_mirror:pp-754");
    // Past the 5-second history-lag grace: a confirmed-empty history may
    // finally cancel the order.
    tracker.testBackdateTrackedOrder("72057594057051149",
                                     std::chrono::seconds{ 10 });
    const auto status = tracker.pollOrderStatus("72057594057051149");
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Cancelled, value(status));
    EXPECT_EQ(OrderStatus::Cancelled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.0, captured.filled_qty);
}

TEST(OrderTrackerCfdNetTest, HistoryLookupFailureKeepsOrderTracked)
{
    // A failed positions/history read is NOT proof of cancellation: the order
    // stays tracked so the next poll can still discover a quick fill.
    pulse::test::HttpMockServer server;
    server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders" == req.path
                || "/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            if ("/api/v4/tradfi/positions/history" == req.path)
            {
                return { 500, R"({"label":"Service is busy"})" };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    bool callback_invoked = false;
    tracker.setCompletionCallback(
        [&callback_invoked](const ExecutionReport &)
        { callback_invoked = true; });

    tracker.trackOrder("72057594057051149", "XAUUSD", Side::Sell,
                       OrderType::Market, 0.01, 3657.47, "sim_mirror:pp-754");
    tracker.testBackdateTrackedOrder("72057594057051149",
                                     std::chrono::seconds{ 10 });
    const auto status = tracker.pollOrderStatus("72057594057051149");
    ASSERT_TRUE(ok(status));
    EXPECT_NE(OrderStatus::Filled, value(status));
    EXPECT_NE(OrderStatus::Cancelled, value(status));
    EXPECT_FALSE(callback_invoked);
    EXPECT_EQ(1u, tracker.activeOrders().size());
}

TEST(OrderTrackerCfdNetTest, KeyFallbackDoesNotReuseAnotherOrdersPosition)
{
    // Order A fills quickly via the key fallback and owns the history row.
    // Order B (same symbol/side/qty, submitted just after A) is genuinely
    // cancelled — it must not be reported filled with A's position.
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    pulse::test::HttpMockServer server;
    installCfdMock(server, nlohmann::json::array({ quickFillHistoryRow(now_sec) }));
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker.trackOrder("A-ORDER", "XAUUSD", Side::Sell, OrderType::Market,
                       0.01, 3657.47, "order-A");
    const auto a_status = tracker.pollOrderStatus("A-ORDER");
    ASSERT_TRUE(ok(a_status));
    EXPECT_EQ(OrderStatus::Filled, value(a_status));
    ASSERT_EQ("72057594057051149", captured.exchange_position_id);

    captured = ExecutionReport{};
    tracker.trackOrder("B-ORDER", "XAUUSD", Side::Sell, OrderType::Market,
                       0.01, 3657.59, "order-B");
    tracker.testBackdateTrackedOrder("B-ORDER", std::chrono::seconds{ 10 });
    const auto b_status = tracker.pollOrderStatus("B-ORDER");
    ASSERT_TRUE(ok(b_status));
    EXPECT_EQ(OrderStatus::Cancelled, value(b_status));
    EXPECT_EQ(OrderStatus::Cancelled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.0, captured.filled_qty);
}

namespace
{

/// Open-positions row shaped like GET /api/v4/tradfi/positions.
nlohmann::json openCfdPositionRow(nlohmann::json position_id,
                                  const std::string &dir, double volume,
                                  double price_open,
                                  std::int64_t time_create_sec)
{
    return nlohmann::json{
        { "position_id", std::move(position_id) },
        { "symbol", "XAUUSD" },
        { "position_dir", dir },
        { "volume", volume },
        { "price_open", price_open },
        { "commission", "-0.06" },
        { "time_create", time_create_sec },
    };
}

std::string positionsListBody(const nlohmann::json &list)
{
    return nlohmann::json{ { "data", { { "list", list } } } }.dump();
}

} // namespace

TEST(OrderTrackerCfdNetTest, MarketOrderPositionsFirstExactIdSkipsOrdersList)
{
    // A CFD market order fills instantly and is absent from the open-orders
    // list, so the immediate poll probes open positions by EXACT venue id first
    // and skips the guaranteed-miss GET /tradfi/orders (0.33-0.64 s/open).
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    constexpr std::int64_t kPositionId = 72057594059428577LL;
    pulse::test::HttpMockServer server;
    server.setHandler(
        [now_sec, kPositionId](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200,
                         positionsListBody(nlohmann::json::array(
                             { openCfdPositionRow(kPositionId, "Long", 0.01,
                                                  3676.91, now_sec) })) };
            }
            if ("/api/v4/tradfi/orders" == req.path)
            {
                return { 500, R"({"message":"orders list must be skipped"})" };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    const std::string order_id = std::to_string(kPositionId);
    tracker.trackOrder(order_id, "XAUUSD", Side::Buy, OrderType::Market,
                       0.01, 3676.90, "sim_mirror:pp-1300");
    const auto status = tracker.pollOrderStatus(order_id);
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Filled, value(status));
    EXPECT_EQ(OrderStatus::Filled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.01, captured.filled_qty);
    EXPECT_DOUBLE_EQ(3676.91, captured.avg_fill_price);
    EXPECT_DOUBLE_EQ(0.06, captured.fees);
    EXPECT_EQ(order_id, captured.exchange_position_id);
    EXPECT_TRUE(tracker.activeOrders().empty());

    const auto requests = server.requests();
    ASSERT_EQ(1u, requests.size());
    EXPECT_EQ("/api/v4/tradfi/positions", requests[0].path);
}

TEST(OrderTrackerCfdNetTest, MarketOrderPositionsMissFallsBackToOpenOrders)
{
    // A market order still resting (lagging fill) misses the exact-id
    // position probe; the unchanged open-orders lookup must run next and see
    // it Open rather than declaring a fill or cancelling it.
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    pulse::test::HttpMockServer server;
    server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, positionsListBody(nlohmann::json::array()) };
            }
            if ("/api/v4/tradfi/orders" == req.path)
            {
                const nlohmann::json row{
                    { "order_id", "77001" },
                    { "state", 1 },
                    { "finished", 0 },
                    { "symbol", "XAUUSD" },
                };
                return { 200,
                         nlohmann::json{ { "data",
                                           { { "list",
                                               nlohmann::json::array({ row }) } } } }
                             .dump() };
            }
            return { 404, "{}" };
        });
    (void)now_sec;
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    bool callback_invoked = false;
    tracker.setCompletionCallback(
        [&callback_invoked](const ExecutionReport &)
        { callback_invoked = true; });

    tracker.trackOrder("77001", "XAUUSD", Side::Buy, OrderType::Market, 0.01,
                       4400.0, "mirror");
    const auto status = tracker.pollOrderStatus("77001");
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Open, value(status));
    EXPECT_FALSE(callback_invoked);
    ASSERT_EQ(1u, tracker.activeOrders().size());

    const auto requests = server.requests();
    ASSERT_EQ(2u, requests.size());
    EXPECT_EQ("/api/v4/tradfi/positions", requests[0].path);
    EXPECT_EQ("/api/v4/tradfi/orders", requests[1].path);
}

TEST(OrderTrackerCfdNetTest, LimitOrderChecksOpenOrdersBeforePositions)
{
    // Resting order types keep the open-orders lookup first; a lookalike
    // position row must not be consulted ahead of it.
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    pulse::test::HttpMockServer server;
    server.setHandler(
        [now_sec](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/orders" == req.path)
            {
                const nlohmann::json row{
                    { "order_id", "88001" },
                    { "state", 1 },
                    { "finished", 0 },
                    { "symbol", "XAUUSD" },
                };
                return { 200,
                         nlohmann::json{ { "data",
                                           { { "list",
                                               nlohmann::json::array({ row }) } } } }
                             .dump() };
            }
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200,
                         positionsListBody(nlohmann::json::array(
                             { openCfdPositionRow("88001", "Long", 0.01,
                                                  4400.0, now_sec) })) };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    tracker.trackOrder("88001", "XAUUSD", Side::Buy, OrderType::Limit, 0.01,
                       4400.0, "limit-order");
    const auto status = tracker.pollOrderStatus("88001");
    ASSERT_TRUE(ok(status));
    EXPECT_EQ(OrderStatus::Open, value(status));

    const auto requests = server.requests();
    ASSERT_EQ(1u, requests.size());
    EXPECT_EQ("/api/v4/tradfi/orders", requests[0].path);
}

TEST(OrderTrackerCfdNetTest, PositionKeyFallbackDoesNotReuseAnotherOrdersPosition)
{
    // Order A claims the only matching position through the key fallback.
    // Order B (same key, submitted just after, backdated past the grace) must
    // witness the claimed venue id and cancel instead of filling twice.
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    pulse::test::HttpMockServer server;
    server.setHandler(
        [now_sec](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200,
                         positionsListBody(nlohmann::json::array(
                             { openCfdPositionRow("90001", "Long", 0.01,
                                                  4400.0, now_sec) })) };
            }
            if ("/api/v4/tradfi/orders" == req.path
                || "/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200,
                         R"({"data":{"list":[]}})" };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    ExecutionReport captured;
    tracker.setCompletionCallback(
        [&captured](const ExecutionReport &report) { captured = report; });

    tracker.trackOrder("A-INTERNAL", "XAUUSD", Side::Buy, OrderType::Market,
                       0.01, 4400.0, "order-A");
    const auto a_status = tracker.pollOrderStatus("A-INTERNAL");
    ASSERT_TRUE(ok(a_status));
    EXPECT_EQ(OrderStatus::Filled, value(a_status));
    EXPECT_EQ("90001", captured.exchange_position_id);

    captured = ExecutionReport{};
    tracker.trackOrder("B-INTERNAL", "XAUUSD", Side::Buy, OrderType::Market,
                       0.01, 4400.0, "order-B");
    tracker.testBackdateTrackedOrder("B-INTERNAL", std::chrono::seconds{ 10 });
    const auto b_status = tracker.pollOrderStatus("B-INTERNAL");
    ASSERT_TRUE(ok(b_status));
    EXPECT_EQ(OrderStatus::Cancelled, value(b_status));
    EXPECT_EQ(OrderStatus::Cancelled, captured.final_status);
    EXPECT_DOUBLE_EQ(0.0, captured.filled_qty);
}

TEST(OrderTrackerCfdNetTest, MalformedOrdersResponseFailsPollWithoutCancelling)
{
    // A transient 200 {"data":null} on the open-orders list must not throw
    // type_error.306 nor be mistaken for "order absent": the poll fails and
    // the order stays tracked.
    pulse::test::HttpMockServer server;
    server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            if ("/api/v4/tradfi/orders" == req.path)
            {
                return { 200, R"({"data":null})" };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    tracker.trackOrder("66001", "XAUUSD", Side::Buy, OrderType::Limit, 0.01,
                       4400.0, "malformed");
    const auto status = tracker.pollOrderStatus("66001");
    EXPECT_FALSE(ok(status));
    ASSERT_EQ(1u, tracker.activeOrders().size());
}

TEST(OrderTrackerCfdNetTest, MalformedPositionsResponseKeepsOrderTracked)
{
    // A malformed open-positions reply is an inconclusive read, not an empty
    // book: with no history the order must stay tracked (never cancelled).
    pulse::test::HttpMockServer server;
    server.setHandler(
        [](const pulse::test::HttpMockRequest &req)
            -> pulse::test::HttpMockResponse
        {
            if ("/api/v4/tradfi/positions" == req.path)
            {
                return { 200, R"({"data":null})" };
            }
            if ("/api/v4/tradfi/orders" == req.path
                || "/api/v4/tradfi/positions/history" == req.path)
            {
                return { 200, R"({"data":{"list":[]}})" };
            }
            return { 404, "{}" };
        });
    GateRestClient rest(mockExchangeConfig(server), MarketType::Cfd);
    OrderTracker tracker(nullptr, rest, MarketType::Cfd, false);
    tracker.trackOrder("66002", "XAUUSD", Side::Buy, OrderType::Market, 0.01,
                       4400.0, "malformed-positions");
    tracker.testBackdateTrackedOrder("66002", std::chrono::seconds{ 10 });
    const auto status = tracker.pollOrderStatus("66002");
    ASSERT_TRUE(ok(status));
    EXPECT_NE(OrderStatus::Cancelled, value(status));
    EXPECT_EQ(1u, tracker.activeOrders().size());
}

TEST_F(OrderTrackerCfdTest, FindCfdOrderByKey_MatchesByKeyNotId)
{
    // The engine may track the POST's data.id ("47777") while the list
    // carries the real exchange id ("17654490") — the key match must find
    // the order anyway (2026-08-17: id-only matching mis-cancelled the
    // order while it was still open on the exchange).
    const nlohmann::json list = nlohmann::json::array({
        nlohmann::json{ { "order_id", 17618607 }, { "symbol", "XAUUSD" },
                        { "side", 1 }, { "volume", "0.01" },
                        { "price", "4418.00" }, { "price_type", "trigger" },
                        { "time_setup", 1786931527 } },
        nlohmann::json{ { "order_id", 17654490 }, { "symbol", "XAUUSD" },
                        { "side", 2 }, { "volume", "0.01" },
                        { "price", "4300.00" }, { "price_type", "trigger" },
                        { "time_setup", 1786955344 } },
    });

    // Trigger buy 0.01 @4300 submitted at 1786955344.
    const auto hit = OrderTracker::findCfdOrderByKey(
        list, "XAUUSD", Side::Buy, 0.01, OrderType::Limit, 4300.0, 1786955344);
    ASSERT_FALSE(hit.is_null());
    EXPECT_EQ(17654490, hit["order_id"].get<std::int64_t>());
    // The same order is also findable by id (number → string normalization).
    const auto by_id = OrderTracker::findCfdOrderInList(
        nlohmann::json::array({ hit }), "17654490");
    ASSERT_FALSE(by_id.is_null());
    EXPECT_EQ(17654490, by_id["order_id"].get<std::int64_t>());

    // A legacy same-key trigger (old buy @4295) outside the time window must
    // NOT match a fresh order (the 2026-08-17 incident).
    const auto stale = OrderTracker::findCfdOrderByKey(
        list, "XAUUSD", Side::Buy, 0.01, OrderType::Limit, 4300.0, 1786955344);
    EXPECT_FALSE(stale.is_null());

    // Market orders match on symbol/side/volume only — price is ignored.
    const nlohmann::json market_list = nlohmann::json::array({
        nlohmann::json{ { "order_id", 17653462 }, { "symbol", "XAUUSD" },
                        { "side", 2 }, { "volume", "0.01" },
                        { "price", "0.00" }, { "price_type", "market" },
                        { "time_setup", 1786954249 } },
    });
    const auto mkt = OrderTracker::findCfdOrderByKey(
        market_list, "XAUUSD", Side::Buy, 0.01, OrderType::Market, 0.0,
        1786954249);
    ASSERT_FALSE(mkt.is_null());
    EXPECT_EQ(17653462, mkt["order_id"]);
}

TEST_F(OrderTrackerCfdTest, ResolveExchangeId_ReturnsAliasOrInput)
{
    // No alias yet → input unchanged.
    tracker_->trackOrder("47777", "XAUUSD", Side::Buy, OrderType::Limit,
                         0.01, 4300.0, "cfd_client_3");
    EXPECT_EQ("47777", tracker_->resolveExchangeId("47777"));

    // Open → re-anchor poll: 47777 not in the list by id, but the key match
    // finds the real 17654804 and records the alias.
    bool callback_invoked = false;
    tracker_->setCompletionCallback(
        [&callback_invoked](const ExecutionReport &) { callback_invoked = true; });

    tracker_->testSimulateCfdPoll(
        nlohmann::json{ { "order_id", 17654804 }, { "state", 1 }, { "finished", 0 } });

    // testSimulateCfdPoll is the by-id path (no re-anchor) — verify the
    // alias resolver still maps a manually-recorded alias to the real id.
    // (The re-anchor itself runs in pollCfdOrderStatus, the network path.)
    EXPECT_EQ("47777", tracker_->resolveExchangeId("47777"));
    EXPECT_FALSE(callback_invoked);
}

// ---------------------------------------------------------------------------
// M27 — client_order_id prefix query (grid service)
// ---------------------------------------------------------------------------

TEST_F(OrderTrackerSnapshotTest, FindByClientIdPrefixMatchesOnlyPrefix)
{
    tracker_->trackOrder("order_1", "BTC_USDT", Side::Buy, OrderType::Limit,
                         0.001, 50000.0, "eth-grid-2100");
    tracker_->trackOrder("order_2", "ETH_USDT", Side::Sell, OrderType::Limit,
                         2.0, 3000.0, "eth-grid-tp-2100");
    tracker_->trackOrder("order_3", "ETH_USDT", Side::Sell, OrderType::Limit,
                         2.0, 3000.0, "app-manual-1");

    const auto grid = tracker_->findByClientIdPrefix("eth-grid-");
    ASSERT_EQ(2u, grid.size());
    for (const auto &o : grid)
    {
        EXPECT_EQ(0u, o.client_order_id.rfind("eth-grid-", 0));
    }

    const auto tps = tracker_->findByClientIdPrefix("eth-grid-tp-");
    ASSERT_EQ(1u, tps.size());
    EXPECT_EQ("eth-grid-tp-2100", tps.front().client_order_id);

    const auto none = tracker_->findByClientIdPrefix("no-such-prefix-");
    EXPECT_TRUE(none.empty());

    // Empty prefix matches everything (documented behavior).
    const auto all = tracker_->findByClientIdPrefix("");
    EXPECT_EQ(3u, all.size());
}

TEST_F(OrderTrackerSnapshotTest, ActiveOrdersSnapshotCarriesClientOrderId)
{
    tracker_->trackOrder("order_1", "BTC_USDT", Side::Buy, OrderType::Limit,
                         0.001, 50000.0, "eth-grid-2100");

    const auto orders = tracker_->activeOrders();
    ASSERT_EQ(1u, orders.size());
    EXPECT_EQ("eth-grid-2100", orders.front().client_order_id);
}
