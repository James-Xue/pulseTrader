// test_order_flow_executor.cpp — Unit tests for OrderFlowExecutor
//
// Uses a FakeOrderPlacer so no network is involved; OrderTracker is
// driven via its testSimulateWsUpdate() interface.

#include "control/OrderFlowExecutor.hpp"

#include "execution/OrderTracker.hpp"
#include "exchange/GateRestClient.hpp"
#include "exchange/GateWsClient.hpp"
#include "market/OrderBookManager.hpp"
#include "market/SymbolRegistry.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/OrderRateLimiter.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"

#ifdef PULSE_ENABLE_SQLITE
#include "trade_recorder/TradeRecorder.hpp"
#endif

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace pulse;
using namespace pulse::control;
using namespace pulse::execution;
using namespace pulse::risk;
using namespace pulse::strategy;
using namespace pulse::exchange;

namespace
{

// ---------------------------------------------------------------------------
// FakeOrderPlacer — records place/cancel calls, returns scripted results
// ---------------------------------------------------------------------------
class FakeOrderPlacer : public IOrderPlacer
{
  public:
    int place_count{ 0 };
    int cancel_count{ 0 };
    int leverage_count{ 0 };
    std::string last_leverage_contract;
    double last_leverage_value{ 0.0 };
    bool fail_leverage{ false };
    bool fail_cancel{ false };   // Simulates an exchange that refuses the cancel
                                 // (order already filled / rejected).
    std::vector<OrderRequest> placed;
    std::optional<Result<OrderResponse>> scripted_result;

    Result<OrderResponse> place(const OrderRequest &req) override
    {
        ++place_count;
        placed.push_back(req);
        if (scripted_result.has_value())
        {
            // Scripted results are one-shot (like a real exchange response).
            auto result = *scripted_result;
            scripted_result.reset();
            return result;
        }
        OrderResponse resp;
        resp.order_id = "fake_" + std::to_string(place_count);
        resp.status = OrderStatus::Open;
        return resp;
    }

    bool cancel(const std::string &) override
    {
        ++cancel_count;
        return !fail_cancel;
    }

    Result<nlohmann::json> setLeverage(const std::string &contract,
                                       double leverage) override
    {
        ++leverage_count;
        last_leverage_contract = contract;
        last_leverage_value = leverage;
        if (fail_leverage)
        {
            return PulseError{ ErrorCode::HttpError, "leverage api down" };
        }
        return nlohmann::json{ { "ok", true } };
    }
};

// ---------------------------------------------------------------------------
// Fixture — realistic risk stack with dummy exchange clients
// ---------------------------------------------------------------------------
class OrderFlowTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_wsClient = std::make_unique<GateWsClient>(m_config);
        m_restClient = std::make_unique<GateRestClient>(m_config);
        m_tracker = std::make_unique<OrderTracker>(m_wsClient.get(), *m_restClient,
                                                   MarketType::Futures);
        m_cfdTracker = std::make_unique<OrderTracker>(nullptr, *m_restClient,
                                                      MarketType::Cfd, /*enable_ws=*/false);
        m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
        m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
        m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
        m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                                  *m_drawdownGuard,
                                                  *m_rateLimiter);

        m_spotPlacer = std::make_unique<FakeOrderPlacer>();
        m_placer = std::make_unique<FakeOrderPlacer>();
        m_cfdPlacer = std::make_unique<FakeOrderPlacer>();
        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
            nullptr, m_tracker.get(), m_cfdTracker.get(),
            nullptr, nullptr, m_restMutex, nullptr);
    }

    void completeOrder(const std::string &order_id, Side side,
                       double qty, double price,
                       const std::string &client_id = "")
    {
        // Simulate the WS fill event through the tracker, which fires the
        // completion callback (same path as live fills).
        m_tracker->testSimulateWsUpdate(nlohmann::json{
            { "id", order_id },
            { "status", "closed" },
            { "filled_total", std::to_string(qty) },
            { "avg_deal_price", std::to_string(price) },
            { "fee", "0.1" },
        });
    }

    /// Simulate a CFD list-poll fill (state=2/finished=1 + the fill fields
    /// pollCfdOrderStatus synthesizes from the positions fallback) through
    /// the CFD tracker — same completion-callback path as live fills.
    void completeCfdOrder(const std::string &order_id, double qty, double price,
                          const std::string &exchange_id = "")
    {
        nlohmann::json update{
            { "order_id", order_id },
            { "state", 2 },
            { "finished", 1 },
            { "filled_volume", std::to_string(qty) },
            { "fill_price", std::to_string(price) },
            { "fee", "-0.06" },
        };
        if (!exchange_id.empty())
        {
            update["exchange_position_id"] = exchange_id;
        }
        m_cfdTracker->testSimulateCfdPoll(update);
    }

    /// Simulate a cancelled (or partially-filled-then-cancelled) order report.
    void completeCancelled(const std::string &order_id, double filled_qty = 0.0,
                           double price = 0.0)
    {
        m_tracker->testSimulateWsUpdate(nlohmann::json{
            { "id", order_id },
            { "status", "finished" },
            { "finish_as", "cancelled" },
            { "filled_total", std::to_string(filled_qty) },
            { "avg_deal_price", std::to_string(price) },
            { "fee", "0" },
        });
    }

    /// Simulate a non-terminal WS update carrying a partial fill.
    void partialFill(const std::string &order_id, double filled_qty)
    {
        m_tracker->testSimulateWsUpdate(nlohmann::json{
            { "id", order_id },
            { "status", "open" },
            { "finish_as", "open" },
            { "filled_total", std::to_string(filled_qty) },
            { "avg_deal_price", "66000" },
            { "fee", "0" },
        });
    }

    /// Seed a one-level order book snapshot for BTC_USDT.
    void applyBook(double bid, double ask)
    {
        m_book.applySnapshot("BTC_USDT", nlohmann::json{
            { "lastUpdateId", 1 },
            { "bids", nlohmann::json::array({ { bid, 5.0 } }) },
            { "asks", nlohmann::json::array({ { ask, 5.0 } }) } });
    }

    /// Rebuild the flow with the fixture's order book wired in.
    void rebuildWithBook()
    {
        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            nullptr, m_placer.get(), nullptr,
            nullptr, m_tracker.get(), nullptr,
            &m_book, &m_book, m_restMutex, nullptr);
    }

#ifdef PULSE_ENABLE_SQLITE
    /// Rebuild the flow with a trade recorder attached (netting-leg tests).
    void rebuildWithBook(trade_recorder::TradeRecorder *recorder)
    {
        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            nullptr, m_placer.get(), nullptr,
            nullptr, m_tracker.get(), nullptr,
            &m_book, &m_book, m_restMutex, recorder);
    }
#endif

    /// Push a BTC_USDT futures instance with the given order config.
    void addFuturesInstance(OrderType order_type, std::uint32_t timeout_ms = 0,
                            double order_quantity = 2.0)
    {
        StrategyInstanceConfig inst;
        inst.name = "momentum_scalper";
        inst.symbol = "BTC_USDT";
        inst.market_type = MarketType::Futures;
        inst.order_quantity = order_quantity;
        inst.leverage = 10.0;
        inst.enabled = true;
        inst.order_type = order_type;
        inst.maker_timeout_ms = timeout_ms;
        m_strategyCfg.strategies.push_back(inst);
    }

    /// Build a standard BTC_USDT futures buy signal.
    TradingSignal makeBuySignal() const
    {
        TradingSignal sig;
        sig.type = SignalType::Buy;
        sig.symbol = "BTC_USDT";
        sig.price = 65000.0;
        sig.strategy_id = "signal_aggregator";   // won't match → fallback path
        sig.market_type = MarketType::Futures;
        sig.confidence = 0.9;
        return sig;
    }

    /// Rebuild the risk stack with tight 500/300 limits (trading.toml values)
    /// so Modified (capped) orders are exercised.
    void rebuildTightStack()
    {
        m_riskCfg.maxPositionNotional = 500.0;
        m_riskCfg.maxSymbolNotional = 300.0;
        m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
        m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
        m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
        m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                                  *m_drawdownGuard, *m_rateLimiter);
        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            nullptr, m_placer.get(), nullptr,
            nullptr, m_tracker.get(), nullptr,
            nullptr, nullptr, m_restMutex, nullptr);
    }

    ExchangeConfig m_config;
    // Generous limits: openPosition() re-validates notional on fill, so a
    // 1-contract BTC order (~65k notional) must fit within the budget.
    RiskConfig m_riskCfg = []()
    {
        RiskConfig cfg;
        cfg.maxPositionNotional = 1'000'000.0;
        cfg.maxSymbolNotional = 1'000'000.0;
        cfg.maxOpenPositions = 3;
        return cfg;
    }();
    StrategyConfig m_strategyCfg;

    std::unique_ptr<GateWsClient> m_wsClient;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<OrderTracker> m_tracker;
    std::unique_ptr<OrderTracker> m_cfdTracker;
    std::unique_ptr<PositionManager> m_positionMgr;
    std::unique_ptr<DrawdownGuard> m_drawdownGuard;
    std::unique_ptr<OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<RiskManager> m_riskMgr;
    std::unique_ptr<FakeOrderPlacer> m_spotPlacer;
    std::unique_ptr<FakeOrderPlacer> m_placer;
    std::unique_ptr<FakeOrderPlacer> m_cfdPlacer;
    std::unique_ptr<OrderFlowExecutor> m_flow;
    pulse::market::OrderBookManager m_book;
    std::mutex m_restMutex;
};

} // anonymous namespace

