// test_risk_manager.cpp — Unit tests for RiskManager (Layer 7 Risk Management)

#include "risk/RiskManager.hpp"

#include <gtest/gtest.h>

using namespace pulse;
using namespace pulse::risk;
using namespace pulse::execution;

// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------

class RiskManagerTest : public ::testing::Test
{
  protected:
    RiskConfig m_config;
    PositionManager m_positionManager{ m_config };
    DrawdownGuard m_drawdownGuard{ m_config };
    OrderRateLimiter m_rateLimiter{ m_config.maxOrdersPerSec };
    RiskManager risk_manager_{ m_config, m_positionManager, m_drawdownGuard, m_rateLimiter };

    static OrderRequest make_order(const std::string &symbol = "BTC_USDT",
        Side side = Side::Buy, Quantity qty = 0.001, Price price = 50000.0)
    {
        OrderRequest req;
        req.symbol = symbol;
        req.side = side;
        req.type = OrderType::Limit;
        req.quantity = qty;
        req.price = price;
        return req;
    }
};

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, DefaultNotHalted)
{
    EXPECT_FALSE(risk_manager_.isTradingHalted());
}

// ---------------------------------------------------------------------------
// Approval
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, OrderWithinAllLimitsApproved)
{
    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Approved, result.decision);
    EXPECT_DOUBLE_EQ(0.001, result.approved_qty);
    EXPECT_EQ(ErrorCode::Ok, result.reason_code);
}

TEST_F(RiskManagerTest, MultipleOrdersApproved)
{
    const auto r1 = risk_manager_.evaluateOrder(make_order("BTC_USDT", Side::Buy, 0.001, 50000.0));
    EXPECT_EQ(RiskDecision::Approved, r1.decision);

    const auto r2 = risk_manager_.evaluateOrder(make_order("ETH_USDT", Side::Buy, 0.1, 3000.0));
    EXPECT_EQ(RiskDecision::Approved, r2.decision);
}

// ---------------------------------------------------------------------------
// Drawdown rejection
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, HaltedDrawdownRejectsOrder)
{
    // Trigger halt: equity drops more than 5% from peak.
    m_drawdownGuard.updateEquity(10000.0);
    m_drawdownGuard.updateEquity(9400.0); // 6% drawdown > 5% threshold.

    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_DOUBLE_EQ(0.0, result.approved_qty);
    EXPECT_EQ(ErrorCode::DrawdownLimitHit, result.reason_code);
}

TEST_F(RiskManagerTest, HaltedFlagReflectedInIsTradingHalted)
{
    m_drawdownGuard.updateEquity(10000.0);
    m_drawdownGuard.updateEquity(9400.0);

    EXPECT_TRUE(risk_manager_.isTradingHalted());
}

// ---------------------------------------------------------------------------
// Rate limit rejection
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, ExhaustedRateLimiterRejectsOrder)
{
    // Exhaust all rate limiter tokens (default: 5 rate, burst = 10).
    for (int i = 0; i < 10; ++i)
    {
        (void)risk_manager_.evaluateOrder(make_order());
    }

    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::RateLimitHit, result.reason_code);
}

TEST_F(RiskManagerTest, RateLimiterDoesNotConsumeTokenOnDrawdownReject)
{
    // Halt trading first.
    m_drawdownGuard.updateEquity(10000.0);
    m_drawdownGuard.updateEquity(9400.0);

    // These should all fail on drawdown, not consuming rate tokens.
    for (int i = 0; i < 20; ++i)
    {
        (void)risk_manager_.evaluateOrder(make_order());
    }

    // Clear halt.
    m_drawdownGuard.clearHalt();

    // Rate limiter should still have capacity.
    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Approved, result.decision);
}

// ---------------------------------------------------------------------------
// Position limit rejection
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, MaxPositionsReachedRejectsOrder)
{
    // Default max positions = 5.
    for (int i = 0; i < 5; ++i)
    {
        auto r = risk_manager_.evaluateOrder(make_order(
            "SYM_" + std::to_string(i), Side::Buy, 0.001, 10.0));
        EXPECT_EQ(RiskDecision::Approved, r.decision);

        // Actually open the position so it counts.
        (void)m_positionManager.openPosition(
            "SYM_" + std::to_string(i), Side::Buy, 0.001, 10.0, "s1");
    }

    // 6th order should be rejected.
    const auto result = risk_manager_.evaluateOrder(make_order("NEW_SYM", Side::Buy, 0.001, 10.0));
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::PositionLimitHit, result.reason_code);
}

