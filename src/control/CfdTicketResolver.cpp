// CfdTicketResolver.cpp — see the header for the Gate id inconsistency.

#include "control/CfdTicketResolver.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <limits>

namespace pulse::control
{

namespace
{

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

std::int64_t intValue(const nlohmann::json &value)
{
    // Position/order ids are ~7.2e16 — above 2^53 — so they MUST NOT travel
    // through double: llround(double) rounds to a neighbouring ticket and a
    // close would then hit "Record not found" for a different id.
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

} // namespace

std::string cfdIdString(const nlohmann::json &value)
{
    // A string field is already exact; preserve it as-is.
    if (value.is_string())
    {
        return value.get<std::string>();
    }
    // A float-encoded id has ALREADY lost the low bits when nlohmann parsed
    // it. Refuse it instead of silently rounding to a neighbouring ticket.
    if (value.is_number_float())
    {
        return {};
    }
    if (!value.is_number())
    {
        return {};
    }
    const auto id = intValue(value);
    return 0 == id ? std::string{} : std::to_string(id);
}

std::string resolveCfdOpeningTicket(const nlohmann::json &history,
                                    const std::string &symbol,
                                    const std::string &side, double quantity,
                                    std::int64_t open_time_ms,
                                    std::int64_t tolerance_s)
{
    if (!history.is_object())
    {
        return {};
    }
    const auto data = history.find("data");
    if (data == history.end() || !data->is_object())
    {
        return {};
    }
    const auto list = data->find("list");
    if (list == data->end() || !list->is_array())
    {
        return {};
    }

    // The venue's order side is numeric: 1 = sell, 2 = buy.
    const int want_side = ("buy" == side) ? 2 : 1;
    const std::int64_t open_time_s = open_time_ms / 1000;
    constexpr double kQtyEps = 1e-9;

    std::string best;
    std::int64_t best_gap = std::numeric_limits<std::int64_t>::max();
    for (const auto &order : *list)
    {
        if (!order.is_object())
        {
            continue;
        }
        // Only a FILLED order can be the position's ticket.
        if (4 != intValue(order.value("state", nlohmann::json{})))
        {
            continue;
        }
        // order_opt_type encodes the order kind: 1 = sell open, 2 = buy open,
        // 4 = SL/TP trigger. Exclude the trigger orders; the side match below
        // selects the opening order (a trigger close can share the side, but
        // its time_setup is the CLOSE time, far outside the open window).
        if (4 == intValue(order.value("order_opt_type", nlohmann::json{})))
        {
            continue;
        }
        if (order.value("symbol", std::string{}) != symbol)
        {
            continue;
        }
        if (intValue(order.value("side", nlohmann::json{})) != want_side)
        {
            continue;
        }
        if (std::abs(numberValue(order.value("volume", nlohmann::json{}))
                     - quantity) > kQtyEps)
        {
            continue;
        }
        const auto setup = intValue(order.value("time_setup", nlohmann::json{}));
        const std::int64_t gap = std::llabs(setup - open_time_s);
        if (gap <= tolerance_s && gap < best_gap)
        {
            const auto id = order.find("order_id");
            if (id == order.end())
            {
                continue;
            }
            best_gap = gap;
            best = std::to_string(intValue(*id));
        }
    }
    return best;
}

} // namespace pulse::control