TEST_F(OrderFlowTest, PlaceOrderApprovedAndTracked)
{
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result));
    EXPECT_EQ("fake_1", value(result).order_id);
    EXPECT_EQ(1, m_placer->place_count);
    EXPECT_EQ(1, m_tracker->activeOrders().size());
}

TEST_F(OrderFlowTest, RejectedOrderNotPlaced)
{
    // Halted trading → orders rejected before reaching the placer.
    m_drawdownGuard->manualHalt();

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.price = 65000.0;
    req.market_type = MarketType::Futures;

    auto result = m_flow->placeOrder(req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ManualHalt, error(result).code);
    EXPECT_EQ(0, m_placer->place_count);
}

TEST_F(OrderFlowTest, BudgetExhaustedOrderRejected)
{
    // A huge first order is Modified down to fit the budget (reservation
    // consumes it entirely); a second order then has no budget left.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1000.0;
    req.price = 65000.0;   // proposed 6.5e7 → Modified to fit 1e6
    req.market_type = MarketType::Futures;

    auto first = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(first)) << error(first).message;

    auto second = m_flow->placeOrder(req);
    ASSERT_FALSE(ok(second));
    EXPECT_EQ(ErrorCode::PositionLimitHit, error(second).code);
}

TEST_F(OrderFlowTest, ModifiedOrderUsesApprovedQty)
{
    // Default risk limits: maxPositionNotional=1000, maxSymbolNotional=300.
    m_riskCfg.maxPositionNotional = 500.0;
    m_riskCfg.maxSymbolNotional = 300.0;
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;   // 1 × 65000 = 65000 notional → too big
    req.price = 65000.0;
    req.market_type = MarketType::Futures;

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1, m_placer->place_count);
    // Approved quantity was reduced to fit the symbol limit.
    EXPECT_LT(m_placer->placed[0].quantity, 1.0);
    EXPECT_GT(m_placer->placed[0].quantity, 0.0);
}

TEST_F(OrderFlowTest, PlaceFailureCancelsReservation)
{
    m_placer->scripted_result = PulseError{ ErrorCode::ExchangeError, "rejected by gate" };

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_FALSE(ok(result));
    // Reservation must not leak — a subsequent order should still fit.
    OrderRequest req2 = req;
    auto result2 = m_flow->placeOrder(req2);
    ASSERT_TRUE(ok(result2)) << error(result2).message;
}

TEST_F(OrderFlowTest, NoExecutorForMarketTypeFails)
{
    // A flow constructed without placers must abort the order instead of
    // dereferencing a null placer. The spot direction must be active first —
    // otherwise the direction gate rejects the order before the placer check.
    auto no_placer_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, nullptr, nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    no_placer_flow->setActiveMarket(MarketType::Spot);

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Spot;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = no_placer_flow->placeOrder(req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InternalError, error(result).code);
}

TEST_F(OrderFlowTest, FillOpensPositionAndConsumesReservation)
{
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result));
    const auto order_id = value(result).order_id;

    // Fill via WS.
    m_tracker->testSimulateWsUpdate(nlohmann::json{
        { "id", order_id },
        { "status", "closed" },
        { "filled_total", "1" },
        { "avg_deal_price", "65000" },
        { "fee", "0.1" },
    });

    EXPECT_EQ(1, m_positionMgr->openPositionCount());
    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1, positions.size());
    EXPECT_EQ("BTC_USDT", positions[0].symbol);
    EXPECT_EQ(Side::Buy, positions[0].side);

    // Reservation consumed: another order can still be placed.
    OrderRequest req2 = req;
    auto result2 = m_flow->placeOrder(req2);
    ASSERT_TRUE(ok(result2)) << error(result2).message;
}

// ---------------------------------------------------------------------------
// Order event push — terminal-report callback (subscribe_orders → order.update)
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, OrderUpdateCallbackFiresOncePerCompletedReport)
{
    // The push channel must announce each terminal report exactly once. A
    // duplicate WS terminal update is ignored by the tracker (the order is
    // erased on completion), so it must not re-fire the sink either.
    std::vector<std::pair<MarketType, ExecutionReport>> updates;
    m_flow->setOrderUpdateCallback(
        [&updates](MarketType market_type, const ExecutionReport &report)
        {
            updates.emplace_back(market_type, report);
        });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    const std::string order_id = value(result).order_id;

    completeOrder(order_id, Side::Buy, 1.0, 65000.0);

    ASSERT_EQ(1u, updates.size());
    EXPECT_EQ(MarketType::Futures, updates[0].first);
    EXPECT_EQ(order_id, updates[0].second.order_id);
    EXPECT_DOUBLE_EQ(1.0, updates[0].second.filled_qty);
    EXPECT_DOUBLE_EQ(65000.0, updates[0].second.avg_fill_price);
    EXPECT_EQ(OrderStatus::Filled, updates[0].second.final_status);

    // Duplicate terminal event: the tracker no longer knows the order.
    completeOrder(order_id, Side::Buy, 1.0, 65000.0);
    EXPECT_EQ(1u, updates.size());
}

// ---------------------------------------------------------------------------
// Order event push — submitted callback (open_order → order.update)
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, ManualOrderAnnouncesSubmitBeforeTracking)
{
    // `submitted` must be published before the tracker starts watching the
    // order: the tracker's immediate fill poll can complete a market order
    // synchronously, and a client applying events in receive order must never
    // see `completed` for an order it has not seen `submitted` for. The
    // observable proxy for "before tracking" is that the tracker does not yet
    // know the order id inside the callback.
    std::vector<OrderRequest> announced;
    bool tracker_knew_order = false;
    m_flow->setOrderSubmitCallback(
        [this, &announced, &tracker_knew_order](const OrderRequest &req,
                                               const OrderResponse &resp)
        {
            announced.push_back(req);
            tracker_knew_order |=
                m_tracker->getStatus(resp.order_id).has_value();
        });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference
    m_flow->setActiveMarket(MarketType::Futures);

    const auto result = m_flow->placeManualOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1u, announced.size());
    EXPECT_FALSE(tracker_knew_order);
    EXPECT_EQ(value(result).order_id, "fake_1");
}

TEST_F(OrderFlowTest, ManualOrderAnnouncesThePlacedQuantity)
{
    // The event carries the request the flow actually sent, i.e. the size
    // after risk adjustment — not the caller's pre-adjustment number.
    rebuildTightStack();
    std::vector<OrderRequest> announced;
    m_flow->setOrderSubmitCallback(
        [&announced](const OrderRequest &req, const OrderResponse &)
        { announced.push_back(req); });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Limit;
    req.quantity = 1.0;
    req.price = 65000.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    m_flow->setActiveMarket(MarketType::Futures);

    const auto result = m_flow->placeManualOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1u, announced.size());
    ASSERT_EQ(1u, m_placer->placed.size());

    // Tight 300 USDT symbol budget at 65k → ~0.0046 contracts, not 1.0.
    EXPECT_LT(announced[0].quantity, 1.0);
    EXPECT_DOUBLE_EQ(m_placer->placed.back().quantity, announced[0].quantity);
}

TEST_F(OrderFlowTest, SignalPathDoesNotAnnounceSubmit)
{
    // Only the manual open_order path is part of the external push contract;
    // strategy-originated placements must stay silent on this channel.
    int submits = 0;
    m_flow->setOrderSubmitCallback(
        [&submits](const OrderRequest &, const OrderResponse &) { ++submits; });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference
    m_flow->setActiveMarket(MarketType::Futures);

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(0, submits);
}