TEST_F(RiskManagerTest, MaxNotionalReachedRejectsOrder)
{
    // Default maxPositionNotional = 1000, maxSymbolNotional = 500 USDT.
    // Fill budget: 450 + 450 + 100 = 1000 USDT across 3 symbols.
    (void)m_positionManager.openPosition("BTC_USDT", Side::Buy, 0.009, 50000.0, "s1"); // 450
    (void)m_positionManager.openPosition("ETH_USDT", Side::Buy, 0.15, 3000.0, "s1");   // 450
    (void)m_positionManager.openPosition("SOL_USDT", Side::Buy, 1.0, 100.0, "s1");     // 100

    // Any new order should be rejected (no remaining budget).
    const auto result = risk_manager_.evaluateOrder(make_order("DOGE_USDT", Side::Buy, 100.0, 0.5));
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::PositionLimitHit, result.reason_code);
}

TEST_F(RiskManagerTest, SymbolNotionalReachedRejectsOrder)
{
    // Default maxSymbolNotional = 500 USDT.
    // Open a 450 USDT BTC position.
    (void)m_positionManager.openPosition("BTC_USDT", Side::Buy, 0.009, 50000.0, "s1");

    // Another BTC order for 0.005 * 50000 = 250 USDT.
    // Remaining symbol budget = 50 USDT -> 50/50000 = 0.001 BTC.
    // Since 0.001 < 0.005, it should be Modified (not rejected).
    const auto result = risk_manager_.evaluateOrder(make_order("BTC_USDT", Side::Buy, 0.005, 50000.0));
    EXPECT_EQ(RiskDecision::Modified, result.decision);
    EXPECT_NEAR(0.001, result.approved_qty, 0.0001);
}

// ---------------------------------------------------------------------------
// Modification (quantity reduced)
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, QuantityReducedWhenPartialNotionalAvailable)
{
    // Default maxPositionNotional = 1000, maxSymbolNotional = 500 USDT.
    // Open positions using up 800 USDT total, within per-symbol limits.
    (void)m_positionManager.openPosition("ETH_USDT", Side::Buy, 0.1, 3000.0, "s1");  // 300
    (void)m_positionManager.openPosition("SOL_USDT", Side::Buy, 5.0, 100.0, "s1");   // 500

    // Remaining total budget = 1000 - 800 = 200 USDT.
    // Remaining SOL symbol budget = 500 - 500 = 0. Use a new symbol.
    // Propose BTC order: 0.01 * 50000 = 500 USDT -> reduced to 200/50000 = 0.004.
    const auto result = risk_manager_.evaluateOrder(make_order("BTC_USDT", Side::Buy, 0.01, 50000.0));
    EXPECT_EQ(RiskDecision::Modified, result.decision);
    EXPECT_NEAR(0.004, result.approved_qty, 0.0001);
}

TEST_F(RiskManagerTest, QuantityReducedBySymbolLimit)
{
    // Default maxSymbolNotional = 500 USDT.
    // Open a 350 USDT BTC position.
    (void)m_positionManager.openPosition("BTC_USDT", Side::Buy, 0.007, 50000.0, "s1");

    // Remaining symbol budget = 150 USDT.
    // Propose: 0.01 * 50000 = 500 USDT -> reduced to 150/50000 = 0.003.
    const auto result = risk_manager_.evaluateOrder(make_order("BTC_USDT", Side::Buy, 0.01, 50000.0));
    EXPECT_EQ(RiskDecision::Modified, result.decision);
    EXPECT_DOUBLE_EQ(0.003, result.approved_qty);
}

// ---------------------------------------------------------------------------
// Integration: full flow
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, FullFlowApproval)
{
    // Ensure all subsystems are healthy.
    m_drawdownGuard.updateEquity(10000.0);

    const auto result = risk_manager_.evaluateOrder(make_order("BTC_USDT", Side::Buy, 0.001, 50000.0));
    EXPECT_EQ(RiskDecision::Approved, result.decision);
    EXPECT_DOUBLE_EQ(0.001, result.approved_qty);
}

