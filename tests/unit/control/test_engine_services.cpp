// test_engine_services.cpp — Unit tests for EngineServices (empty-state)

#include "control/EngineServices.hpp"
#include "control/JsonRpcServer.hpp"
#include "control/ManualHedgeRegistry.hpp"
#include "control/OrderFlowExecutor.hpp"

#include "core/TimeUtil.hpp"
#include "strategy/signal/SignalBoard.hpp"
#include "execution/OrderTracker.hpp"
#include "execution/PaperVenue.hpp"
#include "trade_recorder/TradeRecorder.hpp"
#include "exchange/GateRestClient.hpp"
#include "exchange/GateWsClient.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/OrderRateLimiter.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"
#include "logging/Logger.hpp"

#include <gtest/gtest.h>
#include <spdlog/sinks/base_sink.h>

#ifdef PULSE_ENABLE_SQLITE
#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace pulse;
using namespace pulse::control;
using namespace pulse::exchange;
using namespace pulse::risk;
using namespace pulse::strategy;
// The placement seam moved into L8 on 2026-11-25 (execution/IOrderPlacer.hpp).
using pulse::execution::IOrderPlacer;

namespace
{

class FakePlacer : public IOrderPlacer
{
  public:
    Result<execution::OrderResponse> place(const execution::OrderRequest &req) override
    {
        last_request = req;
        ++place_calls;
        if (scripted_result.has_value())
        {
            // One-shot, like a real exchange response.
            auto result = *scripted_result;
            scripted_result.reset();
            return result;
        }
        execution::OrderResponse resp;
        resp.order_id = "fake";
        resp.status = OrderStatus::Open;
        return resp;
    }
    bool cancel(const std::string &) override { return true; }
    Result<nlohmann::json> setLeverage(const std::string &, double) override
    {
        return nlohmann::json{ { "ok", true } };
    }

    /// Number of orders that actually reached the placer. The idempotency
    /// tests assert this stays at 1 for repeated client_order_ids.
    int place_calls{ 0 };

    /// Last request that reached the placer, so tests can assert what the
    /// control-plane parse actually forwarded (e.g. display attribution).
    std::optional<execution::OrderRequest> last_request;

    /// Optional scripted outcome for the next place() call (success response
    /// or an exchange/transport PulseError).
    std::optional<Result<execution::OrderResponse>> scripted_result;
};

} // anonymous namespace

class EngineServicesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_wsClient = std::make_unique<GateWsClient>(m_config);
        m_restClient = std::make_unique<GateRestClient>(m_config);
        m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
        m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
        m_rateLimiter = std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
        m_riskMgr = std::make_unique<RiskManager>(m_riskCfg, *m_positionMgr,
                                                  *m_drawdownGuard,
                                                  *m_rateLimiter);
        m_placer = std::make_unique<FakePlacer>();
        // The same fake placer serves spot and CFD: the external protection
        // floor tests need a CFD request that passes the floor and actually
        // reaches the order flow, and futures tests build their own stack.
        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            m_placer.get(), nullptr, m_placer.get(),
            nullptr, nullptr, nullptr,
            nullptr, nullptr, m_restMutex, nullptr);
        m_board = std::make_unique<SignalBoard>(
            m_strategyCfg.signal_aggregator_threshold);

        // REST-poll-only trackers (no private WS) so the orders() merge can be
        // exercised without a socket. They stay empty unless a test tracks an
        // order, and reconcileAll() over an empty map performs no REST call.
        m_spotTracker = std::make_unique<execution::OrderTracker>(
            nullptr, *m_restClient, MarketType::Spot, false);
        m_futuresTracker = std::make_unique<execution::OrderTracker>(
            nullptr, *m_restClient, MarketType::Futures, false);
        m_cfdTracker = std::make_unique<execution::OrderTracker>(
            nullptr, *m_restClient, MarketType::Cfd, false);

        // Manual-hedge registry lives on a per-test temp file so add/remove
        // persist without touching the repository's data directory.
        m_hedgePath = std::filesystem::temp_directory_path()
            / ("engine-services-hedge-" + std::to_string(::getpid()) + ".json");
        m_hedges = std::make_unique<ManualHedgeRegistry>(m_hedgePath);
        (void)m_hedges->load();

        m_services = std::make_unique<EngineServices>(
            "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
            nullptr, nullptr, nullptr,
            m_restClient.get(), nullptr, nullptr,
            m_spotTracker.get(), m_futuresTracker.get(), m_cfdTracker.get(),
            *m_flow, *m_board, m_restMutex,
            nullptr, nullptr, nullptr, nullptr, nullptr, m_hedges.get());
    }

    void TearDown() override
    {
        // Join the lazy reconcile worker before the other members go away:
        // m_restMutex and the recorders are declared after m_services, so
        // without this reset they would be destroyed while the worker exists.
        m_services.reset();
        std::error_code ec;
        std::filesystem::remove(m_hedgePath, ec);
    }

    ExchangeConfig m_config;
    PulseConfig m_cfg;
    RiskConfig m_riskCfg;
    StrategyConfig m_strategyCfg;
    StrategyManager m_strategyMgr;
    std::chrono::steady_clock::time_point m_start =
        std::chrono::steady_clock::now();

    std::unique_ptr<GateWsClient> m_wsClient;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<PositionManager> m_positionMgr;
    std::unique_ptr<DrawdownGuard> m_drawdownGuard;
    std::unique_ptr<OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<RiskManager> m_riskMgr;
    std::unique_ptr<FakePlacer> m_placer;
    std::unique_ptr<OrderFlowExecutor> m_flow;
    std::unique_ptr<SignalBoard> m_board;
    std::unique_ptr<execution::OrderTracker> m_spotTracker;
    std::unique_ptr<execution::OrderTracker> m_futuresTracker;
    std::unique_ptr<execution::OrderTracker> m_cfdTracker;
    std::unique_ptr<EngineServices> m_services;
    std::unique_ptr<ManualHedgeRegistry> m_hedges;
    std::filesystem::path m_hedgePath;
    std::mutex m_restMutex;
};

TEST_F(EngineServicesTest, StatusReportsEngineState)
{
    const auto j = m_services->status();
    EXPECT_EQ("test", j["version"]);
    EXPECT_EQ("mainnet", j["network"]);
    EXPECT_EQ(0, j["strategies_total"].get<int>());
    EXPECT_EQ(0, j["open_positions"].get<int>());
    EXPECT_FALSE(j["trading_halted"].get<bool>());
}

TEST_F(EngineServicesTest, PositionsEmptyState)
{
    const auto j = m_services->positions();
    EXPECT_EQ(0, j["positions"].size());
    EXPECT_EQ(0, j["portfolio"]["openPositionCount"].get<int>());
}

TEST_F(EngineServicesTest, OrdersStampMarketType)
{
    // One order per tracker. The merge must preserve the market identity that
    // each tracker knows and the merged snapshot would otherwise lose — the
    // Qt client uses it to put an order on the spot / CFD / futures tab.
    m_spotTracker->trackOrder("spot-1", "BTC_USDT", Side::Buy, OrderType::Limit,
                              1.0, 100.0);
    m_futuresTracker->trackOrder("fut-1", "BTC_USDT", Side::Sell,
                                 OrderType::Limit, 2.0, 100.0);
    m_cfdTracker->trackOrder("cfd-1", "XAUUSD", Side::Buy, OrderType::Market,
                             3.0, 2000.0);

    // reconcile=false keeps the test off the network; tagging happens on the
    // merge regardless.
    const auto j = m_services->orders(false);
    const auto &active = j["activeOrders"];
    ASSERT_EQ(3, active.size());

    // Blocks are appended in spot → futures → cfd order.
    EXPECT_EQ("spot", active[0]["market_type"]);
    EXPECT_EQ("spot-1", active[0]["order_id"]);
    EXPECT_EQ("futures", active[1]["market_type"]);
    EXPECT_EQ("fut-1", active[1]["order_id"]);
    EXPECT_EQ("cfd", active[2]["market_type"]);
    EXPECT_EQ("cfd-1", active[2]["order_id"]);

    // Recent fills go through the same merge and need the same tag.
    execution::ExecutionReport fill;
    fill.order_id = "spot-fill";
    fill.symbol = "BTC_USDT";
    fill.side = Side::Buy;
    fill.type = OrderType::Market;
    fill.requested_qty = 1.0;
    fill.filled_qty = 1.0;
    fill.avg_fill_price = 100.0;
    fill.final_status = OrderStatus::Filled;
    m_spotTracker->recordCompletedReport(fill);

    const auto tagged = m_services->orders(false);
    const auto &fills = tagged["recentReports"];
    ASSERT_EQ(1, fills.size());
    EXPECT_EQ("spot", fills[0]["market_type"]);
    EXPECT_EQ("spot-fill", fills[0]["order_id"]);
}

TEST_F(EngineServicesTest, PositionsIncludeHumanReadableOpenTime)
{
    // A display timezone different from the machine local (US Eastern):
    // the *_str companion must be formatted in that timezone.
    m_cfg.control.displayTimezone = "-04:00";
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        m_restClient.get(), nullptr, nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    // Small qty keeps notional under the fixture's risk limits
    // (per-symbol 500 USDT).
    const auto opened = m_positionMgr->openPosition(
        "BTC_USDT", Side::Sell, 0.007, 63075.5, "s1");
    ASSERT_TRUE(ok(opened));

    const auto j = svc.positions();
    ASSERT_EQ(1, j["positions"].size());
    const auto &p = j["positions"][0];
    ASSERT_TRUE(p.contains("open_time_str"));
    const auto tz = parseDisplayTimezone("-04:00");
    ASSERT_TRUE(tz);
    EXPECT_EQ(p["open_time_str"].get<std::string>(),
              formatEpochMs(p["open_time"].get<std::int64_t>(), *tz));
}

TEST_F(EngineServicesTest, StrategiesEmptyState)
{
    EXPECT_TRUE(m_services->strategies().empty());
}

TEST_F(EngineServicesTest, RiskSnapshotExposesHaltState)
{
    const auto j = m_services->risk();
    EXPECT_FALSE(j["trading_halted"].get<bool>());
}

TEST_F(EngineServicesTest, GetParamsUnknownStrategyReturnsNull)
{
    EXPECT_TRUE(m_services->getStrategyParams("no_such_strategy").is_null());
}

TEST_F(EngineServicesTest, SetParamUnknownStrategyFails)
{
    EXPECT_FALSE(m_services->setStrategyParam("no_such", "min_confidence", 0.5));
}

TEST_F(EngineServicesTest, HaltResumeRoundTrip)
{
    m_services->haltTrading();
    EXPECT_TRUE(m_services->risk()["trading_halted"].get<bool>());
    m_services->resumeTrading();
    EXPECT_FALSE(m_services->risk()["trading_halted"].get<bool>());
}

TEST_F(EngineServicesTest, OpenOrderRequiresValidParams)
{
    // Missing symbol → invalid request.
    auto result = m_services->openOrder(nlohmann::json{ { "side", "buy" } });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);

    // Bad side → invalid request.
    result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "sideways" },
        { "quantity", 1.0 },
    });
    ASSERT_FALSE(ok(result));

    // Valid request → placed via fake placer. The spot direction must be
    // active (default is futures) or the direction gate rejects the order.
    m_flow->setActiveMarket(MarketType::Spot);
    result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
    });
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ("fake", value(result).order_id);
}

// ---------------------------------------------------------------------------
// open_order idempotency (client_order_id)
// ---------------------------------------------------------------------------
TEST_F(EngineServicesTest, OpenOrderCallerSizeRequiresClientOrderId)
{
    // A caller-authoritative size with no key cannot be de-duplicated: a
    // retry after a timeout would place a second order of exactly that size.
    // The external-order gate and the exchange-native protection floor sit
    // BEFORE this check, so arm the gate and use a CFD order that satisfies
    // the floor (sl_price) to keep this test focused on the idempotency
    // contract.
    m_services->setExternalOrdersEnabled(true);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4000.0 },
        { "sl_price", 3900.0 },
        { "size_authority", "caller" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_EQ("open_order: client_order_id is required when size_authority is "
              "\"caller\".",
              error(result).message);
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, FuturesReduceOnlyCallerSizeNeedsNoKey)
{
    // A futures reduce_only close is exempt from the key requirement because
    // Gate enforces the flag: the order cannot exceed the open position, so
    // it is bounded even without de-duplication. The shared fixture wires
    // only the spot placer, so build a futures-capable stack here.
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_futuresTracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, m_futuresTracker.get(), nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "sell" },
        { "quantity", 1.0 },
        { "market_type", "futures" },
        { "size_authority", "caller" },
        { "reduce_only", true },
    });

    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_calls);
}

// ---------------------------------------------------------------------------
// Independent external-order gate ([control] external_orders_enabled)
// ---------------------------------------------------------------------------
TEST_F(EngineServicesTest, CallerSizeRejectedWhileExternalOrdersDisabled)
{
    // Default OFF (fail-safe): the caller-sized path — what an external
    // runtime uses — must be refused before anything reaches the placer.
    // Assert the SPECIFIC gate error: a later stage could also fail for
    // unrelated reasons (risk halt, missing executor), which would make a
    // bare "some error" assertion pass for the wrong reason.
    m_flow->setActiveMarket(MarketType::Spot);
    ASSERT_FALSE(m_services->externalOrdersEnabled());
    EXPECT_FALSE(m_services->status()["external_orders_enabled"].get<bool>());

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "size_authority", "caller" },
        { "client_order_id", "gt-ext-off-1" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("[control] external_orders_enabled"));
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, CallerSizeAllowedWhenExternalOrdersEnabled)
{
    m_services->setExternalOrdersEnabled(true);
    EXPECT_TRUE(m_services->externalOrdersEnabled());
    EXPECT_TRUE(m_services->status()["external_orders_enabled"].get<bool>());

    // CFD with an attached stop: the floor every external open must satisfy.
    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4000.0 },
        { "sl_price", 3900.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-ext-on-1" },
    });

    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, CallerFuturesReduceOnlyBypassesExternalGate)
{
    // Disabled gate, caller authority, FUTURES reduce_only=true: a close must
    // stay possible, or flipping the flag could trap an open position. The
    // exemption is futures-only because the exchange is what enforces it.
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_futuresTracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, m_futuresTracker.get(), nullptr, flow, *m_board, m_restMutex);
    ASSERT_FALSE(svc.externalOrdersEnabled());

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "sell" },
        { "quantity", 1.0 },
        { "market_type", "futures" },
        { "size_authority", "caller" },
        { "reduce_only", true },
        { "client_order_id", "gt-ext-close-1" },
    });

    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, SpotReduceOnlyIsRejectedOutright)
{
    // The spot order body never carries reduce_only to Gate, so the flag is a
    // caller claim that cannot bound the order. Accepting it would open new
    // exposure while also exempting the order from the risk layer's drawdown
    // halt and position-count checks. It is refused before the external gate
    // and the idempotency cache are even consulted.
    m_flow->setActiveMarket(MarketType::Spot);
    ASSERT_FALSE(m_services->externalOrdersEnabled());

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "size_authority", "caller" },
        { "reduce_only", true },
        { "client_order_id", "gt-spot-close-1" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("reduce_only is futures-only"));
    EXPECT_EQ(0, m_placer->place_calls);

    // Engine-authority one-shots are refused the same way: the flag's meaning
    // does not depend on who sized the order.
    const auto engine_sized = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "sell" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "reduce_only", true },
    });
    ASSERT_FALSE(ok(engine_sized));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(engine_sized).code);
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, EngineAuthorityAllowedWhileExternalOrdersDisabled)
{
    // The manual path is engine-sized. The gate must not touch it even with
    // the external flag off — otherwise disabling the external runtime would
    // also disable the REPL / MCP / UI.
    m_flow->setActiveMarket(MarketType::Spot);
    ASSERT_FALSE(m_services->externalOrdersEnabled());

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // limit reference: the notional gate needs it
    });

    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, ExternalGateTogglesAtRuntime)
{
    // The operational point of the flag: arm the external runtime, then kill
    // it without an engine restart. Distinct client_order_ids keep idempotency
    // replay out of the assertions; the first (rejected) request proves the
    // gate does not consume the key, because the same request is placed once
    // the gate opens.
    auto params = nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4000.0 },
        { "sl_price", 3900.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-ext-toggle-1" },
    };

    const auto disabled = m_services->openOrder(params);
    ASSERT_FALSE(ok(disabled));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(disabled).code);
    EXPECT_NE(std::string::npos,
              error(disabled).message.find("[control] external_orders_enabled"));

    m_services->setExternalOrdersEnabled(true);
    const auto armed = m_services->openOrder(params);
    ASSERT_TRUE(ok(armed)) << error(armed).message;
    EXPECT_EQ(1, m_placer->place_calls);

    m_services->setExternalOrdersEnabled(false);
    params["client_order_id"] = "gt-ext-toggle-2";
    const auto killed = m_services->openOrder(params);
    ASSERT_FALSE(ok(killed));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(killed).code);
    EXPECT_NE(std::string::npos,
              error(killed).message.find("[control] external_orders_enabled"));
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderForwardsDisplayAttribution)
{
    // The sim→live account mirror re-issues a simulated strategy's position
    // under the mirror's own correlation id (`sim_mirror:<position_id>`). The
    // optional `attribution` names the source strategy and must reach the
    // placed request untouched — it becomes Position.attribution on the fill,
    // which is what the dashboard shows — while the client order id remains
    // the idempotency/reconciliation key.
    m_services->setExternalOrdersEnabled(true);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4000.0 },
        { "sl_price", 3900.0 },
        { "size_authority", "caller" },
        { "client_order_id", "sim_mirror:XAUUSD_Buy_1" },
        { "attribution", "xau_team:xau_supertrend_1m:000002" },
    });

    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_TRUE(m_placer->last_request.has_value());
    EXPECT_EQ("sim_mirror:XAUUSD_Buy_1",
              m_placer->last_request->client_order_id);
    EXPECT_EQ("xau_team:xau_supertrend_1m:000002",
              m_placer->last_request->attribution);
}

TEST_F(EngineServicesTest, OpenOrderRejectsNonStringAttribution)
{
    // `attribution` is display-only but must stay typed: a number here would
    // silently become a string downstream and poison every position label.
    m_flow->setActiveMarket(MarketType::Spot);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "attribution", 42 },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos, error(result).message.find("attribution"));
    EXPECT_EQ(0, m_placer->place_calls);
}

// ---------------------------------------------------------------------------
// Exchange-native protection floor for external opens
//
// PT software exits never manage an "external" position (ProtectiveExitManager
// and the L7 GoldTrader skip them unconditionally, in every market), so a
// caller-authoritative open must carry an exchange-native stop or it would
// have no exit custodian at all. The floor sits after the external gate and
// before the idempotency cache; the tests below pin each market's requirement.
// ---------------------------------------------------------------------------
TEST_F(EngineServicesTest, ExternalCfdWithoutSlPriceIsRejectedByProtectionFloor)
{
    m_services->setExternalOrdersEnabled(true);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-cfd-1" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("must attach sl_price"));
    EXPECT_EQ(0, m_placer->place_calls);

    // sl_price = 0 is the documented "clear the stop" value (modify_sl_tp),
    // not a level: it must not satisfy the floor either.
    const auto zero_stop = nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "sl_price", 0.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-cfd-zero" },
    };
    const auto zero_result = m_services->openOrder(zero_stop);
    ASSERT_FALSE(ok(zero_result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(zero_result).code);
    EXPECT_NE(std::string::npos,
              error(zero_result).message.find("must attach sl_price"));
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, ExternalCfdWithSlPricePassesProtectionFloor)
{
    m_services->setExternalOrdersEnabled(true);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4000.0 },
        { "sl_price", 3900.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-cfd-2" },
    });

    // The floor must accept this order. Any failure from here on belongs to an
    // unrelated stage (risk limits, placer wiring) — assert only that the
    // floor's own message is absent.
    if (ok(result))
    {
        EXPECT_EQ(1, m_placer->place_calls);
    }
    else
    {
        EXPECT_EQ(std::string::npos,
                  error(result).message.find("must attach sl_price"))
            << error(result).message;
    }
}

TEST_F(EngineServicesTest, ExternalFuturesWithoutExchangeStopIsRejectedByProtectionFloor)
{
    // ExchangeStopConfig defaults to disabled in the fixture; without it
    // ensureFuturesStops() never attaches the catastrophe trigger, so an
    // external futures position would have no floor anywhere.
    ASSERT_FALSE(m_cfg.risk.exchange_stop.enabled);
    m_services->setExternalOrdersEnabled(true);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "futures" },
        { "type", "limit" },
        { "price", 65000.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-fut-1" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("exchange_stop_enabled = true"));
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, ExternalFuturesWithExchangeStopPassesProtectionFloor)
{
    // Enable the feature before constructing the service: EngineServices
    // copies the config, so mutating m_cfg afterwards would not reach it.
    m_cfg.risk.exchange_stop.enabled = true;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        nullptr, m_placer.get(), nullptr,
        nullptr, m_futuresTracker.get(), nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, m_futuresTracker.get(), nullptr, flow, *m_board, m_restMutex);
    svc.setExternalOrdersEnabled(true);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "futures" },
        { "type", "limit" },
        { "price", 65000.0 },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-fut-2" },
    });

    // As above: only the floor's own refusal is this test's subject.
    if (ok(result))
    {
        EXPECT_EQ(1, m_placer->place_calls);
    }
    else
    {
        EXPECT_EQ(std::string::npos,
                  error(result).message.find("exchange_stop_enabled"))
            << error(result).message;
    }
}

