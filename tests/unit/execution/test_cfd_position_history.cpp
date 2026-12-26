// test_cfd_position_history.cpp — Gate TradFi positions/history parsers.
//
// The venue's position history is the authoritative source for live CFD close
// fills (close_price / closed_pnl / fee / time_close). These tests pin the
// lossless id parsing, sign normalization and matching rules used by
// EngineServices (close/ghost reconciliation) and OrderTracker (quick-fill
// fallback before declaring an order cancelled).

#include "execution/CfdPositionHistory.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_set>

using namespace pulse;
using namespace pulse::execution;

namespace
{

/// A verbatim-shaped row from GET /api/v4/tradfi/positions/history
/// (the 2026-12-15 08:36 closed short, ticket ...108094).
nlohmann::json closedRow()
{
    return nlohmann::json{
        { "position_id", 72057594058108094LL },
        { "symbol", "XAUUSD" },
        { "base_symbol", "XAUUSD" },
        { "settlement_currency", "USD" },
        { "exchange_rate", "1" },
        { "leverage", "1000" },
        { "realized_pnl", "0.65" },
        { "volume", "0.01" },
        { "volume_closed", "0.01" },
        { "price_open", "3677.2" },
        { "position_dir", "Short" },
        { "price_tp", "3671.76" },
        { "price_sl", "3681.76" },
        { "close_price", "3676.49" },
        { "time_close", "1797295615" },
        { "time_create", "1797294964" },
        { "position_status", "1" },
        { "realized_pnl_detail",
          { { "closed_pnl", "0.71" }, { "swap", "0" }, { "fee", "-0.06" } } },
        { "close_detail", nullptr },
    };
}

nlohmann::json historyOf(std::initializer_list<nlohmann::json> rows)
{
    nlohmann::json list = nlohmann::json::array();
    for (const auto &row : rows)
    {
        list.push_back(row);
    }
    return nlohmann::json{ { "data", { { "list", list } } } };
}

} // namespace

TEST(CfdPositionHistory, ParsesNumericIdAndStringFields)
{
    const auto row = parseCfdPositionHistoryRow(closedRow());
    ASSERT_TRUE(row.has_value());
    // The ticket is ~7.2e16 (> 2^53): it must be an exact decimal string.
    EXPECT_EQ("72057594058108094", row->position_id);
    EXPECT_EQ("XAUUSD", row->symbol);
    EXPECT_EQ(Side::Sell, row->side);
    EXPECT_DOUBLE_EQ(0.01, row->volume);
    EXPECT_DOUBLE_EQ(3677.2, row->price_open);
    EXPECT_DOUBLE_EQ(3676.49, row->price_close);
    EXPECT_DOUBLE_EQ(0.71, row->closed_pnl);
    // Gate reports commission negative; the parser stores the paid cost.
    EXPECT_DOUBLE_EQ(0.06, row->fee);
    EXPECT_EQ(1797294964000LL, row->time_create_ms);
    EXPECT_EQ(1797295615000LL, row->time_close_ms);
    EXPECT_TRUE(row->closed);
}

TEST(CfdPositionHistory, ParsesStringIdLongAndPositiveFee)
{
    nlohmann::json row_json = closedRow();
    row_json["position_id"] = "72057594058108094";
    row_json["position_dir"] = "Long";
    row_json["realized_pnl_detail"]["fee"] = 0.06; // already positive
    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ("72057594058108094", row->position_id);
    EXPECT_EQ(Side::Buy, row->side);
    EXPECT_DOUBLE_EQ(0.06, row->fee);
}

TEST(CfdPositionHistory, OpenRowIsNotClosed)
{
    nlohmann::json row_json = closedRow();
    row_json["position_status"] = "0";
    row_json["time_close"] = "0";
    row_json["close_price"] = "0";
    row_json.erase("realized_pnl_detail");
    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_FALSE(row->closed);
    EXPECT_EQ(0LL, row->time_close_ms);
    EXPECT_DOUBLE_EQ(0.0, row->price_close);
    EXPECT_DOUBLE_EQ(0.0, row->closed_pnl);
    EXPECT_DOUBLE_EQ(0.0, row->fee);

    // Numeric status 0 behaves identically, and the explicit open status is
    // authoritative: a stray close timestamp must not mark it closed.
    nlohmann::json numeric_open = closedRow();
    numeric_open["position_status"] = 0;
    const auto open = parseCfdPositionHistoryRow(numeric_open);
    ASSERT_TRUE(open.has_value());
    EXPECT_FALSE(open->closed);
}

TEST(CfdPositionHistory, StatusOneClosedNormallyIsClosed)
{
    // position_status 1 = closed normally (engine/TP/SL/manual close).
    // closedRow() carries the string form; the numeric form must match.
    nlohmann::json row_json = closedRow();
    row_json["position_status"] = 1;
    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_TRUE(row->closed);
}

