// test_paper_venue.cpp — In-process simulated exchange (P2: CFD).
//
// Pins the two load-bearing invariants:
//   1. place() never fills and never fires the completion callback.
//   2. A venue exit is exposed as data; the engine (L9) owns the close.

#include "execution/PaperVenue.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::execution;

namespace
{

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class PaperVenueTest : public ::testing::Test
{
  protected:
    /// Constructed before the venue, so the contract table must be complete
    /// here (members are built before SetUp runs).
    static PaperConfig makeConfig()
    {
        PaperConfig config;
        config.contract_volume["XAUUSD"] = 100.0;
        return config;
    }

    PaperConfig cfg{ makeConfig() };
    PaperAccount account{ cfg };
    PaperVenue venue{ cfg, { "XAUUSD" }, account };
    double price{ 4000.0 };
    std::int64_t stamp{ nowMs() };
    std::vector<ExecutionReport> reports;

    void SetUp() override
    {
        venue.setMarkProvider(
            [this](const Symbol &, MarketType)
                -> std::optional<PaperMark>
            { return PaperMark{ price, stamp, price, price }; });
        venue.setCompletionCallback(
            [this](const ExecutionReport &report)
            { reports.push_back(report); });
    }

    OrderRequest marketOrder(Side side, double qty = 0.01,
                             double sl = 0.0, double tp = 0.0)
    {
        OrderRequest req;
        req.symbol = "XAUUSD";
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = qty;
        req.market_type = MarketType::Cfd;
        req.leverage = 1.0;
        req.quanto_multiplier = 100.0;
        req.client_order_id = "test-cid";
        if (sl > 0.0)
        {
            req.sl_price = sl;
        }
        if (tp > 0.0)
        {
            req.tp_price = tp;
        }
        return req;
    }

    std::string placeAndFill(const OrderRequest &req)
    {
        const auto placed = venue.place(req);
        EXPECT_TRUE(ok(placed)) << error(placed).message;
        const std::string id = value(placed).order_id;
        venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity,
                         price, req.client_order_id);
        const auto polled = venue.pollOrderStatus(id);
        EXPECT_TRUE(ok(polled));
        return id;
    }
};

/// Self-contained venue harness for the cross-margin and slippage tests.
/// Owns its config/account/venue and lets a test move the mark and timestamp.
struct VenueHarness
{
    PaperConfig cfg;
    PaperAccount account;
    PaperVenue venue;
    double mark{ 4000.0 };
    std::int64_t stamp{ 0 };
    std::vector<ExecutionReport> reports;

    VenueHarness(PaperConfig config, const Symbol &symbol = "XAUUSD",
                 double initial_mark = 4000.0)
        : cfg{ std::move(config) }
        , account{ cfg }
        , venue{ cfg, { symbol }, account }
        , mark{ initial_mark }
    {
        stamp = nowMs();
        venue.setMarkProvider(
            [this](const Symbol &, MarketType) -> std::optional<PaperMark>
            { return PaperMark{ mark, stamp, mark, mark }; });
        venue.setCompletionCallback(
            [this](const ExecutionReport &report)
            { reports.push_back(report); });
    }

    std::string fillMarketOrder(Side side, double quantity, double leverage,
                                double sl = 0.0, double tp = 0.0,
                                const Symbol &symbol = "XAUUSD",
                                MarketType market_type = MarketType::Cfd,
                                double track_mid_price = -1.0)
    {
        OrderRequest req;
        req.symbol = symbol;
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = quantity;
        req.market_type = market_type;
        req.leverage = leverage;
        req.quanto_multiplier = cfg.contract_volume.at(symbol);
        req.client_order_id = "test-cid";
        req.price = 0.0; // market orders carry no price, like the engine path
        if (sl > 0.0)
        {
            req.sl_price = sl;
        }
        if (tp > 0.0)
        {
            req.tp_price = tp;
        }
        const auto placed = venue.place(req);
        EXPECT_TRUE(ok(placed)) << error(placed).message;
        if (!ok(placed))
        {
            return {};
        }
        const std::string id = value(placed).order_id;
        // Mirror OrderFlowExecutor::submitOrder, which forwards
        // OrderRequest::price to trackOrder(). A negative sentinel means the
        // caller wants the mark used explicitly (historical helper default).
        const double tracked_mid = (track_mid_price >= 0.0) ? track_mid_price : mark;
        venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity,
                         tracked_mid, req.client_order_id);
        const auto polled = venue.pollOrderStatus(id);
        EXPECT_TRUE(ok(polled));
        return id;
    }
};

PaperConfig cfdConfig(double initial_balance)
{
    PaperConfig config;
    config.contract_volume["XAUUSD"] = 100.0;
    config.initial_balance_usdt = initial_balance;
    return config;
}

TEST_F(PaperVenueTest, PlaceDoesNotFillOrFireTheCallback)
{
    const auto placed = venue.place(marketOrder(Side::Buy));
    ASSERT_TRUE(ok(placed));
    EXPECT_EQ(OrderStatus::Open, value(placed).status);
    EXPECT_TRUE(reports.empty());
    EXPECT_EQ(0u, venue.openPositionCount());
}