TEST_F(EngineServicesTest, ExternalSpotIsRejectedByProtectionFloor)
{
    // Spot has no exchange-native stop path (no price_sl, and the futures
    // trigger orders do not exist there), so an external spot position could
    // never be protected. Refuse it rather than open it unmanaged.
    m_services->setExternalOrdersEnabled(true);
    m_flow->setActiveMarket(MarketType::Spot);

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "size_authority", "caller" },
        { "client_order_id", "gt-floor-spot-1" },
    });

    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("external spot orders are not supported"));
    EXPECT_EQ(0, m_placer->place_calls);
}

TEST_F(EngineServicesTest, SetExternalOrdersRegisteredInMethodRegistry)
{
    // Method names on the control socket ARE the MCP tool names, so the
    // registry entry must exist and be a thin boolean setter.
    const auto reg = makeMethodRegistry(*m_services);
    const auto it = reg.find("set_external_orders");
    ASSERT_NE(reg.end(), it);

    const auto enabled = it->second(nlohmann::json{ { "enabled", true } });
    ASSERT_TRUE(std::holds_alternative<nlohmann::json>(enabled));
    EXPECT_TRUE(
        std::get<nlohmann::json>(enabled)["external_orders_enabled"].get<bool>());
    EXPECT_TRUE(m_services->externalOrdersEnabled());

    const auto disabled = it->second(nlohmann::json{ { "enabled", false } });
    ASSERT_TRUE(std::holds_alternative<nlohmann::json>(disabled));
    EXPECT_FALSE(
        std::get<nlohmann::json>(disabled)["external_orders_enabled"].get<bool>());
    EXPECT_FALSE(m_services->externalOrdersEnabled());

    // Non-boolean / missing enabled → invalid request, state untouched.
    const auto wrong_type = it->second(nlohmann::json{ { "enabled", "yes" } });
    EXPECT_TRUE(std::holds_alternative<PulseError>(wrong_type));
    const auto missing = it->second(nlohmann::json::object());
    EXPECT_TRUE(std::holds_alternative<PulseError>(missing));
    EXPECT_FALSE(m_services->externalOrdersEnabled());
}

TEST_F(EngineServicesTest, AddHedgeOrderAcceptsEngineLocalPositionId)
{
    // The client's "Position id" (and scripts/hedge_at_session_close.py) is
    // the engine-local id, not the venue record id. It must resolve to the
    // book entry and record both identities.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.02, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp{}, 0.0, 0.0,
        "987654322");
    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1, positions.size());
    const std::string engine_id = positions[0].position_id;

    auto added = m_services->addHedgeOrder({ { "id", engine_id } });
    ASSERT_TRUE(ok(added)) << (ok(added) ? "" : error(added).message);
    const auto pos = m_positionMgr->getPosition(engine_id);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ("hedge", pos->origin);

    const auto listed = m_services->listHedgeOrders();
    ASSERT_EQ(1, listed["hedges"].size());
    EXPECT_EQ(engine_id,
              listed["hedges"][0]["engine_position_id"].get<std::string>());
    EXPECT_EQ("987654322",
              listed["hedges"][0]["exchange_position_id"].get<std::string>());

    // An engine-id-looking value that matches no position is refused rather
    // than stored as a permanently pending order ticket.
    auto missing = m_services->addHedgeOrder({ { "id", "XAUUSD_Buy_99" } });
    EXPECT_FALSE(ok(missing));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(missing).code);
}

TEST_F(EngineServicesTest, OrphanedHedgeSyncIdDoesNotRetagRestoredPosition)
{
    // Regression for the live registry state on 2026-12-16: two orphaned
    // entries carried engine_position_id = XAUUSD_Sell_sync / XAUUSD_Buy_sync.
    // A restart imports any open XAUUSD CFD position under exactly that
    // engine-local id; it must stay a normal position, and the orphan entry
    // must keep its own venue id instead of being retargeted onto it.
    {
        std::ofstream output(m_hedgePath);
        output << R"json({"schema":1,"hedges":[{"id":"72057594057602214","kind":"position","symbol":"XAUUSD","volume":0.03,"order_id":"","exchange_position_id":"72057594057602214","engine_position_id":"XAUUSD_Sell_sync","status":"orphaned","note":"operator manual hedge pair (sell leg)","created_at_ms":1797212144144}]})json";
    }
    ASSERT_TRUE(m_hedges->load());

    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        "72057594058746296");
    const auto imported = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(imported.has_value());

    // Re-adding the already-recorded id is idempotent and triggers
    // relabelHedgePositions(), the same code path the periodic sync runs.
    ASSERT_TRUE(ok(m_services->addHedgeOrder(
        { { "id", "72057594057602214" } })));

    const auto after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_NE("hedge", after->origin);
    const auto snapshot = m_services->positions(false);
    ASSERT_EQ(1, snapshot["positions"].size());
    EXPECT_FALSE(snapshot["positions"][0]["manual_hedge"].get<bool>());

    const auto entry = m_hedges->find("72057594057602214");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("orphaned", entry->status);
    EXPECT_EQ("72057594057602214", entry->exchange_position_id);
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(EngineServicesTest, StaleBoundEngineIdDoesNotTagRecycledSyncPosition)
{
    // A bound registration still names a recycled `_sync` engine id, but its
    // durable venue id is a different position. A new venue position imported
    // under that same engine id must not inherit the hedge tag, and the
    // registry entry must not be retargeted onto it.
    const std::string hedge_venue = "72057594057602214";
    const std::string other_venue = "72057594058746296";
    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", hedge_venue },
                                   { "symbol", "XAUUSD" },
                                   { "volume", 0.03 } })));
    ASSERT_TRUE(m_hedges->bindEnginePosition(hedge_venue,
                                             "XAUUSD_Sell_sync"));

    // Phase 1: only the unrelated sell position exists and it takes the
    // generic `_sync` id. Relabel must leave it ordinary and must not
    // retarget the registration (checked before the real hedge appears so
    // the result cannot depend on unordered_map iteration order).
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        other_venue);
    const auto other = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(other.has_value());

    // Idempotent re-add triggers relabelHedgePositions() on the public path.
    ASSERT_TRUE(ok(m_services->addHedgeOrder({ { "id", hedge_venue } })));

    const auto other_after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(other_after.has_value());
    EXPECT_NE("hedge", other_after->origin);
    auto entry = m_hedges->find(hedge_venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(hedge_venue, entry->exchange_position_id);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);

    // Phase 2: the actual hedge venue position appears and gets a suffixed
    // engine id. It must still be tagged and re-bound to that id.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        hedge_venue);
    const auto hedge_id = "XAUUSD_Sell_sync_" + hedge_venue;
    const auto hedge_pos = m_positionMgr->getPosition(hedge_id);
    ASSERT_TRUE(hedge_pos.has_value());

    ASSERT_TRUE(ok(m_services->addHedgeOrder({ { "id", hedge_venue } })));

    const auto other_final = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(other_final.has_value());
    EXPECT_NE("hedge", other_final->origin);
    const auto hedge_after = m_positionMgr->getPosition(hedge_id);
    ASSERT_TRUE(hedge_after.has_value());
    EXPECT_EQ("hedge", hedge_after->origin);

    entry = m_hedges->find(hedge_venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(hedge_venue, entry->exchange_position_id);
    EXPECT_EQ(hedge_id, entry->engine_position_id);
}

TEST_F(EngineServicesTest, BoundHedgeSurvivesLoadAndIsReboundByVenueId)
{
    // Registry file: a bound entry known by its venue id only. The persisted
    // engine id belonged to the previous process and is cleared at load.
    // Restart imports the venue position under the generic `_sync` id; it
    // must still be tagged hedge and the engine id re-bound.
    {
        std::ofstream output(m_hedgePath);
        output << R"json({"schema":1,"hedges":[{"id":"72057594057602214","kind":"position","symbol":"XAUUSD","volume":0.03,"order_id":"","exchange_position_id":"72057594057602214","engine_position_id":"XAUUSD_Sell_1","status":"bound","note":"","created_at_ms":1}]})json";
    }
    ASSERT_TRUE(m_hedges->load());
    ASSERT_TRUE(m_hedges->find("72057594057602214").has_value());
    EXPECT_TRUE(
        m_hedges->find("72057594057602214")->engine_position_id.empty());

    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        "72057594057602214");
    const auto pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());

    ASSERT_TRUE(ok(m_services->addHedgeOrder(
        { { "id", "72057594057602214" } })));

    const auto after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ("hedge", after->origin);
    const auto entry = m_hedges->find("72057594057602214");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("bound", entry->status);
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
}

TEST_F(EngineServicesTest, AddHedgeOrderIgnoresCallerEnginePositionId)
{
    const std::string venue = "72057594058746296";
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        venue);
    ASSERT_TRUE(m_positionMgr->getPosition("XAUUSD_Sell_sync").has_value());

    // A caller-forged engine id must never be stored: the engine binds the
    // live position's real engine id itself.
    ASSERT_TRUE(ok(m_services->addHedgeOrder(
        { { "position_id", venue },
          { "engine_position_id", "XAUUSD_Sell_1" },
          { "volume", 0.03 } })));

    const auto entry = m_hedges->find(venue);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ("XAUUSD_Sell_sync", entry->engine_position_id);
    EXPECT_NE("XAUUSD_Sell_1", entry->engine_position_id);
}

TEST_F(EngineServicesTest, AddHedgeOrderRejectsForgedEngineIdOnOrderTicket)
{
    // An order-ticket registration with a forged engine id naming an unrelated
    // live position must neither tag that position nor store the forged id.
    const auto opened = m_positionMgr->openPosition(
        "XAUUSD", Side::Sell, 0.001, 3800.0, "unrelated", MarketType::Cfd,
        500.0, MarginMode::Cross, 100.0, 0.0);
    ASSERT_TRUE(ok(opened)) << (ok(opened) ? "" : error(opened).message);
    const std::string engine_id = value(opened);
    ASSERT_EQ("XAUUSD_Sell_1", engine_id);

    const std::string ticket = "72000000000000999";
    ASSERT_TRUE(ok(m_services->addHedgeOrder(
        { { "order_id", ticket },
          { "engine_position_id", engine_id } })));

    const auto pos = m_positionMgr->getPosition(engine_id);
    ASSERT_TRUE(pos.has_value());
    EXPECT_NE("hedge", pos->origin);
    const auto entry = m_hedges->find(ticket);
    ASSERT_TRUE(entry.has_value());
    EXPECT_TRUE(entry->engine_position_id.empty());
}

TEST_F(EngineServicesTest, AddHedgeOrderRejectsUnknownEngineLocalPositionId)
{
    auto rejected =
        m_services->addHedgeOrder({ { "position_id", "XAUUSD_Buy_99" } });
    ASSERT_FALSE(ok(rejected));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(rejected).code);
    EXPECT_TRUE(m_services->listHedgeOrders()["hedges"].empty());
}

TEST_F(EngineServicesTest, RemoveHedgeOrderByOpeningTicketRestoresCustody)
{
    const std::string ticket = "72000000000000101";
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Buy, 0.02, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        ticket);
    ASSERT_TRUE(m_positionMgr->getPosition("XAUUSD_Buy_sync").has_value());

    auto added = m_services->addHedgeOrder({ { "order_id", ticket } });
    ASSERT_TRUE(ok(added)) << (ok(added) ? "" : error(added).message);
    ASSERT_TRUE(m_positionMgr->getPosition("XAUUSD_Buy_sync").has_value());
    EXPECT_EQ("hedge",
              m_positionMgr->getPosition("XAUUSD_Buy_sync")->origin);

    auto removed = m_services->removeHedgeOrder({ { "id", ticket } });
    ASSERT_TRUE(ok(removed));
    const auto after = m_positionMgr->getPosition("XAUUSD_Buy_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_NE("hedge", after->origin);
    EXPECT_TRUE(m_services->listHedgeOrders()["hedges"].empty());
}

TEST_F(EngineServicesTest, RemoveHedgeOrderByEngineIdRestoresCustody)
{
    const std::string venue = "72057594058746296";
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        venue);
    const auto pos = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(pos.has_value());

    auto added = m_services->addHedgeOrder({ { "id", pos->position_id } });
    ASSERT_TRUE(ok(added)) << (ok(added) ? "" : error(added).message);
    EXPECT_EQ("hedge",
              m_positionMgr->getPosition("XAUUSD_Sell_sync")->origin);

    auto removed =
        m_services->removeHedgeOrder({ { "id", pos->position_id } });
    ASSERT_TRUE(ok(removed));
    const auto after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_NE("hedge", after->origin);
    EXPECT_TRUE(m_services->listHedgeOrders()["hedges"].empty());
}

TEST_F(EngineServicesTest, RemoveHedgeOrderDoesNotUntagProtectedSiblingOnStaleEngineId)
{
    const std::string stale_venue = "72057594057602214";
    const std::string live_venue = "72057594058746296";
    // Stale entry A: bound to a venue that is no longer in the book, still
    // naming the generic `_sync` engine id from an earlier binding.
    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", stale_venue },
                                   { "symbol", "XAUUSD" },
                                   { "volume", 0.03 } })));
    ASSERT_TRUE(m_hedges->bindEnginePosition(stale_venue,
                                             "XAUUSD_Sell_sync"));

    // Live position takes the `_sync` id and is protected by a second entry B.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        live_venue);
    ASSERT_TRUE(ok(m_services->addHedgeOrder({ { "id", live_venue } })));
    ASSERT_EQ(2u, m_services->listHedgeOrders()["hedges"].size());
    ASSERT_EQ("hedge",
              m_positionMgr->getPosition("XAUUSD_Sell_sync")->origin);

    // Removing A must not strip B's protection through the colliding engine
    // id: B still registers the position's current venue id.
    ASSERT_TRUE(ok(m_services->removeHedgeOrder({ { "id", stale_venue } })));
    const auto after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ("hedge", after->origin);
    EXPECT_EQ(1u, m_services->listHedgeOrders()["hedges"].size());
}

TEST_F(EngineServicesTest, RemoveHedgeOrderByEngineIdPrefersLiveVenueOverStaleEntry)
{
    const std::string stale_venue = "72057594057602214";
    const std::string live_venue = "72057594058746296";
    ASSERT_TRUE(ok(m_hedges->add({ { "position_id", stale_venue },
                                   { "symbol", "XAUUSD" },
                                   { "volume", 0.03 } })));
    ASSERT_TRUE(m_hedges->bindEnginePosition(stale_venue,
                                             "XAUUSD_Sell_sync"));

    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Sell, 0.03, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        live_venue);
    ASSERT_TRUE(ok(m_services->addHedgeOrder({ { "id", live_venue } })));
    ASSERT_EQ(2u, m_services->listHedgeOrders()["hedges"].size());
    ASSERT_EQ("hedge",
              m_positionMgr->getPosition("XAUUSD_Sell_sync")->origin);

    // The recycled engine id belongs to both entries; removal must pick the
    // entry bound to the live position, erase it, and release that position.
    ASSERT_TRUE(ok(m_services->removeHedgeOrder(
        { { "id", "XAUUSD_Sell_sync" } })));
    const auto after = m_positionMgr->getPosition("XAUUSD_Sell_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_NE("hedge", after->origin);
    const auto remaining = m_services->listHedgeOrders()["hedges"];
    ASSERT_EQ(1u, remaining.size());
    EXPECT_EQ(stale_venue,
              remaining[0]["exchange_position_id"].get<std::string>());
}

TEST_F(EngineServicesTest, RemoveHedgeOrderMatchesNumericallyEquivalentVenueId)
{
    const std::string venue = "17653462";
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Buy, 0.02, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp::clock::now(), 0.0, 0.0,
        venue);
    ASSERT_TRUE(m_positionMgr->getPosition("XAUUSD_Buy_sync").has_value());

    // Leading-zero spelling binds via the registry's numeric-aware matcher.
    auto added = m_services->addHedgeOrder(
        { { "position_id", "017653462" }, { "volume", 0.02 } });
    ASSERT_TRUE(ok(added)) << (ok(added) ? "" : error(added).message);
    EXPECT_EQ("hedge",
              m_positionMgr->getPosition("XAUUSD_Buy_sync")->origin);

    auto removed =
        m_services->removeHedgeOrder({ { "id", "017653462" } });
    ASSERT_TRUE(ok(removed));
    const auto after = m_positionMgr->getPosition("XAUUSD_Buy_sync");
    ASSERT_TRUE(after.has_value());
    EXPECT_NE("hedge", after->origin);
}

TEST_F(EngineServicesTest, HedgeMethodsRegisteredInMethodRegistry)
{
    // Socket method names ARE the MCP tool names; all three must exist on
    // the one shared registry.
    const auto reg = makeMethodRegistry(*m_services);
    EXPECT_NE(reg.end(), reg.find("add_hedge_order"));
    EXPECT_NE(reg.end(), reg.find("remove_hedge_order"));
    ASSERT_NE(reg.end(), reg.find("list_hedge_orders"));

    const auto listed =
        reg.find("list_hedge_orders")->second(nlohmann::json::object());
    ASSERT_TRUE(std::holds_alternative<nlohmann::json>(listed));
    EXPECT_TRUE(std::get<nlohmann::json>(listed).contains("hedges"));
}

TEST_F(EngineServicesTest, OpenOrderReplaysSameClientOrderId)
{
    // The core guarantee: the retry returns the first attempt's OrderResponse
    // and never reaches the order flow a second time.
    m_flow->setActiveMarket(MarketType::Spot);

    const auto params = nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "gt-retry-1" },
    };

    const auto first = m_services->openOrder(params);
    ASSERT_TRUE(ok(first)) << error(first).message;

    const auto second = m_services->openOrder(params);
    ASSERT_TRUE(ok(second)) << error(second).message;

    EXPECT_EQ(value(first).order_id, value(second).order_id);
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderRejectsClientOrderIdReuseWithDifferentParams)
{
    // Same key, different quantity — the caller is describing a different
    // order, so it must be refused rather than replayed.
    m_flow->setActiveMarket(MarketType::Spot);

    nlohmann::json params{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "gt-reuse-1" },
    };
    const auto first = m_services->openOrder(params);
    ASSERT_TRUE(ok(first)) << error(first).message;

    params["quantity"] = 0.002;
    const auto second = m_services->openOrder(params);
    ASSERT_FALSE(ok(second));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(second).code);
    EXPECT_EQ("open_order: client_order_id reused with different order "
              "parameters.",
              error(second).message);
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderEmitsSubmittedEventOncePerPlacedOrder)
{
    // The push channel announces a placed order exactly once. A replayed
    // idempotent retry placed nothing new, so it must not announce a second
    // order; a rejected request never reached the exchange, so it stays
    // silent as well.
    std::vector<nlohmann::json> events;
    m_services->setOrderEventSink(
        [&events](const nlohmann::json &event) { events.push_back(event); });
    m_flow->setActiveMarket(MarketType::Spot);

    const auto params = nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "price", 65000.0 },
        { "type", "limit" },
        { "market_type", "spot" },
        { "client_order_id", "evt-submit-1" },
    };

    const auto placed = m_services->openOrder(params);
    ASSERT_TRUE(ok(placed)) << error(placed).message;

    ASSERT_EQ(1u, events.size());
    const auto &event = events[0];
    EXPECT_EQ("submitted", event["event"].get<std::string>());
    EXPECT_EQ(value(placed).order_id, event["order_id"].get<std::string>());
    EXPECT_EQ("evt-submit-1", event["client_order_id"].get<std::string>());
    EXPECT_EQ("BTC_USDT", event["symbol"].get<std::string>());
    EXPECT_EQ("spot", event["market_type"].get<std::string>());
    EXPECT_EQ("buy", event["side"].get<std::string>());
    EXPECT_EQ("limit", event["type"].get<std::string>());
    EXPECT_DOUBLE_EQ(65000.0, event["price"].get<double>());
    EXPECT_DOUBLE_EQ(0.001, event["quantity"].get<double>());
    EXPECT_DOUBLE_EQ(0.0, event["filled_quantity"].get<double>());
    EXPECT_EQ("open", event["status"].get<std::string>());
    EXPECT_GT(event["ts"].get<std::int64_t>(), 0);

    // Replay of the same key: same order, no new event.
    const auto replayed = m_services->openOrder(params);
    ASSERT_TRUE(ok(replayed)) << error(replayed).message;
    EXPECT_EQ(1u, events.size());

    // Rejected request: nothing was placed, nothing is announced.
    const auto rejected = m_services->openOrder(nlohmann::json{
        { "symbol", "" },
        { "side", "buy" },
        { "quantity", 0.001 },
    });
    EXPECT_FALSE(ok(rejected));
    EXPECT_EQ(1u, events.size());
}