TEST_F(RiskManagerTest, SubComponentsAccessible)
{
    // Verify sub-components can be accessed.
    EXPECT_EQ(0, risk_manager_.positionManager().openPositionCount());
    EXPECT_FALSE(risk_manager_.drawdownGuard().isHalted());
    EXPECT_FALSE(risk_manager_.rateLimiter().isExhausted());
}

TEST_F(RiskManagerTest, ClearHaltAllowsTradingAgain)
{
    // Halt, verify rejection.
    m_drawdownGuard.updateEquity(10000.0);
    m_drawdownGuard.updateEquity(9400.0);
    EXPECT_EQ(RiskDecision::Rejected, risk_manager_.evaluateOrder(make_order()).decision);

    // Clear halt, verify approval.
    m_drawdownGuard.clearHalt();
    EXPECT_EQ(RiskDecision::Approved, risk_manager_.evaluateOrder(make_order()).decision);
}

// ---------------------------------------------------------------------------
// riskSnapshot() — interface gap bridge for dashboard
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, RiskSnapshotDefaultAllZerosAndFalse)
{
    // A fresh risk manager must return a snapshot with all default values.
    const auto snap = risk_manager_.riskSnapshot();

    EXPECT_FALSE(snap.trading_halted);
    EXPECT_EQ(ErrorCode::Ok, snap.haltReason);
    EXPECT_DOUBLE_EQ(0.0, snap.dailyDrawdown);
    EXPECT_DOUBLE_EQ(0.0, snap.maxDrawdown);
    EXPECT_FALSE(snap.rate_limiter_exhausted);
    EXPECT_EQ(0, snap.portfolio.openPositionCount);
    EXPECT_DOUBLE_EQ(0.0, snap.portfolio.total_notional);
    EXPECT_DOUBLE_EQ(0.0, snap.portfolio.total_unrealized_pnl);
    EXPECT_DOUBLE_EQ(0.0, snap.portfolio.net_exposure);
    EXPECT_EQ(0, snap.openPositionCount);
}

TEST_F(RiskManagerTest, RiskSnapshotReflectsOpenPositions)
{
    // Open positions and verify the snapshot reflects them.
    (void)m_positionManager.openPosition("BTC_USDT", Side::Buy, 0.001, 50000.0, "s1");
    (void)m_positionManager.openPosition("ETH_USDT", Side::Buy, 0.1, 3000.0, "s1");

    const auto snap = risk_manager_.riskSnapshot();

    EXPECT_EQ(2, snap.openPositionCount);
    EXPECT_EQ(2, snap.portfolio.openPositionCount);
    // total_notional = 0.001 * 50000 + 0.1 * 3000 = 50 + 300 = 350
    EXPECT_DOUBLE_EQ(350.0, snap.portfolio.total_notional);
    // net_exposure for two longs = 350
    EXPECT_DOUBLE_EQ(350.0, snap.portfolio.net_exposure);
}

TEST_F(RiskManagerTest, RiskSnapshotReflectsHaltedState)
{
    // Trigger a drawdown halt and verify the snapshot reflects it.
    m_drawdownGuard.updateEquity(10000.0);
    m_drawdownGuard.updateEquity(9400.0); // 6% drawdown > 5% threshold.

    const auto snap = risk_manager_.riskSnapshot();

    EXPECT_TRUE(snap.trading_halted);
    EXPECT_NE(ErrorCode::Ok, snap.haltReason);
    EXPECT_GT(snap.maxDrawdown, 0.0);
}

// ---------------------------------------------------------------------------
// M11: Futures order evaluation tests
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, FuturesOrder_LeverageExceeded)
{
    // m_config.max_leverage defaults to 10.0
    // Requesting 20x leverage should be rejected with FuturesLeverageExceeded (7001).
    const auto order = make_order();
    const auto result = risk_manager_.evaluateFuturesOrder(order, 20.0, 10000.0);

    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::FuturesLeverageExceeded, result.reason_code);
}

