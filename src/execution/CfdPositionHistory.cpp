// CfdPositionHistory.cpp — see the header for the reconciliation contract.

#include "execution/CfdPositionHistory.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

namespace pulse::execution
{

std::string cfdIdText(const nlohmann::json &value)
{
    if (value.is_string())
    {
        return value.get<std::string>();
    }
    if (value.is_number_float() || !value.is_number())
    {
        return {};
    }
    if (value.is_number_unsigned())
    {
        return std::to_string(value.get<std::uint64_t>());
    }
    return std::to_string(value.get<std::int64_t>());
}

namespace
{

/// `data.list` of a positions/history reply, or nullptr when the envelope is
/// malformed.
const nlohmann::json *historyList(const nlohmann::json &history)
{
    if (!history.is_object())
    {
        return nullptr;
    }
    const auto data = history.find("data");
    if (data == history.end() || !data->is_object())
    {
        return nullptr;
    }
    const auto list = data->find("list");
    if (list == data->end() || !list->is_array())
    {
        return nullptr;
    }
    return &(*list);
}

/// Gate mixes numeric and string encodings across endpoints; accept both.
double numberValue(const nlohmann::json &value)
{
    if (value.is_number())
    {
        return value.get<double>();
    }
    if (value.is_string())
    {
        return std::strtod(value.get_ref<const std::string &>().c_str(),
                           nullptr);
    }
    return 0.0;
}

/// Lossless integer parse for status flags / epoch seconds.
std::int64_t intValue(const nlohmann::json &value)
{
    if (value.is_number_integer())
    {
        return value.get<std::int64_t>();
    }
    if (value.is_number_unsigned())
    {
        return static_cast<std::int64_t>(value.get<std::uint64_t>());
    }
    if (value.is_number_float())
    {
        return static_cast<std::int64_t>(std::llround(value.get<double>()));
    }
    if (value.is_string())
    {
        return std::strtoll(value.get_ref<const std::string &>().c_str(),
                            nullptr, 10);
    }
    return 0;
}

/// String field access that tolerates null / non-string values.
///
/// nlohmann::json::value(key, std::string{}) throws type_error when the key is
/// present with a non-string value (Gate does emit JSON null for optional
/// fields); a malformed row must yield nullopt, not abort the caller.
std::string stringValue(const nlohmann::json &row, const char *key)
{
    const auto it = row.find(key);
    if (it == row.end() || !it->is_string())
    {
        return {};
    }
    return it->get<std::string>();
}

/// Epoch seconds (number or numeric string) -> epoch milliseconds. 0 when
/// absent/non-positive (an open position has time_close "0").
std::int64_t secondsToMs(const nlohmann::json &value)
{
    const double secs = numberValue(value);
    if (secs <= 0.0)
    {
        return 0;
    }
    return static_cast<std::int64_t>(std::llround(secs * 1000.0));
}

/// Gate TradFi position_status semantics (GET /tradfi/positions/history):
///   0 — open / still held (time_close is "0"; partial closes can also keep
///       the position row open until volume_closed reaches volume).
///   1 — closed normally (engine/TP/SL/manual close; close_detail is null).
///   2 — closed by stop-out / forced liquidation; close_detail carries
///       margin_level, stop_out_level, margin and equity (observed on MY
///       ticket 72057594060345460, 2026-12-24: close_detail.stop_out_level
///       = "50"). The close_price / time_close / realized_pnl fields are
///       populated exactly like a normal close, so the row is a usable fill.
/// Unknown statuses stay not-closed: callers gate fill matching on `closed`
/// (EngineServices::closedCfdRowFromHistory), so a new status must be
/// classified deliberately before it can be consumed as a close.
bool isClosedPositionStatus(std::int64_t status)
{
    return 1 == status || 2 == status;
}

std::optional<CfdPositionHistoryRow> parseRow(const nlohmann::json &row)
{
    if (!row.is_object())
    {
        return std::nullopt;
    }
    CfdPositionHistoryRow out;
    const auto id = row.find("position_id");
    if (id == row.end())
    {
        return std::nullopt;
    }
    out.position_id = cfdIdText(*id);
    if (out.position_id.empty())
    {
        return std::nullopt;
    }
    out.symbol = stringValue(row, "symbol");
    if (out.symbol.empty())
    {
        return std::nullopt; // malformed / null symbol
    }
    const std::string dir = stringValue(row, "position_dir");
    if ("Long" == dir)
    {
        out.side = Side::Buy;
    }
    else if ("Short" == dir)
    {
        out.side = Side::Sell;
    }
    else
    {
        return std::nullopt;
    }
    out.volume = numberValue(row.value("volume", nlohmann::json{}));
    if (out.volume <= 0.0)
    {
        return std::nullopt;
    }
    out.price_open = numberValue(row.value("price_open", nlohmann::json{}));
    out.price_close = numberValue(row.value("close_price", nlohmann::json{}));
    out.time_create_ms =
        secondsToMs(row.value("time_create", nlohmann::json{}));
    out.time_close_ms =
        secondsToMs(row.value("time_close", nlohmann::json{}));

    // Gate reports commission as a negative amount (e.g. "-0.06");
    // ExecutionReport::fees is the fee PAID, so store its absolute value.
    const auto detail = row.find("realized_pnl_detail");
    if (detail != row.end() && detail->is_object())
    {
        out.closed_pnl = numberValue(
            detail->value("closed_pnl", nlohmann::json{}));
        out.fee = std::abs(numberValue(detail->value("fee", nlohmann::json{})));
    }

    const auto status = row.find("position_status");
    if (status != row.end()
        && (status->is_string() || status->is_number()))
    {
        // Explicit status is authoritative: 1 (normal close) and 2
        // (stop-out/liquidation) are terminal; 0 (open) and unknown values
        // are not closed even if a stray time_close is present.
        out.closed = isClosedPositionStatus(intValue(*status));
    }
    else
    {
        // Missing/null/non-numeric status: fall back to the close timestamp
        // instead of treating the row as open.
        out.closed = out.time_close_ms > 0;
    }
    return out;
}

} // namespace

std::optional<CfdPositionHistoryRow>
parseCfdPositionHistoryRow(const nlohmann::json &row)
{
    return parseRow(row);
}

std::optional<CfdPositionHistoryRow>
findCfdPositionHistoryRow(const nlohmann::json &history,
                          const std::string &position_id)
{
    if (position_id.empty())
    {
        return std::nullopt;
    }
    const auto *list = historyList(history);
    if (nullptr == list)
    {
        return std::nullopt;
    }
    std::optional<CfdPositionHistoryRow> best;
    for (const auto &item : *list)
    {
        auto row = parseRow(item);
        if (!row.has_value() || row->position_id != position_id)
        {
            continue;
        }
        // Prefer a closed row, then the newest close (a position can appear
        // in several history rows when it was closed in partial legs).
        if (!best.has_value()
            || (row->closed != best->closed ? row->closed
                                            : row->time_close_ms
                                                  >= best->time_close_ms))
        {
            best = std::move(row);
        }
    }
    return best;
}

std::optional<CfdPositionHistoryRow>
findCfdPositionHistoryByKey(const nlohmann::json &history,
                            const std::string &symbol, Side entry_side,
                            double volume, std::int64_t open_time_ms,
                            std::int64_t before_slack_s,
                            std::int64_t after_slack_s,
                            const std::unordered_set<std::string>
                                *excluded_position_ids)
{
    const auto *list = historyList(history);
    if (nullptr == list)
    {
        return std::nullopt;
    }
    const std::int64_t lo = open_time_ms - before_slack_s * 1000;
    const std::int64_t hi = open_time_ms + after_slack_s * 1000;
    std::optional<CfdPositionHistoryRow> best;
    std::int64_t best_gap = std::numeric_limits<std::int64_t>::max();
    for (const auto &item : *list)
    {
        auto row = parseRow(item);
        if (!row.has_value())
        {
            continue;
        }
        if (row->symbol != symbol || row->side != entry_side)
        {
            continue;
        }
        if (nullptr != excluded_position_ids
            && excluded_position_ids->contains(row->position_id))
        {
            continue;
        }
        if (std::abs(row->volume - volume) > 1e-9)
        {
            continue;
        }
        if (row->time_create_ms < lo || row->time_create_ms > hi)
        {
            continue;
        }
        const std::int64_t gap = std::llabs(row->time_create_ms - open_time_ms);
        if (gap < best_gap)
        {
            best_gap = gap;
            best = std::move(row);
        }
    }
    return best;
}

nlohmann::json cfdPositionHistoryFillUpdate(const CfdPositionHistoryRow &row,
                                            const std::string &order_id)
{
    // Mirrors the shape pollCfdOrderStatus synthesizes from an open position
    // (state=2/finished=1) so applyUpdateAndMaybeComplete takes the same path.
    return nlohmann::json{
        { "order_id", order_id },
        { "state", 2 },
        { "finished", 1 },
        { "filled_volume", row.volume },
        { "fill_price", row.price_open },
        { "fee", row.fee },
        { "exchange_position_id", row.position_id },
    };
}

Timestamp cfdTimestampFromMs(std::int64_t ms)
{
    return Timestamp{ std::chrono::duration_cast<Timestamp::duration>(
        std::chrono::milliseconds{ ms }) };
}

} // namespace pulse::execution