TEST_F(OrderFlowTest, ThrowingSubmitCallbackDoesNotFailAPlacedOrder)
{
    // The order is already live on the exchange when the sink runs; a broken
    // consumer must not turn a success into an error reply.
    m_flow->setOrderSubmitCallback(
        [](const OrderRequest &, const OrderResponse &)
        { throw std::runtime_error("push sink down"); });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference
    m_flow->setActiveMarket(MarketType::Futures);

    const auto result = m_flow->placeManualOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, OrderUpdateCallbackReportsTheReportingTrackersMarket)
{
    // The market type comes from the tracker that fired, not from the symbol:
    // the CFD tracker's report must be tagged "cfd" even for a symbol that
    // could exist on another market.
    MarketType seen = MarketType::Spot;
    int calls = 0;

    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_riskCfg.maxSymbolNotional = 6000.0;
    m_riskCfg.maxOpenPositions = 5;
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    // Rebuild rewires the trackers, so the callback must be reinstalled on
    // the new executor (each tracker gets a fresh completion callback).
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);
    m_flow->setOrderUpdateCallback(
        [&seen, &calls](MarketType market_type, const ExecutionReport &)
        {
            ++calls;
            seen = market_type;
        });
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.reference_price = 4400.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    const auto cfd_order_id = value(result).order_id;
    completeCfdOrder(cfd_order_id, 0.01, 4400.0, "exchange-123");

    EXPECT_EQ(1, calls);
    EXPECT_EQ(MarketType::Cfd, seen);

    // The engine-opened CFD position remembers its opening order ticket so
    // close_position can skip the order-history lookup.
    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("exchange-123", positions[0].exchange_position_id);
    EXPECT_EQ(cfd_order_id, positions[0].opening_ticket);
}

TEST_F(OrderFlowTest, ThrowingOrderUpdateCallbackDoesNotBreakBookkeeping)
{
    // The sink runs after the reservation, position and drawdown updates are
    // committed. A throwing consumer must be swallowed: the fill still opens
    // the position and a later order still places.
    m_flow->setOrderUpdateCallback(
        [](MarketType, const ExecutionReport &)
        {
            throw std::runtime_error("push sink down");
        });

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_NO_THROW(completeOrder(value(result).order_id, Side::Buy, 1.0, 65000.0));

    EXPECT_EQ(1, m_positionMgr->openPositionCount());

    OrderRequest req2 = req;
    const auto result2 = m_flow->placeOrder(req2);
    ASSERT_TRUE(ok(result2)) << error(result2).message;
}

// ---------------------------------------------------------------------------
// Position origin — exit ownership
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, FillWithoutClientIdLabelsPositionManual)
{
    // A one-shot order with no client tag is operator-driven: PT exit logic
    // keeps managing it.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    completeOrder(value(result).order_id, Side::Buy, 1.0, 65000.0);

    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("manual", positions[0].origin);
}

TEST_F(OrderFlowTest, FillWithClientIdLabelsPositionStrategy)
{
    // The signal path mints a client order id; such a fill belongs to the
    // engine's own exit logic.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.client_order_id = "t-sig-1";
    req.reference_price = 65000.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    completeOrder(value(result).order_id, Side::Buy, 1.0, 65000.0);

    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("strategy", positions[0].origin);
    EXPECT_EQ("t-sig-1", positions[0].strategy_id);
}

TEST_F(OrderFlowTest, CallerAuthoritativeFillLabelsPositionExternal)
{
    // The GT path: caller-authoritative size plus a client order id. Size
    // authority wins over the client tag — the caller owns the exit.
    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_riskCfg.maxSymbolNotional = 6000.0;
    m_riskCfg.maxOpenPositions = 5;

    // Rebuild the stack AFTER setting caps (PositionManager copies the
    // config) with the CFD placer/tracker wired in — same shape as SetUp.
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);

    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.size_authoritative = true;
    req.client_order_id = "gt-xau-1";
    req.reference_price = 4400.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    completeCfdOrder(value(result).order_id, 0.01, 4400.0);

    const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("external", positions[0].origin);
}

TEST_F(OrderFlowTest, FillCarriesDisplayAttributionOntoThePosition)
{
    // The sim→live account mirror opens caller-authoritative CFD orders under
    // its own correlation id (`sim_mirror:<sim position id>`) and names the
    // source strategy in `attribution`. The fill must keep the correlation id
    // in strategy_id — idempotency and the mirror's reconciliation key depend
    // on it — and store the source strategy separately for display.
    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_riskCfg.maxSymbolNotional = 6000.0;
    m_riskCfg.maxOpenPositions = 5;

    // Rebuild the stack AFTER setting caps (PositionManager copies the
    // config) with the CFD placer/tracker wired in — same shape as SetUp.
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);

    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.size_authoritative = true;
    req.client_order_id = "sim_mirror:XAUUSD_Buy_1";
    req.attribution = "xau_team:xau_supertrend_1m:000002";
    req.reference_price = 4400.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    completeCfdOrder(value(result).order_id, 0.01, 4400.0);

    const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("sim_mirror:XAUUSD_Buy_1", positions[0].strategy_id);
    EXPECT_EQ("xau_team:xau_supertrend_1m:000002", positions[0].attribution);
}

TEST_F(OrderFlowTest, SellFillClosesPositionWithPnl)
{
    // Open a position directly, then close it via a sell fill.
    const auto open_result = m_positionMgr->openPosition(
        "BTC_USDT", Side::Buy, 1.0, 60000.0,
        "test_strategy", MarketType::Futures,
        10.0, MarginMode::Cross, 0.001, 0.005);
    ASSERT_TRUE(ok(open_result));

    // Build a real ExecutionReport via the tracker path: place a sell,
    // then simulate its fill.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Sell;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result));
    const auto order_id = value(result).order_id;

    m_tracker->testSimulateWsUpdate(nlohmann::json{
        { "id", order_id },
        { "status", "closed" },
        { "filled_total", "1" },
        { "avg_deal_price", "61000" },
        { "fee", "0.1" },
    });

    EXPECT_EQ(0, m_positionMgr->openPositionCount());
}

TEST_F(OrderFlowTest, OnSignalSkipsFlat)
{
    TradingSignal sig;
    sig.type = SignalType::Flat;
    m_flow->onSignal(sig);
    EXPECT_EQ(0, m_placer->place_count);
}

TEST_F(OrderFlowTest, SignalOnlyConfigGateMovedUpstream)
{
    // 2026-08-23: the global signal-only gate moved UPSTREAM into the
    // strategy→aggregator wiring (per-strategy auto_trade). onSignal is only
    // reached by signals that already passed that gate, so a signal_only
    // config no longer blocks execution here — it only seeds each strategy's
    // auto_trade default at startup (main.cpp). signalOnly() remains as an
    // observability query.
    auto signal_only_cfg = m_strategyCfg;
    signal_only_cfg.signal_only = true;
    OrderFlowExecutor flow(signal_only_cfg, *m_riskMgr, *m_positionMgr,
                           *m_drawdownGuard, m_spotPlacer.get(), m_placer.get(),
                           m_cfdPlacer.get(), nullptr, m_tracker.get(),
                           m_cfdTracker.get(), nullptr, nullptr, m_restMutex,
                           nullptr);
    EXPECT_TRUE(flow.signalOnly());

    TradingSignal sig;
    sig.type = SignalType::Buy;
    sig.symbol = "BTC_USDT";
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;
    sig.price = 60000.0;
    flow.onSignal(sig);

    // The signal executes: the executor trusts upstream per-strategy gating.
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, SignalOnlyModeManualOrdersStillWork)
{
    auto signal_only_cfg = m_strategyCfg;
    signal_only_cfg.signal_only = true;
    OrderFlowExecutor flow(signal_only_cfg, *m_riskMgr, *m_positionMgr,
                           *m_drawdownGuard, m_spotPlacer.get(), m_placer.get(),
                           m_cfdPlacer.get(), nullptr, m_tracker.get(),
                           m_cfdTracker.get(), nullptr, nullptr, m_restMutex,
                           nullptr);

    // The sub-agent's execution path: manual orders bypass the signal gate.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = flow.placeOrder(req);
    ASSERT_TRUE(ok(result));
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, OnSignalUsesStrategyConfigQuantity)
{
    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "BTC_USDT";
    inst.market_type = MarketType::Futures;
    inst.order_quantity = 2.0;
    inst.leverage = 10.0;
    inst.enabled = true;
    m_strategyCfg.strategies.push_back(inst);

    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);

    TradingSignal sig;
    sig.type = SignalType::Buy;
    sig.symbol = "BTC_USDT";
    sig.price = 65000.0;
    sig.strategy_id = "signal_aggregator"; // won't match → fallback path
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;

    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count);
    // Fallback: first enabled strategy on the symbol → qty 2.0
    EXPECT_DOUBLE_EQ(2.0, m_placer->placed[0].quantity);
}

TEST_F(OrderFlowTest, CancelOrderProbesTracker)
{
    // Tracked order can be cancelled.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result));

    EXPECT_TRUE(m_flow->cancelOrder(value(result).order_id));
    EXPECT_EQ(1, m_placer->cancel_count);

    // Untracked order id → false.
    EXPECT_FALSE(m_flow->cancelOrder("not_tracked"));
    EXPECT_EQ(1, m_placer->cancel_count);
}