TEST_F(RiskManagerTest, FuturesOrder_MarginInsufficient)
{
    // m_config.max_margin_used defaults to 0.5 (50% of equity)
    // equity = 1000, max margin = 500
    // proposed margin = 0.01 * 50000 / 5 = 100 → OK (within 500)
    // But let's make it exceed: qty=1, price=50000, leverage=2 → margin=25000 > 500
    OrderRequest order;
    order.symbol = "BTC_USDT";
    order.side = Side::Buy;
    order.type = OrderType::Limit;
    order.quantity = 1.0;
    order.price = 50000.0;

    const auto result = risk_manager_.evaluateFuturesOrder(order, 2.0, 1000.0);

    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::FuturesMarginInsufficient, result.reason_code);
}

TEST_F(RiskManagerTest, FuturesOrder_Approved)
{
    // Reasonable futures order within all limits.
    // equity=10000, leverage=5x, qty=0.001, price=50000
    // margin = 0.001 * 50000 / 5 = 10 → well within 5000 (50% of 10000)
    const auto order = make_order("BTC_USDT", Side::Buy, 0.001, 50000.0);
    const auto result = risk_manager_.evaluateFuturesOrder(order, 5.0, 10000.0);

    EXPECT_EQ(RiskDecision::Approved, result.decision);
    EXPECT_DOUBLE_EQ(0.001, result.approved_qty);
    EXPECT_EQ(ErrorCode::Ok, result.reason_code);
}

TEST_F(RiskManagerTest, FuturesOrder_LeverageAtBoundary)
{
    // Leverage exactly at max_leverage should be approved.
    m_config.max_leverage = 10.0;
    const auto order = make_order("BTC_USDT", Side::Buy, 0.001, 50000.0);
    const auto result = risk_manager_.evaluateFuturesOrder(order, 10.0, 10000.0);

    EXPECT_NE(RiskDecision::Rejected, result.decision);
}

// ---------------------------------------------------------------------------
// Atomic notional reservation (TOCTOU-safe)
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, ReserveNotional_ReturnsReservationId)
{
    // evaluateOrder() with approval should return a non-zero reservation_id.
    const auto order = make_order("BTC_USDT", Side::Buy, 0.001, 50000.0);
    const auto result = risk_manager_.evaluateOrder(order);

    EXPECT_EQ(RiskDecision::Approved, result.decision);
    EXPECT_GT(result.reservation_id, 0u);
}

TEST_F(RiskManagerTest, ReserveNotional_CancelFreesBudget)
{
    // After cancelling a reservation, the budget should be available again.
    // Open 4 positions (of max 5), then reserve the 5th, cancel it, and
    // verify a new reservation succeeds.
    for (int i = 0; i < 4; ++i)
    {
        auto r = risk_manager_.evaluateOrder(make_order(
            "SYM_" + std::to_string(i), Side::Buy, 0.001, 10.0));
        (void)m_positionManager.openPosition(
            "SYM_" + std::to_string(i), Side::Buy, 0.001, 10.0, "s1");
        // Reservation auto-consumed by openPosition.
    }

    // Reserve 5th position.
    auto r5 = risk_manager_.evaluateOrder(
        make_order("SYM_4", Side::Buy, 0.001, 10.0));
    EXPECT_EQ(RiskDecision::Approved, r5.decision);
    EXPECT_GT(r5.reservation_id, 0u);

    // Cancel it (order failed on exchange).
    m_positionManager.cancelReservation(r5.reservation_id);

    // Now a new reservation should succeed (only 4 positions open).
    auto r6 = risk_manager_.evaluateOrder(
        make_order("SYM_5", Side::Buy, 0.001, 10.0));
    EXPECT_EQ(RiskDecision::Approved, r6.decision);
}