TEST(CfdPositionHistory, StatusTwoStopOutIsClosed)
{
    // Gate returns position_status 2 when the venue forces the position closed
    // (stop-out / liquidation). Verbatim shape of MY ticket 72057594060345460
    // (2026-12-24): close_detail carries stop_out_level = "50"; the authoritative
    // close fields are populated like a normal close.
    nlohmann::json row_json = closedRow();
    row_json["position_id"] = 72057594060345460LL;
    row_json["position_status"] = "2";
    row_json["close_detail"] = {
        { "margin_level", "48.49" },
        { "stop_out_level", "50" },
        { "margin", "36.716" },
        { "equity", "17.807" },
    };

    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_TRUE(row->closed);
    EXPECT_EQ("72057594060345460", row->position_id);
    EXPECT_DOUBLE_EQ(3676.49, row->price_close);
    EXPECT_DOUBLE_EQ(0.06, row->fee);
    EXPECT_EQ(1797295615000LL, row->time_close_ms);

    // Numeric status 2 is accepted identically.
    row_json["position_status"] = 2;
    const auto numeric = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(numeric.has_value());
    EXPECT_TRUE(numeric->closed);

    // A duplicate-id lookup prefers the status 2 row as the closed fill over
    // a still-open (status 0) row for the same ticket.
    nlohmann::json open_row = closedRow();
    open_row["position_id"] = 72057594060345460LL;
    open_row["position_status"] = "0";
    open_row["time_close"] = "0";
    const auto hit = findCfdPositionHistoryRow(
        historyOf({ open_row, row_json }), "72057594060345460");
    ASSERT_TRUE(hit.has_value());
    EXPECT_TRUE(hit->closed);
    EXPECT_EQ("72057594060345460", hit->position_id);
}

TEST(CfdPositionHistory, RejectsMalformedRows)
{
    EXPECT_FALSE(parseCfdPositionHistoryRow(nlohmann::json::array()).has_value());

    nlohmann::json no_id = closedRow();
    no_id.erase("position_id");
    EXPECT_FALSE(parseCfdPositionHistoryRow(no_id).has_value());

    // A float-encoded ticket has already lost low bits — refuse it.
    nlohmann::json float_id = closedRow();
    float_id["position_id"] = 72057594058108094.0;
    EXPECT_FALSE(parseCfdPositionHistoryRow(float_id).has_value());

    nlohmann::json bad_dir = closedRow();
    bad_dir["position_dir"] = "Flat";
    EXPECT_FALSE(parseCfdPositionHistoryRow(bad_dir).has_value());

    nlohmann::json zero_vol = closedRow();
    zero_vol["volume"] = "0";
    EXPECT_FALSE(parseCfdPositionHistoryRow(zero_vol).has_value());

    // Null / wrong-typed fields must yield nullopt, never a nlohmann throw.
    nlohmann::json null_symbol = closedRow();
    null_symbol["symbol"] = nullptr;
    EXPECT_FALSE(parseCfdPositionHistoryRow(null_symbol).has_value());

    nlohmann::json numeric_symbol = closedRow();
    numeric_symbol["symbol"] = 123;
    EXPECT_FALSE(parseCfdPositionHistoryRow(numeric_symbol).has_value());

    nlohmann::json null_dir = closedRow();
    null_dir["position_dir"] = nullptr;
    EXPECT_FALSE(parseCfdPositionHistoryRow(null_dir).has_value());
}

TEST(CfdPositionHistory, NullStatusFallsBackToCloseTime)
{
    nlohmann::json row_json = closedRow();
    row_json["position_status"] = nullptr;
    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_TRUE(row->closed); // time_close > 0
}

TEST(CfdPositionHistory, MissingStatusFallsBackToCloseTime)
{
    // Absent status uses the close timestamp: present => closed, absent => open.
    nlohmann::json row_json = closedRow();
    row_json.erase("position_status");
    const auto row = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(row.has_value());
    EXPECT_TRUE(row->closed); // time_close > 0

    row_json["time_close"] = "0";
    const auto still_open = parseCfdPositionHistoryRow(row_json);
    ASSERT_TRUE(still_open.has_value());
    EXPECT_FALSE(still_open->closed); // no close timestamp either
}

TEST(CfdPositionHistory, PrefersLatestClosedRowForDuplicateId)
{
    nlohmann::json older_closed = closedRow();
    older_closed["time_close"] = "1797295000";
    older_closed["close_price"] = "3670.00";

    nlohmann::json newer_closed = closedRow();
    newer_closed["time_close"] = "1797295615";
    newer_closed["close_price"] = "3676.49";

    nlohmann::json still_open = closedRow();
    still_open["position_status"] = "0";
    still_open["time_close"] = "0";

    const auto hit = findCfdPositionHistoryRow(
        historyOf({ still_open, older_closed, newer_closed }),
        "72057594058108094");
    ASSERT_TRUE(hit.has_value());
    EXPECT_TRUE(hit->closed);
    EXPECT_EQ(1797295615000LL, hit->time_close_ms);
    EXPECT_DOUBLE_EQ(3676.49, hit->price_close);
}