TEST_F(OrderFlowTest, FuturesOrderSetsLeverageBeforePlace)
{
    // Futures orders must apply the requested leverage BEFORE placement —
    // Gate.io sets leverage at the position level, not per order, so the
    // account's current setting would silently apply otherwise.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;

    EXPECT_EQ(1, m_placer->leverage_count);
    EXPECT_EQ("BTC_USDT", m_placer->last_leverage_contract);
    EXPECT_DOUBLE_EQ(10.0, m_placer->last_leverage_value);
    EXPECT_EQ(1, m_placer->place_count); // order still placed after leverage OK
}

TEST_F(OrderFlowTest, FuturesOrderSkipsLeverageWhenUnset)
{
    // leverage == 0 (default) means "don't manage leverage" — no API call.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    // req.leverage left at default 0.0
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;

    EXPECT_EQ(0, m_placer->leverage_count);
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, SpotOrderSkipsLeverage)
{
    // Leverage is futures-only — spot orders never touch the leverage API,
    // even when a leverage value is present on the request.
    // Activate the spot direction first (default is futures).
    m_flow->setActiveMarket(MarketType::Spot);
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.001;
    req.market_type = MarketType::Spot;
    req.leverage = 10.0;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;

    EXPECT_EQ(0, m_spotPlacer->leverage_count);
    EXPECT_EQ(1, m_spotPlacer->place_count);
    EXPECT_EQ(0, m_placer->leverage_count);
}

TEST_F(OrderFlowTest, LeverageFailureAbortsOrder)
{
    // If the leverage API call fails, the order must NOT be placed — trading
    // at the account's stale leverage (e.g. 200x) would violate the strategy
    // config silently.
    m_placer->fail_leverage = true;

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.contract_size = 1;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::HttpError, error(result).code);
    EXPECT_EQ(0, m_placer->place_count); // aborted before placement
    EXPECT_TRUE(m_tracker->activeOrders().empty());
}

// ---------------------------------------------------------------------------
// Regression tests: single-evaluation flow + futures contract multipliers
// ---------------------------------------------------------------------------

// A signal whose quantity exceeds the notional budget is Modified (capped)
// by risk evaluation; the order must still be PLACED with the reduced
// quantity. Before the fix, placeOrder() re-evaluated the reduced order and
// rejected it against its own reservation — every signal ended in the 3002
// "Position notional limit reached" reject loop.
TEST_F(OrderFlowTest, OnSignalModifiedOrderIsPlaced)
{
    rebuildTightStack();

    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "BTC_USDT";
    inst.market_type = MarketType::Futures;
    inst.order_quantity = 1.0;
    inst.leverage = 10.0;
    inst.enabled = true;
    m_strategyCfg.strategies.push_back(inst);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);

    TradingSignal sig;
    sig.type = SignalType::Sell;
    sig.symbol = "BTC_USDT";
    sig.price = 65000.0;
    sig.strategy_id = "signal_aggregator";
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;

    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count) << "Modified signal order must be placed";
    // Placed with the risk-capped quantity (not the full 1.0).
    EXPECT_GT(m_placer->placed[0].quantity, 0.0);
    EXPECT_LT(m_placer->placed[0].quantity, 1.0);
}

// The aggregator keeps its public id ("signal_aggregator") but carries the
// dominant contributor in contributor_id. Sizing and attribution must follow
// that contributor; before the fix every aggregated fill matched the FIRST
// instance on the symbol, so a five-strategy simulation produced PnL under
// one strategy's name (2026-12-12).
TEST_F(OrderFlowTest, AggregatedSignalUsesContributorForSizingAndAttribution)
{
    StrategyInstanceConfig first;
    first.name = "momentum_scalper";
    first.symbol = "BTC_USDT";
    first.market_type = MarketType::Futures;
    first.order_quantity = 1.0;
    first.leverage = 10.0;
    first.enabled = true;
    m_strategyCfg.strategies.push_back(first);

    StrategyInstanceConfig second;
    second.name = "ema_resonance_scalper";
    second.symbol = "BTC_USDT";
    second.market_type = MarketType::Futures;
    second.order_quantity = 3.0;
    second.leverage = 10.0;
    second.enabled = true;
    m_strategyCfg.strategies.push_back(second);

    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);

    TradingSignal sig;
    sig.type = SignalType::Buy;
    sig.symbol = "BTC_USDT";
    sig.price = 65000.0;
    sig.strategy_id = "signal_aggregator";
    sig.contributor_id = "ema_resonance_scalper_BTC_USDT";
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;

    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count);
    // The contributor's order_quantity (3), not the first instance's (1).
    EXPECT_DOUBLE_EQ(3.0, m_placer->placed[0].quantity);

    completeOrder("fake_1", Side::Buy, 3.0, 65000.0);

    ASSERT_EQ(1, m_positionMgr->openPositionCount());
    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ("ema_resonance_scalper_BTC_USDT", positions[0].attribution);
}

// When a Modified order fails to place (exchange error), its reservation must
// be released so subsequent signals can still place. Before the fix the
// leaked reservation permanently exhausted the symbol budget, rejecting every
// later signal with 3002.
TEST_F(OrderFlowTest, OnSignalModifiedFailureReleasesReservation)
{
    rebuildTightStack();

    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "BTC_USDT";
    inst.market_type = MarketType::Futures;
    inst.order_quantity = 1.0;
    inst.leverage = 10.0;
    inst.enabled = true;
    m_strategyCfg.strategies.push_back(inst);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);

    TradingSignal sig;
    sig.type = SignalType::Buy;
    sig.symbol = "BTC_USDT";
    sig.price = 65000.0;
    sig.strategy_id = "signal_aggregator";
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;

    // First signal: exchange rejects the placement.
    m_placer->scripted_result = PulseError{ ErrorCode::ExchangeError, "gate down" };
    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count);

    // Second signal: the released budget must allow placement.
    m_flow->onSignal(sig);
    ASSERT_EQ(2, m_placer->place_count) << "reservation must be released after failure";
}

// With contract metadata injected, a 1-contract futures order is evaluated at
// its true notional (1 contract * price * 0.0001 = ~6.5 USDT for BTC_USDT)
// and placed at the FULL quantity. Before the fix, 1 contract was treated as
// 1 BTC (~65k USDT), capped to a sub-contract size, and the exchange would
// reject the invalid size.
TEST_F(OrderFlowTest, FuturesQuantoKeepsFullContractQuantity)
{
    rebuildTightStack();

    auto registry = std::make_shared<market::SymbolRegistry>(
        *m_restClient, MarketType::Futures);
    market::SymbolInfo info;
    info.symbol = "BTC_USDT";
    info.market_type = MarketType::Futures;
    info.quanto_multiplier = 0.0001;
    registry->upsert(info);
    m_flow->setSymbolRegistry(registry);

    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "BTC_USDT";
    inst.market_type = MarketType::Futures;
    inst.order_quantity = 1.0;
    inst.leverage = 10.0;
    inst.enabled = true;
    m_strategyCfg.strategies.push_back(inst);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_tracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    m_flow->setSymbolRegistry(registry);

    TradingSignal sig;
    sig.type = SignalType::Buy;
    sig.symbol = "BTC_USDT";
    sig.price = 65000.0;
    sig.strategy_id = "signal_aggregator";
    sig.market_type = MarketType::Futures;
    sig.confidence = 0.9;

    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_DOUBLE_EQ(1.0, m_placer->placed[0].quantity)
        << "1 contract fits within the budget at true notional";
}

// A control-plane close request carries OrderRequest's 1.0 multiplier default
// (EngineServices::closePosition never resolved it). The flow must normalize
// it from the registry BEFORE the risk gate: with 1.0, one ETH contract is
// read as one ETH (~1460 USDT), capped to a fraction of the 300-USDT budget,
// and the position is left half-open — exactly the 2026-12-12 ETH report.
TEST_F(OrderFlowTest, CloseOrderResolvesQuantoBeforeRisk)
{
    rebuildTightStack();

    auto registry = std::make_shared<market::SymbolRegistry>(
        *m_restClient, MarketType::Futures);
    market::SymbolInfo info;
    info.symbol = "ETH_USDT";
    info.market_type = MarketType::Futures;
    info.quanto_multiplier = 0.01;
    registry->upsert(info);
    m_flow->setSymbolRegistry(registry);

    const auto opened = m_positionMgr->openPosition(
        "ETH_USDT", Side::Buy, 1.0, 1460.0, "test_strategy",
        MarketType::Futures, 10.0, MarginMode::Cross, 0.01, 0.005);
    ASSERT_TRUE(ok(opened));
    // 1 contract at 1460 x 0.01 is 14.60 USDT — inside the 300 USDT budget.

    OrderRequest close;
    close.symbol = "ETH_USDT";
    close.side = Side::Sell;
    close.type = OrderType::Market;
    close.quantity = 1.0;
    close.market_type = MarketType::Futures;
    close.leverage = 10.0;
    close.reduce_only = true;
    close.reference_price = 1460.0;
    // Deliberately leave quanto_multiplier at OrderRequest's 1.0 default.

    const auto placed = m_flow->placeOrder(close);
    ASSERT_TRUE(ok(placed)) << error(placed).message;
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_DOUBLE_EQ(1.0, m_placer->placed[0].quantity)
        << "close must keep the full contract quantity";
}

