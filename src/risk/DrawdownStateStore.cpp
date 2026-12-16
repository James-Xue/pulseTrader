// DrawdownStateStore.cpp — see the header for the persistence contract.

#include "risk/DrawdownStateStore.hpp"

#include "logging/Logger.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>

namespace pulse::risk
{

using namespace pulse::logging;

namespace
{

/// Read a field that may be a JSON number or a numeric string.
/// Gate mixes encodings, and the state file is operator-readable.
std::optional<double> numberField(const nlohmann::json &object,
                                  const char *key)
{
    const auto it = object.find(key);
    if (it == object.end())
    {
        return std::nullopt;
    }
    if (it->is_number())
    {
        return it->get<double>();
    }
    if (it->is_string())
    {
        return std::strtod(it->get_ref<const std::string &>().c_str(), nullptr);
    }
    return std::nullopt;
}

/// Read utc_day as a signed integer. Reject fractional values: a day number
/// is a count, and a half-day means the file was written by something else.
std::optional<std::int64_t> dayField(const nlohmann::json &object,
                                     const char *key)
{
    const auto it = object.find(key);
    if (it == object.end())
    {
        return std::nullopt;
    }
    if (it->is_number_integer())
    {
        return it->get<std::int64_t>();
    }
    if (it->is_number_unsigned())
    {
        return static_cast<std::int64_t>(it->get<std::uint64_t>());
    }
    if (it->is_number_float())
    {
        const double value = it->get<double>();
        if (std::isfinite(value) && std::floor(value) == value)
        {
            return static_cast<std::int64_t>(value);
        }
        return std::nullopt;
    }
    if (it->is_string())
    {
        return std::strtoll(it->get_ref<const std::string &>().c_str(),
                            nullptr, 10);
    }
    return std::nullopt;
}

} // namespace

std::string drawdownLegsKey(bool futures_enabled, bool cfd_enabled)
{
    if (futures_enabled && cfd_enabled)
    {
        return "futures+cfd";
    }
    if (futures_enabled)
    {
        return "futures";
    }
    if (cfd_enabled)
    {
        return "cfd";
    }
    return {};
}

bool drawdownLegsMatch(const std::string &stored_legs, bool futures_enabled,
                       bool cfd_enabled)
{
    const std::string current = drawdownLegsKey(futures_enabled, cfd_enabled);

    // No mark-to-market leg to measure: never seed baselines.
    if (current.empty())
    {
        return false;
    }

    // A legacy file (no legs field) predates the wired-leg selection and was
    // produced by the two-leg implementation, so it matches only that basis.
    if (stored_legs.empty())
    {
        return "futures+cfd" == current;
    }

    return stored_legs == current;
}

DrawdownStateStore::DrawdownStateStore(std::filesystem::path path)
    : m_path(std::move(path))
{
}

std::optional<DrawdownState> DrawdownStateStore::load() const
{
    std::error_code ec;
    if (!std::filesystem::exists(m_path, ec) || ec)
    {
        return std::nullopt;
    }

    std::ifstream in(m_path);
    if (!in)
    {
        PULSE_LOG_WARN("risk", "Drawdown state {} is unreadable", m_path.string());
        return std::nullopt;
    }

    // 1. Parse without exceptions; a truncated file (power loss) is a normal
    //    condition for a state file, not a fatal error.
    nlohmann::json json = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (json.is_discarded() || !json.is_object())
    {
        PULSE_LOG_WARN("risk", "Drawdown state {} is malformed — ignoring it",
                       m_path.string());
        return std::nullopt;
    }

    // 2. Validate every field. Invalid values must never seed the guard: a
    //    zero baseline would make the next snapshot read as a 100% loss.
    const auto day = dayField(json, "utc_day");
    const auto peak = numberField(json, "peak_equity");
    const auto daily = numberField(json, "daily_start_equity");
    // Optional for forward compatibility with a state file written before the
    // transfer tracker existed: absent means "no transfer applied yet".
    const auto flow_through = dayField(json, "flow_applied_through_s");
    const std::int64_t through = flow_through.value_or(0);
    if (!day.has_value() || *day < 0
        || !peak.has_value() || !std::isfinite(*peak) || *peak <= 0.0
        || !daily.has_value() || !std::isfinite(*daily) || *daily <= 0.0
        || through < 0)
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {} has invalid values — ignoring it",
                       m_path.string());
        return std::nullopt;
    }

    // The leg key is optional for backward compatibility with state files
    // written before it existed. When present it must be a known token: an
    // unknown basis cannot be compared safely, so refuse the whole state.
    std::string legs;
    if (const auto it = json.find("legs"); it != json.end())
    {
        if (!it->is_string())
        {
            PULSE_LOG_WARN("risk",
                           "Drawdown state {} has a non-string legs field — "
                           "ignoring it",
                           m_path.string());
            return std::nullopt;
        }
        legs = it->get<std::string>();
        if ("futures+cfd" != legs && "futures" != legs && "cfd" != legs)
        {
            PULSE_LOG_WARN("risk",
                           "Drawdown state {} has an unknown legs value '{}' "
                           "— ignoring it",
                           m_path.string(), legs);
            return std::nullopt;
        }
    }

    return DrawdownState{ *day, *peak, *daily, through, legs };
}