TEST_F(PaperVenueTest, PollFillsExactlyOnceAndOpensAVenuePosition)
{
    const auto req = marketOrder(Side::Buy, 0.01, 3995.0, 4005.0);
    const std::string id = placeAndFill(req);

    ASSERT_EQ(1u, reports.size());
    EXPECT_EQ(OrderStatus::Filled, reports[0].final_status);
    EXPECT_EQ(id, reports[0].order_id);
    EXPECT_DOUBLE_EQ(4000.0, reports[0].avg_fill_price);
    EXPECT_FALSE(reports[0].exchange_position_id.empty());
    EXPECT_EQ(1u, venue.openPositionCount());

    // A second poll returns the same terminal status without re-firing.
    ASSERT_TRUE(ok(venue.pollOrderStatus(id)));
    EXPECT_EQ(OrderStatus::Filled, value(venue.pollOrderStatus(id)));
    EXPECT_EQ(1u, reports.size());
    EXPECT_EQ(1u, venue.openPositionCount());
}

TEST_F(PaperVenueTest, FillLocksMarginAndChargesTheBuyLegCommission)
{
    placeAndFill(marketOrder(Side::Buy));

    const auto snapshot = venue.accountSnapshot();
    // 0.01 lot x 100 oz x 4000 = 4000 notional; leverage 1 -> 4000 margin.
    EXPECT_DOUBLE_EQ(4000.0, snapshot.cfd.locked_margin_usdt);
    // 6 USDT/lot buy-side commission = 0.06.
    EXPECT_DOUBLE_EQ(0.06, snapshot.cfd.fees_paid_usdt);
    EXPECT_DOUBLE_EQ(9999.94 - 4000.0, snapshot.cfd.cash_usdt);
    EXPECT_NEAR(29999.94, snapshot.equity_usdt, 1e-6);
}

TEST_F(PaperVenueTest, ShortOpenPaysNoCommission)
{
    placeAndFill(marketOrder(Side::Sell));
    EXPECT_DOUBLE_EQ(0.0, venue.accountSnapshot().cfd.fees_paid_usdt);
}

TEST_F(PaperVenueTest, StaleMarkRefusesAMarketOrder)
{
    stamp -= static_cast<std::int64_t>(cfg.max_mark_age_ms) + 1000;
    const auto placed = venue.place(marketOrder(Side::Buy));
    EXPECT_FALSE(ok(placed));
    EXPECT_EQ(0u, venue.openPositionCount());
}

TEST_F(PaperVenueTest, CancelEmitsOneCancelledReport)
{
    auto req = marketOrder(Side::Buy);
    req.type = OrderType::Limit;
    req.price = 3900.0; // below the mark: rests, does not cross
    const auto placed = venue.place(req);
    ASSERT_TRUE(ok(placed));
    const std::string id = value(placed).order_id;
    venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity, price,
                     req.client_order_id);

    EXPECT_TRUE(venue.cancel(id));
    ASSERT_EQ(1u, reports.size());
    EXPECT_EQ(OrderStatus::Cancelled, reports[0].final_status);

    // A second cancel finds a terminal order and reports nothing.
    EXPECT_FALSE(venue.cancel(id));
    EXPECT_EQ(1u, reports.size());
}

TEST_F(PaperVenueTest, EngineCloseReleasesMarginAndEmitsNoExitEvent)
{
    placeAndFill(marketOrder(Side::Buy));
    ASSERT_EQ(1u, reports.size());
    const std::string venue_id = reports[0].exchange_position_id;
    price = 4010.0;

    const auto closed = venue.closeCfdPosition(venue_id, 0.01, 0.01);
    ASSERT_TRUE(ok(closed));
    EXPECT_DOUBLE_EQ(4010.0, value(closed).exit_price);
    EXPECT_DOUBLE_EQ(10.0, value(closed).realized_pnl);
    EXPECT_DOUBLE_EQ(4000.0, value(closed).margin_released);
    EXPECT_EQ(0u, venue.openPositionCount());
    // Engine-initiated close: L9 records it via recordCfdClose.
    EXPECT_TRUE(venue.drainExitEvents().empty());
}

TEST_F(PaperVenueTest, StopLossExitsAtTheObservedMarkAndQueuesAnEvent)
{
    placeAndFill(marketOrder(Side::Buy, 0.01, 3995.0, 4005.0));

    // Gap through the stop: the fill must be the mark, not the stop level.
    price = 3990.0;
    venue.tick(nowMs());

    EXPECT_EQ(0u, venue.openPositionCount());
    const auto events = venue.drainExitEvents();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ(PaperExitReason::StopLoss, events[0].reason);
    EXPECT_DOUBLE_EQ(3990.0, events[0].fill_price);
    EXPECT_DOUBLE_EQ(-10.0, venue.accountSnapshot().cfd.realized_pnl_usdt);
}

TEST_F(PaperVenueTest, TakeProfitFillsAtItsOwnPrice)
{
    placeAndFill(marketOrder(Side::Buy, 0.01, 3995.0, 4005.0));

    price = 4012.0;
    venue.tick(nowMs());

    const auto events = venue.drainExitEvents();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ(PaperExitReason::TakeProfit, events[0].reason);
    EXPECT_DOUBLE_EQ(4005.0, events[0].fill_price);
    EXPECT_DOUBLE_EQ(5.0, venue.accountSnapshot().cfd.realized_pnl_usdt);
}