// A SELL fill with no matching long must OPEN a short position. Before the
// fix, sells only closed longs — shorts were never recorded, leaving the risk
// gate blind to real short exposure.
TEST_F(OrderFlowTest, SellFillOpensShortWhenNoLong)
{
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Sell;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.reference_price = 65000.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1, m_placer->place_count);

    completeOrder("fake_1", Side::Sell, 1.0, 65000.0);

    const auto positions = m_positionMgr->getPositionsBySymbol("BTC_USDT");
    ASSERT_EQ(1, positions.size());
    EXPECT_EQ(Side::Sell, positions[0].side);
    EXPECT_DOUBLE_EQ(1.0, positions[0].quantity);
    EXPECT_EQ(MarketType::Futures, positions[0].market_type);
    EXPECT_DOUBLE_EQ(10.0, positions[0].leverage);
}

// ---------------------------------------------------------------------------
// Direction gate tests (M15 — single active trading direction)
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, GateRejectsInactiveMarketOrder)
{
    // Default active market is futures — a CFD order must be rejected at the
    // gate without touching the CFD placer.
    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;

    auto result = m_flow->placeOrder(req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InactiveMarket, error(result).code);
    EXPECT_EQ(0, m_cfdPlacer->place_count);
}

TEST_F(OrderFlowTest, SwitchActiveMarketAllowsCfdAndRejectsFutures)
{
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest cfd_req;
    cfd_req.symbol = "XAUUSD";
    cfd_req.side = Side::Buy;
    cfd_req.type = OrderType::Market;
    cfd_req.quantity = 0.01;
    cfd_req.market_type = MarketType::Cfd;
    cfd_req.leverage = 500.0;
    cfd_req.quanto_multiplier = 100.0;
    cfd_req.reference_price = 4400.0; // market orders need a notional reference

    auto result = m_flow->placeOrder(cfd_req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_cfdPlacer->place_count);
    EXPECT_EQ(0, m_placer->place_count);

    // Futures now inactive — rejected at the gate.
    OrderRequest futures_req;
    futures_req.symbol = "BTC_USDT";
    futures_req.side = Side::Buy;
    futures_req.type = OrderType::Market;
    futures_req.quantity = 1.0;
    futures_req.market_type = MarketType::Futures;
    futures_req.leverage = 10.0;

    result = m_flow->placeOrder(futures_req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InactiveMarket, error(result).code);
    EXPECT_EQ(0, m_placer->place_count); // futures placer never touched
}

TEST_F(OrderFlowTest, ReduceOnlyExemptFromDirectionGate)
{
    // After switching to CFD, closing an old futures position (reduce_only)
    // must still pass the gate.
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Sell;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.reduce_only = true;

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_count);
}

// ---------------------------------------------------------------------------
// M22: manual orders may execute futures/CFD in any active direction
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, ManualCfdOrderAllowedWhileFuturesActive)
{
    // Active direction is futures (fixture default) — a manual CFD order must
    // pass the gate and reach the CFD placer (M22 relaxed manual gate).
    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.reference_price = 4400.0; // market orders need a notional reference

    auto result = m_flow->placeManualOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_cfdPlacer->place_count);
    EXPECT_EQ(0, m_placer->place_count);
}

TEST_F(OrderFlowTest, ManualFuturesOrderAllowedWhileCfdActive)
{
    // The 2026-08-18 SNDK scenario: active direction is CFD, a manual futures
    // short must pass the gate and reach the futures placer.
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "SNDK_USDT";
    req.side = Side::Sell;
    req.type = OrderType::Limit;
    req.price = 2000.0;
    req.quantity = 20.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;

    auto result = m_flow->placeManualOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_count);
    EXPECT_EQ(0, m_cfdPlacer->place_count);
}

TEST_F(OrderFlowTest, ManualSpotOrderStillGatedWhenInactive)
{
    // Spot is not part of the M22 relaxation — a spot manual order while the
    // active direction is futures is still rejected at the gate.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Spot;

    auto result = m_flow->placeManualOrder(req);
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InactiveMarket, error(result).code);
    EXPECT_EQ(0, m_spotPlacer->place_count);
}

TEST_F(OrderFlowTest, SignalFromInactiveMarketIsSkipped)
{
    // A signal for the inactive direction must be dropped without consuming
    // rate-limiter tokens or reaching the placer.
    pulse::strategy::TradingSignal sig;
    sig.symbol = "XAUUSD";
    sig.market_type = MarketType::Cfd;
    sig.type = pulse::strategy::SignalType::Buy;
    sig.price = 4348.0;
    sig.confidence = 0.9;
    sig.strategy_id = "momentum_scalper";
    sig.reason = "test";

    m_flow->onSignal(sig);
    EXPECT_EQ(0, m_cfdPlacer->place_count);
    EXPECT_EQ(0, m_placer->place_count);
}

TEST_F(OrderFlowTest, CancelAllOpenOrdersSweepsMarket)
{
    // Track a futures order, then sweep — the cancel must reach the placer.
    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Limit;
    req.quantity = 1.0;
    req.price = 60000.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;

    auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1, m_placer->place_count);

    m_tracker->trackOrder("fake_1", "BTC_USDT", Side::Buy, OrderType::Limit,
                          1.0, 60000.0);

    std::lock_guard lock(m_restMutex);
    const int cancelled = m_flow->cancelAllOpenOrders(MarketType::Futures);
    EXPECT_GE(cancelled, 1);
    EXPECT_GE(m_placer->cancel_count, 1);
}

// ---------------------------------------------------------------------------
// Maker-first order flow (order_type = post_only / maker_first)
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, SignalWithDefaultMarketTypePlacesMarketOrder)
{
    // Regression guard: no order_type config → unchanged market-order behavior.
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::Market, m_placer->placed[0].type);
    EXPECT_DOUBLE_EQ(65000.0, m_placer->placed[0].price);
}

TEST_F(OrderFlowTest, SignalPostOnlyBuyUsesBestBid)
{
    addFuturesInstance(OrderType::PostOnly);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::PostOnly, m_placer->placed[0].type);
    EXPECT_DOUBLE_EQ(66000.0, m_placer->placed[0].price);
}

TEST_F(OrderFlowTest, SignalPostOnlySellUsesBestAsk)
{
    addFuturesInstance(OrderType::PostOnly);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    auto sig = makeBuySignal();
    sig.type = SignalType::Sell;   // sell signal → price at best ASK

    m_flow->onSignal(sig);
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::PostOnly, m_placer->placed[0].type);
    EXPECT_DOUBLE_EQ(66010.0, m_placer->placed[0].price);
}

TEST_F(OrderFlowTest, SignalMakerFirstWithoutBookFallsBackToMarket)
{
    addFuturesInstance(OrderType::MakerFirst, 500);
    rebuildWithBook();   // empty book — no snapshot applied

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::Market, m_placer->placed[0].type);

    // No post-only order was placed → no attempt, sweep is a no-op.
    m_flow->sweepMakerAttempts();
    EXPECT_EQ(1, m_placer->place_count);
    EXPECT_EQ(0, m_placer->cancel_count);
}

TEST_F(OrderFlowTest, SignalPostOnlyWithoutBookDropsSignal)
{
    addFuturesInstance(OrderType::PostOnly);
    rebuildWithBook();   // empty book

    m_flow->onSignal(makeBuySignal());
    EXPECT_EQ(0, m_placer->place_count);   // post_only never crosses the spread
}

TEST_F(OrderFlowTest, MakerFirstExpiredAttemptCancelsAndFallsBack)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::PostOnly, m_placer->placed[0].type);
    EXPECT_DOUBLE_EQ(66000.0, m_placer->placed[0].price);

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();

    // Maker order cancelled, market fallback placed for the full remainder.
    ASSERT_EQ(1, m_placer->cancel_count);
    ASSERT_EQ(2, m_placer->place_count);
    EXPECT_EQ(OrderType::Market, m_placer->placed[1].type);
    EXPECT_DOUBLE_EQ(2.0, m_placer->placed[1].quantity);
    EXPECT_EQ(Side::Buy, m_placer->placed[1].side);

    // Cancelled maker report (filled 0) opens nothing; fallback fill opens 1.
    completeCancelled("fake_1");
    completeOrder("fake_2", Side::Buy, 2.0, 66000.0);
    EXPECT_EQ(1, m_positionMgr->openPositionCount());
}