TEST_F(EngineServicesTest, SubmittedEventNeverReportsATerminalStatus)
{
    // A market order's POST reply can already be Filled. The submit event
    // must still describe a non-terminal state with no fill, or a client that
    // treats `filled` as terminal records a zero-size fill and re-arms the
    // entry before the `completed` report arrives.
    std::vector<nlohmann::json> events;
    m_services->setOrderEventSink(
        [&events](const nlohmann::json &event) { events.push_back(event); });
    m_flow->setActiveMarket(MarketType::Spot);

    execution::OrderResponse filled;
    filled.order_id = "fake-filled";
    filled.status = OrderStatus::Filled;
    m_placer->scripted_result = filled;

    const auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "evt-filled-1" },
    });
    ASSERT_TRUE(ok(result)) << error(result).message;
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ("submitted", events[0]["event"].get<std::string>());
    EXPECT_EQ("open", events[0]["status"].get<std::string>());
    EXPECT_DOUBLE_EQ(0.0, events[0]["filled_quantity"].get<double>());
}

TEST_F(EngineServicesTest, OpenOrderPreFlightRiskRejectionKeepsKeyRetryable)
{
    // A halt is a pre-flight veto: nothing reached the exchange and the
    // condition is transient. Caching it would pin the key to a rejection that
    // is no longer true; instead the SAME client_order_id must place the order
    // once trading resumes.
    m_flow->setActiveMarket(MarketType::Spot);

    const auto params = nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "gt-halt-1" },
    };

    m_services->haltTrading();
    const auto rejected = m_services->openOrder(params);
    ASSERT_FALSE(ok(rejected)) << "a halted engine must reject the order";
    EXPECT_EQ(0, m_placer->place_calls);

    m_services->resumeTrading();
    const auto retried = m_services->openOrder(params);
    ASSERT_TRUE(ok(retried)) << "the key must stay retryable: "
                             << error(retried).message;
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderTransportFailureReplaysAsOutcomeUnknown)
{
    // A POST that timed out may already be live at the exchange. Replaying
    // the raw timeout would tell the caller "not placed" and invite a second
    // order; the replay must instead mark the outcome unknown and ask for a
    // reconcile. The original call still reports the real failure.
    m_flow->setActiveMarket(MarketType::Spot);
    m_placer->scripted_result =
        PulseError{ ErrorCode::NetworkTimeout, "curl timeout" };

    const auto params = nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "gt-unknown-1" },
    };

    const auto first = m_services->openOrder(params);
    ASSERT_FALSE(ok(first));
    EXPECT_EQ(ErrorCode::NetworkTimeout, error(first).code);
    EXPECT_EQ(1, m_placer->place_calls);

    const auto replay = m_services->openOrder(params);
    ASSERT_FALSE(ok(replay));
    EXPECT_EQ(ErrorCode::ControlOrderOutcomeUnknown, error(replay).code);
    EXPECT_NE(std::string::npos,
              error(replay).message.find("reconcile"));
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderDefinitiveRejectionIsReplayedVerbatim)
{
    // An exchange rejection is terminal: nothing was created, so replaying it
    // is correct and the order must not be sent again.
    m_flow->setActiveMarket(MarketType::Spot);
    m_placer->scripted_result =
        PulseError{ ErrorCode::InvalidOrder, "order size below minimum" };

    const auto params = nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 0.001 },
        { "market_type", "spot" },
        { "price", 65000.0 }, // the notional gate needs a reference
        { "client_order_id", "gt-reject-1" },
    };

    const auto first = m_services->openOrder(params);
    ASSERT_FALSE(ok(first));
    const auto replay = m_services->openOrder(params);
    ASSERT_FALSE(ok(replay));
    EXPECT_EQ(error(first).code, error(replay).code);
    EXPECT_EQ(error(first).message, error(replay).message);
    EXPECT_EQ(1, m_placer->place_calls);
}

TEST_F(EngineServicesTest, OpenOrderPreFlightFailureKeepsKeyRetryable)
{
    // A request that fails BEFORE the order flow (the CFD free-margin gate)
    // must not poison the key: the guard aborts it, so the same
    // client_order_id can be evaluated again on a later retry. A leaked
    // in-flight entry would surface as the duplicate-in-flight rejection.
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto params = nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4395.0 },
        { "sl_price", 4390.0 },
        { "client_order_id", "gt-gate-1" },
    };

    const auto gated = svc.openOrder(params);
    ASSERT_FALSE(ok(gated));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(gated).code);

    const auto retried = svc.openOrder(params);
    ASSERT_FALSE(ok(retried));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(retried).code);
    EXPECT_EQ(0, m_placer->place_calls);
}

// ---------------------------------------------------------------------------
// M23: futures trigger orders (price_orders)
// ---------------------------------------------------------------------------
TEST_F(EngineServicesTest, PlaceTriggerOrderRequiresContract)
{
    auto result = m_services->placeTriggerOrder(nlohmann::json::object());
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
}

TEST_F(EngineServicesTest, PlaceTriggerOrderRequiresPositivePrice)
{
    auto result = m_services->placeTriggerOrder(
        nlohmann::json{ { "contract", "SNDK_USDT" },
                        { "trigger_price", 0.0 } });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
}

TEST_F(EngineServicesTest, PlaceTriggerOrderRejectsNonZeroSize)
{
    // Gate price_orders supports whole-position closes only (2026-08-18
    // live probes: 1017/1014/1021). Partial closes go through open_order
    // with reduce_only — reject non-zero size with clear guidance. Wire the
    // REST client onto the futures slot so the size check (which sits after
    // the wiring check) is reached.
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, m_restClient.get(), nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    auto result = svc.placeTriggerOrder(
        nlohmann::json{ { "contract", "SNDK_USDT" },
                        { "trigger_price", 1720.0 },
                        { "rule", 2 },
                        { "size", 2 },
                        { "order_type", "close-short-position" } });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("whole-position closes only"));
}

TEST_F(EngineServicesTest, PlaceTriggerOrderReachesRestLayer)
{
    // The fixture wires its REST client to the spot slot; build a services
    // instance with it on the FUTURES slot. The fixture has no API
    // credentials, so the request must fail deterministically at the REST
    // layer ("Missing API key") — proving the body made it past validation
    // and serialization, not with a validation error.
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, m_restClient.get(), nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    auto result = svc.placeTriggerOrder(
        nlohmann::json{ { "contract", "SNDK_USDT" },
                        { "trigger_price", 1720.0 },
                        { "rule", 2 },
                        { "size", 0 },
                        { "order_type", "close-short-position" } });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::HttpError, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("Missing API key"));
}

TEST_F(EngineServicesTest, ListTriggerOrdersRequiresContract)
{
    auto result = m_services->listTriggerOrders(nlohmann::json::object());
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
}

TEST_F(EngineServicesTest, CancelTriggerOrderRequiresId)
{
    auto result = m_services->cancelTriggerOrder(nlohmann::json::object());
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
}

TEST_F(EngineServicesTest, ClosePositionUnknownFails)
{
    auto result = m_services->closePosition(
        nlohmann::json{ { "position_id", "nope" } });
    ASSERT_FALSE(ok(result));
}

TEST_F(EngineServicesTest, ManualHedgeIsTaggedAndProtected)
{
    // Import a CFD position the way the venue sync does.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Buy, 0.02, 3800.0, 3800.0, MarketType::Cfd, 500.0,
        MarginMode::Cross, 100.0, 0.0, 0.0, Timestamp{}, 0.0, 0.0,
        "987654321");
    const auto positions = m_positionMgr->getAllPositions();
    ASSERT_EQ(1, positions.size());
    const std::string engine_id = positions[0].position_id;

    // Recording the venue position id must bind and tag it immediately.
    auto added = m_services->addHedgeOrder(
        { { "id", "987654321" }, { "volume", 0.02 } });
    ASSERT_TRUE(ok(added));
    const auto pos = m_positionMgr->getPosition(engine_id);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ("hedge", pos->origin);

    // get_positions carries both the origin and the explicit boolean.
    const auto snapshot = m_services->positions(false);
    ASSERT_EQ(1, snapshot["positions"].size());
    EXPECT_TRUE(snapshot["positions"][0]["manual_hedge"].get<bool>());

    // Every engine exit path is refused without the explicit override.
    auto close = m_services->closePosition(
        { { "position_id", engine_id } });
    ASSERT_FALSE(ok(close));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(close).code);
    auto modify = m_services->modifySlTp(
        { { "position_id", engine_id }, { "sl_price", 3790.0 } });
    ASSERT_FALSE(ok(modify));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(modify).code);

    // Listing and removing round-trip; removal returns PT custody.
    EXPECT_EQ(1, m_services->listHedgeOrders()["hedges"].size());
    auto removed = m_services->removeHedgeOrder(
        { { "id", "987654321" } });
    ASSERT_TRUE(ok(removed));
    const auto after = m_positionMgr->getPosition(engine_id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ("manual", after->origin);
    EXPECT_EQ(0, m_services->listHedgeOrders()["hedges"].size());
}

TEST_F(EngineServicesTest, MarketNoFeedReturnsError)
{
    const auto j = m_services->market("BTC_USDT", 5, 0);
    EXPECT_TRUE(j.contains("error"));
}

// ---------------------------------------------------------------------------
// Direction switch tests (M15)
// ---------------------------------------------------------------------------

TEST_F(EngineServicesTest, StatusReportsActiveMarket)
{
    const auto j = m_services->status();
    EXPECT_EQ("futures", j["active_market"].get<std::string>());
}

TEST_F(EngineServicesTest, SwitchDirectionToUnconfiguredCfdFails)
{
    // CFD infra is not wired in this fixture — the switch must be refused
    // instead of leaving the engine in a half-switched state.
    const auto j = m_services->switchDirection("cfd");
    EXPECT_TRUE(j.contains("error"));
    EXPECT_EQ("futures", m_flow->activeMarket() == MarketType::Futures
                             ? "futures" : "other");
}

TEST_F(EngineServicesTest, SwitchDirectionRejectsUnknownDirection)
{
    const auto j = m_services->switchDirection("options");
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(EngineServicesTest, SwitchDirectionToSpotSwitchesState)
{
    // This fixture wires only the spot REST client, so spot is switchable.
    const auto j = m_services->switchDirection("spot");
    ASSERT_FALSE(j.contains("error")) << j.dump();
    EXPECT_EQ("futures", j["switched_from"].get<std::string>());
    EXPECT_EQ("spot", j["switched_to"].get<std::string>());
    EXPECT_EQ(MarketType::Spot, m_flow->activeMarket());
}

TEST_F(EngineServicesTest, SwitchDirectionNoopKeepsState)
{
    // A second switch to the same direction is a no-op returning status JSON.
    const auto j1 = m_services->switchDirection("spot");
    ASSERT_FALSE(j1.contains("error")) << j1.dump();
    const auto j2 = m_services->switchDirection("spot");
    ASSERT_FALSE(j2.contains("error")) << j2.dump();
    EXPECT_EQ("spot", j2["switched_to"].get<std::string>());
    EXPECT_EQ(0, j2["cancelled_orders"].get<int>());
}

TEST_F(EngineServicesTest, OpenOrderDefaultsToActiveMarket)
{
    // market_type omitted → the active direction (futures) is used, so the
    // futures FakePlacer receives the order.
    auto result = m_services->openOrder(nlohmann::json{
        { "symbol", "BTC_USDT" },
        { "side", "buy" },
        { "quantity", 1.0 },
    });
    // The futures placer is null in this fixture — expect the no-executor
    // error, NOT an InactiveMarket gate rejection (proves defaulting worked).
    ASSERT_FALSE(ok(result));
    EXPECT_NE(ErrorCode::InactiveMarket, error(result).code);
}

TEST_F(EngineServicesTest, MarketSelectsFeedByMarketType)
{
    // No feeds wired — explicit cfd market_type must still produce a feed
    // lookup result (error) rather than crashing.
    const auto j = m_services->market("XAUUSD", 5, 0, "cfd");
    EXPECT_TRUE(j.contains("error"));
}

TEST_F(EngineServicesTest, SignalsEmptyBoard)
{
    const auto j = m_services->signals();
    ASSERT_TRUE(j.contains("signals"));
    EXPECT_EQ(0u, j["signals"].size());
    EXPECT_TRUE(j["aggregate"].is_null());
}

TEST_F(EngineServicesTest, SignalsReflectPublishedEntries)
{
    TradingSignal sig;
    sig.type = SignalType::Sell;
    sig.symbol = "XAUUSD";
    sig.confidence = 0.8;
    sig.price = 4401.5;
    sig.strategy_id = "momentum_scalper_XAUUSD";
    sig.reason = "unit test";
    sig.market_type = MarketType::Cfd;
    sig.indicators = { { "ema_fast", 4401.0 }, { "ema_slow", 4399.0 } };
    m_board->publish(sig);

    const auto j = m_services->signals();
    ASSERT_EQ(1u, j["signals"].size());
    const auto &e = j["signals"][0];
    EXPECT_EQ("momentum_scalper_XAUUSD", e["source"].get<std::string>());
    EXPECT_EQ("sell", e["type"].get<std::string>());
    EXPECT_DOUBLE_EQ(0.8, e["confidence"].get<double>());
    EXPECT_EQ("cfd", e["market_type"].get<std::string>());
    // The display-timezone companion must exist.
    EXPECT_FALSE(e["ts_str"].get<std::string>().empty());
    EXPECT_DOUBLE_EQ(4401.0, e["indicators"]["ema_fast"].get<double>());
}

TEST_F(EngineServicesTest, GetSignalsRegisteredInMethodRegistry)
{
    m_board->publishAggregate([]()
    {
        TradingSignal sig;
        sig.type = SignalType::Buy;
        sig.symbol = "XAUUSD";
        sig.confidence = 0.72;
        sig.price = 4402.0;
        sig.strategy_id = "aggregate";
        sig.reason = "unit test";
        sig.market_type = MarketType::Cfd;
        return sig;
    }());

    const auto reg = makeMethodRegistry(*m_services);
    const auto it = reg.find("get_signals");
    ASSERT_NE(reg.end(), it);
    const auto result = it->second(nlohmann::json::object());
    const auto payload = std::get<nlohmann::json>(result);
    ASSERT_TRUE(payload["aggregate"].is_object());
    EXPECT_DOUBLE_EQ(0.72, payload["aggregate"]["confidence"].get<double>());
    // Board was constructed with StrategyConfig's default threshold (0.7).
    EXPECT_DOUBLE_EQ(0.7, payload["aggregate"]["threshold"].get<double>());
}

// ---------------------------------------------------------------------------
// M21 — hot position sync + dynamic SL/TP
// ---------------------------------------------------------------------------

TEST_F(EngineServicesTest, ModifySlTpRejectsUnknownPosition)
{
    const auto result = m_services->modifySlTp(
        nlohmann::json{ { "position_id", "no_such_position" },
                        { "sl_price", 4300.0 } });
    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos, error(result).message.find("not found"));
}

TEST_F(EngineServicesTest, ModifySlTpRequiresAtLeastOneField)
{
    const auto result = m_services->modifySlTp(
        nlohmann::json{ { "position_id", "XAUUSD_Buy_1" } });
    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos,
              error(result).message.find("sl_price/tp_price"));
}

TEST_F(EngineServicesTest, ModifySlTpRejectsNonCfdPosition)
{
    const auto opened = m_positionMgr->openPosition(
        "BTC_USDT", Side::Sell, 0.007, 63075.5, "s1");
    ASSERT_TRUE(ok(opened));

    const auto result = m_services->modifySlTp(
        nlohmann::json{ { "position_id", value(opened) },
                        { "sl_price", 63000.0 } });
    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos,
              error(result).message.find("CFD positions"));
}

TEST_F(EngineServicesTest, ModifySlTpOnCfdPositionRequiresInfrastructure)
{
    // CFD-only validation passes; the fixture wires no CFD REST client, so
    // the method must fail with the infrastructure error (not crash).
    const auto opened = m_positionMgr->openPosition(
        "XAUUSD", Side::Buy, 0.01, 4400.0, "s1", MarketType::Cfd, 100.0,
        MarginMode::Cross, 1.0, 0.0);
    ASSERT_TRUE(ok(opened));

    const auto result = m_services->modifySlTp(
        nlohmann::json{ { "position_id", value(opened) },
                        { "sl_price", 4395.0 },
                        { "tp_price", 4408.0 } });
    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos,
              error(result).message.find("infrastructure"));
}

TEST_F(EngineServicesTest, ModifySlTpRejectsClearingAnExternalStop)
{
    // An external position's exchange-native sl_price is the protection floor
    // that replaces PT's software exits. Clearing it ("0" is the documented
    // clear value) would leave the position with no exit custodian at all, so
    // the runtime may tighten it but not remove it.
    const auto opened = m_positionMgr->openPosition(
        "XAUUSD", Side::Buy, 0.01, 4400.0, "s1", MarketType::Cfd, 100.0,
        MarginMode::Cross, 1.0, 0.0, 4390.0, 0.0);
    ASSERT_TRUE(ok(opened));
    m_positionMgr->setOrigin(value(opened), "external");

    // Wire the fixture's REST client onto the CFD slot: the guard sits after
    // the infrastructure check, so without it the request would go on to REST.
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    for (const double clear_value : { 0.0, -1.0 })
    {
        const auto cleared = svc.modifySlTp(nlohmann::json{
            { "position_id", value(opened) }, { "sl_price", clear_value } });
        ASSERT_FALSE(ok(cleared)) << clear_value;
        EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(cleared).code);
        EXPECT_NE(std::string::npos,
                  error(cleared).message.find("cannot clear the exchange stop"))
            << error(cleared).message;
    }

    // Control: the same request on a PT-managed position is NOT blocked by
    // the floor guard — it proceeds to the REST layer (which fails here for
    // lack of credentials, a different error).
    m_positionMgr->setOrigin(value(opened), "manual");
    const auto manual_clear = svc.modifySlTp(nlohmann::json{
        { "position_id", value(opened) }, { "sl_price", 0.0 } });
    ASSERT_FALSE(ok(manual_clear));
    EXPECT_EQ(std::string::npos,
              error(manual_clear).message.find("cannot clear the exchange stop"))
        << error(manual_clear).message;
}

TEST_F(EngineServicesTest, HasExchangeStopDefaultsToUnverified)
{
    // Absence is the fail-safe answer: with no verified record the caller's
    // exit stays in charge instead of trusting a protection nobody placed.
    EXPECT_FALSE(m_services->hasExchangeStop("BTC_USDT_Buy_1"));
}

TEST_F(EngineServicesTest, PositionsIncludeAttachedSlTp)
{
    // A CFD position synced from the exchange carries its native
    // price_sl / price_tp — get_positions must surface them so consumers
    // (sub-agent) can read the attached protective stops.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Buy, 0.01, 4396.01, 4396.01, MarketType::Cfd, 500.0,
        MarginMode::Cross, 1.0, 0.0, 0.0, Timestamp{}, 4391.33, 4405.33);

    const auto j = m_services->positions();
    ASSERT_EQ(1, j["positions"].size());
    const auto &p = j["positions"][0];
    EXPECT_DOUBLE_EQ(4391.33, p["sl_price"].get<double>());
    EXPECT_DOUBLE_EQ(4405.33, p["tp_price"].get<double>());
    // Provenance travels with every position (additive field): a synced
    // exchange position is "manual", and clients use it to distinguish
    // caller-owned ("external") positions from engine-managed ones.
    ASSERT_TRUE(p.contains("origin"));
    EXPECT_EQ("manual", p["origin"].get<std::string>());
}

TEST_F(EngineServicesTest, PositionsExposeDisplayAttribution)
{
    // The dashboard's Strategy column reads this JSON key — the C++ field
    // alone is not enough. An adopted fill (the account mirror's real leg
    // when the engine book refused it) must reach get_positions with the
    // source strategy preserved.
    m_positionMgr->syncPositionFromExchange(
        "XAUUSD", Side::Buy, 0.01, 4396.01, 4396.01, MarketType::Cfd, 500.0,
        MarginMode::Cross, 1.0, 0.0, 0.0, Timestamp{}, 4391.33, 4405.33,
        "ex-attrib-1", "xau_team:xau_supertrend_1m:000002");

    const auto j = m_services->positions();
    ASSERT_EQ(1u, j["positions"].size());
    const auto &p = j["positions"][0];
    ASSERT_TRUE(p.contains("attribution"));
    EXPECT_EQ("xau_team:xau_supertrend_1m:000002",
              p["attribution"].get<std::string>());
    // strategy_id stays the correlation field (empty for venue imports).
    EXPECT_EQ("", p["strategy_id"].get<std::string>());
}