TEST_F(PaperVenueTest, ModifyStopsUpdatesTheVenueBook)
{
    placeAndFill(marketOrder(Side::Buy, 0.01, 3995.0, 4005.0));
    ASSERT_EQ(1u, reports.size());
    const std::string venue_id = reports[0].exchange_position_id;

    const auto modified = venue.modifyCfdStops(venue_id, 3998.0, 4010.0);
    ASSERT_TRUE(ok(modified));

    const auto stops = venue.cfdStopState(venue_id);
    ASSERT_TRUE(stops.has_value());
    EXPECT_DOUBLE_EQ(3998.0, stops->sl_price);
    EXPECT_DOUBLE_EQ(4010.0, stops->tp_price);

    const auto rows = venue.openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, rows.size());
    EXPECT_DOUBLE_EQ(3998.0, rows[0].sl_price);
}

TEST_F(PaperVenueTest, MissingContractVolumeIsRejected)
{
    OrderRequest req = marketOrder(Side::Buy);
    req.symbol = "XAU_USDT"; // no [paper.contract_volume] entry
    const auto placed = venue.place(req);
    EXPECT_FALSE(ok(placed));
}

TEST_F(PaperVenueTest, JsonRoundTripRestoresThePositionBook)
{
    OrderRequest req = marketOrder(Side::Buy, 0.01, 3995.0, 4005.0);
    req.attribution = "momentum_scalper_XAUUSD";
    placeAndFill(req);
    ASSERT_EQ(1u, venue.openPositionCount());
    const nlohmann::json saved = venue.toJson();

    PaperConfig restored_cfg = cfg;
    PaperAccount restored_account{ restored_cfg };
    PaperVenue restored{ restored_cfg, { "XAUUSD" }, restored_account };

    ASSERT_TRUE(restored.restore(saved));
    EXPECT_EQ(1u, restored.openPositionCount());
    const auto rows = restored.openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, rows.size());
    EXPECT_DOUBLE_EQ(4000.0, rows[0].entry_price);
    EXPECT_DOUBLE_EQ(3995.0, rows[0].sl_price);
    EXPECT_DOUBLE_EQ(4005.0, rows[0].tp_price);
    EXPECT_EQ("test-cid", rows[0].client_order_id);
    EXPECT_EQ("momentum_scalper_XAUUSD", rows[0].attribution);
    EXPECT_FALSE(rows[0].exchange_position_id.empty());
}

TEST_F(PaperVenueTest, RestoreRejectsMalformedPayload)
{
    EXPECT_FALSE(venue.restore(nlohmann::json::object()));
    EXPECT_FALSE(venue.restore(
        nlohmann::json{ { "positions", nlohmann::json::array(
                                             { nlohmann::json::object() }) } }));
}

// ---------------------------------------------------------------------------
// P1 of the 2026-11-27 paper-team reconciliation audit: the exit event is the
// ledger's only venue-truth source, so it must carry the economics, not just
// the fill price. These tests are red on the pre-P1 struct (it has no
// realized_pnl / entry_price / client_order_id / market_type / leverage /
// quanto fields).
// ---------------------------------------------------------------------------

TEST_F(PaperVenueTest, ExitEventCarriesRealizedPnlAndEntryPrice)
{
    // Short 0.01 lot at 3621.38. The protective stop sits at 3625.00 and the
    // mark gaps to 3625.15, so the venue exits at the observed mark (a gap is
    // not forgiven).
    price = 3621.38;
    OrderRequest req = marketOrder(Side::Sell, 0.01, 3625.00, 0.0);
    req.leverage = 1000.0;
    req.client_order_id = "xau_team:xau_bouncy:000001";
    placeAndFill(req);
    ASSERT_EQ(1u, venue.openPositionCount());

    price = 3625.15;
    venue.tick(stamp + 1);

    const auto exits = venue.drainExitEvents();
    ASSERT_EQ(1u, exits.size());
    const PaperExitEvent &exit = exits[0];

    // -3.77 = (3621.38 - 3625.15) * 0.01 lot * 100 oz/lot. The ledger must use
    // the venue's number, not recompute it from PositionManager.
    EXPECT_NEAR(-3.77, exit.realized_pnl, 1e-9);
    EXPECT_DOUBLE_EQ(3621.38, exit.entry_price);
    EXPECT_NEAR(0.06, exit.fee, 1e-9); // closing a short is the BUY leg
    EXPECT_EQ("xau_team:xau_bouncy:000001", exit.client_order_id);
    EXPECT_EQ(MarketType::Cfd, exit.market_type);
    EXPECT_DOUBLE_EQ(1000.0, exit.leverage);
    EXPECT_DOUBLE_EQ(100.0, exit.quanto);
}

TEST_F(PaperVenueTest, ShortCloseChargesBuyLegCommission)
{
    // Gate TradFi bills the commission on the BUY leg only: opening a short is
    // free, closing it costs 6 USDT per lot.
    price = 3600.0;
    placeAndFill(marketOrder(Side::Sell, 0.01));
    ASSERT_EQ(1u, venue.openPositionCount());

    const auto rows = venue.openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, rows.size());
    const auto closed = venue.closeCfdPosition(rows[0].exchange_position_id,
                                               0.01, 0.01);
    ASSERT_TRUE(ok(closed));
    EXPECT_NEAR(0.06, value(closed).fee, 1e-9);
    EXPECT_NEAR(0.06, account.snapshot().cfd.fees_paid_usdt, 1e-9);
}

