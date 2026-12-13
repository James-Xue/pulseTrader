#pragma once
// JsonId.hpp — lossless JSON id/price parsing for the grid gateway.
//
// Gate's futures order objects mix JSON types: `id` is an integer, while
// `price` and `size` are strings. nlohmann's value<T>() THROWS on a type
// mismatch, and the grid tick has no catch — one open order used to abort
// the engine. Futures/trigger ids can also exceed 2^53 (trigger ids reach
// ~2.1e18), so an id must never travel through double.

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <string>

namespace pulse::grid
{

/// Exact decimal text for an order id (JSON string or integer). A
/// float-encoded id has already lost its low bits in the JSON parser and is
/// refused rather than rounded into a neighbouring ticket.
inline std::string gridIdString(const nlohmann::json &value)
{
    if (value.is_string())
    {
        return value.get<std::string>();
    }
    if (value.is_number_integer())
    {
        return std::to_string(value.get<std::int64_t>());
    }
    if (value.is_number_unsigned())
    {
        return std::to_string(value.get<std::uint64_t>());
    }
    return {};
}

/// Read a price/size field that Gate encodes as a string (futures) or a
/// number. These magnitudes are small, so double is safe here.
inline double gridNumberOrString(const nlohmann::json &value, double fallback)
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
    return fallback;
}

} // namespace pulse::grid