TEST_F(EngineServicesTest, SyncPositionsHandlesUnconfiguredRest)
{
    // No futures/CFD REST clients are wired in this fixture — the sync must
    // return a zeroed summary instead of crashing or erroring.
    const auto summary = m_services->syncPositions();
    EXPECT_TRUE(summary.is_object());
    EXPECT_EQ(0, summary["futures_synced"].get<int>());
    EXPECT_EQ(0, summary["cfd_synced"].get<int>());
    EXPECT_EQ(0, summary["pruned"].get<int>());
}

TEST_F(EngineServicesTest, FuturesGhostPruneNeverRunsOnFailedListing)
{
    // M26: futures ghost pruning (fill-tracked positions on contracts the
    // exchange no longer holds) must ONLY run against a SUCCESSFUL exchange
    // listing. The fixture has no API credentials, so the futures sync fails
    // fast at the REST layer — seed a stale-looking fill-tracked ETH grid
    // position and verify it survives the sync untouched. A prune that ran
    // on failure would drop real positions.
    const auto opened = m_positionMgr->openPosition(
        "ETH_USDT", Side::Sell, 2.0, 2050.0, "eth-grid-2050",
        MarketType::Futures, 10.0, MarginMode::Cross, 0.01, 0.0);
    ASSERT_TRUE(ok(opened));

    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, m_restClient.get(), nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    const auto summary = svc.syncPositions();
    EXPECT_EQ(0, summary["futures_synced"].get<int>());
    const auto j = svc.positions();
    ASSERT_EQ(1, j["positions"].size());
    EXPECT_EQ("eth-grid-2050",
              j["positions"][0]["strategy_id"].get<std::string>());
}

TEST_F(EngineServicesTest, OpenOrderCfdWithSlRejectedWhenFreeMarginFloorUnmet)
{
    // M22 minimum-free-margin-after-stop gate: with a floor configured, a CFD
    // order carrying an attached SL must leave available - margin - stop-loss
    // >= floor. The fixture's REST client has no credentials, so the balance
    // fetch fails and available is treated as 0 — any SL order is rejected.
    // A local flow with the fake CFD placer keeps the test off the network.
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),  // spot / futures / CFD rest
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4395.0 },
        { "sl_price", 4390.0 },
    });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("minAvailableAfterStopUsd"));
}

TEST_F(EngineServicesTest, OpenOrderCfdWithSlUsesConfiguredLeverageForMargin)
{
    // Regression (2026-08-18 round 152): manual CFD orders don't carry a
    // leverage field; the gate assumed 1:1 and computed the full notional as
    // margin (43.95 USD here with the fixture's 1.0 quanto), blocking every
    // order. The margin must fall back to the configured instance leverage
    // (500x → 0.0879 USD in this fixture, 8.79 USD live at quanto 100).
    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "XAUUSD";
    inst.market_type = MarketType::Cfd;
    inst.leverage = 500.0;
    inst.enabled = true;
    m_cfg.strategy.strategies.push_back(inst);
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4395.0 },
        { "sl_price", 4390.0 },
    });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(result).code);
    // 4395 * 0.01 * 1.0 (fixture quanto) / 500 = 0.0879 — not 43.95 full notional.
    EXPECT_NE(std::string::npos, error(result).message.find("margin 0.087900"));
}

TEST_F(EngineServicesTest, OpenOrderCfdWithSlNoInstanceFallsBackToFullNotional)
{
    // No matching CFD instance configured: the gate conservatively assumes
    // 1:1 margin (full notional) rather than guessing a leverage.
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4395.0 },
        { "sl_price", 4390.0 },
    });
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(result).code);
    EXPECT_NE(std::string::npos, error(result).message.find("margin 43.950000"));
}

TEST_F(EngineServicesTest, OpenOrderCfdWithoutSlBypassesGate)
{
    // Same floor configured, but no attached stop-loss — the gate does not
    // apply (nothing guarantees a bounded loss), the order flows through.
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "buy" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4395.0 },
    });
    ASSERT_TRUE(ok(result));
}

TEST_F(EngineServicesTest, OpenOrderCfdWithSlGateDisabledByDefault)
{
    // Floor unset (0) — the gate is off entirely; SL orders pass.
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto result = svc.openOrder(nlohmann::json{
        { "symbol", "XAUUSD" },
        { "side", "sell" },
        { "quantity", 0.01 },
        { "market_type", "cfd" },
        { "type", "limit" },
        { "price", 4400.0 },
        { "sl_price", 4405.0 },
    });
    ASSERT_TRUE(ok(result));
}

#ifdef PULSE_ENABLE_SQLITE
TEST_F(EngineServicesTest, ExternalCloseTracesIntoTradesDb)
{
    // M22 external-close trace: recordExternalClose must land the close side
    // in trades.db with the ext_ marker, even though the engine never saw an
    // order for it (user manual close / exchange-side SL fill).
    const std::string db_path = "/tmp/pulse_ext_close_test.db";
    std::filesystem::remove(db_path);
    std::filesystem::remove(db_path + "-wal");
    std::filesystem::remove(db_path + "-shm");

    auto recorder = trade_recorder::TradeRecorder::open(db_path);
    ASSERT_TRUE(ok(recorder));

    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, &value(recorder));

    execution::ExecutionReport report;
    report.order_id = "ext_close_XAUUSD_Buy_1";
    report.client_order_id = report.order_id;
    report.symbol = "XAUUSD";
    report.side = Side::Sell;
    report.type = OrderType::Market;
    report.requested_qty = 0.01;
    report.filled_qty = 0.01;
    report.avg_fill_price = 4390.1;
    report.submit_mid_price = 4390.1;
    report.slippage_bps = 0.0;
    report.fees = 0.0;
    report.latency = std::chrono::milliseconds{ 0 };
    report.submit_time = Timestamp::clock::now();
    report.fill_time = report.submit_time;
    report.final_status = OrderStatus::Filled;

    flow.recordExternalClose(report, -5.53, MarketType::Cfd, 500.0);

    const auto trades = value(recorder).getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades));
    const auto &rows = value(trades);
    ASSERT_EQ(1, rows.size());
    EXPECT_EQ("ext_close_XAUUSD_Buy_1", rows[0].order_id);
    EXPECT_DOUBLE_EQ(-5.53, rows[0].pnl);
    EXPECT_EQ("XAUUSD", rows[0].symbol);
}
#endif // PULSE_ENABLE_SQLITE

TEST_F(EngineServicesTest, SyncPositionsAndModifySlTpRegistered)
{
    const auto reg = makeMethodRegistry(*m_services);
    EXPECT_NE(reg.end(), reg.find("sync_positions"));
    EXPECT_NE(reg.end(), reg.find("modify_sl_tp"));
    EXPECT_NE(reg.end(), reg.find("get_gold_trader"));
    EXPECT_NE(reg.end(), reg.find("get_gt_status"));

    // sync_positions is a no-arg query that must resolve without params.
    const auto sync_result = reg.at("sync_positions")(nlohmann::json::object());
    const auto payload = std::get<nlohmann::json>(sync_result);
    EXPECT_TRUE(payload.is_object());
}

TEST_F(EngineServicesTest, GoldTraderStatusDisabledReportsConfigAndReason)
{
    GoldTraderConfig cfg;
    cfg.enabled = true;
    cfg.symbol = "XAUUSD";
    cfg.hard_stop_usd = 8.0;
    cfg.contract_volume = 100.0;

    m_services->setGoldTrader(nullptr, cfg, "XAUUSD contract metadata unavailable");
    const auto status = m_services->goldTraderStatus();

    EXPECT_FALSE(status.value("armed", true));
    EXPECT_TRUE(status.value("enabled", false));
    EXPECT_EQ("XAUUSD", status.value("symbol", ""));
    EXPECT_EQ("cfd", status.value("market_type", ""));
    EXPECT_EQ("XAUUSD contract metadata unavailable", status.value("reason", ""));
    EXPECT_DOUBLE_EQ(8.0, status["config"].value("hard_stop_usd", 0.0));
    EXPECT_DOUBLE_EQ(100.0, status["config"].value("contract_volume", 0.0));
    EXPECT_TRUE(status["tracked_positions"].is_array());
    EXPECT_TRUE(status["tracked_positions"].empty());
}

TEST_F(EngineServicesTest, GtStatusReportsProviderAndNotAttachedFallback)
{
    // No provider: the fallback must explain why there is no runtime.
    const auto fallback = m_services->gtStatus();
    EXPECT_EQ("gt.status/1", fallback.value("schema", ""));
    EXPECT_FALSE(fallback.value("available", true));
    EXPECT_FALSE(fallback.value("enabled", true));
    EXPECT_EQ("sim", fallback.value("stack", ""));
    EXPECT_TRUE(fallback.contains("reason"));

    // Provider forwarding: the service copies the function and returns its
    // document unchanged (the registry handler does the same).
    m_services->setGtStatusProvider([]() -> nlohmann::json
    {
        nlohmann::json status;
        status["schema"] = "gt.status/1";
        status["available"] = true;
        status["running"] = true;
        status["stack"] = "sim";
        return status;
    });

    const auto forwarded = m_services->gtStatus();
    EXPECT_TRUE(forwarded.value("available", false));
    EXPECT_TRUE(forwarded.value("running", false));

    const auto reg = makeMethodRegistry(*m_services);
    const auto reply = reg.at("get_gt_status")(nlohmann::json::object());
    ASSERT_TRUE(ok(reply));
    EXPECT_TRUE(value(reply).value("running", false));

    // Clearing the provider restores the not-attached answer.
    m_services->setGtStatusProvider({});
    EXPECT_FALSE(m_services->gtStatus().value("available", true));
}

TEST_F(EngineServicesTest, ListFuturesOrdersRequiresContract)
{
    auto result = m_services->listFuturesOrders(nlohmann::json::object());
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::ControlInvalidRequest, error(result).code);
}

TEST_F(EngineServicesTest, GridResumeWhenNotConfiguredFails)
{
    // The fixture wires no GridManager — the service must fail cleanly with
    // 9200 before touching the manager.
    const auto result = m_services->gridResume();
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::GridNotStarted, error(result).code);
}

// ---------------------------------------------------------------------------
// AI tuning observability — bounds clamping + audit log
// ---------------------------------------------------------------------------

namespace
{

class MockScalper : public strategy::StrategyBase
{
  public:
    explicit MockScalper(const strategy::StrategyContext &ctx)
    {
        m_context = ctx;
    }

    [[nodiscard]] std::string name() const override
    {
        return "MockScalper";
    }

    [[nodiscard]] std::string id() const override
    {
        return "mock_scalper_" + m_context.config.symbol;
    }

    [[nodiscard]] strategy::StrategyParams &params() override
    {
        return m_params;
    }

    void onTick(const market::Ticker &) override
    {
    }

    void onKline(const market::Kline &) override
    {
    }

    void onOrderbook(const market::OrderBook &) override
    {
    }

    strategy::StrategyParams m_params;
};

} // anonymous namespace

TEST_F(EngineServicesTest, SetParamClampsToHardBounds)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    // min_confidence hard_max = 0.95; hard_min = 0.1.
    EXPECT_TRUE(svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.99));
    const auto params = svc.getStrategyParams("mock_scalper_BTC_USDT");
    EXPECT_DOUBLE_EQ(0.95, params["min_confidence"].get<double>());

    EXPECT_TRUE(svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.05));
    EXPECT_DOUBLE_EQ(0.1, svc.getStrategyParams("mock_scalper_BTC_USDT")["min_confidence"].get<double>());
}

TEST_F(EngineServicesTest, SetParamWithinBoundsPassThrough)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    EXPECT_TRUE(svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.5));
    EXPECT_DOUBLE_EQ(0.5, svc.getStrategyParams("mock_scalper_BTC_USDT")["min_confidence"].get<double>());
}

TEST_F(EngineServicesTest, SetParamUnboundedPassThrough)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    // supertrend_period has no entry in the shared bounds table → passthrough.
    EXPECT_TRUE(svc.setStrategyParam("mock_scalper_BTC_USDT", "supertrend_period", 500.0));
    EXPECT_DOUBLE_EQ(500.0, svc.getStrategyParams("mock_scalper_BTC_USDT")["supertrend_period"].get<double>());
}

TEST_F(EngineServicesTest, SetParamRecordsManualAudit)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    EXPECT_TRUE(svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.7));
    const auto snap = change_log.snapshot();
    ASSERT_EQ(1u, snap.size());
    EXPECT_EQ("manual", snap[0].source);
    EXPECT_EQ("mock_scalper_BTC_USDT", snap[0].strategy_id);
    EXPECT_EQ("min_confidence", snap[0].param_name);
    EXPECT_DOUBLE_EQ(0.6, snap[0].old_value); // default min_confidence
    EXPECT_DOUBLE_EQ(0.7, snap[0].new_value);
}

TEST_F(EngineServicesTest, ParamHistoryReturnsRecentFirst)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    (void)svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.61);
    (void)svc.setStrategyParam("mock_scalper_BTC_USDT", "min_confidence", 0.62);

    const auto history = svc.paramHistory();
    ASSERT_TRUE(history.is_array());
    ASSERT_EQ(2u, history.size());
    EXPECT_DOUBLE_EQ(0.62, history[0]["new_value"].get<double>()); // newest first
    EXPECT_DOUBLE_EQ(0.61, history[1]["new_value"].get<double>());
    EXPECT_EQ("manual", history[0]["source"].get<std::string>());
}

TEST_F(EngineServicesTest, SetStrategyTradingTogglesSnapshot)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    // Default: auto_trade = 1.0 → snapshot shows trading on.
    auto snap = m_services->strategies();
    ASSERT_TRUE(snap.is_array());
    ASSERT_EQ(1u, snap.size());
    EXPECT_TRUE(snap[0]["auto_trade"].get<bool>());

    // One-click OFF → signals-only (board visible, no orders).
    EXPECT_TRUE(m_services->setStrategyTrading("mock_scalper_BTC_USDT", false));
    snap = m_services->strategies();
    ASSERT_EQ(1u, snap.size());
    EXPECT_FALSE(snap[0]["auto_trade"].get<bool>());

    // One-click ON → auto-trade restored.
    EXPECT_TRUE(m_services->setStrategyTrading("mock_scalper_BTC_USDT", true));
    snap = m_services->strategies();
    EXPECT_TRUE(snap[0]["auto_trade"].get<bool>());

    // Unknown strategy → false.
    EXPECT_FALSE(m_services->setStrategyTrading("no_such", true));
}

TEST_F(EngineServicesTest, SetStrategyTradingRecordsManualAudit)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    core::ParamChangeLog change_log;
    EngineServices svc("test", m_start, m_cfg, m_strategyMgr, *m_riskMgr,
                       *m_positionMgr, nullptr, nullptr, nullptr,
                       m_restClient.get(), nullptr, nullptr,
                       nullptr, nullptr, nullptr, *m_flow, *m_board,
                       m_restMutex, nullptr, nullptr, &change_log);

    EXPECT_TRUE(svc.setStrategyTrading("mock_scalper_BTC_USDT", false));
    const auto snap = change_log.snapshot();
    ASSERT_EQ(1u, snap.size());
    EXPECT_EQ("manual", snap[0].source);
    EXPECT_EQ("mock_scalper_BTC_USDT", snap[0].strategy_id);
    EXPECT_EQ("auto_trade", snap[0].param_name);
    EXPECT_DOUBLE_EQ(1.0, snap[0].old_value); // default auto_trade
    EXPECT_DOUBLE_EQ(0.0, snap[0].new_value);
}

TEST_F(EngineServicesTest, SetStrategyTradingRegisteredInMethodRegistry)
{
    strategy::StrategyContext ctx;
    ctx.config.symbol = "BTC_USDT";
    ctx.config.market_type = MarketType::Futures;
    m_strategyMgr.registerStrategy(std::make_unique<MockScalper>(ctx));

    const auto reg = makeMethodRegistry(*m_services);
    const auto it = reg.find("set_strategy_trading");
    ASSERT_NE(reg.end(), it);

    const auto result = it->second(nlohmann::json{
        { "strategy_id", "mock_scalper_BTC_USDT" },
        { "enabled", false } });
    const auto payload = std::get<nlohmann::json>(result);
    ASSERT_TRUE(payload.is_array());
    ASSERT_EQ(1u, payload.size());
    EXPECT_FALSE(payload[0]["auto_trade"].get<bool>());

    // Non-boolean enabled → invalid request.
    const auto bad = it->second(nlohmann::json{
        { "strategy_id", "mock_scalper_BTC_USDT" },
        { "enabled", "yes" } });
    EXPECT_TRUE(std::holds_alternative<PulseError>(bad));
}

#ifdef PULSE_ENABLE_SQLITE
// ---------------------------------------------------------------------------
// P1 of the 2026-11-27 paper-team reconciliation audit.
//
// The paper venue is the exchange: it owns the positions and the money. These
// tests wire a real PaperVenue to a real TradeRecorder and assert that every
// venue economic event reaches the trades table exactly once, with the venue's
// own PnL and fee — not the engine's recomputation.
// ---------------------------------------------------------------------------
class PaperEngineServicesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_paperCfg.initial_balance_usdt = 100.0;
        m_paperCfg.contract_volume["XAUUSD"] = 100.0;
        // The E1 replay drives exits through target prices on both sides of the
        // book; stop-out would fire on the far-side mark first and change which
        // price the exit fills at.
        m_paperCfg.stop_out_enabled = false;
        m_stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();

        m_account = std::make_unique<execution::PaperAccount>(m_paperCfg);
        m_venue = std::make_unique<execution::PaperVenue>(
            m_paperCfg, std::vector<Symbol>{ "XAUUSD" }, *m_account);
        m_venue->setMarkProvider(
            [this](const Symbol &, MarketType) -> std::optional<execution::PaperMark>
            { return execution::PaperMark{ m_price, m_stamp, m_price, m_price }; });

        // One database per test so a parallel ctest run cannot collide.
        const auto *test_info =
            ::testing::UnitTest::GetInstance()->current_test_info();
        m_dbPath = (std::filesystem::temp_directory_path()
                    / (std::string("pulse_paper_") + test_info->name() + ".db"))
                       .string();
        // Keep the capital journal beside the test database, never in data/.
        m_cfg.paper.state_file = m_dbPath + ".state.json";
        cleanupDb();
        auto recorder = trade_recorder::TradeRecorder::open(m_dbPath);
        ASSERT_TRUE(ok(recorder)) << error(recorder).message;
        m_recorder = std::make_unique<trade_recorder::TradeRecorder>(
            std::move(value(recorder)));

        // One 0.01-lot XAUUSD leg is 3,621 notional at 3621.38; the default
        // 1000/500 caps would reject the mirror position in the close test.
        // 20k lets the audit's four concurrent legs fit (P2 §10.2).
        m_riskCfg.maxPositionNotional = 20000.0;
        m_riskCfg.maxSymbolNotional = 20000.0;
        m_riskCfg.maxPositionNotionalCfd = 20000.0;
        m_riskCfg.maxOpenPositions = 5;

        buildStack();
    }

    /// (Re)build the risk + order-flow + services stack from m_riskCfg. Tests
    /// that change a cap call this again; the venue and recorder persist.
    void buildStack()
    {
        m_positionMgr = std::make_unique<PositionManager>(m_riskCfg);
        m_drawdownGuard = std::make_unique<DrawdownGuard>(m_riskCfg);
        m_rateLimiter =
            std::make_unique<OrderRateLimiter>(m_riskCfg.maxOrdersPerSec);
        m_riskMgr = std::make_unique<RiskManager>(
            m_riskCfg, *m_positionMgr, *m_drawdownGuard, *m_rateLimiter);
        m_board = std::make_unique<SignalBoard>(
            m_strategyCfg.signal_aggregator_threshold);
        // Only there to satisfy close_position's "CFD infrastructure" guard; the
        // paper branch never calls REST.
        m_restClient = std::make_unique<GateRestClient>(m_exchangeCfg);

        m_flow = std::make_unique<OrderFlowExecutor>(
            m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
            nullptr, nullptr, m_venue.get(),
            nullptr, nullptr, m_venue.get(),
            nullptr, nullptr, m_restMutex, m_recorder.get());

        m_services = std::make_unique<EngineServices>(
            "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
            nullptr, nullptr, nullptr,
            nullptr, nullptr, m_restClient.get(),
            nullptr, nullptr, m_venue.get(),
            *m_flow, *m_board, m_restMutex,
            nullptr, nullptr, nullptr, m_recorder.get(), m_venue.get());
    }

    void TearDown() override
    {
        m_services.reset();
        m_flow.reset();
        m_recorder.reset();
        cleanupDb();
    }

    void cleanupDb()
    {
        std::error_code ec;
        std::filesystem::remove(m_dbPath, ec);
        std::filesystem::remove(m_dbPath + "-wal", ec);
        std::filesystem::remove(m_dbPath + "-shm", ec);
        std::filesystem::remove(m_dbPath + ".state.json", ec);
        std::filesystem::remove(m_dbPath + ".state.json.capital.jsonl", ec);
    }

    /// Inject a venue position through the startup-restore path. No completion
    /// callback fires, so the engine never learns about it — exactly the
    /// "unknown PositionManager position" case the audit found 18 times (the
    /// venue restored the position, but the engine import failed or netted it).
    std::string restoreVenueShort(double entry, double sl)
    {
        m_price = entry;
        nlohmann::json state{
            { "seq", 1 },
            { "positions",
              nlohmann::json::array({ nlohmann::json{
                  { "exchange_position_id", "pp-1" },
                  { "symbol", "XAUUSD" },
                  { "side", "sell" },
                  { "lots", 0.01 },
                  { "entry_price", entry },
                  { "leverage", 1000.0 },
                  { "quanto", 100.0 },
                  { "locked_margin", 0.01 * 100.0 * entry / 1000.0 },
                  { "sl_price", sl },
                  { "tp_price", 0.0 },
                  { "open_time_ms", m_stamp },
                  { "client_order_id", "xau_team:xau_bouncy:000001" },
              } }) },
        };
        EXPECT_TRUE(m_venue->restore(state));

        const auto rows = m_venue->openPositions(MarketType::Cfd);
        EXPECT_EQ(1u, rows.size());
        return rows.empty() ? std::string{} : rows.back().exchange_position_id;
    }

    /// Place a market order through the engine's order flow. The paper venue
    /// fills it on the immediate poll, so the completion callback runs and the
    /// entry row is recorded before this returns.
    void placeThroughFlow(Side side, const std::string &member, double price)
    {
        const auto placed = placeThroughFlowResult(side, member, price);
        ASSERT_TRUE(ok(placed)) << error(placed).message;
    }

    /// Same, but hands the risk gate's verdict back to the caller.
    /// attribution optionally sets the order's display provenance (the
    /// account mirror's source strategy).
    Result<execution::OrderResponse> placeThroughFlowResult(
        Side side, const std::string &member, double price,
        const std::string &attribution = {})
    {
        m_price = price;
        execution::OrderRequest req;
        req.symbol = "XAUUSD";
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = 0.01;
        req.market_type = MarketType::Cfd;
        req.leverage = 1000.0;
        req.quanto_multiplier = 100.0;
        req.client_order_id = member;
        req.attribution = attribution;
        // Direct flow call: no EngineServices::openOrder to resolve the mark,
        // so the test supplies the reference price the risk gate needs.
        req.reference_price = price;
        return m_flow->placeOrder(req);
    }

    PaperConfig m_paperCfg;
    ExchangeConfig m_exchangeCfg;
    PulseConfig m_cfg;
    RiskConfig m_riskCfg;
    StrategyConfig m_strategyCfg;
    StrategyManager m_strategyMgr;
    std::chrono::steady_clock::time_point m_start =
        std::chrono::steady_clock::now();

    std::unique_ptr<execution::PaperAccount> m_account;
    std::unique_ptr<execution::PaperVenue> m_venue;
    std::unique_ptr<trade_recorder::TradeRecorder> m_recorder;
    std::unique_ptr<PositionManager> m_positionMgr;
    std::unique_ptr<DrawdownGuard> m_drawdownGuard;
    std::unique_ptr<OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<RiskManager> m_riskMgr;
    std::unique_ptr<SignalBoard> m_board;
    std::unique_ptr<GateRestClient> m_restClient;
    std::unique_ptr<OrderFlowExecutor> m_flow;
    std::unique_ptr<EngineServices> m_services;
    std::mutex m_restMutex;

    double m_price{ 3621.38 };
    std::int64_t m_stamp{ 0 };
    std::string m_dbPath;
};