TEST_F(PaperVenueTest, LongCloseChargesNoCommission)
{
    // The mirror case: entry pays 0.06, the SELL close leg is free.
    price = 3600.0;
    placeAndFill(marketOrder(Side::Buy, 0.01));
    ASSERT_EQ(1u, venue.openPositionCount());

    const auto rows = venue.openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, rows.size());
    const auto closed = venue.closeCfdPosition(rows[0].exchange_position_id,
                                               0.01, 0.01);
    ASSERT_TRUE(ok(closed));
    EXPECT_NEAR(0.0, value(closed).fee, 1e-12);
    EXPECT_NEAR(0.06, account.snapshot().cfd.fees_paid_usdt, 1e-9);
}

TEST_F(PaperVenueTest, TwoExitsSamePositionPartialClose)
{
    // Two 0.005 closes must each charge a pro-rata commission and release a
    // pro-rata margin, and the second must retire the position cleanly.
    price = 3600.0;
    placeAndFill(marketOrder(Side::Sell, 0.01));
    const auto rows = venue.openPositions(MarketType::Cfd);
    ASSERT_EQ(1u, rows.size());
    const std::string pid = rows[0].exchange_position_id;
    const double full_margin = rows[0].locked_margin;

    const auto first = venue.closeCfdPosition(pid, 0.005, 0.01);
    ASSERT_TRUE(ok(first));
    EXPECT_NEAR(0.03, value(first).fee, 1e-9);
    EXPECT_NEAR(full_margin / 2.0, value(first).margin_released, 1e-9);
    {
        const auto partial = venue.openPositions(MarketType::Cfd);
        ASSERT_EQ(1u, partial.size());
        EXPECT_NEAR(0.005, partial[0].lots, 1e-12);
        EXPECT_NEAR(full_margin / 2.0, partial[0].locked_margin, 1e-9);
    }

    const auto second = venue.closeCfdPosition(pid, 0.005, 0.005);
    ASSERT_TRUE(ok(second));
    EXPECT_NEAR(0.03, value(second).fee, 1e-9);
    EXPECT_EQ(0u, venue.openPositionCount());
    EXPECT_NEAR(0.06, account.snapshot().cfd.fees_paid_usdt, 1e-9);
}

// ---------------------------------------------------------------------------
// CFD cross-margin stop-out (operator rule 2026-12-23)
//
// Gate TradFi CFD is cross-margin: total CFD equity (cash + locked margin +
// unrealized) must fall to cfd_stop_out_level x TOTAL locked CFD margin
// before the venue liquidates. A single position losing more than its own
// locked margin must NOT trigger a close.
// ---------------------------------------------------------------------------

TEST_F(PaperVenueTest, CfdLossBeyondOwnMarginDoesNotStopOutUnderCrossMargin)
{
    // 0.01 lot x 100 oz x 4000 = 4000 notional; 1000x -> 4.0 locked margin.
    // At 3995 the position is down 5.0 (more than its own 4.0 margin), which
    // the old per-position rule stopped out. Cross-margin equity is still
    // ~94.94 vs a 0.4 x 4.0 = 1.6 trigger, so the position must stay open.
    PaperConfig config = cfdConfig(100.0);
    VenueHarness h{ config };
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0);
    ASSERT_EQ(1u, h.venue.openPositionCount());

    h.mark = 3995.0;
    h.venue.tick(nowMs());

    const auto snapshot = h.venue.accountSnapshot();
    EXPECT_NEAR(4.0, snapshot.cfd.locked_margin_usdt, 1e-9);
    EXPECT_NEAR(-5.0, snapshot.cfd.unrealized_pnl_usdt, 1e-9);
    EXPECT_NEAR(94.94, snapshot.cfd.cash_usdt
                            + snapshot.cfd.locked_margin_usdt
                            + snapshot.cfd.unrealized_pnl_usdt,
                1e-9);
    EXPECT_EQ(1u, h.venue.openPositionCount());
    EXPECT_TRUE(h.venue.drainExitEvents().empty());
}

TEST_F(PaperVenueTest, CfdCrossMarginStopOutLiquidatesAllPositions)
{
    // Two 0.01-lot longs at 4000: total locked margin 8.0, buy commission
    // 0.12, equity at entry 99.88. Trigger: equity <= 0.4 x 8.0 = 3.2.
    //   equity(P) = 99.88 + 2 * (P - 4000), so P* = 3951.66.
    PaperConfig config = cfdConfig(100.0);
    VenueHarness h{ config };
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0);
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0);
    ASSERT_EQ(2u, h.venue.openPositionCount());

    // One cent above the trigger: equity 3.22 > 3.2 -> nothing closes.
    h.mark = 3951.67;
    h.venue.tick(nowMs());
    EXPECT_EQ(2u, h.venue.openPositionCount());
    EXPECT_TRUE(h.venue.drainExitEvents().empty());

    // At the trigger every CFD position closes with a StopOut event.
    h.mark = 3951.66;
    h.venue.tick(nowMs());
    EXPECT_EQ(0u, h.venue.openPositionCount());
    const auto exits = h.venue.drainExitEvents();
    ASSERT_EQ(2u, exits.size());
    for (const auto &exit : exits)
    {
        EXPECT_EQ(PaperExitReason::StopOut, exit.reason);
        EXPECT_EQ(MarketType::Cfd, exit.market_type);
        EXPECT_NEAR(3951.66, exit.fill_price, 1e-9);
        EXPECT_NEAR(-48.34, exit.realized_pnl, 1e-6);
        EXPECT_NEAR(4.0, exit.closed_qty * exit.quanto * exit.entry_price
                              / exit.leverage,
                    1e-9);
    }
    const auto snapshot = h.venue.accountSnapshot();
    EXPECT_NEAR(0.0, snapshot.cfd.locked_margin_usdt, 1e-9);
    EXPECT_NEAR(3.2, snapshot.cfd.cash_usdt, 1e-6);
    EXPECT_NEAR(-96.68, snapshot.cfd.realized_pnl_usdt, 1e-6);
    EXPECT_NEAR(0.12, snapshot.cfd.fees_paid_usdt, 1e-9);
}