TEST_F(RiskManagerTest, ReserveNotional_StaleBudgetPrevented)
{
    // Two consecutive reservations should not double-spend.
    // Config: maxPositionNotional = 1000, maxSymbolNotional = 500, maxOpenPositions = 5.
    // Use different symbols to avoid symbol notional limits.
    // Reserve 400 notional for SYM_A, then 400 for SYM_B, then try 400 for SYM_C.
    // After A + B = 800, only 200 remains for C → Modified.
    auto r1 = risk_manager_.evaluateOrder(
        make_order("SYM_A", Side::Buy, 4.0, 100.0)); // 400 notional
    EXPECT_EQ(RiskDecision::Approved, r1.decision);

    auto r2 = risk_manager_.evaluateOrder(
        make_order("SYM_B", Side::Buy, 4.0, 100.0)); // 400 notional
    EXPECT_EQ(RiskDecision::Approved, r2.decision);

    // Third: only 200 remaining → Modified with qty = 200/100 = 2.0.
    auto r3 = risk_manager_.evaluateOrder(
        make_order("SYM_C", Side::Buy, 4.0, 100.0)); // 400 requested
    EXPECT_EQ(RiskDecision::Modified, r3.decision);
    EXPECT_DOUBLE_EQ(2.0, r3.approved_qty);
}

TEST_F(RiskManagerTest, ReserveNotional_ModifiedWithReducedQty)
{
    // When only partial budget is available, reserve should return Modified.
    // Config: maxPositionNotional = 1000, maxSymbolNotional = 500.
    // Reserve 400 for SYM_A, then 400 for SYM_B → uses 800 of 1000 total.
    // Then try 400 for SYM_C → only 200 remaining → Modified.
    auto r1 = risk_manager_.evaluateOrder(
        make_order("SYM_A", Side::Buy, 4.0, 100.0)); // 400 notional
    EXPECT_EQ(RiskDecision::Approved, r1.decision);

    auto r2 = risk_manager_.evaluateOrder(
        make_order("SYM_B", Side::Buy, 4.0, 100.0)); // 400 notional
    EXPECT_EQ(RiskDecision::Approved, r2.decision);

    // Third: 400 requested, but only 200 remaining → Modified qty = 2.0.
    auto r3 = risk_manager_.evaluateOrder(
        make_order("SYM_C", Side::Buy, 4.0, 100.0));
    EXPECT_EQ(RiskDecision::Modified, r3.decision);
    EXPECT_DOUBLE_EQ(2.0, r3.approved_qty);
}

TEST_F(RiskManagerTest, ReserveNotional_CancelZeroIsNoOp)
{
    // Cancelling reservation_id=0 should be safe (no-op).
    m_positionManager.cancelReservation(0);
    // No crash = success.
    SUCCEED();
}

// ---------------------------------------------------------------------------
// TradFi CFD evaluation (M15)
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, CfdLeverageExceedsMaxRejected)
{
    // max_leverage in the fixture config caps CFD at 500x (updated for the
    // CFD ladder) — request 600x → CfdLeverageExceeded (7101).
    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.price = 4348.0;
    req.market_type = MarketType::Cfd;
    req.quanto_multiplier = 100.0;

    auto r = risk_manager_.evaluateCfdOrder(req, /*leverage=*/600.0,
                                            /*equity=*/81.86);
    EXPECT_EQ(RiskDecision::Rejected, r.decision);
    EXPECT_EQ(ErrorCode::CfdLeverageExceeded, r.reason_code);
}

TEST_F(RiskManagerTest, CfdMarginIncludesContractVolume)
{
    // 0.01 lot XAUUSD = 0.01 * 100 * 4348 = 4,348 USD notional;
    // margin at 500x = 8.70 USD. Equity 81.86, max_margin_used 0.5 →
    // budget 40.93 → fits. RiskManager reads max_leverage by reference,
    // so widening it here applies to the evaluation below.
    m_config.max_leverage = 500.0;
    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 0.01;
    req.price = 4348.0;
    req.market_type = MarketType::Cfd;
    req.quanto_multiplier = 100.0;

    auto r = risk_manager_.evaluateCfdOrder(req, /*leverage=*/500.0,
                                            /*equity=*/81.86);
    // Delegates to evaluateOrder → position limits in the fixture config may
    // modify/reject; the margin check itself must NOT reject with 7102.
    EXPECT_NE(ErrorCode::CfdMarginInsufficient, r.reason_code);
}