TEST_F(PaperEngineServicesTest, PaperExitUnknownPositionRecordsTheVenueRow)
{
    // A venue position the engine never imported: no PositionManager row, no
    // entry trade row. The stop fires; the venue has already realized the PnL
    // and charged the commission, so dropping the exit loses real money.
    const std::string pid = restoreVenueShort(3621.38, 3625.00);
    ASSERT_EQ(1u, m_venue->openPositionCount());
    ASSERT_TRUE(m_positionMgr->getAllPositions().empty());

    m_price = 3625.15;
    m_services->tickPaperVenue(m_stamp + 1);

    const auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades)) << error(trades).message;
    const auto &rows = value(trades);
    ASSERT_EQ(1u, rows.size());
    const auto &row = rows[0];
    EXPECT_EQ(0u, row.order_id.rfind("paper_exit_" + pid + "_", 0));
    EXPECT_EQ("xau_team:xau_bouncy:000001", row.client_order_id);
    EXPECT_NEAR(-3.77, row.pnl, 1e-9);
    EXPECT_NEAR(0.06, row.fees, 1e-9);
    EXPECT_EQ("cfd", row.market_type);
    EXPECT_NEAR(1000.0, row.leverage, 1e-12);
    EXPECT_NEAR(100.0, row.quanto_multiplier, 1e-12);

    // No engine position was invented, and a second tick must not duplicate the
    // row (the venue erased the position on the first pass).
    EXPECT_TRUE(m_positionMgr->getAllPositions().empty());
    m_services->tickPaperVenue(m_stamp + 2);
    EXPECT_EQ(1u, value(m_recorder->getTrades("XAUUSD")).size());
}

TEST_F(PaperEngineServicesTest, ClosePositionRecordsTheVenueFee)
{
    // The control-plane close path synthesizes a "close_" report. It must use
    // the venue's realized PnL and commission, not hard-code fees = 0.
    const std::string pid = restoreVenueShort(3621.38, 0.0);

    // Mirror the venue position into PositionManager, as importPaperPositions
    // does at startup.
    const auto opened = m_positionMgr->openPosition(
        "XAUUSD", Side::Sell, 0.01, 3621.38, std::string{}, MarketType::Cfd,
        1000.0, MarginMode::Cross, 100.0, 0.005, 0.0, 0.0);
    ASSERT_TRUE(ok(opened)) << error(opened).message;
    const std::string position_id = value(opened);
    m_positionMgr->setExchangePositionId(position_id, pid);

    m_price = 3625.15;
    const auto closed = m_services->closePosition(
        nlohmann::json{ { "position_id", position_id } });
    ASSERT_TRUE(ok(closed)) << error(closed).message;

    const auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades)) << error(trades).message;
    const auto &rows = value(trades);
    // Manual/synced close writes the synthetic opening leg plus the exit row
    // (2026-12-17: without the entry leg the history reused the close row).
    ASSERT_EQ(2u, rows.size());
    const trade_recorder::TradeRecord *exit_row = nullptr;
    const trade_recorder::TradeRecord *entry_row = nullptr;
    for (const auto &row : rows)
    {
        if (row.order_id == "close_" + pid)
        {
            exit_row = &row;
        }
        else if (row.order_id == "ext_open_" + pid)
        {
            entry_row = &row;
        }
    }
    ASSERT_NE(nullptr, exit_row);
    ASSERT_NE(nullptr, entry_row);
    EXPECT_NEAR(-3.77, exit_row->pnl, 1e-9);
    EXPECT_NEAR(0.06, exit_row->fees, 1e-9);
    EXPECT_EQ("sell", entry_row->side);
    EXPECT_DOUBLE_EQ(3621.38, entry_row->avg_fill_price);
    EXPECT_NEAR(0.0, entry_row->pnl, 1e-12);
    EXPECT_NEAR(0.0, entry_row->fees, 1e-12);
    // Requirement #27: the synced/manual position's synthetic entry and close
    // both carry recorded manual provenance.
    EXPECT_EQ("manual", entry_row->attribution_class);
    EXPECT_EQ("manual", entry_row->attribution_key);
    EXPECT_EQ("manual", exit_row->attribution_class);
    EXPECT_EQ("manual", exit_row->attribution_key);
    EXPECT_TRUE(m_positionMgr->getAllPositions().empty());
}

TEST_F(PaperEngineServicesTest, CfdEntryRowsCarryNoPnl)
{
    // A's buy and B's sell are two economic opens at the venue, so they must be
    // two engine positions and two entry rows with pnl == 0. Before P2 the
    // sell closed A's long and carried the netting PnL (+1.00) on its entry
    // row, cross-crediting member B.
    m_flow->setActiveMarket(MarketType::Cfd);

    placeThroughFlow(Side::Buy, "xau_team:xau_a:000001", 4400.0);
    placeThroughFlow(Side::Sell, "xau_team:xau_b:000001", 4401.0);

    EXPECT_EQ(2u, m_positionMgr->getPositionsBySymbol("XAUUSD").size());
    EXPECT_EQ(2u, m_venue->openPositionCount());

    const auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades)) << error(trades).message;
    const auto &rows = value(trades);
    ASSERT_EQ(2u, rows.size());
    for (const auto &row : rows)
    {
        EXPECT_NEAR(0.0, row.pnl, 1e-12) << row.order_id;
    }
}

TEST_F(PaperEngineServicesTest, E1ReplayReproducesVenueTotals)
{
    // Full E1 replay (audit §6 P1/P2, §7 #8): 74 entries, 74 exits, one
    // PnL-bearing row per venue position, and the audit's totals:
    //   Sum pnl -74.55, Sum fees 4.44, cash 21.01.
    //
    // The fixture stores 56 recorded exits (entry prices derived from the
    // venue's recorded PnL) plus 18 reconstructed legs whose aggregate is the
    // audit's unrecorded -2.49 / 0.48. See tests/fixtures/reconciliation/.
    std::ifstream stream(std::filesystem::path(PULSE_RECONCILIATION_FIXTURE_DIR)
                         / "e1-legs.json");
    ASSERT_TRUE(stream.good()) << "missing e1-legs.json fixture";
    const nlohmann::json document = nlohmann::json::parse(stream);
    const nlohmann::json &legs = document.at("legs");
    ASSERT_EQ(74, legs.size());

    // 1. Entry rows. A long entry is the BUY leg and pays 0.06; a short entry
    //    is free. The replay records them through the same audit path the
    //    engine uses for fills it did not place.
    int index = 0;
    for (const auto &leg : legs)
    {
        const bool is_long = (leg.at("side") == "long");
        const double entry_price = leg.at("entry").get<double>();
        ++index;

        execution::ExecutionReport entry;
        entry.order_id = "paper-cfd-" + std::to_string(index);
        entry.client_order_id = "xau_team:e1_replay:000001";
        entry.symbol = "XAUUSD";
        entry.side = is_long ? Side::Buy : Side::Sell;
        entry.type = OrderType::Market;
        entry.requested_qty = 0.01;
        entry.filled_qty = 0.01;
        entry.avg_fill_price = entry_price;
        entry.submit_mid_price = entry_price;
        entry.fees = is_long ? 0.06 : 0.0;
        entry.submit_time = Timestamp::clock::now();
        entry.fill_time = entry.submit_time;
        entry.final_status = OrderStatus::Filled;
        m_flow->recordExternalClose(entry, 0.0, MarketType::Cfd, 1000.0, 100.0);

        if (is_long)
        {
            m_account->chargeFee(execution::PaperLeg::Cfd, 0.06);
        }
    }

    // 2. Exits. One position at a time: restore it with its exit price as the
    //    take-profit, tick at that exact price, and require the venue to drain
    //    the book. Per-leg isolation keeps a long's TP from firing on the mark
    //    chosen for a short (E1's exit prices overlap across both sides).
    index = 0;
    for (const auto &leg : legs)
    {
        const bool is_long = (leg.at("side") == "long");
        const double entry_price = leg.at("entry").get<double>();
        const double exit_price = leg.at("exit").get<double>();
        ++index;

        const nlohmann::json position{
            { "exchange_position_id", "pp-" + std::to_string(index) },
            { "symbol", "XAUUSD" },
            { "side", is_long ? "buy" : "sell" },
            { "lots", 0.01 },
            { "entry_price", entry_price },
            { "leverage", 1000.0 },
            { "quanto", 100.0 },
            { "locked_margin", 0.01 * 100.0 * entry_price / 1000.0 },
            { "sl_price", 0.0 },
            { "tp_price", exit_price },
            { "open_time_ms", m_stamp },
            { "client_order_id", "xau_team:e1_replay:000001" },
        };
        ASSERT_TRUE(m_venue->restore(nlohmann::json{
            { "seq", index },
            { "positions", nlohmann::json::array({ position }) } }));
        ASSERT_EQ(1u, m_venue->openPositionCount());

        m_price = exit_price;
        m_services->tickPaperVenue(m_stamp + index);
        ASSERT_EQ(0u, m_venue->openPositionCount());
    }

    // 3. One row per entry and one per exit, with the venue's PnL and fees.
    const auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades)) << error(trades).message;
    const auto &rows = value(trades);
    ASSERT_EQ(148u, rows.size());
    double sum_pnl = 0.0;
    double sum_fees = 0.0;
    int pnl_rows = 0;
    for (const auto &row : rows)
    {
        sum_pnl += row.pnl;
        sum_fees += row.fees;
        if (0.0 != row.pnl)
        {
            ++pnl_rows;
        }
    }
    EXPECT_EQ(74, pnl_rows);
    EXPECT_NEAR(-74.55, sum_pnl, 1e-9);
    EXPECT_NEAR(4.44, sum_fees, 1e-9);

    // 4. Account identity (audit §2): cash = seed + realized - fees.
    const auto snapshot = m_account->snapshot();
    EXPECT_NEAR(-74.55, snapshot.cfd.realized_pnl_usdt, 1e-9);
    EXPECT_NEAR(4.44, snapshot.cfd.fees_paid_usdt, 1e-9);
    EXPECT_NEAR(21.01, snapshot.cfd.cash_usdt, 1e-9);
}

TEST_F(PaperEngineServicesTest, FifthConcurrentCfdLegRejectedPreTrade)
{
    // Four 0.01-lot legs at 4,000 = 16,000 notional exactly fill the CFD cap.
    // The fifth must be refused by the risk gate BEFORE the venue sees it, so
    // no orphan venue position is left behind.
    m_riskCfg.maxPositionNotional = 16000.0;
    m_riskCfg.maxSymbolNotional = 20000.0;
    m_riskCfg.maxPositionNotionalCfd = 16000.0;
    m_riskCfg.maxOpenPositions = 10;
    buildStack();
    m_flow->setActiveMarket(MarketType::Cfd);

    for (int i = 0; i < 4; ++i)
    {
        placeThroughFlow(Side::Buy, "member" + std::to_string(i), 4000.0);
    }
    ASSERT_EQ(4u, m_venue->openPositionCount());

    const auto fifth = placeThroughFlowResult(Side::Buy, "member4", 4000.0);
    ASSERT_FALSE(ok(fifth));
    EXPECT_EQ(4u, m_venue->openPositionCount());

    const auto trades = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(trades)) << error(trades).message;
    EXPECT_EQ(4u, value(trades).size());
}

TEST_F(PaperEngineServicesTest, PostFillOpenFailureAdoptsVenuePosition)
{
    // The reservation approves at the reference price (4,000) but the venue
    // fills at 4,500, which exceeds the 4,200 cap. The engine book refuses to
    // open the position; it must adopt the venue leg by exchange id instead of
    // leaving a real position invisible to the risk engine (audit §4.6).
    m_riskCfg.maxPositionNotional = 4200.0;
    m_riskCfg.maxSymbolNotional = 20000.0;
    m_riskCfg.maxPositionNotionalCfd = 4200.0;
    m_riskCfg.maxOpenPositions = 5;
    buildStack();
    m_flow->setActiveMarket(MarketType::Cfd);

    m_price = 4500.0; // the fill mark
    execution::OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 1000.0;
    req.quanto_multiplier = 100.0;
    req.client_order_id = "xau_team:adopt:000001";
    req.attribution = "xau_team:xau_supertrend_1m:000002";
    req.reference_price = 4000.0; // what the risk gate reserved against

    const auto placed = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(placed)) << error(placed).message;

    ASSERT_EQ(1u, m_venue->openPositionCount());
    const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
    ASSERT_EQ(1u, positions.size());
    // The adopted position carries the venue's id (order ids and position ids
    // share the venue sequence, so the first position is pp-2, not pp-1).
    const auto venue_rows = m_venue->openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, venue_rows.size());
    EXPECT_EQ(venue_rows[0].exchange_position_id,
              positions[0].exchange_position_id);
    EXPECT_FALSE(positions[0].exchange_position_id.empty());
    EXPECT_DOUBLE_EQ(4500.0, positions[0].entry_price);
    // The adoption path keeps the order's display provenance: the dashboard
    // still names the strategy that opened this real leg. strategy_id stays
    // empty, exactly like every exchange-imported entry.
    EXPECT_TRUE(positions[0].strategy_id.empty());
    EXPECT_EQ("xau_team:xau_supertrend_1m:000002",
              positions[0].attribution);
}

TEST_F(PaperEngineServicesTest, MirrorEntryRowRecordsTheSourceStrategy)
{
    // The account mirror's real order carries client_order_id
    // "sim_mirror:<id>" (its reconciliation key) and names the source
    // strategy in attribution. The entry trade row must record the source
    // strategy — the dashboard history attributes a round trip from its
    // entry leg.
    m_flow->setActiveMarket(MarketType::Cfd);
    const auto placed = placeThroughFlowResult(
        Side::Buy, "sim_mirror:XAUUSD_Buy_9", 3621.38,
        "xau_team:xau_supertrend_1m:000002");
    ASSERT_TRUE(ok(placed)) << error(placed).message;

    const auto rows = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(rows));
    bool seen = false;
    for (const auto &row : value(rows))
    {
        if ("sim_mirror:XAUUSD_Buy_9" == row.client_order_id)
        {
            seen = true;
            EXPECT_EQ("xau_team:xau_supertrend_1m:000002",
                      row.strategy_name);
            // Requirement #27: the live opening origin is stamped as recorded
            // provenance — keyed on the source strategy, not sim_mirror.
            EXPECT_EQ("strategy", row.attribution_class);
            EXPECT_EQ("xau_team:xau_supertrend_1m", row.attribution_key);
        }
    }
    EXPECT_TRUE(seen) << "entry row was not recorded";
}

TEST_F(PaperEngineServicesTest, TradeHistoryReturnsNewestPageAndTimeFilter)
{
    // Audit 2026-11-27 §4.4: get_trade_history iterated rbegin() over a
    // DESC result, returning the OLDEST page, and had no time window. Three
    // rows one second apart pin both behaviours.
    const auto base = Timestamp::clock::now();
    for (int i = 0; i < 3; ++i)
    {
        execution::ExecutionReport report;
        report.order_id = "hist-" + std::to_string(i);
        report.client_order_id = "hist-client-" + std::to_string(i);
        report.symbol = "XAUUSD";
        report.side = Side::Buy;
        report.type = OrderType::Market;
        report.requested_qty = 0.01;
        report.filled_qty = 0.01;
        report.avg_fill_price = 4000.0 + i;
        report.fees = 0.06;
        report.submit_time = base + std::chrono::seconds(i);
        report.fill_time = report.submit_time;
        report.final_status = OrderStatus::Filled;
        report.exchange_position_id = "pp-hist-" + std::to_string(i);
        m_flow->recordExternalClose(report,
                                    static_cast<double>(i),
                                    MarketType::Cfd, 1000.0, 100.0);
    }

    const auto page = m_services->tradeHistory(nlohmann::json{ { "limit", 2 } });
    ASSERT_TRUE(ok(page)) << error(page).message;
    const auto &rows = value(page).at("rows");
    ASSERT_EQ(2u, rows.size());
    EXPECT_EQ("hist-2", rows[0].at("order_id"));
    EXPECT_EQ("hist-1", rows[1].at("order_id"));
    EXPECT_EQ("pp-hist-2", rows[0].at("exchange_position_id"));
    EXPECT_EQ(0, rows[0].at("epoch"));
    // The leverage captured on the trade row must survive into the history
    // reply so the client can show "0.01 ×1000" per round trip.
    EXPECT_DOUBLE_EQ(1000.0, rows[0].at("leverage").get<double>());
    EXPECT_DOUBLE_EQ(1000.0, rows[1].at("leverage").get<double>());
    // Contract size must survive too: the client derives the base amount
    // (qty × quanto) so the price move and the PnL reconcile.
    EXPECT_DOUBLE_EQ(100.0,
                     rows[0].at("quanto_multiplier").get<double>());

    // Summary: gross PnL 0 + 1 + 2 across the three matched fills, fees
    // 3 × 0.06, net = gross - fees. A smaller page must not change it.
    const auto &summary = value(page).at("summary");
    EXPECT_DOUBLE_EQ(3.0, summary.at("gross_pnl").get<double>());
    EXPECT_DOUBLE_EQ(0.18, summary.at("fees").get<double>());
    EXPECT_DOUBLE_EQ(2.82, summary.at("net_pnl").get<double>());

    // Time window around the middle row: only it is returned.
    const auto middle_ns = std::chrono::duration_cast<std::chrono::milliseconds>(
                               (base + std::chrono::seconds(1)).time_since_epoch())
                               .count();
    const auto window = m_services->tradeHistory(nlohmann::json{
        { "from_ms", middle_ns - 1 },
        { "to_ms", middle_ns + 1 },
    });
    ASSERT_TRUE(ok(window)) << error(window).message;
    const auto &window_rows = value(window).at("rows");
    ASSERT_EQ(1u, window_rows.size());
    EXPECT_EQ("hist-1", window_rows[0].at("order_id"));
}