TEST_F(PaperVenueTest, CfdCrossMarginStopOutUsesNetExposure)
{
    // Equal long and short legs: unrealized PnL cancels at any price, so
    // equity stays at 99.94 > 0.4 x 8.0 = 3.2 even if the mark halves.
    PaperConfig config = cfdConfig(100.0);
    VenueHarness h{ config };
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0);
    h.fillMarketOrder(Side::Sell, 0.01, 1000.0);
    ASSERT_EQ(2u, h.venue.openPositionCount());

    h.mark = 3000.0;
    h.venue.tick(nowMs());

    EXPECT_EQ(2u, h.venue.openPositionCount());
    EXPECT_TRUE(h.venue.drainExitEvents().empty());
    const auto snapshot = h.venue.accountSnapshot();
    EXPECT_NEAR(99.94,
                snapshot.cfd.cash_usdt + snapshot.cfd.locked_margin_usdt
                    + snapshot.cfd.unrealized_pnl_usdt,
                1e-9);
}

TEST_F(PaperVenueTest, CfdCrossMarginStopOutSkipsStaleMarks)
{
    PaperConfig config = cfdConfig(100.0);
    VenueHarness h{ config };
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0);

    // 3900 would liquidate (equity ~-0.06), but the mark is stale.
    h.mark = 3900.0;
    h.stamp -= static_cast<std::int64_t>(config.max_mark_age_ms) + 1000;
    h.venue.tick(nowMs());

    EXPECT_EQ(1u, h.venue.openPositionCount());
    EXPECT_TRUE(h.venue.drainExitEvents().empty());
}

TEST_F(PaperVenueTest, MarketSlippageAppliesToEntryAndEngineClose)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0; // 0.10%
    VenueHarness h{ config };
    h.mark = 4000.0;

    const std::string id = h.fillMarketOrder(Side::Buy, 0.01, 1.0);
    ASSERT_EQ(1u, h.reports.size());
    // Buy pays up: 4000 x 1.001.
    EXPECT_NEAR(4004.0, h.reports[0].avg_fill_price, 1e-9);
    EXPECT_EQ(1u, h.venue.openPositionCount());
    const std::string venue_id = h.reports[0].exchange_position_id;
    ASSERT_FALSE(venue_id.empty());

    // Engine close is a SELL: fills 0.10% below the mark.
    h.mark = 4010.0;
    const auto closed = h.venue.closeCfdPosition(venue_id, 0.01, 0.01);
    ASSERT_TRUE(ok(closed));
    EXPECT_NEAR(4010.0 * 0.999, value(closed).exit_price, 1e-9);
    EXPECT_NEAR(4010.0 * 0.999 - 4004.0,
                value(closed).realized_pnl, 1e-9);
}

// ---------------------------------------------------------------------------
// Filled-order slippage recording (2026-12-24)
//
// 1. place() resolves and stores the fresh mark for a market order.
// 2. OrderFlowExecutor then calls trackOrder() with OrderRequest::price, which
//    is 0 for market orders.
// trackOrder() used to overwrite the stored mark with that 0, so every paper
// market fill recorded slippage_bps == 0 even though the venue applied its
// configured directional slippage to the fill price.
// ---------------------------------------------------------------------------

TEST_F(PaperVenueTest, MarketBuySlippageIsRecordedWhenTrackMidPriceIsZero)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0; // 0.10% = 10 bps
    VenueHarness h{ config };
    h.mark = 4000.0;

    h.fillMarketOrder(Side::Buy, 0.01, 1000.0, 0.0, 0.0, "XAUUSD",
                      MarketType::Cfd, /*track_mid_price=*/0.0);

    ASSERT_EQ(1u, h.reports.size());
    const ExecutionReport &report = h.reports[0];
    EXPECT_EQ(OrderStatus::Filled, report.final_status);
    // The mark captured at place() survives the zero track price.
    EXPECT_DOUBLE_EQ(4000.0, report.submit_mid_price);
    // Buy pays up 10 bps: 4000 x 1.001.
    EXPECT_NEAR(4004.0, report.avg_fill_price, 1e-9);
    // calculateSlippageBps: positive = worse fill (Buy paid more).
    EXPECT_NEAR(10.0, report.slippage_bps, 1e-6);

    // The venue's own recorded report carries the same slippage baseline so
    // trades.db stores a non-zero slippage_bps column.
    const auto recorded = h.venue.recentReports(1);
    ASSERT_EQ(1u, recorded.size());
    EXPECT_DOUBLE_EQ(4000.0, recorded[0].submit_mid_price);
    EXPECT_NEAR(10.0, recorded[0].slippage_bps, 1e-6);
}