TEST_F(RiskManagerTest, CfdMarginInsufficientRejected)
{
    // 6 lots = 6 * 100 * 4348 = 2,608,800 USD notional; margin at 500x =
    // 5,217.6 USD >> 40.93 budget → CfdMarginInsufficient (7102).
    m_config.max_leverage = 500.0;
    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Market;
    req.quantity = 6.0;
    req.price = 4348.0;
    req.market_type = MarketType::Cfd;
    req.quanto_multiplier = 100.0;

    auto r = risk_manager_.evaluateCfdOrder(req, /*leverage=*/500.0,
                                            /*equity=*/81.86);
    EXPECT_EQ(RiskDecision::Rejected, r.decision);
    EXPECT_EQ(ErrorCode::CfdMarginInsufficient, r.reason_code);
}

// ---------------------------------------------------------------------------
// Per-market notional budget (M17)
//
// NOTE: these use a LOCAL stack (config set BEFORE construction). The fixture
// holds `const RiskConfig&` (sees late mutations) while PositionManager holds
// a COPY (does not) — mutating the fixture config would not reach the budget.
// ---------------------------------------------------------------------------

namespace
{

// Local stack with per-market caps mirroring the live engine.
//
// The config must be fully built BEFORE the PositionManager member is
// constructed — PositionManager copies the config, RiskManager only
// references it. Mutating cfg after construction would NOT reach the budget.
struct PerMarketStack
{
    RiskConfig cfg;
    PositionManager positionManager;
    DrawdownGuard drawdownGuard;
    OrderRateLimiter rateLimiter;
    RiskManager riskManager;

    static RiskConfig makeCfg(std::optional<double> futures_cap,
                              std::optional<double> cfd_cap,
                              double fallback)
    {
        RiskConfig c;
        c.maxPositionNotional = fallback;
        c.maxPositionNotionalFutures = futures_cap;
        c.maxPositionNotionalCfd = cfd_cap;
        c.maxSymbolNotional = 6000.0;
        c.maxOpenPositions = 5;
        return c;
    }

    PerMarketStack(std::optional<double> futures_cap = 6000.0,
                   std::optional<double> cfd_cap = 6000.0,
                   double fallback = 1000.0)
        : cfg(makeCfg(futures_cap, cfd_cap, fallback)),
          positionManager{ cfg },
          drawdownGuard{ cfg },
          rateLimiter{ cfg.maxOrdersPerSec },
          riskManager{ cfg, positionManager, drawdownGuard, rateLimiter }
    {
    }

    void openSkhyFutures()
    {
        // 3000 contracts * 169.97 * 0.01 = 5099.1 USDT notional.
        const auto r = positionManager.openPosition(
            "SKHY_USDT", Side::Sell, 3000.0, 169.97, "manual",
            MarketType::Futures, 25.0, MarginMode::Cross, 0.01, 0.025);
        ASSERT_TRUE(ok(r));
    }

    static OrderRequest cfdOrder()
    {
        OrderRequest req;
        req.symbol = "XAUUSD";
        req.side = Side::Buy;
        req.type = OrderType::Limit;
        req.quantity = 0.01;
        req.price = 4392.0;
        req.market_type = MarketType::Cfd;
        req.quanto_multiplier = 100.0;
        return req;
    }
};

} // namespace

TEST(RiskManager, PerMarketBudget_CfdOrderApprovedWithFuturesPosition)
{
    // Regression for the 2026-08-17 incident: with the SKHY futures position
    // occupying 5099 of the futures cap, a 0.01-lot CFD order (4392 USDT
    // notional) must still be APPROVED at full quantity.
    PerMarketStack stack;
    stack.openSkhyFutures();

    const auto r = stack.riskManager.evaluateOrder(PerMarketStack::cfdOrder());
    EXPECT_EQ(RiskDecision::Approved, r.decision);
    EXPECT_DOUBLE_EQ(0.01, r.approved_qty);
    EXPECT_EQ(ErrorCode::Ok, r.reason_code);
}

TEST(RiskManager, PerMarketBudget_CfdClampedByItsOwnCap)
{
    // CFD cap 3000 < proposed 4392 → Modified to 3000 / (4392*100).
    // (futures cap stays 6000 so the SKHY position opens.)
    PerMarketStack stack(/*futures_cap=*/6000.0, /*cfd_cap=*/3000.0);
    stack.openSkhyFutures();

    const auto r = stack.riskManager.evaluateOrder(PerMarketStack::cfdOrder());
    EXPECT_EQ(RiskDecision::Modified, r.decision);
    EXPECT_NEAR(3000.0 / (4392.0 * 100.0), r.approved_qty, 1e-9);
}