TEST(CfdPositionHistory, FindsRowByExactId)
{
    nlohmann::json other = closedRow();
    other["position_id"] = 72057594058116262LL;
    const auto history = historyOf({ other, closedRow() });

    const auto hit = findCfdPositionHistoryRow(history, "72057594058108094");
    ASSERT_TRUE(hit.has_value());
    EXPECT_DOUBLE_EQ(3676.49, hit->price_close);
    EXPECT_FALSE(
        findCfdPositionHistoryRow(history, "72057594058108095").has_value());
    EXPECT_FALSE(
        findCfdPositionHistoryRow(history, "").has_value());
    EXPECT_FALSE(
        findCfdPositionHistoryRow(nlohmann::json{}, "72057594058108094")
            .has_value());
}

TEST(CfdPositionHistory, FindsRowByKeyWindowAndClosestOpen)
{
    nlohmann::json earlier = closedRow();
    earlier["position_id"] = 111LL;
    earlier["time_create"] = "1797294900"; // 64 s before the anchor

    nlohmann::json in_window_earlier = closedRow();
    in_window_earlier["position_id"] = 777LL;
    in_window_earlier["time_create"] = "1797294961"; // 3 s before, in window

    nlohmann::json closest = closedRow();
    closest["position_id"] = 222LL;
    closest["time_create"] = "1797294963"; // 1 s before the anchor

    nlohmann::json wrong_side = closedRow();
    wrong_side["position_id"] = 333LL;
    wrong_side["position_dir"] = "Long";
    wrong_side["time_create"] = "1797294964";

    nlohmann::json wrong_volume = closedRow();
    wrong_volume["position_id"] = 444LL;
    wrong_volume["volume"] = "0.02";
    wrong_volume["time_create"] = "1797294964";

    nlohmann::json outside = closedRow();
    outside["position_id"] = 555LL;
    outside["time_create"] = "1797294700"; // 264 s before anchor

    const auto history = historyOf(
        { earlier, in_window_earlier, closest, wrong_side, wrong_volume,
          outside });
    const auto hit = findCfdPositionHistoryByKey(
        history, "XAUUSD", Side::Sell, 0.01, 1797294964000LL);
    ASSERT_TRUE(hit.has_value());
    // Both 777 (-3 s) and 222 (-1 s) are inside the 5 s lookback; 222 is the
    // closest candidate.
    EXPECT_EQ("222", hit->position_id);

    // Long entries map to position_dir=Long.
    nlohmann::json long_row = closedRow();
    long_row["position_id"] = 666LL;
    long_row["position_dir"] = "Long";
    long_row["time_create"] = "1797294964";
    const auto long_hit = findCfdPositionHistoryByKey(
        historyOf({ long_row }), "XAUUSD", Side::Buy, 0.01, 1797294964000LL);
    ASSERT_TRUE(long_hit.has_value());
    EXPECT_EQ("666", long_hit->position_id);

    // Nothing inside the default [-5 s, +120 s] window.
    EXPECT_FALSE(findCfdPositionHistoryByKey(
        historyOf({ outside }), "XAUUSD", Side::Sell, 0.01,
        1797294964000LL).has_value());

    // A position id already claimed by another order must never be matched.
    const std::unordered_set<std::string> excluded{ "222" };
    const auto blocked = findCfdPositionHistoryByKey(
        history, "XAUUSD", Side::Sell, 0.01, 1797294964000LL, 5, 120,
        &excluded);
    ASSERT_TRUE(blocked.has_value());
    EXPECT_EQ("777", blocked->position_id);

    const std::unordered_set<std::string> exclude_all{ "222", "777" };
    EXPECT_FALSE(findCfdPositionHistoryByKey(
        history, "XAUUSD", Side::Sell, 0.01, 1797294964000LL, 5, 120,
        &exclude_all).has_value());
}

TEST(CfdPositionHistory, BuildsSyntheticFillUpdate)
{
    const auto row = parseCfdPositionHistoryRow(closedRow());
    ASSERT_TRUE(row.has_value());
    const auto fill = cfdPositionHistoryFillUpdate(*row, "tracked-id-1");
    EXPECT_EQ("tracked-id-1", fill["order_id"]);
    EXPECT_EQ(2, fill["state"]);
    EXPECT_EQ(1, fill["finished"]);
    EXPECT_DOUBLE_EQ(0.01, fill["filled_volume"]);
    EXPECT_DOUBLE_EQ(3677.2, fill["fill_price"]);
    EXPECT_DOUBLE_EQ(0.06, fill["fee"]);
    EXPECT_EQ("72057594058108094", fill["exchange_position_id"]);
}

TEST(CfdPositionHistory, ConvertsMsToTimestamp)
{
    const Timestamp ts = cfdTimestampFromMs(1797295615000LL);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        ts.time_since_epoch())
                        .count();
    EXPECT_EQ(1797295615000000000LL, ns);
}