TEST_F(PaperVenueTest, MarketSellSlippageIsRecordedAsPositiveWhenWorse)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0;
    VenueHarness h{ config };
    h.mark = 4000.0;

    h.fillMarketOrder(Side::Sell, 0.01, 1000.0, 0.0, 0.0, "XAUUSD",
                      MarketType::Cfd, /*track_mid_price=*/0.0);

    ASSERT_EQ(1u, h.reports.size());
    const ExecutionReport &report = h.reports[0];
    EXPECT_EQ(OrderStatus::Filled, report.final_status);
    EXPECT_DOUBLE_EQ(4000.0, report.submit_mid_price);
    // Sell receives less: 4000 x 0.999.
    EXPECT_NEAR(4000.0 * 0.999, report.avg_fill_price, 1e-9);
    // calculateSlippageBps inverts the raw delta for Sell so positive still
    // means a worse fill (received less than the submission mark).
    EXPECT_NEAR(10.0, report.slippage_bps, 1e-6);
}

TEST_F(PaperVenueTest, LimitOrderKeepsItsPriceAndZeroSlippageWithZeroTrackMid)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0;
    VenueHarness h{ config };
    h.mark = 4000.0;

    OrderRequest req;
    req.symbol = "XAUUSD";
    req.side = Side::Buy;
    req.type = OrderType::Limit;
    req.price = 3990.0; // below the mark: rests until the mark crosses
    req.quantity = 0.01;
    req.market_type = MarketType::Cfd;
    req.leverage = 1000.0;
    req.quanto_multiplier = 100.0;
    req.client_order_id = "limit-cid";

    const auto placed = h.venue.place(req);
    ASSERT_TRUE(ok(placed)) << error(placed).message;
    const std::string id = value(placed).order_id;
    // A zero track mid must keep the limit price stored by place().
    h.venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity,
                       /*submit_mid_price=*/0.0, req.client_order_id);
    ASSERT_TRUE(ok(h.venue.pollOrderStatus(id)));
    EXPECT_TRUE(h.reports.empty()); // 4000 has not crossed 3990 yet

    h.mark = 3989.0;
    ASSERT_TRUE(ok(h.venue.pollOrderStatus(id)));
    ASSERT_EQ(1u, h.reports.size());
    const ExecutionReport &report = h.reports[0];
    EXPECT_EQ(OrderStatus::Filled, report.final_status);
    // Limit fills rest at their own price: the configured market slippage
    // must not touch them, and the baseline stays the limit price.
    EXPECT_DOUBLE_EQ(3990.0, report.avg_fill_price);
    EXPECT_DOUBLE_EQ(3990.0, report.submit_mid_price);
    EXPECT_DOUBLE_EQ(0.0, report.slippage_bps);
}

TEST_F(PaperVenueTest, PositiveTrackMidPriceStillOverridesThePlaceMark)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0;
    VenueHarness h{ config };
    h.mark = 4000.0;

    // Existing callers that do supply a positive mid keep their own slippage
    // baseline instead of the mark captured at place().
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0, 0.0, 0.0, "XAUUSD",
                      MarketType::Cfd, /*track_mid_price=*/3990.0);

    ASSERT_EQ(1u, h.reports.size());
    const ExecutionReport &report = h.reports[0];
    EXPECT_DOUBLE_EQ(3990.0, report.submit_mid_price);
    EXPECT_NEAR(4004.0, report.avg_fill_price, 1e-9);
    // Fill 4004 vs tracked mid 3990: worse by ~35.09 bps.
    EXPECT_NEAR((4004.0 - 3990.0) / 3990.0 * 10000.0, report.slippage_bps,
                1e-6);
}

TEST_F(PaperVenueTest, StopLossAndStopOutApplyCloseSideSlippage)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0;
    VenueHarness h{ config };
    h.mark = 4000.0;
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0, /*sl=*/3995.0);

    // Gap through the stop: mark 3990, closing a long is a SELL -> 0.10% less.
    h.mark = 3990.0;
    h.venue.tick(nowMs());
    auto exits = h.venue.drainExitEvents();
    ASSERT_EQ(1u, exits.size());
    EXPECT_EQ(PaperExitReason::StopLoss, exits[0].reason);
    EXPECT_NEAR(3990.0 * 0.999, exits[0].fill_price, 1e-9);

    // Stop-out also uses the closing side's adverse slippage.
    PaperConfig so_config = cfdConfig(100.0);
    so_config.slippage_bps = 10.0;
    VenueHarness so{ so_config };
    so.mark = 4000.0;
    so.fillMarketOrder(Side::Buy, 0.01, 1000.0);
    so.mark = 3901.66; // cross-margin trigger for one 0.01-lot position
    so.venue.tick(nowMs());
    const auto so_exits = so.venue.drainExitEvents();
    ASSERT_EQ(1u, so_exits.size());
    EXPECT_EQ(PaperExitReason::StopOut, so_exits[0].reason);
    EXPECT_NEAR(3901.66 * 0.999, so_exits[0].fill_price, 1e-6);
}