bool DrawdownStateStore::save(const DrawdownState &state) const
{
    // 1. Refuse to write a state that could poison a later restart.
    if (state.utc_day < 0 || state.flow_applied_through_s < 0
        || !std::isfinite(state.peak_equity) || state.peak_equity <= 0.0
        || !std::isfinite(state.daily_start_equity)
        || state.daily_start_equity <= 0.0)
    {
        PULSE_LOG_WARN("risk",
                       "Refusing to persist invalid drawdown baselines "
                       "(day={}, peak={}, daily={}, flow_through={})",
                       state.utc_day, state.peak_equity,
                       state.daily_start_equity, state.flow_applied_through_s);
        return false;
    }

    // Every new state file must name the leg basis it was summed from so a
    // later wiring change can never compare two different equity bases.
    if ("futures+cfd" != state.legs && "futures" != state.legs
        && "cfd" != state.legs)
    {
        PULSE_LOG_WARN("risk",
                       "Refusing to persist drawdown baselines with invalid "
                       "legs key '{}'",
                       state.legs);
        return false;
    }

    // 2. Ensure the parent directory exists (data/ is normally created by the
    //    engine's lock/db code, but a custom profile may point elsewhere).
    std::error_code ec;
    const auto parent = m_path.parent_path();
    if (!parent.empty())
    {
        std::filesystem::create_directories(parent, ec);
        if (ec)
        {
            PULSE_LOG_WARN("risk",
                           "Cannot create drawdown state directory {}: {}",
                           parent.string(), ec.message());
            return false;
        }
    }

    // 3. Write beside the target and rename over it, so a crash mid-write
    //    leaves the previous good file intact instead of a truncated one.
    std::filesystem::path temporary = m_path;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        if (!out)
        {
            PULSE_LOG_WARN("risk", "Cannot open drawdown state {} for writing",
                           temporary.string());
            return false;
        }
        nlohmann::json json{
            { "utc_day", state.utc_day },
            { "peak_equity", state.peak_equity },
            { "daily_start_equity", state.daily_start_equity },
            { "flow_applied_through_s", state.flow_applied_through_s },
            { "legs", state.legs },
        };
        out << json.dump(2) << '\n';
        out.flush();
        if (!out)
        {
            PULSE_LOG_WARN("risk", "Failed while writing drawdown state {}",
                           temporary.string());
            return false;
        }
    }

    std::filesystem::rename(temporary, m_path, ec);
    if (ec)
    {
        // POSIX rename replaces atomically; Windows refuses when the target
        // exists, so fall back to remove-then-rename there.
        std::error_code remove_ec;
        std::filesystem::remove(m_path, remove_ec);
        ec.clear();
        std::filesystem::rename(temporary, m_path, ec);
    }
    if (ec)
    {
        PULSE_LOG_WARN("risk", "Cannot replace drawdown state {}: {}",
                       m_path.string(), ec.message());
        std::error_code cleanup_ec;
        std::filesystem::remove(temporary, cleanup_ec);
        return false;
    }
    return true;
}

} // namespace pulse::risk