TEST(RiskManager, PerMarketBudget_FallbackMatchesLegacyBehavior)
{
    // No per-market overrides: CFD uses the global 1000 cap → the 4392-USDT
    // order is clamped exactly as the legacy shared budget would.
    PerMarketStack stack(std::nullopt, std::nullopt, /*fallback=*/1000.0);

    const auto r = stack.riskManager.evaluateOrder(PerMarketStack::cfdOrder());
    EXPECT_EQ(RiskDecision::Modified, r.decision);
    EXPECT_NEAR(1000.0 / (4392.0 * 100.0), r.approved_qty, 1e-9);
}

// ---------------------------------------------------------------------------
// B4 (2026-11-13): a halt stops NEW exposure but must never trap a position.
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, HaltRejectsNormalOrder)
{
    m_drawdownGuard.manualHalt();

    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_EQ(ErrorCode::ManualHalt, result.reason_code);
}

TEST_F(RiskManagerTest, HaltAllowsReduceOnlyOrder)
{
    m_drawdownGuard.manualHalt();

    auto req = make_order();
    req.reduce_only = true;

    const auto result = risk_manager_.evaluateOrder(req);
    EXPECT_NE(RiskDecision::Rejected, result.decision)
        << "reason code: " << static_cast<int>(result.reason_code);
    EXPECT_NE(ErrorCode::ManualHalt, result.reason_code);
}

TEST_F(RiskManagerTest, HaltAllowsFuturesReduceOnlyDespiteLeverage)
{
    m_drawdownGuard.manualHalt();

    auto req = make_order("BTC_USDT", Side::Sell, 0.001, 50000.0);
    req.reduce_only = true;
    req.quanto_multiplier = 1.0;

    // Opening-side leverage check (999x) must not apply to an exit.
    const auto result = risk_manager_.evaluateFuturesOrder(req, 999.0, 100.0);
    EXPECT_NE(RiskDecision::Rejected, result.decision)
        << "reason code: " << static_cast<int>(result.reason_code);
    EXPECT_NE(ErrorCode::FuturesLeverageExceeded, result.reason_code);
}

// ---------------------------------------------------------------------------
// Requirement #29: a halt restored from persisted state gates orders at once.
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, RestoredHaltRejectsNewOrdersImmediately)
{
    m_drawdownGuard.restoreHalt(ErrorCode::ManualHalt, 1796910999);

    EXPECT_TRUE(risk_manager_.isTradingHalted());

    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Rejected, result.decision);
    EXPECT_DOUBLE_EQ(0.0, result.approved_qty);
    EXPECT_EQ(ErrorCode::ManualHalt, result.reason_code);

    const auto snap = risk_manager_.riskSnapshot();
    EXPECT_TRUE(snap.trading_halted);
    EXPECT_EQ(ErrorCode::ManualHalt, snap.haltReason);
}

TEST_F(RiskManagerTest, RestoredHaltAllowsReduceOnlyClose)
{
    m_drawdownGuard.restoreHalt(ErrorCode::ManualHalt, 1796910999);

    auto req = make_order();
    req.reduce_only = true;

    const auto result = risk_manager_.evaluateOrder(req);
    EXPECT_NE(RiskDecision::Rejected, result.decision)
        << "reason code: " << static_cast<int>(result.reason_code);
    EXPECT_NE(ErrorCode::ManualHalt, result.reason_code);
}

TEST_F(RiskManagerTest, RestoredHaltClearedByResumeAllowsOrders)
{
    m_drawdownGuard.restoreHalt(ErrorCode::DrawdownLimitHit, 1796910999);
    EXPECT_TRUE(risk_manager_.isTradingHalted());

    m_drawdownGuard.clearHalt();
    EXPECT_FALSE(risk_manager_.isTradingHalted());

    const auto result = risk_manager_.evaluateOrder(make_order());
    EXPECT_EQ(RiskDecision::Approved, result.decision);
    EXPECT_EQ(ErrorCode::Ok, result.reason_code);
}