TEST_F(PaperVenueTest, TakeProfitKeepsItsLimitPriceWithSlippageEnabled)
{
    PaperConfig config = cfdConfig(10000.0);
    config.slippage_bps = 10.0;
    VenueHarness h{ config };
    h.mark = 4000.0;
    h.fillMarketOrder(Side::Buy, 0.01, 1000.0, /*sl=*/3995.0,
                      /*tp=*/4005.0);

    h.mark = 4010.0;
    h.venue.tick(nowMs());
    const auto exits = h.venue.drainExitEvents();
    ASSERT_EQ(1u, exits.size());
    EXPECT_EQ(PaperExitReason::TakeProfit, exits[0].reason);
    EXPECT_DOUBLE_EQ(4005.0, exits[0].fill_price);
}

// ---------------------------------------------------------------------------
// Futures leg — the weekend ETH simulation (2026-12-12)
//
// Pins the futures economics the paper engine relies on:
//   1. The futures wallet leg, not the CFD leg, is charged and margined.
//   2. Market fills pay the taker rate; resting/limit fills pay the maker rate.
//   3. A reduce-only order closes FIFO instead of opening a new position.
//   4. The configured catastrophe stop exits at the observed mark.
// ---------------------------------------------------------------------------

class PaperFuturesVenueTest : public ::testing::Test
{
  protected:
    static PaperConfig makeConfig()
    {
        PaperConfig config;
        config.contract_volume["ETH_USDT"] = 0.01; // 1 contract = 0.01 ETH.
        config.futures_catastrophe_stop_pct = 0.05;
        return config;
    }

    PaperConfig cfg{ makeConfig() };
    PaperAccount account{ cfg };
    PaperVenue venue{ cfg, { "ETH_USDT" }, account };
    double price{ 3000.0 };
    std::int64_t stamp{ nowMs() };
    std::vector<ExecutionReport> reports;

    void SetUp() override
    {
        venue.setMarkProvider(
            [this](const Symbol &, MarketType market)
                -> std::optional<PaperMark>
            {
                // A futures order must never be marked from a CFD quote.
                if (MarketType::Futures != market)
                {
                    return std::nullopt;
                }
                return PaperMark{ price, stamp, price, price };
            });
        venue.setCompletionCallback(
            [this](const ExecutionReport &report)
            { reports.push_back(report); });
    }

    OrderRequest marketOrder(Side side, double qty = 1.0)
    {
        OrderRequest req;
        req.symbol = "ETH_USDT";
        req.side = side;
        req.type = OrderType::Market;
        req.quantity = qty;
        req.market_type = MarketType::Futures;
        req.leverage = 10.0;
        req.quanto_multiplier = 0.01;
        req.client_order_id = "eth-test";
        return req;
    }

    std::string placeAndFill(const OrderRequest &req)
    {
        const auto placed = venue.place(req);
        EXPECT_TRUE(ok(placed)) << error(placed).message;
        const std::string id = value(placed).order_id;
        venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity,
                         price, req.client_order_id);
        const auto polled = venue.pollOrderStatus(id);
        EXPECT_TRUE(ok(polled));
        return id;
    }
};

TEST_F(PaperFuturesVenueTest, MarketFillUsesFuturesLegAndTakerFee)
{
    placeAndFill(marketOrder(Side::Buy));

    const auto snapshot = venue.accountSnapshot();
    // 1 contract x 0.01 ETH x 3000 = 30 USDT notional; 10x -> 3 margin.
    EXPECT_DOUBLE_EQ(3.0, snapshot.futures.locked_margin_usdt);
    // Taker 0.05% of 30 = 0.015.
    EXPECT_DOUBLE_EQ(0.015, snapshot.futures.fees_paid_usdt);
    EXPECT_DOUBLE_EQ(0.0, snapshot.cfd.fees_paid_usdt);
    EXPECT_EQ(1u, venue.openPositionCount());

    const auto rows = venue.openPositions(MarketType::Futures);
    ASSERT_EQ(1u, rows.size());
    EXPECT_DOUBLE_EQ(3000.0, rows[0].entry_price);
    // The venue applies the configured catastrophe stop when the entry order
    // carries none: 5% below entry for a long.
    EXPECT_DOUBLE_EQ(2850.0, rows[0].sl_price);
}

TEST_F(PaperFuturesVenueTest, LimitFillPaysTheMakerRate)
{
    OrderRequest req = marketOrder(Side::Buy);
    req.type = OrderType::Limit;
    req.price = 3001.0;
    const auto placed = venue.place(req);
    ASSERT_TRUE(ok(placed));

    const std::string id = value(placed).order_id;
    venue.trackOrder(id, req.symbol, req.side, req.type, req.quantity,
                     price, req.client_order_id);
    // A buy limit above the mark crosses immediately and fills at its price.
    ASSERT_TRUE(ok(venue.pollOrderStatus(id)));

    // Maker 0.02% of 1 x 0.01 x 3001 = 0.006002, rounded UP to 0.0061.
    EXPECT_DOUBLE_EQ(0.0061,
                     venue.accountSnapshot().futures.fees_paid_usdt);
}

