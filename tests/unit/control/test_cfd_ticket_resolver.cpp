// test_cfd_ticket_resolver.cpp — venue ticket resolution for CFD closes.
//
// Gate's live positions list reports a position-record id, while the close
// endpoint keys on the opening order id (positions/history). These tests pin
// the order-history matcher that recovers it.

#include "control/CfdTicketResolver.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <initializer_list>
#include <string>

using namespace pulse::control;

namespace
{

nlohmann::json makeOrder(std::int64_t orderId, int side,
                         const std::string &volume, std::int64_t timeSetup,
                         int optType = 1, int state = 4,
                         const std::string &symbol = "XAUUSD")
{
    return nlohmann::json{
        { "order_id", orderId },
        { "symbol", symbol },
        { "side", side },
        { "volume", volume },
        { "time_setup", timeSetup },
        { "order_opt_type", optType },
        { "state", state },
    };
}

nlohmann::json makeHistory(std::initializer_list<nlohmann::json> orders)
{
    nlohmann::json list = nlohmann::json::array();
    for (const auto &order : orders)
    {
        list.push_back(order);
    }
    return nlohmann::json{ { "data", { { "list", list } } } };
}

} // namespace

TEST(CfdTicketResolver, ResolvesTheFilledOpenOrder)
{
    // The 2026-12-10 live case: position record id ...472, opening order
    // ticket ...469, TP order ...? with order_opt_type 4.
    const auto history = makeHistory({
        makeOrder(72057594056427469LL, 1, "0.01", 1796886186),
        makeOrder(72057594056425266LL, 2, "0.01", 1796886017, 4),
    });

    EXPECT_EQ("72057594056427469",
              resolveCfdOpeningTicket(history, "XAUUSD", "sell", 0.01,
                                      1796886186000LL));
}

TEST(CfdTicketResolver, IgnoresCloseOrdersAndMismatches)
{
    const auto history = makeHistory({
        makeOrder(1, 1, "0.01", 1000, 4),              // TP/SL leg
        makeOrder(2, 2, "0.01", 1000),                 // wrong side
        makeOrder(3, 1, "0.01", 1000, 1, 4, "XAGUSD"), // wrong symbol
        makeOrder(4, 1, "0.02", 1000),                 // wrong volume
        makeOrder(5, 1, "0.01", 5000),                 // outside tolerance
    });

    EXPECT_EQ("", resolveCfdOpeningTicket(history, "XAUUSD", "sell", 0.01,
                                          1000000LL));
}

TEST(CfdTicketResolver, PicksTheClosestOpenOrder)
{
    // order_opt_type 2 = buy open (1 = sell open); the resolver must accept
    // both kinds. Live case 2026-12-10: the buy's opening order was ...44268
    // with order_opt_type 2, which an "open == 1" assumption missed.
    const auto history = makeHistory({
        makeOrder(10, 2, "0.01", 1000, 2),
        makeOrder(11, 2, "0.01", 1005, 2),
    });

    EXPECT_EQ("11", resolveCfdOpeningTicket(history, "XAUUSD", "buy", 0.01,
                                            1004000LL));
}

TEST(CfdTicketResolver, IgnoresTriggerOrdersOfTheSameSide)
{
    // A sell position's TP closes with a BUY trigger (opt 4). It must not be
    // mistaken for a buy position's opening order even though side and
    // volume match.
    const auto history = makeHistory({
        makeOrder(20, 2, "0.01", 1000, 2),  // buy open
        makeOrder(21, 2, "0.01", 9000, 4),  // later TP trigger, same side
    });

    EXPECT_EQ("20", resolveCfdOpeningTicket(history, "XAUUSD", "buy", 0.01,
                                            1001000LL));
}

TEST(CfdTicketResolver, EmptyOrMalformedHistoryFallsBack)
{
    EXPECT_EQ("", resolveCfdOpeningTicket(nlohmann::json{}, "XAUUSD", "sell",
                                          0.01, 0));
    EXPECT_EQ("", resolveCfdOpeningTicket(
                      nlohmann::json{ { "data", nlohmann::json::object() } },
                      "XAUUSD", "sell", 0.01, 0));
}

TEST(CfdTicketResolver, CfdIdStringKeepsAdjacentLargeIdsDistinct)
{
    // 2026-12-13: a long 72057594057470686 and a short 72057594057470687 in
    // the same book. Through double both became 72057594057470688, and the
    // sync merged the two positions into one.
    constexpr std::int64_t long_id = 72'057'594'057'470'686LL;
    constexpr std::int64_t short_id = 72'057'594'057'470'687LL;
    EXPECT_EQ("72057594057470686", cfdIdString(nlohmann::json(long_id)));
    EXPECT_EQ("72057594057470687", cfdIdString(nlohmann::json(short_id)));
    EXPECT_NE(cfdIdString(nlohmann::json(long_id)),
              cfdIdString(nlohmann::json(short_id)));
    // String encodings preserve their exact text.
    EXPECT_EQ("72057594057470687",
              cfdIdString(nlohmann::json("72057594057470687")));
    EXPECT_EQ("", cfdIdString(nlohmann::json()));
    // A float-encoded id is already corrupt (the parser rounded it); refuse
    // it rather than silently addressing a neighbouring ticket.
    EXPECT_EQ("", cfdIdString(nlohmann::json(72057594057470686.0)));
}