TEST_F(OrderFlowTest, PostOnlyExpiredAttemptCancelsWithoutFallback)
{
    // A plain post_only instance opts into the expiry through
    // maker_timeout_ms: the sweep cancels the resting maker order and never
    // takes liquidity. A stale order would otherwise hold a risk reservation
    // and block every later entry (2026-12-13 starvation).
    addFuturesInstance(OrderType::PostOnly, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);
    EXPECT_EQ(OrderType::PostOnly, m_placer->placed[0].type);
    EXPECT_DOUBLE_EQ(66000.0, m_placer->placed[0].price);

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();

    // Cancelled, and NO market fallback was placed.
    EXPECT_EQ(1, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);

    // The Cancelled report opens nothing and releases the reservation.
    completeCancelled("fake_1");
    EXPECT_EQ(0, m_positionMgr->openPositionCount());
}

#ifdef PULSE_ENABLE_SQLITE
TEST_F(OrderFlowTest, NettingFillRecordsCloseAndOpenLegs)
{
    // 2026-12-13 history readability: a fill that closes an opposite
    // position and opens a remainder must produce two trade rows — the
    // close leg carries the realised PnL and the position owner, the open
    // leg is a clean entry — and both must be grouped by the engine
    // position id.
    auto opened = trade_recorder::TradeRecorder::open(":memory:");
    ASSERT_TRUE(ok(opened)) << error(opened).message;
    auto recorder = std::move(value(opened));

    addFuturesInstance(OrderType::Market, 0, 3.0);
    rebuildWithBook(&recorder);

    auto entry_sig = makeBuySignal();
    entry_sig.contributor_id = "momentum_scalper";
    m_flow->onSignal(entry_sig);
    ASSERT_EQ(1, m_placer->place_count);
    completeOrder("fake_1", Side::Buy, 2.0, 65000.0);
    ASSERT_EQ(1, m_positionMgr->openPositionCount());
    const std::string long_id =
        m_positionMgr->getAllPositions().front().position_id;

    auto exit_sig = makeBuySignal();
    exit_sig.type = SignalType::Sell;
    exit_sig.contributor_id = "mean_reversion_scalper";
    m_flow->onSignal(exit_sig);
    ASSERT_EQ(2, m_placer->place_count);
    completeOrder("fake_2", Side::Sell, 3.0, 66000.0);

    // The long is closed and the remainder opens a short.
    ASSERT_EQ(1, m_positionMgr->openPositionCount());
    const std::string short_id =
        m_positionMgr->getAllPositions().front().position_id;
    EXPECT_NE(long_id, short_id);

    const auto rows_result = recorder.getTrades();
    ASSERT_TRUE(ok(rows_result));
    const auto &rows = value(rows_result);
    ASSERT_EQ(3u, rows.size());

    const trade_recorder::TradeRecord *entry_row = nullptr;
    const trade_recorder::TradeRecord *close_row = nullptr;
    const trade_recorder::TradeRecord *open_row = nullptr;
    for (const auto &row : rows)
    {
        if ("fake_1" == row.order_id)
        {
            entry_row = &row;
        }
        else if ("fake_2#close1" == row.order_id)
        {
            close_row = &row;
        }
        else if ("fake_2#open" == row.order_id)
        {
            open_row = &row;
        }
    }
    ASSERT_NE(nullptr, entry_row);
    ASSERT_NE(nullptr, close_row);
    ASSERT_NE(nullptr, open_row);

    // Entries and their exits share the engine position id.
    EXPECT_EQ(long_id, entry_row->position_id);
    EXPECT_EQ(long_id, close_row->position_id);
    EXPECT_EQ(short_id, open_row->position_id);

    // The close carries the realised PnL; entry/open rows are clean.
    EXPECT_DOUBLE_EQ(0.0, entry_row->pnl);
    EXPECT_DOUBLE_EQ(0.0, open_row->pnl);
    EXPECT_GT(close_row->pnl, 0.0);   // long 65000 -> 66000
    EXPECT_DOUBLE_EQ(2.0, close_row->filled_qty);
    EXPECT_DOUBLE_EQ(1.0, open_row->filled_qty);

    // Both legs of the round trip name the position owner; the new short
    // names the strategy whose order opened it.
    EXPECT_EQ("momentum_scalper", entry_row->strategy_name);
    EXPECT_EQ("momentum_scalper", close_row->strategy_name);
    EXPECT_EQ("mean_reversion_scalper", open_row->strategy_name);

    // Requirement #27: recorded provenance is stamped from the live opening
    // origin — the close inherits the position owner, the remainder the new
    // signal's strategy.
    EXPECT_EQ("strategy", entry_row->attribution_class);
    EXPECT_EQ("momentum_scalper", entry_row->attribution_key);
    EXPECT_EQ("strategy", close_row->attribution_class);
    EXPECT_EQ("momentum_scalper", close_row->attribution_key);
    EXPECT_EQ("strategy", open_row->attribution_class);
    EXPECT_EQ("mean_reversion_scalper", open_row->attribution_key);

    // Fees are split across the legs without loss.
    EXPECT_NEAR(0.1, close_row->fees + open_row->fees, 1e-9);
}

TEST_F(OrderFlowTest, RecordedAttributionForManualExternalAndNettingClose)
{
    // Requirement #27: stamping covers the manual one-shot, the external
    // account-mirror entry (source strategy in attribution), the close leg
    // that inherits the position owner, and a strategy position closed by a
    // client-id-less manual order.
    auto opened = trade_recorder::TradeRecorder::open(":memory:");
    ASSERT_TRUE(ok(opened)) << error(opened).message;
    auto recorder = std::move(value(opened));
    addFuturesInstance(OrderType::Market, 0, 1.0);
    rebuildWithBook(&recorder);

    const auto place = [this](Side side, double qty,
                              const std::string &client_id,
                              const std::string &attribution,
                              bool size_authoritative)
    {
        OrderRequest req;
        req.symbol = "BTC_USDT";
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = qty;
        req.market_type = MarketType::Futures;
        req.leverage = 10.0;
        req.reference_price = 65000.0;
        req.client_order_id = client_id;
        req.attribution = attribution;
        req.size_authoritative = size_authoritative;
        return m_flow->placeOrder(req);
    };

    // 1. Manual one-shot Buy 1: no client id, no attribution -> manual.
    auto manual = place(Side::Buy, 1.0, "", "", false);
    ASSERT_TRUE(ok(manual)) << error(manual).message;
    completeOrder(value(manual).order_id, Side::Buy, 1.0, 65000.0);

    // 2. External mirror Sell 2: closes the manual long (1) and opens a short
    //    (1). The close inherits the manual owner; the new short records the
    //    mirror's source strategy.
    auto mirror = place(Side::Sell, 2.0, "sim_mirror:pp-ext-1",
                        "xau_team:xau_supertrend_1m:000002", true);
    ASSERT_TRUE(ok(mirror)) << error(mirror).message;
    completeOrder(value(mirror).order_id, Side::Sell, 2.0, 65000.0);

    // 3. Manual one-shot Buy 1 closes the mirror short: the exit inherits the
    //    strategy owner of the position it closed.
    auto close = place(Side::Buy, 1.0, "", "", false);
    ASSERT_TRUE(ok(close)) << error(close).message;
    completeOrder(value(close).order_id, Side::Buy, 1.0, 64990.0);

    const auto rows_result = recorder.getTrades();
    ASSERT_TRUE(ok(rows_result));
    const auto &rows = value(rows_result);
    ASSERT_EQ(4u, rows.size());
    const trade_recorder::TradeRecord *manual_entry = nullptr;
    const trade_recorder::TradeRecord *manual_close = nullptr;
    const trade_recorder::TradeRecord *mirror_open = nullptr;
    const trade_recorder::TradeRecord *strategy_close = nullptr;
    for (const auto &row : rows)
    {
        if ("fake_1" == row.order_id)
        {
            manual_entry = &row;
        }
        else if ("fake_2#close1" == row.order_id)
        {
            manual_close = &row;
        }
        else if ("fake_2#open" == row.order_id)
        {
            mirror_open = &row;
        }
        else if ("fake_3" == row.order_id)
        {
            strategy_close = &row;
        }
    }
    ASSERT_NE(nullptr, manual_entry);
    ASSERT_NE(nullptr, manual_close);
    ASSERT_NE(nullptr, mirror_open);
    ASSERT_NE(nullptr, strategy_close);

    EXPECT_EQ("manual", manual_entry->attribution_class);
    EXPECT_EQ("manual", manual_entry->attribution_key);
    EXPECT_EQ("manual", manual_close->attribution_class);
    EXPECT_EQ("manual", manual_close->attribution_key);
    EXPECT_EQ("strategy", mirror_open->attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", mirror_open->attribution_key);
    EXPECT_EQ("strategy", strategy_close->attribution_class);
    EXPECT_EQ("xau_team:xau_supertrend_1m", strategy_close->attribution_key);
}

TEST_F(OrderFlowTest, PlainClientIdDoesNotOverrideResolvedStrategyName)
{
    // Requirement #27 review fix: entry attribution precedence must match the
    // read path. A plain client_order_id ("grid-42") on a symbol with a
    // configured strategy instance must not become the recorded strategy key:
    // the read path prefers the resolved strategy_name
    // ("momentum_scalper") over a plain client id.
    auto opened = trade_recorder::TradeRecorder::open(":memory:");
    ASSERT_TRUE(ok(opened)) << error(opened).message;
    auto recorder = std::move(value(opened));
    addFuturesInstance(OrderType::Market, 0, 1.0);
    rebuildWithBook(&recorder);

    OrderRequest req;
    req.symbol = "BTC_USDT";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 1.0;
    req.market_type = MarketType::Futures;
    req.leverage = 10.0;
    req.reference_price = 65000.0;
    req.client_order_id = "grid-42";
    const auto placed = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(placed)) << error(placed).message;
    completeOrder(value(placed).order_id, Side::Buy, 1.0, 65000.0);

    const auto rows_result = recorder.getTrades();
    ASSERT_TRUE(ok(rows_result));
    const auto &rows = value(rows_result);
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ("momentum_scalper", rows[0].strategy_name);
    EXPECT_EQ("strategy", rows[0].attribution_class);
    EXPECT_EQ("momentum_scalper", rows[0].attribution_key);
}