TEST_F(PaperFuturesVenueTest, ReduceOnlyOrderClosesAndRealisesPnl)
{
    const std::string entry_id = placeAndFill(marketOrder(Side::Buy));
    // An ordinary entry keeps the paper-fut- id; only closes are tagged.
    EXPECT_EQ(0u, entry_id.rfind("paper-fut-", 0));
    price = 3100.0;

    OrderRequest close = marketOrder(Side::Sell);
    close.reduce_only = true;
    const std::string close_id = placeAndFill(close);
    // The history merge relies on this prefix to show the close time.
    EXPECT_EQ(0u, close_id.rfind("paper_exit_fut-", 0));

    const auto snapshot = venue.accountSnapshot();
    EXPECT_EQ(0u, venue.openPositionCount());
    // (3100 - 3000) x 1 x 0.01 = +1.0 USDT.
    EXPECT_DOUBLE_EQ(1.0, snapshot.futures.realized_pnl_usdt);
    // Open taker 0.015 + close taker 0.0155.
    EXPECT_DOUBLE_EQ(0.0305, snapshot.futures.fees_paid_usdt);
    EXPECT_DOUBLE_EQ(0.0, snapshot.futures.locked_margin_usdt);

    ASSERT_FALSE(reports.empty());
    EXPECT_EQ(OrderStatus::Filled, reports.back().final_status);
}

TEST_F(PaperFuturesVenueTest, OppositeFillNetsInsteadOfHedging)
{
    // Gate's USDT-M account is one-way: an opposite fill closes the existing
    // position instead of opening a hedge leg. The engine's completion
    // handler nets the same way, so the venue must too (2026-12-12).
    placeAndFill(marketOrder(Side::Sell, 1.0));
    ASSERT_EQ(1u, venue.openPositionCount());

    price = 3100.0;
    placeAndFill(marketOrder(Side::Buy, 1.0));

    EXPECT_EQ(0u, venue.openPositionCount());
    // Short entry 3000, exit 3100: (3000 - 3100) * 1 * 0.01 = -1.0 USDT.
    EXPECT_DOUBLE_EQ(-1.0, venue.accountSnapshot().futures.realized_pnl_usdt);
}

TEST_F(PaperFuturesVenueTest, OppositeFillNetsThenOpensTheRemainder)
{
    placeAndFill(marketOrder(Side::Sell, 1.0));
    price = 3100.0;

    // Buy 2: close the short, open the remaining 1 as a long.
    placeAndFill(marketOrder(Side::Buy, 2.0));

    ASSERT_EQ(1u, venue.openPositionCount());
    const auto rows = venue.openPositions(MarketType::Futures);
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ(Side::Buy, rows[0].side);
    EXPECT_DOUBLE_EQ(1.0, rows[0].lots);
    EXPECT_DOUBLE_EQ(3100.0, rows[0].entry_price);
    EXPECT_DOUBLE_EQ(-1.0, venue.accountSnapshot().futures.realized_pnl_usdt);
}

TEST_F(PaperFuturesVenueTest, CatastropheStopExitsAtTheObservedMark)
{
    placeAndFill(marketOrder(Side::Buy));
    price = 2800.0; // below the 5% stop at 2850

    venue.tick(nowMs());

    EXPECT_EQ(0u, venue.openPositionCount());

    auto exits = venue.drainExitEvents();
    ASSERT_EQ(1u, exits.size());
    EXPECT_EQ(PaperExitReason::StopLoss, exits[0].reason);
    EXPECT_EQ(MarketType::Futures, exits[0].market_type);
    EXPECT_DOUBLE_EQ(2800.0, exits[0].fill_price);
    // Gap-honest: the stop fills at the mark, not at 2850.
    EXPECT_DOUBLE_EQ(-2.0, exits[0].realized_pnl);
}

TEST_F(PaperFuturesVenueTest, ReduceOnlyWithoutAPositionIsCancelled)
{
    OrderRequest close = marketOrder(Side::Sell);
    close.reduce_only = true;
    placeAndFill(close);

    ASSERT_EQ(1u, reports.size());
    EXPECT_EQ(OrderStatus::Cancelled, reports[0].final_status);
    EXPECT_EQ(0u, venue.openPositionCount());
}

TEST_F(PaperFuturesVenueTest, FuturesStopOutKeepsTheLegacyPerPositionRule)
{
    // ETH futures still liquidate when one position's loss reaches its own
    // locked margin. The CFD cross-margin rule must not change this leg.
    PaperConfig eth_cfg;
    eth_cfg.contract_volume["ETH_USDT"] = 0.01;
    eth_cfg.initial_balance_usdt = 10000.0;
    eth_cfg.futures_catastrophe_stop_pct = 0.0;
    VenueHarness h{ eth_cfg, "ETH_USDT", 3000.0 };

    // 1 contract x 0.01 ETH x 3000 = 30 notional; 10x -> 3.0 margin.
    h.fillMarketOrder(Side::Buy, 1.0, 10.0, 0.0, 0.0, "ETH_USDT",
                      MarketType::Futures);
    ASSERT_EQ(1u, h.venue.openPositionCount());

    // (2690 - 3000) x 1 x 0.01 = -3.10, beyond the 3.0 locked margin.
    h.mark = 2690.0;
    h.venue.tick(nowMs());

    EXPECT_EQ(0u, h.venue.openPositionCount());
    const auto exits = h.venue.drainExitEvents();
    ASSERT_EQ(1u, exits.size());
    EXPECT_EQ(PaperExitReason::StopOut, exits[0].reason);
    EXPECT_EQ(MarketType::Futures, exits[0].market_type);
    EXPECT_NEAR(-3.10, exits[0].realized_pnl, 1e-9);
}

} // namespace