TEST_F(PaperEngineServicesTest, TradeHistoryWindowKeepsRoundTripFeesAndLegs)
{
    // A round trip opened before the window and closed inside it: the entry
    // fee (0.06) and the full realised PnL belong to the close day, and the
    // entry leg must ride with the exit so the client folds them into one
    // closed round trip instead of an orphan close with a zero fee.
    const auto base = Timestamp::clock::now();

    execution::ExecutionReport entry;
    entry.order_id = "trip-entry-1";
    entry.client_order_id = "trip-client-1";
    entry.symbol = "XAUUSD";
    entry.side = Side::Buy;
    entry.type = OrderType::Market;
    entry.requested_qty = 0.01;
    entry.filled_qty = 0.01;
    entry.avg_fill_price = 4000.0;
    entry.fees = 0.06;
    entry.submit_time = base;
    entry.fill_time = base;
    entry.final_status = OrderStatus::Filled;
    entry.exchange_position_id = "pp-trip-1";
    m_flow->recordExternalClose(entry, 0.0, MarketType::Cfd, 1000.0, 100.0);

    execution::ExecutionReport exit;
    exit.order_id = "ext_close_pp-trip-1";
    exit.client_order_id = "ext_close_pp-trip-1";
    exit.symbol = "XAUUSD";
    exit.side = Side::Sell;
    exit.type = OrderType::Market;
    exit.requested_qty = 0.01;
    exit.filled_qty = 0.01;
    exit.avg_fill_price = 4003.0;
    exit.fees = 0.0;
    exit.submit_time = base + std::chrono::hours(1);
    exit.fill_time = exit.submit_time;
    exit.final_status = OrderStatus::Filled;
    exit.exchange_position_id = "pp-trip-1";
    m_flow->recordExternalClose(exit, 3.0, MarketType::Cfd, 1000.0, 100.0);

    // Window around only the exit (the entry is one hour earlier).
    const auto exit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             exit.fill_time.time_since_epoch())
                             .count();
    const auto window = m_services->tradeHistory(nlohmann::json{
        { "from_ms", exit_ms - 1000 },
        { "to_ms", exit_ms + 1000 },
    });
    ASSERT_TRUE(ok(window)) << error(window).message;
    const auto &payload = value(window);

    const auto &summary = payload.at("summary");
    EXPECT_DOUBLE_EQ(3.0, summary.at("gross_pnl").get<double>());
    EXPECT_DOUBLE_EQ(0.06, summary.at("fees").get<double>());
    EXPECT_DOUBLE_EQ(2.94, summary.at("net_pnl").get<double>());
    EXPECT_EQ(1, summary.at("wins").get<int>());
    EXPECT_DOUBLE_EQ(1.0, summary.at("win_rate").get<double>());
    // Window-row counts stay fill-based for the page header.
    EXPECT_EQ(1, summary.at("count").get<int>());
    EXPECT_EQ(1, summary.at("filled").get<int>());

    // The entry leg comes back with the exit so the client's merge sees a
    // closed pair, newest first.
    const auto &rows = payload.at("rows");
    ASSERT_EQ(2u, rows.size());
    EXPECT_EQ("ext_close_pp-trip-1", rows[0].at("order_id"));
    EXPECT_EQ("trip-entry-1", rows[1].at("order_id"));
}

TEST_F(PaperEngineServicesTest, TradeHistoryAttributionReconcilesToDb)
{
    // Requirement #27: every closed trip attributed once through the real
    // writer paths (strategy mirror, strategy signal with empty client id,
    // manual one-shot, duplicate-exit group) + an open trip + a cancelled
    // row; strategy + manual == closed == DB net to the cent.
    m_flow->setActiveMarket(MarketType::Cfd);

    const auto close_position = [this](const std::string &position_id,
                                       double mark)
    {
        m_price = mark;
        const auto closed = m_services->closePosition(
            nlohmann::json{ { "position_id", position_id } });
        ASSERT_TRUE(ok(closed)) << (ok(closed) ? "" : error(closed).message);
    };

    // Strategy round trip 1 (account mirror: source strategy in attribution).
    auto first = placeThroughFlowResult(
        Side::Buy, "sim_mirror:XAUUSD_Buy_1", 3621.38,
        "xau_team:supertrend_1m:000002");
    ASSERT_TRUE(ok(first)) << error(first).message;
    {
        const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
        ASSERT_EQ(1u, positions.size());
        close_position(positions[0].position_id, 3625.15);
    }
    // Strategy round trip 2 (short).
    auto second = placeThroughFlowResult(
        Side::Sell, "sim_mirror:XAUUSD_Sell_2", 3630.0,
        "xau_team:bouncy_1m:000003");
    ASSERT_TRUE(ok(second)) << error(second).message;
    {
        const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
        ASSERT_EQ(1u, positions.size());
        close_position(positions[0].position_id, 3628.0);
    }
    // Manual one-shot round trip (no client id, no attribution).
    auto manual = placeThroughFlowResult(Side::Buy, "", 3640.0);
    ASSERT_TRUE(ok(manual)) << error(manual).message;
    {
        const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
        ASSERT_EQ(1u, positions.size());
        close_position(positions[0].position_id, 3638.0);
    }
    // CFD signal fill: empty client_order_id, strategy attribution only. The
    // legacy origin label says manual, but recorded provenance keeps strategy
    // (recon-27 R2).
    auto signal = placeThroughFlowResult(Side::Buy, "", 3660.0,
                                         "xau_team:cfd_signal:000005");
    ASSERT_TRUE(ok(signal)) << error(signal).message;
    {
        const auto positions = m_positionMgr->getPositionsBySymbol("XAUUSD");
        ASSERT_EQ(1u, positions.size());
        EXPECT_EQ("manual", positions[0].origin);
        EXPECT_EQ("xau_team:cfd_signal:000005", positions[0].attribution);
        close_position(positions[0].position_id, 3661.0);
    }
    // Open strategy trip left open (fees only, negative net).
    auto open = placeThroughFlowResult(
        Side::Buy, "xau_team:xau_open:000004", 3650.0,
        "xau_team:xau_open:000004");
    ASSERT_TRUE(ok(open)) << error(open).message;

    // Duplicate-exit mirror group recorded through the shared recorder path.
    auto record = [this](const std::string &order_id, const std::string &client,
                         Side side, double qty, double price, double pnl,
                         double fees, const std::string &pos_id,
                         const std::string &cls, const std::string &key,
                         Timestamp at)
    {
        execution::ExecutionReport r;
        r.order_id = order_id;
        r.client_order_id = client;
        r.symbol = "XAUUSD";
        r.side = side;
        r.type = OrderType::Market;
        r.requested_qty = qty;
        r.filled_qty = qty;
        r.avg_fill_price = price;
        r.submit_mid_price = price;
        r.fees = fees;
        r.submit_time = at;
        r.fill_time = at;
        r.final_status = OrderStatus::Filled;
        r.exchange_position_id = pos_id;
        const auto res = m_recorder->recordTrade(
            r, pnl, key.empty() ? client : key, MarketType::Cfd, 1000.0,
            100.0, {}, cls, key);
        ASSERT_TRUE(ok(res)) << (ok(res) ? "" : error(res).message);
    };
    const Timestamp dup_base =
        Timestamp::clock::now() + std::chrono::seconds(5);
    record("dup-entry", "sim_mirror:XAUUSD_Buy_9", Side::Buy, 0.01, 4000.0,
           0.0, 0.054, "pp-dup", "strategy", "xau_team:supertrend_1m",
           dup_base);
    record("paper_exit_pp-dup_1", "xau_team:supertrend_1m:000002",
           Side::Sell, 0.01, 4004.27, 4.27, 0.0, "pp-dup", "strategy",
           "xau_team:supertrend_1m", dup_base + std::chrono::seconds(1));
    // Duplicate exit carries a contradicting recorded manual stamp: the
    // entry's recorded strategy provenance still decides the whole trip.
    record("ext_close_pp-dup", "ext_close_pp-dup", Side::Sell, 0.01, 4000.0,
           0.0, 0.0, "pp-dup", "manual", "manual",
           dup_base + std::chrono::seconds(2));

    // Cancelled row with non-zero pnl/fees: excluded from every sum.
    {
        execution::ExecutionReport cancel;
        cancel.order_id = "cancel-attr-1";
        cancel.client_order_id = "xau_team:cancelled:000017";
        cancel.symbol = "XAUUSD";
        cancel.side = Side::Buy;
        cancel.type = OrderType::Market;
        cancel.requested_qty = 0.01;
        cancel.filled_qty = 0.01;
        cancel.avg_fill_price = 4000.0;
        cancel.fees = 1.0;
        cancel.final_status = OrderStatus::Cancelled;
        cancel.submit_time = dup_base + std::chrono::seconds(3);
        cancel.fill_time = cancel.submit_time;
        cancel.exchange_position_id = "pp-cancel-attr";
        const auto res = m_recorder->recordTrade(
            cancel, 5.0, "xau_team:cancelled:000017", MarketType::Cfd,
            1000.0, 100.0, {}, "strategy", "xau_team:cancelled");
        ASSERT_TRUE(ok(res)) << (ok(res) ? "" : error(res).message);
    }

    // Raw SQL DB side from a separate read-only connection.
    int db_rows = 0;
    int db_filled = 0;
    double db_gross = 0.0;
    double db_fees = 0.0;
    {
        SQLite::Database db(m_dbPath, SQLite::OPEN_READONLY);
        SQLite::Statement stmt(db,
            "SELECT COUNT(*), "
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN 1 ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN pnl ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN fees ELSE 0 END),0) "
            "FROM trades");
        ASSERT_TRUE(stmt.executeStep());
        db_rows = stmt.getColumn(0).getInt();
        db_filled = stmt.getColumn(1).getInt();
        db_gross = stmt.getColumn(2).getDouble();
        db_fees = stmt.getColumn(3).getDouble();
    }
    const double db_net = db_gross - db_fees;

    const auto reply = m_services->tradeHistory(nlohmann::json::object());
    ASSERT_TRUE(ok(reply)) << error(reply).message;
    const auto &payload = value(reply);
    const auto &summary = payload.at("summary");
    const auto &attr = payload.at("attribution");
    const auto &totals = attr.at("totals");
    const auto &rec = attr.at("reconciliation");

    // DB identity: attribution sums == raw DB rows == summary net.
    EXPECT_EQ(db_rows, totals.at("rows").get<int>());
    EXPECT_EQ(db_filled, totals.at("filled_rows").get<int>());
    EXPECT_NEAR(db_gross, totals.at("gross").get<double>(), 1e-6);
    EXPECT_NEAR(db_fees, totals.at("fees").get<double>(), 1e-6);
    EXPECT_NEAR(db_net, totals.at("net").get<double>(), 1e-6);
    EXPECT_NEAR(db_net, rec.at("db").at("net").get<double>(), 1e-6);
    EXPECT_TRUE(rec.at("ok").get<bool>());
    EXPECT_NEAR(0.0, rec.at("residual_usd").get<double>(), 1e-6);
    EXPECT_NEAR(0.0, rec.at("db").at("net").get<double>()
                          - rec.at("attributed").at("net").get<double>(), 1e-6);
    EXPECT_NEAR(db_net, summary.at("net_pnl").get<double>(), 1e-6);
    EXPECT_TRUE(summary.at("reconciliation_ok").get<bool>());
    EXPECT_NEAR(0.0, summary.at("residual_usd").get<double>(), 1e-6);

    // Partition: strategy + manual == closed; closed + open == total.
    EXPECT_EQ(6, totals.at("trips").get<int>());
    EXPECT_EQ(5, totals.at("closed_trips").get<int>());
    EXPECT_EQ(1, totals.at("open_trips").get<int>());
    EXPECT_EQ(4, summary.at("strategy_trips").get<int>());
    EXPECT_EQ(1, summary.at("manual_trips").get<int>());
    EXPECT_NEAR(summary.at("closed_net").get<double>(),
                summary.at("strategy_net").get<double>()
                    + summary.at("manual_net").get<double>(),
                1e-9);
    EXPECT_NEAR(summary.at("net_pnl").get<double>(),
                summary.at("closed_net").get<double>()
                    + summary.at("open_net").get<double>(),
                1e-9);
    // The duplicated mirror group contributes +4.216 to the strategy net.
    EXPECT_GT(summary.at("strategy_net").get<double>(), 4.0);
    EXPECT_LT(summary.at("manual_net").get<double>(), 0.0);

    double class_net = 0.0;
    for (const auto &bucket : attr.at("by_class"))
    {
        class_net += bucket.at("net").get<double>();
    }
    EXPECT_NEAR(summary.at("closed_net").get<double>(), class_net, 1e-9);
    double strategy_net = 0.0;
    for (const auto &bucket : attr.at("by_strategy"))
    {
        strategy_net += bucket.at("net").get<double>();
    }
    EXPECT_NEAR(summary.at("strategy_net").get<double>(), strategy_net, 1e-9);
    double day_net = 0.0;
    for (const auto &day : attr.at("by_day"))
    {
        EXPECT_NEAR(day.at("strategyNet").get<double>()
                        + day.at("manualNet").get<double>(),
                    day.at("net").get<double>(), 1e-9);
        day_net += day.at("net").get<double>();
    }
    EXPECT_NEAR(summary.at("closed_net").get<double>(), day_net, 1e-9);

    // Per-row fields: the duplicate group's entry and duplicate exit share
    // the full-table trip class/key/status.
    const auto &rows = payload.at("rows");
    bool saw_dup_entry = false;
    bool saw_dup_exit = false;
    bool saw_cancelled = false;
    for (const auto &row : rows)
    {
        EXPECT_TRUE(row.contains("attribution_class"));
        EXPECT_TRUE(row.contains("attribution_key"));
        EXPECT_TRUE(row.contains("trip_key"));
        EXPECT_TRUE(row.contains("trip_status"));
        const std::string order_id = row.at("order_id").get<std::string>();
        if ("cancel-attr-1" == order_id)
        {
            saw_cancelled = true;
            EXPECT_EQ("non_filled", row.at("trip_status").get<std::string>());
            EXPECT_EQ(0, row.at("trip_legs").get<int>());
        }
        if ("dup-entry" == order_id || "ext_close_pp-dup" == order_id)
        {
            (("dup-entry" == order_id) ? saw_dup_entry : saw_dup_exit) = true;
            EXPECT_EQ("strategy",
                      row.at("attribution_class").get<std::string>());
            EXPECT_EQ("xau_team:supertrend_1m",
                      row.at("attribution_key").get<std::string>());
            EXPECT_EQ("closed", row.at("trip_status").get<std::string>());
            EXPECT_EQ(3, row.at("trip_legs").get<int>());
            EXPECT_NEAR(4.216, row.at("trip_net").get<double>(), 1e-9);
        }
    }
    EXPECT_TRUE(saw_dup_entry);
    EXPECT_TRUE(saw_dup_exit);
    EXPECT_TRUE(saw_cancelled);

    // Recorded provenance on the real writer rows (manual one-shot, mirror
    // source strategy, CFD signal with empty client id, open strategy).
    const auto stored = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(stored));
    bool saw_manual_entry = false;
    bool saw_mirror_entry = false;
    bool saw_signal_entry = false;
    bool saw_open_entry = false;
    for (const auto &row : value(stored))
    {
        if ("filled" != row.final_status)
        {
            continue;
        }
        if ("manual" == row.attribution_class)
        {
            saw_manual_entry = true;
            EXPECT_EQ("manual", row.attribution_key);
        }
        if ("xau_team:supertrend_1m" == row.attribution_key
            && row.client_order_id.starts_with("sim_mirror:"))
        {
            saw_mirror_entry = true;
            EXPECT_EQ("strategy", row.attribution_class);
        }
        if ("xau_team:cfd_signal" == row.attribution_key)
        {
            saw_signal_entry = true;
            EXPECT_EQ("strategy", row.attribution_class);
            if (row.order_id.starts_with("paper-cfd-"))
            {
                EXPECT_TRUE(
                    row.strategy_name.starts_with("xau_team:cfd_signal"));
            }
        }
        if ("xau_team:xau_open" == row.attribution_key)
        {
            saw_open_entry = true;
            EXPECT_EQ("strategy", row.attribution_class);
        }
    }
    EXPECT_TRUE(saw_manual_entry);
    EXPECT_TRUE(saw_mirror_entry);
    EXPECT_TRUE(saw_signal_entry);
    EXPECT_TRUE(saw_open_entry);
}