TEST_F(OrderFlowTest, UnusableOwnerExitIsUnattributedNotClosingOrderTag)
{
    // Requirement #27 review fix: when a closed strategy position has no
    // usable owner id, the exit must record strategy/unattributed instead of
    // borrowing the closing order's client_order_id (which may belong to a
    // different strategy).
    auto opened = trade_recorder::TradeRecorder::open(":memory:");
    ASSERT_TRUE(ok(opened)) << error(opened).message;
    auto recorder = std::move(value(opened));
    addFuturesInstance(OrderType::Market, 0, 1.0);
    rebuildWithBook(&recorder);

    const auto place = [this](Side side, double qty, const std::string &client_id,
                              bool size_authoritative)
    {
        OrderRequest req;
        req.symbol = "BTC_USDT";
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = qty;
        req.market_type = MarketType::Futures;
        req.leverage = 10.0;
        req.reference_price = 65000.0;
        req.client_order_id = client_id;
        req.size_authoritative = size_authoritative;
        return m_flow->placeOrder(req);
    };

    // External order whose only owner id is order-id-like (unusable) and
    // carries no display attribution.
    auto entry = place(Side::Buy, 1.0, "12345", true);
    ASSERT_TRUE(ok(entry)) << error(entry).message;
    completeOrder(value(entry).order_id, Side::Buy, 1.0, 65000.0);

    // The closing order carries another strategy's tag; it must NOT become
    // the exit attribution key.
    auto exit = place(Side::Sell, 1.0, "xau_team:other:000009", false);
    ASSERT_TRUE(ok(exit)) << error(exit).message;
    completeOrder(value(exit).order_id, Side::Sell, 1.0, 65010.0);

    const auto rows_result = recorder.getTrades();
    ASSERT_TRUE(ok(rows_result));
    const auto &rows = value(rows_result);
    ASSERT_EQ(2u, rows.size());
    const trade_recorder::TradeRecord *close_row = nullptr;
    for (const auto &row : rows)
    {
        if ("filled" == row.final_status && 0.0 != row.pnl)
        {
            close_row = &row;
        }
    }
    ASSERT_NE(nullptr, close_row);
    EXPECT_EQ("strategy", close_row->attribution_class);
    EXPECT_EQ("unattributed", close_row->attribution_key);
}
#endif

TEST_F(OrderFlowTest, MakerFirstNotExpiredNoFallback)
{
    addFuturesInstance(OrderType::MakerFirst, 60000);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);

    m_flow->sweepMakerAttempts();   // before the 60s deadline
    EXPECT_EQ(0, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, MakerFirstCancelRejectedLeavesAttempt)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);

    // Exchange refuses the cancel (order already filled / rejected) → no
    // fallback; the attempt survives for the next sweep.
    m_placer->fail_cancel = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();
    EXPECT_EQ(1, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);

    // Terminal report arrives → attempt cleaned up; next sweep is a no-op.
    m_placer->fail_cancel = false;
    completeCancelled("fake_1");
    m_flow->sweepMakerAttempts();
    EXPECT_EQ(1, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, ExchangeRejectedPostOnlyNoMarketFallback)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    // Exchange rejects the post-only outright (would have crossed).
    m_placer->scripted_result =
        PulseError{ ErrorCode::OrderRejected, "post-only would match" };

    m_flow->onSignal(makeBuySignal());
    EXPECT_EQ(1, m_placer->place_count);   // placement attempted, failed
    EXPECT_EQ(0, m_placer->cancel_count);

    // No attempt was registered (placement failed) → no chase with a taker.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();
    EXPECT_EQ(1, m_placer->place_count);
    EXPECT_EQ(0, m_placer->cancel_count);
}

TEST_F(OrderFlowTest, CancelledReportBeforeExpiryErasesAttempt)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);

    // Exchange-side cancel (rejected post-only) arrives before the deadline.
    completeCancelled("fake_1");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();

    EXPECT_EQ(0, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, PartialFillFallbackUsesRemainingQuantity)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);

    partialFill("fake_1", 0.8);   // 0.8 of 2.0 filled, order still open
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();

    ASSERT_EQ(1, m_placer->cancel_count);
    ASSERT_EQ(2, m_placer->place_count);
    EXPECT_EQ(OrderType::Market, m_placer->placed[1].type);
    EXPECT_NEAR(1.2, m_placer->placed[1].quantity, 1e-9);   // remainder only

    // Cancelled report for the partially-filled maker order: the 0.8 must
    // open with the original futures metadata (kept via reservation entry).
    completeCancelled("fake_1", 0.8, 66000.0);
    auto positions = m_positionMgr->getPositionsBySymbol("BTC_USDT");
    ASSERT_EQ(1u, positions.size());
    EXPECT_EQ(MarketType::Futures, positions[0].market_type);
    EXPECT_DOUBLE_EQ(10.0, positions[0].leverage);
    EXPECT_NEAR(0.8, positions[0].quantity, 1e-9);

    // Fallback fill completes the intended total quantity.
    completeOrder("fake_2", Side::Buy, 1.2, 66000.0);
    positions = m_positionMgr->getPositionsBySymbol("BTC_USDT");
    double total_qty = 0.0;
    for (const auto &pos : positions)
    {
        total_qty += pos.quantity;
    }
    EXPECT_NEAR(2.0, total_qty, 1e-9);
}

TEST_F(OrderFlowTest, FallbackRejectedByRateLimit)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());   // consumes 1 rate-limiter token
    ASSERT_EQ(1, m_placer->place_count);

    // Drain the token bucket so the fallback's fresh evaluation is rejected.
    while (m_rateLimiter->tryAcquire())
    {
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->sweepMakerAttempts();

    EXPECT_EQ(1, m_placer->cancel_count);
    EXPECT_EQ(1, m_placer->place_count);   // fallback rejected — no trade
    EXPECT_EQ(0, m_positionMgr->openPositionCount());
}

TEST_F(OrderFlowTest, FallbackBlockedAfterDirectionSwitch)
{
    addFuturesInstance(OrderType::MakerFirst, 1);
    applyBook(66000.0, 66010.0);
    rebuildWithBook();

    m_flow->onSignal(makeBuySignal());
    ASSERT_EQ(1, m_placer->place_count);

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    m_flow->setActiveMarket(MarketType::Spot);   // switch away mid-attempt

    m_flow->sweepMakerAttempts();
    EXPECT_EQ(1, m_placer->cancel_count);
    // Fallback rejected by the direction gate (InactiveMarket) — switch wins.
    EXPECT_EQ(1, m_placer->place_count);
}

TEST_F(OrderFlowTest, SweepToleratesNullBookAndEmptyAttempts)
{
    // Fixture has no order book and no attempts — sweep must be a safe no-op.
    m_flow->sweepMakerAttempts();
    EXPECT_EQ(0, m_placer->place_count);
    EXPECT_EQ(0, m_placer->cancel_count);
}

