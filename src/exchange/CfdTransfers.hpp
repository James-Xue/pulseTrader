#pragma once
// CfdTransfers.hpp — external cash-flow accounting for the drawdown breaker.
//
// The TradFi (CFD) account equity moves for two reasons:
//   1. trading PnL — the only thing the drawdown breaker must act on;
//   2. transfers between the main account and the MT5 CFD account.
//
// Treating a transfer as trading PnL is not hypothetical: on 2026-12-10 a
// 27.68 USDT withdrawal (87.68 -> 60.00 equity) was read as a 31.6% loss and
// polluted both the daily and the peak-to-valley drawdown figures.
//
// GET /api/v4/tradfi/transactions returns both kinds:
//
//   {"data":{"list":[
//       {"asset":"USDT","change":"-27.68","time":1796914263,
//        "type":"withdraw","ref_id":"1380150640"}]}}
//
// `change` is signed (deposit positive, withdrawal negative) and `time` is
// Unix seconds. The caller sums the transfers in a bounded window and applies
// the delta to the guard's BASELINES (see DrawdownGuard::applyExternalFlow):
// subtracting from the current equity instead would break continuity at the
// UTC day boundary and on a restart.
//
// Window bounds matter because the equity and the transfer history are two
// separate REST reads:
//   * `after_s`            — the last transfer time already applied
//   * `through_s`          — conservative upper bound derived from the ASSET
//                            read's server timestamp; transfers in the same
//                            second as that read are deferred to the next
//                            heartbeat, so a transfer can never be applied to
//                            an equity snapshot that did not contain it.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

namespace pulse::exchange
{

/// Net signed transfer flow inside one half-open interval (after, through].
struct CfdTransferDelta
{
    double flow = 0.0;            ///< deposits positive, withdrawals negative
    std::int64_t max_time_s = 0;  ///< newest row time included (0 = none)
};

/// Sum the signed USDT transfer changes with `after_s < time <= through_s`.
///
/// Gate's documented empty shape `{"data":{"list":null}}` (and an empty
/// array) is a successful "no transfers" reply and yields a zero delta.
/// Returns std::nullopt only when the reply itself is unusable (no `data`
/// object, or `list` is neither an array nor null). The caller must then keep
/// evaluating RAW equity — fail-safe against a missed loss, logging the
/// failure — instead of disabling the breaker.
///
/// \param reply      parsed GET /tradfi/transactions body
/// \param after_s    exclusive lower bound (last applied transfer time)
/// \param through_s  inclusive upper bound (asset snapshot time minus one
///                   second, see the header comment)
[[nodiscard]] inline std::optional<CfdTransferDelta> cfdTransferDelta(
    const nlohmann::json &reply, std::int64_t after_s, std::int64_t through_s)
{
    if (!reply.is_object())
    {
        return std::nullopt;
    }
    const auto data = reply.find("data");
    if (data == reply.end() || !data->is_object())
    {
        return std::nullopt;
    }
    const auto list = data->find("list");

    // A missing `list` is a malformed reply; null is the documented "empty
    // history" shape. The distinction matters: the former is logged and the
    // caller falls back to raw equity, the latter is a successful zero delta.
    if (list == data->end())
    {
        return std::nullopt;
    }
    if (list->is_null())
    {
        return CfdTransferDelta{};
    }
    if (!list->is_array())
    {
        return std::nullopt;
    }

    CfdTransferDelta delta;
    for (const auto &row : *list)
    {
        if (!row.is_object())
        {
            continue;
        }

        // 1. Timestamp: integer in practice; accept a numeric string because
        //    Gate mixes encodings across TradFi endpoints.
        std::int64_t timestamp = 0;
        const auto time = row.find("time");
        if (time != row.end())
        {
            if (time->is_number_integer())
            {
                timestamp = time->get<std::int64_t>();
            }
            else if (time->is_number_unsigned())
            {
                timestamp =
                    static_cast<std::int64_t>(time->get<std::uint64_t>());
            }
            else if (time->is_string())
            {
                timestamp = std::strtoll(
                    time->get_ref<const std::string &>().c_str(), nullptr, 10);
            }
            else
            {
                continue;
            }
        }
        if (timestamp <= after_s || timestamp > through_s)
        {
            continue;
        }

        // 2. The CFD account settles in USDT only. A row without an asset is
        //    accepted (older replies omitted it); other assets are not part
        //    of this account's USD-equivalent equity.
        const auto asset = row.value("asset", std::string{});
        if (!asset.empty() && asset != "USDT")
        {
            continue;
        }

        // 3. change is signed and may arrive as a string ("5.5", "-27.68").
        double change = 0.0;
        const auto change_field = row.find("change");
        if (change_field != row.end())
        {
            if (change_field->is_number())
            {
                change = change_field->get<double>();
            }
            else if (change_field->is_string())
            {
                change = std::strtod(
                    change_field->get_ref<const std::string &>().c_str(),
                    nullptr);
            }
            else
            {
                continue;
            }
        }
        if (!std::isfinite(change))
        {
            continue;
        }
        delta.flow += change;
        delta.max_time_s = std::max(delta.max_time_s, timestamp);
    }
    return delta;
}

} // namespace pulse::exchange