TEST_F(PaperEngineServicesTest, TradeHistoryAttributionWindowOpenAndAmbiguous)
{
    // Window scope: a trip belongs to its close-else-entry day; an entry
    // outside the window rides with its exit. Ambiguous legacy rows are
    // surfaced, open trips counted separately, cancelled rows never summed.
    const Timestamp base{ std::chrono::milliseconds(1797739200000LL) }; // 2026-12-20 12:00 CST
    const auto ms = [](Timestamp t)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   t.time_since_epoch())
            .count();
    };
    const auto report_for = [](const std::string &order_id,
                               const std::string &client, Side side, double qty,
                               double price, double pnl, double fees,
                               const std::string &pos_id, Timestamp at,
                               OrderStatus status = OrderStatus::Filled)
    {
        execution::ExecutionReport r;
        r.order_id = order_id;
        r.client_order_id = client;
        r.symbol = "XAUUSD";
        r.side = side;
        r.type = OrderType::Market;
        r.requested_qty = qty;
        r.filled_qty = qty;
        r.avg_fill_price = price;
        r.submit_mid_price = price;
        r.fees = fees;
        r.submit_time = at;
        r.fill_time = at;
        r.final_status = status;
        r.exchange_position_id = pos_id;
        return r;
    };

    // Strategy trip: entry one hour BEFORE the window, exit inside it.
    {
        auto entry = report_for("win-entry", "xau_team:alpha:000001",
                                Side::Buy, 0.01, 4000.0, 0.0, 0.06,
                                "pp-win-1", base - std::chrono::hours(1));
        ASSERT_TRUE(ok(m_recorder->recordTrade(
            entry, 0.0, "xau_team:alpha:000001", MarketType::Cfd, 1000.0,
            100.0, {}, "strategy", "xau_team:alpha")));
        auto exit = report_for("ext_close_pp-win-1", "ext_close_pp-win-1",
                               Side::Sell, 0.01, 4002.0, 2.0, 0.0,
                               "pp-win-1", base);
        m_flow->recordExternalClose(exit, 2.0, MarketType::Cfd, 1000.0, 100.0,
                                    /*price_estimated=*/false, "strategy",
                                    "xau_team:alpha");
    }
    // Manual app pair entirely inside the window (inferred by the shared
    // recordExternalClose path: ext_open_ entry + ext_close_ exit).
    {
        auto entry = report_for("ext_open_pp-win-2", "ext_close_pp-win-2",
                                Side::Sell, 0.01, 4000.0, 0.0, 0.0,
                                "pp-win-2", base);
        m_flow->recordExternalClose(entry, 0.0, MarketType::Cfd, 1000.0,
                                    100.0, false);
        auto exit = report_for("ext_close_pp-win-2", "ext_close_pp-win-2",
                               Side::Buy, 0.01, 4001.0, -1.0, 0.06,
                               "pp-win-2", base + std::chrono::seconds(1));
        m_flow->recordExternalClose(exit, -1.0, MarketType::Cfd, 1000.0,
                                    100.0, false);
    }
    // Ambiguous legacy orphan close_ (empty v5 provenance, untagged).
    {
        auto orphan = report_for("close_pp-win-3", "close_pp-win-3",
                                 Side::Sell, 0.01, 4000.0, -0.20, 0.0,
                                 "pp-win-3", base + std::chrono::seconds(2));
        ASSERT_TRUE(ok(m_recorder->recordTrade(
            orphan, -0.20, "close_pp-win-3", MarketType::Cfd, 1000.0,
            100.0)));
    }
    // Open strategy entry inside the window.
    {
        auto open = report_for("open-pp-win-4", "xau_team:xau_open:000004",
                               Side::Buy, 0.01, 4000.0, 0.0, 0.06,
                               "pp-win-4", base + std::chrono::seconds(3));
        ASSERT_TRUE(ok(m_recorder->recordTrade(
            open, 0.0, "xau_team:xau_open:000004", MarketType::Cfd, 1000.0,
            100.0, {}, "strategy", "xau_team:xau_open")));
    }
    // Cancelled row inside the window.
    {
        auto cancel = report_for("cancel-win-5", "xau_team:cancelled:1",
                                 Side::Buy, 0.01, 4000.0, 3.0, 0.50,
                                 "pp-win-5", base + std::chrono::seconds(4),
                                 OrderStatus::Cancelled);
        ASSERT_TRUE(ok(m_recorder->recordTrade(
            cancel, 3.0, "xau_team:cancelled:1", MarketType::Cfd, 1000.0,
            100.0, {}, "strategy", "xau_team:cancelled")));
    }

    const auto window = m_services->tradeHistory(nlohmann::json{
        { "from_ms", ms(base) - 1000 },
        { "to_ms", ms(base) + 10000 },
    });
    ASSERT_TRUE(ok(window)) << error(window).message;
    const auto &payload = value(window);
    const auto &summary = payload.at("summary");
    const auto &attr = payload.at("attribution");
    const auto &totals = attr.at("totals");
    const auto &rec = attr.at("reconciliation");

    // Summary scope: fills whose own timestamp is in the window (incl. cancel).
    EXPECT_EQ(6, summary.at("count").get<int>());
    EXPECT_EQ(5, summary.at("filled").get<int>());
    // Trip scope: the entry that opened before the window rides with its exit.
    EXPECT_EQ(4, totals.at("trips").get<int>());
    EXPECT_EQ(3, totals.at("closed_trips").get<int>());
    EXPECT_EQ(1, totals.at("open_trips").get<int>());
    EXPECT_EQ(6, totals.at("filled_rows").get<int>());
    EXPECT_EQ(1, totals.at("non_filled_rows").get<int>());
    EXPECT_EQ(7, totals.at("rows").get<int>());
    // 1.94 (strategy) + (-1.06) (manual) + (-0.20) (ambiguous) + (-0.06) open
    EXPECT_NEAR(0.80, totals.at("closed_gross").get<double>(), 1e-9);
    EXPECT_NEAR(0.12, totals.at("closed_fees").get<double>(), 1e-9);
    EXPECT_NEAR(0.68, totals.at("closed_net").get<double>(), 1e-9);
    EXPECT_NEAR(-0.06, totals.at("open_net").get<double>(), 1e-9);
    EXPECT_NEAR(0.62, totals.at("net").get<double>(), 1e-9);
    EXPECT_NEAR(1.74, summary.at("strategy_net").get<double>(), 1e-9);
    EXPECT_NEAR(-1.06, summary.at("manual_net").get<double>(), 1e-9);
    EXPECT_NEAR(summary.at("closed_net").get<double>(),
                summary.at("strategy_net").get<double>()
                    + summary.at("manual_net").get<double>(),
                1e-9);
    EXPECT_EQ(1, summary.at("ambiguous_trips").get<int>());
    EXPECT_NEAR(-0.20, summary.at("ambiguous_net").get<double>(), 1e-9);
    EXPECT_TRUE(rec.at("ok").get<bool>());
    EXPECT_NEAR(0.0, rec.at("residual_usd").get<double>(), 1e-9);
    EXPECT_NEAR(totals.at("net").get<double>(),
                rec.at("db").at("net").get<double>(), 1e-9);
    ASSERT_EQ(1u, attr.at("by_day").size());
    const auto &day = attr.at("by_day").at(0);
    EXPECT_EQ("2026-12-20", day.at("dateKey").get<std::string>());
    EXPECT_EQ(3, day.at("trips").get<int>());
    EXPECT_EQ(1, day.at("open").get<int>());
    EXPECT_NEAR(1.74, day.at("strategyNet").get<double>(), 1e-9);
    EXPECT_NEAR(-1.06, day.at("manualNet").get<double>(), 1e-9);
    EXPECT_NEAR(0.68, day.at("net").get<double>(), 1e-9);
    EXPECT_NEAR(0.06, day.at("openFees").get<double>(), 1e-9);
    EXPECT_NEAR(-0.20, day.at("ambiguousNet").get<double>(), 1e-9);

    // Page rows: all six legs of the four window trips, including the entry
    // that opened before the window (cancelled row is not part of a trip).
    const auto &rows = payload.at("rows");
    ASSERT_EQ(6u, rows.size());
    bool saw_off_window_entry = false;
    bool saw_ambiguous = false;
    bool saw_manual_entry = false;
    for (const auto &row : rows)
    {
        const std::string order_id = row.at("order_id").get<std::string>();
        if ("win-entry" == order_id)
        {
            saw_off_window_entry = true;
            EXPECT_EQ("strategy",
                      row.at("attribution_class").get<std::string>());
            EXPECT_EQ("xau_team:alpha",
                      row.at("attribution_key").get<std::string>());
            EXPECT_EQ("closed", row.at("trip_status").get<std::string>());
            EXPECT_EQ("pp-win-1", row.at("trip_key").get<std::string>());
            EXPECT_NEAR(1.94, row.at("trip_net").get<double>(), 1e-9);
        }
        if ("close_pp-win-3" == order_id)
        {
            saw_ambiguous = true;
            EXPECT_TRUE(row.at("attribution_ambiguous").get<bool>());
            EXPECT_EQ("strategy",
                      row.at("attribution_class").get<std::string>());
            EXPECT_EQ("unattributed",
                      row.at("attribution_key").get<std::string>());
        }
        if ("ext_open_pp-win-2" == order_id)
        {
            saw_manual_entry = true;
            EXPECT_EQ("manual",
                      row.at("attribution_class").get<std::string>());
            EXPECT_EQ("manual",
                      row.at("attribution_key").get<std::string>());
        }
    }
    EXPECT_TRUE(saw_off_window_entry);
    EXPECT_TRUE(saw_ambiguous);
    EXPECT_TRUE(saw_manual_entry);

    // The shared record path stamped the manual pair at write time; the
    // ambiguous legacy row kept its empty provenance.
    const auto stored = m_recorder->getTrades("XAUUSD");
    ASSERT_TRUE(ok(stored));
    bool checked_manual_entry = false;
    bool checked_legacy = false;
    for (const auto &row : value(stored))
    {
        if ("ext_open_pp-win-2" == row.order_id)
        {
            checked_manual_entry = true;
            EXPECT_EQ("manual", row.attribution_class);
            EXPECT_EQ("manual", row.attribution_key);
        }
        if ("ext_close_pp-win-2" == row.order_id)
        {
            EXPECT_EQ("manual", row.attribution_class);
            EXPECT_EQ("manual", row.attribution_key);
        }
        if ("close_pp-win-3" == row.order_id)
        {
            checked_legacy = true;
            EXPECT_EQ("", row.attribution_class);
            EXPECT_EQ("", row.attribution_key);
        }
    }
    EXPECT_TRUE(checked_manual_entry);
    EXPECT_TRUE(checked_legacy);
}

TEST_F(PaperEngineServicesTest, TradeHistoryAttributionPageLimitKeepsFullScope)
{
    // A small page must not change the attribution/reconciliation scope:
    // summary + attribution always cover the full effective window, and the
    // market_type filter narrows both sides consistently.
    const Timestamp base{ std::chrono::milliseconds(1797739200000LL) }; // 2026-12-20 12:00 CST
    const auto record = [this, base](
                            const std::string &order_id,
                            const std::string &client, Side side, double qty,
                            double price, double pnl, double fees,
                            const std::string &pos_id, const std::string &cls,
                            const std::string &key, int seconds,
                            MarketType market = MarketType::Cfd)
    {
        execution::ExecutionReport r;
        r.order_id = order_id;
        r.client_order_id = client;
        r.symbol = "XAUUSD";
        r.side = side;
        r.type = OrderType::Market;
        r.requested_qty = qty;
        r.filled_qty = qty;
        r.avg_fill_price = price;
        r.submit_mid_price = price;
        r.fees = fees;
        r.fill_time = base + std::chrono::seconds(seconds);
        r.submit_time = r.fill_time;
        r.final_status = OrderStatus::Filled;
        r.exchange_position_id = pos_id;
        const auto res = m_recorder->recordTrade(
            r, pnl, key.empty() ? order_id : key, market,
            MarketType::Cfd == market ? 1000.0 : 200.0,
            MarketType::Cfd == market ? 100.0 : 1.0, {}, cls, key);
        ASSERT_TRUE(ok(res)) << (ok(res) ? "" : error(res).message);
    };

    // A: strategy +0.94, B: manual -0.56, C: strategy +0.19, D: open -0.06,
    // E: strategy futures +0.48.
    record("page-a-e", "xau_team:alpha:1", Side::Buy, 0.01, 4000.0, 0.0,
           0.06, "pp-a", "strategy", "xau_team:alpha", 0);
    record("paper_exit_pp-a_1", "xau_team:alpha:1", Side::Sell, 0.01, 4001.0,
           1.0, 0.0, "pp-a", "strategy", "xau_team:alpha", 1);
    record("ext_open_pp-b", "ext_close_pp-b", Side::Sell, 0.01, 4000.0, 0.0,
           0.0, "pp-b", "manual", "manual", 2);
    record("ext_close_pp-b", "ext_close_pp-b", Side::Buy, 0.01, 4001.0, -0.5,
           0.06, "pp-b", "manual", "manual", 3);
    record("page-c-e", "xau_team:beta:1", Side::Buy, 0.01, 4000.0, 0.0, 0.06,
           "pp-c", "strategy", "xau_team:beta", 4);
    record("paper_exit_pp-c_1", "xau_team:beta:1", Side::Sell, 0.01, 4000.25,
           0.25, 0.0, "pp-c", "strategy", "xau_team:beta", 5);
    record("page-d-e", "xau_team:alpha:2", Side::Buy, 0.01, 4000.0, 0.0, 0.06,
           "pp-d", "strategy", "xau_team:alpha", 6);
    record("page-e-e", "xau_team:eps:1", Side::Buy, 0.01, 4000.0, 0.0, 0.02,
           "pp-e", "strategy", "xau_team:eps", 7, MarketType::Futures);
    record("paper_exit_pp-e_1", "xau_team:eps:1", Side::Sell, 0.01, 4000.5,
           0.50, 0.0, "pp-e", "strategy", "xau_team:eps", 8,
           MarketType::Futures);

    const auto paged = m_services->tradeHistory(nlohmann::json{ { "limit", 1 } });
    ASSERT_TRUE(ok(paged)) << error(paged).message;
    const auto &payload = value(paged);
    const auto &summary = payload.at("summary");
    const auto &attr = payload.at("attribution");
    const auto &totals = attr.at("totals");
    const auto &rec = attr.at("reconciliation");
    // Page is one row (the newest fill), yet the scope is the full table.
    ASSERT_EQ(1u, payload.at("rows").size());
    EXPECT_EQ("paper_exit_pp-e_1",
              payload.at("rows")[0].at("order_id").get<std::string>());
    EXPECT_EQ("strategy",
              payload.at("rows")[0].at("attribution_class").get<std::string>());
    EXPECT_EQ(2, payload.at("rows")[0].at("trip_legs").get<int>());
    EXPECT_NEAR(0.48, payload.at("rows")[0].at("trip_net").get<double>(), 1e-9);
    EXPECT_EQ(5, totals.at("trips").get<int>());
    EXPECT_EQ(4, totals.at("closed_trips").get<int>());
    EXPECT_EQ(1, totals.at("open_trips").get<int>());
    EXPECT_EQ(9, totals.at("filled_rows").get<int>());
    EXPECT_NEAR(1.25, totals.at("gross").get<double>(), 1e-9);
    EXPECT_NEAR(0.26, totals.at("fees").get<double>(), 1e-9);
    EXPECT_NEAR(0.99, totals.at("net").get<double>(), 1e-9);
    EXPECT_NEAR(1.05, totals.at("closed_net").get<double>(), 1e-9);
    EXPECT_NEAR(-0.06, totals.at("open_net").get<double>(), 1e-9);
    EXPECT_TRUE(rec.at("ok").get<bool>());
    EXPECT_NEAR(0.0, rec.at("residual_usd").get<double>(), 1e-9);
    EXPECT_NEAR(1.61, summary.at("strategy_net").get<double>(), 1e-9);
    EXPECT_NEAR(-0.56, summary.at("manual_net").get<double>(), 1e-9);
    ASSERT_EQ(3u, attr.at("by_strategy").size());

    // Independent SQL DB side for the full scope.
    {
        SQLite::Database db(m_dbPath, SQLite::OPEN_READONLY);
        SQLite::Statement stmt(db,
            "SELECT COUNT(*), "
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN pnl ELSE 0 END),0),"
            "COALESCE(SUM(CASE WHEN final_status='filled' THEN fees ELSE 0 END),0) "
            "FROM trades");
        ASSERT_TRUE(stmt.executeStep());
        EXPECT_EQ(9, stmt.getColumn(0).getInt());
        EXPECT_NEAR(1.25, stmt.getColumn(1).getDouble(), 1e-9);
        EXPECT_NEAR(0.26, stmt.getColumn(2).getDouble(), 1e-9);
    }

    // A bigger page returns the same full-scope attribution + summary.
    const auto full =
        m_services->tradeHistory(nlohmann::json{ { "limit", 100 } });
    ASSERT_TRUE(ok(full)) << error(full).message;
    EXPECT_EQ(attr, value(full).at("attribution"));
    EXPECT_EQ(summary, value(full).at("summary"));

    // market_type filter narrows both the attributed and DB sides (drops the
    // futures trip E: one closed trip, 2 rows, +0.48).
    const auto cfd = m_services->tradeHistory(nlohmann::json{
        { "limit", 1 }, { "market_type", "cfd" },
    });
    ASSERT_TRUE(ok(cfd)) << error(cfd).message;
    const auto &cfd_attr = value(cfd).at("attribution");
    const auto &cfd_totals = cfd_attr.at("totals");
    EXPECT_EQ("cfd", cfd_attr.at("scope").at("market_type").get<std::string>());
    EXPECT_EQ(4, cfd_totals.at("trips").get<int>());
    EXPECT_EQ(3, cfd_totals.at("closed_trips").get<int>());
    EXPECT_EQ(7, cfd_totals.at("filled_rows").get<int>());
    EXPECT_NEAR(0.75, cfd_totals.at("gross").get<double>(), 1e-9);
    EXPECT_NEAR(0.24, cfd_totals.at("fees").get<double>(), 1e-9);
    EXPECT_NEAR(0.51, cfd_totals.at("net").get<double>(), 1e-9);
    EXPECT_EQ(2u, cfd_attr.at("by_strategy").size());
    EXPECT_NEAR(1.13, value(cfd).at("summary").at("strategy_net").get<double>(),
                1e-9);
    EXPECT_TRUE(cfd_attr.at("reconciliation").at("ok").get<bool>());
    EXPECT_NEAR(0.0, cfd_attr.at("reconciliation").at("residual_usd").get<double>(),
                1e-9);
}

TEST_F(PaperEngineServicesTest, PaperCapitalAppliesAndMirrorsToTheJournal)
{
    const auto applied = m_services->paperCapital(nlohmann::json{
        { "leg", "cfd" },
        { "kind", "topup" },
        { "amount", 25.0 },
        { "note", "audit test" },
    });
    ASSERT_TRUE(ok(applied)) << error(applied).message;
    const auto &payload = value(applied);
    EXPECT_EQ("topup", payload["event"]["kind"]);
    EXPECT_NEAR(125.0, payload["account"]["cash_usdt"].get<double>(), 1e-9);
    EXPECT_NEAR(0.0, payload["identity_residual_usdt"].get<double>(), 1e-9);

    std::ifstream journal(m_cfg.paper.state_file + ".capital.jsonl");
    ASSERT_TRUE(journal.good());
    std::string line;
    std::getline(journal, line);
    EXPECT_NE(line.find("topup"), std::string::npos);
    EXPECT_FALSE(std::getline(journal, line)); // exactly one line

    // get_account exposes the same identity the startup check uses.
    const auto account = m_services->account(false);
    ASSERT_TRUE(account.contains("paper_ledger"));
    const auto &ledger = account["paper_ledger"];
    EXPECT_TRUE(ledger["identity_ok"].get<bool>());
    EXPECT_NEAR(125.0, ledger["legs"]["cfd"]["deposits_usdt"].get<double>(),
                1e-9);
    EXPECT_NEAR(0.0,
                ledger["legs"]["cfd"]["identity_residual_usdt"].get<double>(),
                1e-9);
    ASSERT_EQ(1u, ledger["capital_events"].size());
    EXPECT_EQ("topup", ledger["capital_events"][0]["kind"].get<std::string>());
}

TEST_F(PaperEngineServicesTest, PaperCapitalResetRequiresAFlatBook)
{
    const std::string pid = restoreVenueShort(3621.38, 0.0);
    ASSERT_EQ(1u, m_venue->openPositionCount());

    const auto refused = m_services->paperCapital(nlohmann::json{
        { "leg", "cfd" }, { "kind", "reset" }, { "amount", 100.0 } });
    ASSERT_FALSE(ok(refused));

    // Flatten the venue book, then the reset opens a new capital epoch.
    ASSERT_TRUE(ok(m_venue->closeCfdPosition(pid, 0.01, 0.01)));
    ASSERT_EQ(0u, m_venue->openPositionCount());

    const auto applied = m_services->paperCapital(nlohmann::json{
        { "leg", "cfd" }, { "kind", "reset" }, { "amount", 50.0 } });
    ASSERT_TRUE(ok(applied)) << error(applied).message;
    EXPECT_NEAR(50.0, value(applied)["account"]["cash_usdt"].get<double>(), 1e-9);
    EXPECT_NEAR(0.0, value(applied)["identity_residual_usdt"].get<double>(), 1e-9);
}

TEST_F(PaperEngineServicesTest, DuplicateExitRowIsSuppressedByOrderId)
{
    // Crash-window guarantee: replaying the same exit report after a restart
    // must not add a second row. order_id is UNIQUE, and the engine's
    // paper-exit sequence restarts at 1, so the replay collides.
    m_flow->setActiveMarket(MarketType::Cfd);
    execution::OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 1000.0;
    req.quanto_multiplier = 100.0;
    req.reference_price = 4000.0;
    req.tp_price = 4010.0; // the long's take-profit is what closes it
    const auto placed = m_flow->placeOrder(req);
    ASSERT_TRUE(ok(placed)) << error(placed).message;
    ASSERT_EQ(1u, m_venue->openPositionCount());

    m_price = 4010.0;
    m_services->tickPaperVenue(m_stamp + 1);
    // One entry row + one exit row.
    ASSERT_EQ(2u, value(m_recorder->getTrades("XAUUSD")).size());

    // Replay the same exit id the restarted engine would mint.
    execution::ExecutionReport replay;
    replay.order_id = "paper_exit_pp-2_1";
    replay.client_order_id = "xau_team:e1:000001";
    replay.symbol = "XAUUSD";
    replay.side = Side::Sell;
    replay.type = OrderType::Market;
    replay.requested_qty = 0.01;
    replay.filled_qty = 0.01;
    replay.avg_fill_price = 4010.0;
    replay.fees = 0.0;
    replay.final_status = OrderStatus::Filled;
    replay.exchange_position_id = "pp-2";
    m_flow->recordExternalClose(replay, 1.0, MarketType::Cfd, 1000.0, 100.0);

    // Still one entry + one exit: the duplicate exit row was rejected.
    EXPECT_EQ(2u, value(m_recorder->getTrades("XAUUSD")).size());
}

#endif // PULSE_ENABLE_SQLITE

// ---------------------------------------------------------------------------
// Background reconcile worker (2026-12-17)
//
// get_positions/get_orders used to run the tracker reconcile REST round
// synchronously on the control-session thread (one sample blocked 10.5 s).
// They now only schedule a throttled, single-flight round on a lazily started
// worker. These tests pin the off-thread execution, the shutdown hook, and the
// completion-stamped 3 s rate limit (the old guard stamped on early returns, so
// continuous 2 Hz polling suppressed every round after the first).
// ---------------------------------------------------------------------------

namespace
{

class CountingTracker : public execution::IOrderTracker
{
  public:
    void trackOrder(const std::string &, const Symbol &, Side, OrderType,
                    Quantity, Price, const std::string &) override
    {
    }

    [[nodiscard]] std::optional<OrderStatus>
    getStatus(const std::string &) const override
    {
        return std::nullopt;
    }

    void setCompletionCallback(CompletionCallback) override {}

    [[nodiscard]] Result<OrderStatus>
    pollOrderStatus(const std::string &) override
    {
        return OrderStatus::Pending;
    }

    void reconcileAll() override {}

    void reconcileAll(std::mutex &) override
    {
        m_thread.store(std::this_thread::get_id());
        m_calls.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] std::vector<execution::OrderSnapshot>
    activeOrders() const override
    {
        return {};
    }

    [[nodiscard]] std::vector<execution::ExecutionReport>
    recentReports(std::size_t) const override
    {
        return {};
    }

    void recordCompletedReport(const execution::ExecutionReport &) override {}

    [[nodiscard]] std::string
    resolveExchangeId(const std::string &order_id) const override
    {
        return order_id;
    }

    std::atomic<int> m_calls{ 0 };
    std::atomic<std::thread::id> m_thread{};
};

} // namespace