// ---------------------------------------------------------------------------
// M17: per-market notional budget — end-to-end through OrderFlowExecutor
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, PerMarketBudget_CfdOrderNotClampedByFuturesPosition)
{
    // Regression for the 2026-08-17 incident: with a SKHY futures position
    // occupying 5099 of the FUTURES cap, a 0.01-lot CFD order (4392 USDT
    // notional) must pass the risk gate at full quantity under the CFD cap.
    // (Old shared-budget code clamped it to ~0.003 lots → exchange reject.)
    m_riskCfg.maxPositionNotional = 1000.0;       // fallback (not used here)
    m_riskCfg.maxPositionNotionalFutures = 6000.0;
    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_riskCfg.maxSymbolNotional = 6000.0;
    m_riskCfg.maxOpenPositions = 5;

    // Rebuild the stack AFTER setting caps (PositionManager copies the config)
    // with the CFD placer/tracker wired in — same shape as SetUp.
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);

    // SKHY futures short: 3000 contracts * 169.97 * 0.01 = 5099.1 notional.
    const auto skhy = m_positionMgr->openPosition(
        "SKHY_USDT", Side::Sell, 3000.0, 169.97, "manual",
        MarketType::Futures, 25.0, MarginMode::Cross, 0.01, 0.025);
    ASSERT_TRUE(ok(skhy));

    // CFD must be the active direction for the gate to pass.
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Limit;
    req.quantity = 0.01;
    req.price = 4392.0;
    req.market_type = MarketType::Cfd;
    req.quanto_multiplier = 100.0;

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_cfdPlacer->place_count);
    ASSERT_EQ(1u, m_cfdPlacer->placed.size());
    EXPECT_DOUBLE_EQ(0.01, m_cfdPlacer->placed[0].quantity);
    // The futures placer must not see the CFD order.
    EXPECT_EQ(0, m_placer->place_count);
}

TEST_F(OrderFlowTest, CfdFillOpensPositionWithCfdMetadata)
{
    // M19: a CFD market-order fill (detected via the positions fallback in
    // pollCfdOrderStatus) must flow through the completion callback into
    // PositionManager with the CFD market metadata — the engine's CFD fills
    // were invisible before (no tracked position, no report, no recordTrade).
    m_riskCfg.maxPositionNotional = 6000.0;   // fallback cap
    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_riskCfg.maxSymbolNotional = 6000.0;
    m_riskCfg.maxOpenPositions = 5;

    // Rebuild the stack AFTER setting caps (PositionManager copies the
    // config) — same shape as SetUp.
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);

    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.reference_price = 4400.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_cfdPlacer->place_count);
    const std::string order_id = value(result).order_id;
    ASSERT_FALSE(order_id.empty());

    // The immediate poll (CFD market orders) hits the network-less client,
    // fails gracefully and leaves the order tracked — then the fill arrives
    // via the CFD tracker state machine (positions-fallback shape).
    completeCfdOrder(order_id, 0.01, 4406.68);

    // The fill must open a tracked XAUUSD long with CFD metadata.
    EXPECT_EQ(1, m_positionMgr->openPositionCount());
    const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
    ASSERT_EQ(1u, positions.size());
    const auto &pos = positions[0];
    EXPECT_EQ(Side::Buy, pos.side);
    EXPECT_DOUBLE_EQ(0.01, pos.quantity);
    EXPECT_EQ(MarketType::Cfd, pos.market_type);
    EXPECT_DOUBLE_EQ(500.0, pos.leverage);
    EXPECT_DOUBLE_EQ(4406.68, pos.entry_price);
}

TEST_F(OrderFlowTest, CfdMarketOrderTriggersImmediatePollNoCrash)
{
    // Regression guard: the immediate poll for CFD market orders runs against
    // a network-less REST client — it must fail with a WARN and leave the
    // order tracked, never crash or open a phantom position.
    m_riskCfg.maxPositionNotionalCfd = 6000.0;
    m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
    m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
    m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
    m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                              *m_drawdownGuard, *m_rateLimiter);
    m_flow = std::make_unique<OrderFlowExecutor>(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_spotPlacer.get(), m_placer.get(), m_cfdPlacer.get(),
        nullptr, m_tracker.get(), m_cfdTracker.get(),
        nullptr, nullptr, m_restMutex, nullptr);

    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 500.0;
    req.quanto_multiplier = 100.0;
    req.reference_price = 4400.0; // market orders need a notional reference

    const auto result = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_cfdPlacer->place_count);

    // No fill was simulated — no position, order still tracked (trackOrder
    // starts at Pending; the failed poll leaves it there).
    EXPECT_EQ(0, m_positionMgr->openPositionCount());
    const auto active = m_cfdTracker->activeOrders();
    ASSERT_EQ(1u, active.size());
    EXPECT_EQ(OrderStatus::Pending, active[0].status);
}

// ---------------------------------------------------------------------------
// makeClientOrderId — automatic-path idempotency key (audit B7, 2026-11-13)
// ---------------------------------------------------------------------------

TEST(ClientOrderId, SanitizesAndFitsGateLimit)
{
    const auto id = makeClientOrderId("Momentum_Scalper_v2", 7, 1794536576883LL);

    // Gate limits `text` to 26 bytes after OrderExecutor prepends "t-".
    EXPECT_LE(id.size(), 26u);

    // Only [a-z0-9-] is allowed in the key.
    for (char c : id)
    {
        const bool legal = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || ('-' == c);
        EXPECT_TRUE(legal) << "illegal char: " << c;
    }

    // Underscores are dropped; the prefix is capped at 8 chars.
    EXPECT_EQ(0u, id.rfind("momentum-", 0)) << id;
}

TEST(ClientOrderId, UniqueAcrossSequence)
{
    const auto a = makeClientOrderId("eth", 1, 1794536576883LL);
    const auto b = makeClientOrderId("eth", 2, 1794536576883LL);
    EXPECT_NE(a, b);
}

TEST(ClientOrderId, UniqueAcrossMilliseconds)
{
    const auto a = makeClientOrderId("eth", 0, 1794536576883LL);
    const auto b = makeClientOrderId("eth", 0, 1794536576884LL);
    EXPECT_NE(a, b);
}

TEST(ClientOrderId, EmptyStrategyFallsBackToAuto)
{
    const auto id = makeClientOrderId("", 0, 0);
    EXPECT_EQ(0u, id.rfind("auto-", 0)) << id;
}

// ---------------------------------------------------------------------------
// P2 of the 2026-11-27 paper-team reconciliation audit: CFD is 1:1 with venue
// positions. The venue opens a position per order and never nets, so an
// opposite-side entry must not close anyone else's position.
// ---------------------------------------------------------------------------

TEST_F(OrderFlowTest, CrossMemberOppositeCfdFillKeepsBothPositions)
{
    // Member A buys, member B sells. Before P2 the sell closed A's long and
    // credited its PnL to B's entry; the venue had opened two positions.
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest member_a;
    member_a.symbol = "XAUUSD";
    member_a.side = Side::Buy;
    member_a.type = OrderType::Market;
    member_a.quantity = 0.01;
    member_a.market_type = MarketType::Cfd;
    member_a.leverage = 500.0;
    member_a.quanto_multiplier = 100.0;
    member_a.reference_price = 4400.0; // market orders need a notional reference
    member_a.client_order_id = "xau_team:xau_a:000001";

    const auto a_placed = m_flow->placeOrder(member_a);
    ASSERT_TRUE(ok(a_placed)) << error(a_placed).message;
    completeCfdOrder(value(a_placed).order_id, 0.01, 4400.0);
    ASSERT_EQ(1, m_positionMgr->openPositionCount());

    OrderRequest member_b = member_a;
    member_b.side = Side::Sell;
    member_b.client_order_id = "xau_team:xau_b:000001";

    const auto b_placed = m_flow->placeOrder(member_b);
    ASSERT_TRUE(ok(b_placed)) << error(b_placed).message;
    completeCfdOrder(value(b_placed).order_id, 0.01, 4401.0);

    const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
    ASSERT_EQ(2u, positions.size());
    int longs = 0;
    int shorts = 0;
    for (const auto &pos : positions)
    {
        if (Side::Buy == pos.side)
        {
            ++longs;
        }
        else
        {
            ++shorts;
        }
    }
    EXPECT_EQ(1, longs);
    EXPECT_EQ(1, shorts);
}

TEST_F(OrderFlowTest, EmptyClientIdCfdOpensDoNotNet)
{
    // Manual/API opens with no client tag are still two economic opens. An
    // empty id must never be treated as "same trade".
    m_flow->setActiveMarket(MarketType::Cfd);

    OrderRequest open_long;
    open_long.symbol = "XAUUSD";
    open_long.side = Side::Buy;
    open_long.type = OrderType::Market;
    open_long.quantity = 0.01;
    open_long.market_type = MarketType::Cfd;
    open_long.leverage = 500.0;
    open_long.quanto_multiplier = 100.0;
    open_long.reference_price = 4400.0; // market orders need a notional reference

    const auto long_placed = m_flow->placeOrder(open_long);
    ASSERT_TRUE(ok(long_placed)) << error(long_placed).message;
    completeCfdOrder(value(long_placed).order_id, 0.01, 4400.0);

    OrderRequest open_short = open_long;
    open_short.side = Side::Sell;
    const auto short_placed = m_flow->placeOrder(open_short);
    ASSERT_TRUE(ok(short_placed)) << error(short_placed).message;
    completeCfdOrder(value(short_placed).order_id, 0.01, 4401.0);

    EXPECT_EQ(2u, m_positionMgr->getPositionsBySymbol("XAUUSD").size());
}