TEST_F(EngineServicesTest, ReconcileRunsOnWorkerThreadAndStops)
{
    CountingTracker fake;
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        m_restClient.get(), nullptr, nullptr,
        nullptr, nullptr, &fake, *m_flow, *m_board, m_restMutex,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

    const auto caller = std::this_thread::get_id();
    const auto started = std::chrono::steady_clock::now();
    (void)svc.positions();
    const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    EXPECT_LT(call_ms, 200); // scheduling must not wait for the round

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (fake.m_calls.load(std::memory_order_acquire) == 0
           && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(1, fake.m_calls.load());
    EXPECT_NE(caller, fake.m_thread.load());

    // Stopping is idempotent and prevents further rounds.
    svc.stopReconcileWorker();
    svc.stopReconcileWorker();
    (void)svc.positions();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(1, fake.m_calls.load());
}

TEST_F(EngineServicesTest, ReconcileRunsAgainAfterIntervalUnderRapidPolling)
{
    // Regression for the old early-return guard: every skipped poll pushed
    // the "last reconcile" stamp forward, so a continuous 2 Hz UI poll meant
    // no round ever ran after the first. The interval must be measured from
    // the completion of a REAL round.
    CountingTracker fake;
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        m_restClient.get(), nullptr, nullptr,
        nullptr, nullptr, &fake, *m_flow, *m_board, m_restMutex,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start
           < std::chrono::milliseconds(3400))
    {
        (void)svc.positions();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_GE(fake.m_calls.load(), 2);
    svc.stopReconcileWorker();
}

TEST_F(EngineServicesTest, NullTrackersNeverScheduleReconcile)
{
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        m_restClient.get(), nullptr, nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    EXPECT_NO_THROW((void)svc.positions());
    EXPECT_NO_THROW((void)svc.orders());
    svc.stopReconcileWorker();
}


// ---------------------------------------------------------------------------
// CFD balance snapshot cache: TTL windows, preflight log levels and the
// unchanged 30 s stale fallback / fail-closed rules (requirement #7).
// ---------------------------------------------------------------------------

namespace pulse::control
{

/// Test-only seam declared as a friend of EngineServices in
/// EngineServices.hpp. Seeding the cache directly keeps TTL/staleness tests
/// deterministic without sleeping through real 5/10/30 s windows.
struct CfdBalanceTestAccess
{
    static std::chrono::milliseconds preflightMaxAge()
    {
        return EngineServices::kCfdBalancePreflightMaxAge;
    }
    static std::chrono::milliseconds accountMaxAge()
    {
        return EngineServices::kCfdBalanceAccountMaxAge;
    }
    static std::chrono::milliseconds maxStale()
    {
        return EngineServices::kCfdBalanceMaxStale;
    }
    static std::chrono::milliseconds slowWarn()
    {
        return EngineServices::kCfdBalanceSlowWarn;
    }

    static void seed(EngineServices &services, double equity,
                     double margin_free, double margin, double unrealised_pnl,
                     std::chrono::milliseconds age)
    {
        const auto at = std::chrono::steady_clock::now() - age;
        std::lock_guard lock(services.m_cfdBalanceMutex);
        services.m_cfdBalance.equity = equity;
        services.m_cfdBalance.margin_free = margin_free;
        services.m_cfdBalance.margin = margin;
        services.m_cfdBalance.unrealised_pnl = unrealised_pnl;
        services.m_cfdBalance.at = at;
        services.m_cfdBalance.valid = true;
    }

    static void clear(EngineServices &services)
    {
        std::lock_guard lock(services.m_cfdBalanceMutex);
        services.m_cfdBalance = EngineServices::CfdBalanceSnapshot{};
    }

    static std::optional<EngineServices::CfdBalanceSnapshot> snapshot(
        const EngineServices &services, std::chrono::milliseconds max_age)
    {
        return services.cfdBalanceSnapshot(max_age);
    }

    static std::optional<EngineServices::CfdBalanceSnapshot> snapshot(
        const EngineServices &services)
    {
        return services.cfdBalanceSnapshot();
    }

    static void logPreflight(std::chrono::milliseconds lock_wait_ms,
                             std::chrono::milliseconds fetch_ms,
                             bool fetch_ok)
    {
        EngineServices::logCfdBalancePreflight(lock_wait_ms, fetch_ms,
                                               fetch_ok);
    }

    static std::optional<std::pair<double, double>> preflight(
        const EngineServices &services)
    {
        return services.cfdBalanceForPreflight();
    }
};

} // namespace pulse::control

namespace
{

/// Captures the formatted payload + level of every record reaching the
/// "control" logger while a test runs.
class CaptureSink : public spdlog::sinks::base_sink<std::mutex>
{
  public:
    struct Entry
    {
        spdlog::level::level_enum level = spdlog::level::info;
        std::string message;
    };

    std::vector<Entry> entries() const
    {
        std::lock_guard lock(m_entriesMutex);
        return m_entries;
    }

    void clear()
    {
        std::lock_guard lock(m_entriesMutex);
        m_entries.clear();
    }

  protected:
    void sink_it_(const spdlog::details::log_msg &msg) override
    {
        std::lock_guard lock(m_entriesMutex);
        m_entries.push_back(Entry{
            msg.level,
            std::string(msg.payload.data(), msg.payload.size()),
        });
    }
    void flush_() override {}

  private:
    mutable std::mutex m_entriesMutex;
    std::vector<Entry> m_entries;
};

} // namespace

class EngineServicesCfdBalanceTest : public EngineServicesTest
{
  protected:
    void SetUp() override
    {
        EngineServicesTest::SetUp();
        m_logger = pulse::logging::Logger::get("control");
        m_previousLevel = m_logger->level();
        // Let DEBUG records pass the logger's own filter; the existing sinks
        // keep their own levels (info), so only CaptureSink sees DEBUG.
        m_logger->set_level(spdlog::level::debug);
        m_sink = std::make_shared<CaptureSink>();
        m_sink->set_level(spdlog::level::trace);
        m_logger->sinks().push_back(m_sink);
    }

    void TearDown() override
    {
        if (m_logger && m_sink)
        {
            auto &sinks = m_logger->sinks();
            std::erase(sinks, m_sink);
        }
        if (m_logger)
        {
            m_logger->set_level(m_previousLevel);
        }
        m_sink.reset();
        m_logger.reset();
        EngineServicesTest::TearDown();
    }

    std::vector<CaptureSink::Entry> cfdLogs(
        const std::string &needle = "CFD balance") const
    {
        std::vector<CaptureSink::Entry> out;
        for (const auto &entry : m_sink->entries())
        {
            if (entry.message.find(needle) != std::string::npos)
            {
                out.push_back(entry);
            }
        }
        return out;
    }

    std::shared_ptr<spdlog::logger> m_logger;
    std::shared_ptr<CaptureSink> m_sink;
    spdlog::level::level_enum m_previousLevel{ spdlog::level::info };
};

TEST_F(EngineServicesCfdBalanceTest, SnapshotMaxAgeWindowsAndExpiredFailClosed)
{
    // Constants preserve the historical 5 s preflight TTL and 30 s stale
    // fallback; the account display path gets a 10 s reuse window.
    EXPECT_EQ(std::chrono::milliseconds(5000),
              CfdBalanceTestAccess::preflightMaxAge());
    EXPECT_EQ(std::chrono::milliseconds(10000),
              CfdBalanceTestAccess::accountMaxAge());
    EXPECT_EQ(std::chrono::milliseconds(30000),
              CfdBalanceTestAccess::maxStale());
    EXPECT_EQ(std::chrono::milliseconds(500),
              CfdBalanceTestAccess::slowWarn());

    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 100.0, 12.5,
                               std::chrono::milliseconds(7000));
    // 7 s is stale for the default 5 s preflight window; no REST client is
    // wired, so the expired lookup fails closed instead of reusing it.
    EXPECT_FALSE(CfdBalanceTestAccess::snapshot(svc).has_value());
    // The same snapshot is still fresh for the 10 s account display window.
    const auto display = CfdBalanceTestAccess::snapshot(
        svc, CfdBalanceTestAccess::accountMaxAge());
    ASSERT_TRUE(display.has_value());
    EXPECT_DOUBLE_EQ(1234.5, display->equity);
    EXPECT_DOUBLE_EQ(700.25, display->margin_free);
    EXPECT_DOUBLE_EQ(100.0, display->margin);
    EXPECT_DOUBLE_EQ(12.5, display->unrealised_pnl);

    // Past 10 s the display window expires too (no REST client → fail
    // closed with no snapshot).
    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 100.0, 12.5,
                               std::chrono::milliseconds(11000));
    EXPECT_FALSE(CfdBalanceTestAccess::snapshot(
                     svc, CfdBalanceTestAccess::accountMaxAge())
                     .has_value());
    EXPECT_FALSE(CfdBalanceTestAccess::snapshot(svc).has_value());
}

TEST_F(EngineServicesCfdBalanceTest, PreflightLogsDebugOnlyWhenFastAndOk)
{
    using namespace std::chrono_literals;
    m_sink->clear();
    CfdBalanceTestAccess::logPreflight(0ms, 0ms, true);
    CfdBalanceTestAccess::logPreflight(499ms, 499ms, true);
    CfdBalanceTestAccess::logPreflight(500ms, 0ms, true);
    CfdBalanceTestAccess::logPreflight(0ms, 500ms, true);
    CfdBalanceTestAccess::logPreflight(600ms, 1200ms, true);
    CfdBalanceTestAccess::logPreflight(0ms, 0ms, false);
    CfdBalanceTestAccess::logPreflight(5247ms, 5604ms, false);

    const auto logs = cfdLogs("CFD balance preflight:");
    ASSERT_EQ(7u, logs.size());
    EXPECT_EQ(spdlog::level::debug, logs[0].level);
    EXPECT_EQ("CFD balance preflight: lock_wait_ms=0 fetch_ms=0 ok=true",
              logs[0].message);
    EXPECT_EQ(spdlog::level::debug, logs[1].level);
    EXPECT_EQ("CFD balance preflight: lock_wait_ms=499 fetch_ms=499 ok=true",
              logs[1].message);
    EXPECT_EQ(spdlog::level::warn, logs[2].level);
    EXPECT_EQ("CFD balance preflight: lock_wait_ms=500 fetch_ms=0 ok=true",
              logs[2].message);
    EXPECT_EQ(spdlog::level::warn, logs[3].level);
    EXPECT_EQ("CFD balance preflight: lock_wait_ms=0 fetch_ms=500 ok=true",
              logs[3].message);
    EXPECT_EQ(spdlog::level::warn, logs[4].level);
    EXPECT_EQ(spdlog::level::warn, logs[5].level);
    EXPECT_EQ("CFD balance preflight: lock_wait_ms=0 fetch_ms=0 ok=false",
              logs[5].message);
    EXPECT_EQ(spdlog::level::warn, logs[6].level);
    EXPECT_EQ(
        "CFD balance preflight: lock_wait_ms=5247 fetch_ms=5604 ok=false",
        logs[6].message);
    // No INFO-level preflight lines remain: the production log flood is gone.
    for (const auto &entry : logs)
    {
        EXPECT_NE(spdlog::level::info, entry.level);
    }
}

TEST_F(EngineServicesCfdBalanceTest,
       FailedRefreshLogsWarnAndAccountFailsClosedWithoutSnapshot)
{
    // The fixture's GateRestClient has no credentials, so getCfdAssets fails
    // immediately without touching the network. Wired into the CFD slot, an
    // empty cache must fail closed and surface one WARN, never an INFO line.
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    m_sink->clear();
    const auto account = svc.account(false);
    EXPECT_FALSE(account.contains("cfd"));

    const auto logs = cfdLogs("CFD balance preflight:");
    ASSERT_EQ(1u, logs.size());
    EXPECT_EQ(spdlog::level::warn, logs[0].level);
    EXPECT_NE(std::string::npos, logs[0].message.find("ok=false"));
    for (const auto &entry : cfdLogs())
    {
        EXPECT_NE(spdlog::level::info, entry.level);
    }
}

TEST_F(EngineServicesCfdBalanceTest,
       AccountDisplayReusesUpToTenSecondsThenStaleFallbackAndFailClosed)
{
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    // 7 s old: past the 5 s preflight TTL but inside the 10 s display window,
    // so account() reuses it without even attempting a REST refresh.
    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 100.0, 12.5,
                               std::chrono::milliseconds(7000));
    m_sink->clear();
    auto account = svc.account(false);
    ASSERT_TRUE(account.contains("cfd"));
    EXPECT_DOUBLE_EQ(1234.5, account["cfd"]["total"].get<double>());
    EXPECT_DOUBLE_EQ(700.25, account["cfd"]["available"].get<double>());
    EXPECT_DOUBLE_EQ(100.0, account["cfd"]["margin"].get<double>());
    EXPECT_DOUBLE_EQ(12.5, account["cfd"]["unrealised_pnl"].get<double>());
    EXPECT_TRUE(cfdLogs().empty());

    // 11 s old: past the display window, so the refresh is attempted; the
    // credential-less client fails, the existing 30 s stale fallback keeps
    // the display populated, and the failed attempt is WARN-visible.
    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 100.0, 12.5,
                               std::chrono::milliseconds(11000));
    m_sink->clear();
    account = svc.account(false);
    ASSERT_TRUE(account.contains("cfd"));
    EXPECT_DOUBLE_EQ(1234.5, account["cfd"]["total"].get<double>());
    auto logs = cfdLogs();
    ASSERT_EQ(2u, logs.size()); // preflight WARN + stale-reuse WARN
    EXPECT_EQ(spdlog::level::warn, logs[0].level);
    EXPECT_NE(std::string::npos, logs[0].message.find("ok=false"));
    EXPECT_EQ(spdlog::level::warn, logs[1].level);
    EXPECT_NE(std::string::npos,
              logs[1].message.find("reusing a 11s-old snapshot"));

    // 31 s old: refresh fails and the 30 s stale window is over → account()
    // omits the cfd block (unchanged fail-closed display).
    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 100.0, 12.5,
                               std::chrono::milliseconds(31000));
    m_sink->clear();
    account = svc.account(false);
    EXPECT_FALSE(account.contains("cfd"));
    logs = cfdLogs();
    ASSERT_EQ(1u, logs.size());
    EXPECT_EQ(spdlog::level::warn, logs[0].level);
    EXPECT_NE(std::string::npos, logs[0].message.find("ok=false"));
}

TEST_F(EngineServicesCfdBalanceTest,
       OpenOrderPreflightUsesFiveSecondTtlAndFailsClosedWhenStale)
{
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    OrderFlowExecutor flow(
        m_strategyCfg, *m_riskMgr, *m_positionMgr, *m_drawdownGuard,
        m_placer.get(), m_placer.get(), m_placer.get(),
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restMutex, nullptr);
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, m_restClient.get(),
        nullptr, nullptr, nullptr, flow, *m_board, m_restMutex);

    const auto order = []()
    {
        return nlohmann::json{
            { "symbol", "XAUUSD" },
            { "side", "buy" },
            { "quantity", 0.01 },
            { "market_type", "cfd" },
            { "type", "limit" },
            { "price", 4395.0 },
            { "sl_price", 4390.0 },
        };
    };

    // 2 s old: fresh for the 5 s preflight window → reused without a REST
    // refresh; the seeded free margin passes the M22 floor.
    CfdBalanceTestAccess::seed(svc, 5000.0, 1000.0, 0.0, 0.0,
                               std::chrono::milliseconds(2000));
    m_sink->clear();
    auto result = svc.openOrder(order());
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_TRUE(cfdLogs().empty());

    // 7 s old: past the 5 s preflight TTL → the refresh is attempted; it
    // fails (no credentials), the 30 s stale fallback still supplies the
    // balance, and the failed attempt is WARN-visible.
    CfdBalanceTestAccess::seed(svc, 5000.0, 1000.0, 0.0, 0.0,
                               std::chrono::milliseconds(7000));
    m_sink->clear();
    result = svc.openOrder(order());
    ASSERT_TRUE(ok(result)) << error(result).message;
    auto logs = cfdLogs();
    ASSERT_EQ(2u, logs.size());
    EXPECT_EQ(spdlog::level::warn, logs[0].level);
    EXPECT_NE(std::string::npos, logs[0].message.find("ok=false"));
    EXPECT_EQ(spdlog::level::warn, logs[1].level);
    EXPECT_NE(std::string::npos,
              logs[1].message.find("reusing a 7s-old snapshot"));

    // 31 s old: refresh fails and the stale fallback has expired → the
    // balance is unavailable and the open fails closed, unchanged.
    CfdBalanceTestAccess::seed(svc, 5000.0, 1000.0, 0.0, 0.0,
                               std::chrono::milliseconds(31000));
    m_sink->clear();
    result = svc.openOrder(order());
    ASSERT_FALSE(ok(result));
    EXPECT_EQ(ErrorCode::InsufficientFreeMargin, error(result).code);
    EXPECT_NE(std::string::npos,
              error(result).message.find("minAvailableAfterStopUsd"));
    logs = cfdLogs();
    ASSERT_EQ(1u, logs.size());
    EXPECT_EQ(spdlog::level::warn, logs[0].level);
    EXPECT_NE(std::string::npos, logs[0].message.find("ok=false"));
}

TEST_F(EngineServicesCfdBalanceTest,
       PreflightRejectsNonFiniteOrNegativeCachedBalance)
{
    EngineServices svc(
        "test", m_start, m_cfg, m_strategyMgr, *m_riskMgr, *m_positionMgr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, *m_flow, *m_board, m_restMutex);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const auto expect_rejected =
        [this, &svc](double equity, double margin_free)
    {
        CfdBalanceTestAccess::seed(svc, equity, margin_free, 0.0, 0.0,
                                   std::chrono::milliseconds(1000));
        m_sink->clear();
        EXPECT_FALSE(CfdBalanceTestAccess::preflight(svc).has_value());
        const auto logs = cfdLogs("CFD balance preflight:");
        ASSERT_EQ(1u, logs.size());
        EXPECT_EQ(spdlog::level::warn, logs[0].level);
        EXPECT_NE(std::string::npos,
                  logs[0].message.find("non-finite"));
    };
    expect_rejected(nan, 100.0);
    expect_rejected(inf, 100.0);
    expect_rejected(-inf, 100.0);
    expect_rejected(100.0, nan);
    expect_rejected(100.0, inf);
    expect_rejected(-1.0, 100.0);
    expect_rejected(100.0, -0.01);

    // Valid finite non-negative values pass through unchanged.
    CfdBalanceTestAccess::seed(svc, 1234.5, 700.25, 0.0, 0.0,
                               std::chrono::milliseconds(1000));
    m_sink->clear();
    const auto balance = CfdBalanceTestAccess::preflight(svc);
    ASSERT_TRUE(balance.has_value());
    EXPECT_DOUBLE_EQ(1234.5, balance->first);
    EXPECT_DOUBLE_EQ(700.25, balance->second);
    EXPECT_TRUE(cfdLogs("CFD balance preflight:").empty());
}

// ---------------------------------------------------------------------------
// Requirement #29: halt/resume persist immediately through the persist hook.
// ---------------------------------------------------------------------------

TEST_F(EngineServicesTest, HaltAndResumeInvokeDrawdownPersistHook)
{
    int calls = 0;
    bool halted_in_hook = false;
    m_services->setDrawdownStatePersistHook([&]()
    {
        ++calls;
        halted_in_hook = m_riskMgr->isTradingHalted();
    });

    m_services->haltTrading();
    EXPECT_EQ(1, calls);
    EXPECT_TRUE(halted_in_hook);
    EXPECT_TRUE(m_services->status()["trading_halted"].get<bool>());
    {
        const auto risk = m_services->risk();
        EXPECT_TRUE(risk["trading_halted"].get<bool>());
        EXPECT_EQ(static_cast<std::uint32_t>(ErrorCode::ManualHalt),
                  risk["haltReason"].get<std::uint32_t>());
    }

    m_services->resumeTrading();
    EXPECT_EQ(2, calls);
    EXPECT_FALSE(halted_in_hook);
    {
        const auto risk = m_services->risk();
        EXPECT_FALSE(risk["trading_halted"].get<bool>());
        EXPECT_EQ(0u, risk["haltReason"].get<std::uint32_t>());
    }
}

TEST_F(EngineServicesTest, ThrowingPersistHookDoesNotBreakHaltOrResume)
{
    m_services->setDrawdownStatePersistHook([]()
    {
        throw std::runtime_error("disk full");
    });

    EXPECT_NO_THROW(m_services->haltTrading());
    EXPECT_TRUE(m_services->risk()["trading_halted"].get<bool>());
    EXPECT_TRUE(m_riskMgr->isTradingHalted());

    EXPECT_NO_THROW(m_services->resumeTrading());
    EXPECT_FALSE(m_services->risk()["trading_halted"].get<bool>());
    EXPECT_FALSE(m_riskMgr->isTradingHalted());
}
