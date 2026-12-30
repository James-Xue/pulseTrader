// DrawdownStateStore.cpp — see the header for the persistence contract.

#include "risk/DrawdownStateStore.hpp"

#include "core/PulseError.hpp"
#include "logging/Logger.hpp"
#include "risk/DrawdownGuard.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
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

/// Strict optional boolean field: absent => present=false; any non-bool type
/// makes the caller treat the whole state as corrupt.
bool parseBoolField(const nlohmann::json &object, const char *key,
                    bool &present, bool &value)
{
    const auto it = object.find(key);
    present = (it != object.end());
    if (!present)
    {
        value = false;
        return true;
    }
    if (!it->is_boolean())
    {
        return false;
    }
    value = it->get<bool>();
    return true;
}

/// Strict optional unsigned 32-bit field (halt_reason). Accepts JSON
/// integers only — floats, strings and booleans are corrupt. Absent => 0.
bool parseU32Field(const nlohmann::json &object, const char *key,
                   std::uint32_t &value)
{
    const auto it = object.find(key);
    if (it == object.end())
    {
        value = 0;
        return true;
    }
    if (it->is_number_unsigned())
    {
        const auto raw = it->get<std::uint64_t>();
        if (raw > std::numeric_limits<std::uint32_t>::max())
        {
            return false;
        }
        value = static_cast<std::uint32_t>(raw);
        return true;
    }
    if (it->is_number_integer())
    {
        const auto raw = it->get<std::int64_t>();
        if (raw < 0
            || raw > static_cast<std::int64_t>(
                   std::numeric_limits<std::uint32_t>::max()))
        {
            return false;
        }
        value = static_cast<std::uint32_t>(raw);
        return true;
    }
    return false;
}

/// Strict optional non-negative int64 field (halted_at_s). Accepts JSON
/// integers only; absent => 0.
bool parseInt64NonNegField(const nlohmann::json &object, const char *key,
                           std::int64_t &value)
{
    const auto it = object.find(key);
    if (it == object.end())
    {
        value = 0;
        return true;
    }
    if (it->is_number_unsigned())
    {
        const auto raw = it->get<std::uint64_t>();
        if (raw
            > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max()))
        {
            return false;
        }
        value = static_cast<std::int64_t>(raw);
        return true;
    }
    if (it->is_number_integer())
    {
        const auto raw = it->get<std::int64_t>();
        if (raw < 0)
        {
            return false;
        }
        value = raw;
        return true;
    }
    return false;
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

DrawdownLoadResult DrawdownStateStore::loadDetailed() const
{
    std::lock_guard<std::mutex> io_lock(m_ioMutex);

    const auto corrupt = []() -> DrawdownLoadResult
    {
        DrawdownLoadResult bad;
        bad.status = DrawdownLoadStatus::Corrupt;
        return bad;
    };
    const auto missing = []() -> DrawdownLoadResult
    {
        DrawdownLoadResult none;
        none.status = DrawdownLoadStatus::Missing;
        return none;
    };

    std::error_code ec;
    const bool exists = std::filesystem::exists(m_path, ec);
    if (ec)
    {
        // An unreadable directory/stat error is not "first run": fail closed.
        PULSE_LOG_WARN("risk", "Cannot inspect drawdown state {}: {}",
                       m_path.string(), ec.message());
        return corrupt();
    }
    if (!exists)
    {
        return missing();
    }

    std::ifstream in(m_path);
    if (!in)
    {
        PULSE_LOG_WARN("risk", "Drawdown state {} is unreadable", m_path.string());
        return corrupt();
    }

    // 1. Parse without exceptions; a truncated file (power loss) is a normal
    //    condition for a state file, not a fatal error.
    nlohmann::json json = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (json.is_discarded() || !json.is_object())
    {
        PULSE_LOG_WARN("risk", "Drawdown state {} is malformed — ignoring it",
                       m_path.string());
        return corrupt();
    }

    // 2. Optional halt fields (schema v2). Absent = legacy v1 file, which
    //    loads as not halted (per requirement). Wrong types are corrupt: a
    //    latch that cannot be read must never be guessed away.
    bool halted_key_present = false;
    bool halted = false;
    std::uint32_t halt_reason = 0;
    std::int64_t halted_at_s = 0;
    if (!parseBoolField(json, "halted", halted_key_present, halted)
        || !parseU32Field(json, "halt_reason", halt_reason)
        || !parseInt64NonNegField(json, "halted_at_s", halted_at_s))
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {} has invalid halt fields — ignoring it",
                       m_path.string());
        return corrupt();
    }

    // 3. Validate every baseline field. Invalid values must never seed the
    //    guard: a zero baseline would make the next snapshot read as a 100%
    //    loss. Zero/zero is accepted only for a v2 halt-only/empty state.
    const auto day = dayField(json, "utc_day");
    const auto peak = numberField(json, "peak_equity");
    const auto daily = numberField(json, "daily_start_equity");
    // Optional for forward compatibility with a state file written before the
    // transfer tracker existed: absent means "no transfer applied yet".
    const auto flow_through = dayField(json, "flow_applied_through_s");
    const std::int64_t through = flow_through.value_or(0);
    if (!day.has_value() || !peak.has_value() || !daily.has_value()
        || !std::isfinite(*peak) || !std::isfinite(*daily) || *peak < 0.0
        || *daily < 0.0 || through < 0)
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {} has invalid values — ignoring it",
                       m_path.string());
        return corrupt();
    }

    const bool zero_baselines = (0.0 == *peak && 0.0 == *daily);
    if (!zero_baselines)
    {
        // Normal baselines: both positive and the day non-negative.
        if (*peak <= 0.0 || *daily <= 0.0 || *day < 0)
        {
            PULSE_LOG_WARN("risk",
                           "Drawdown state {} has invalid values — ignoring it",
                           m_path.string());
            return corrupt();
        }
    }
    else if (!halted_key_present || *day < -1)
    {
        // A zero-baseline state exists only in schema v2 (halt-only or
        // empty). Without the `halted` key it is a legacy/partial file.
        PULSE_LOG_WARN("risk",
                       "Drawdown state {} has zero baselines without valid "
                       "v2 halt fields — ignoring it",
                       m_path.string());
        return corrupt();
    }

    // 4. The leg key is optional for backward compatibility with state files
    //    written before it existed (legacy = two-leg basis). When present it
    //    must be a known token: an unknown basis cannot be compared safely,
    //    so refuse the whole state. A zero-baseline v2 state always names it,
    //    but may name no leg ("none" or "") when the live stack has no
    //    mark-to-market leg wired (a spot-only profile still persists its
    //    wiring-independent halt latch). Positive baselines keep requiring a
    //    real leg basis so a saved peak can never be compared across leg sets.
    std::string legs;
    if (const auto it = json.find("legs"); it != json.end())
    {
        if (!it->is_string())
        {
            PULSE_LOG_WARN("risk",
                           "Drawdown state {} has a non-string legs field — "
                           "ignoring it",
                           m_path.string());
            return corrupt();
        }
        legs = it->get<std::string>();
        const bool known_legs =
            ("futures+cfd" == legs || "futures" == legs || "cfd" == legs);
        const bool no_legs = legs.empty() || "none" == legs;
        if (!known_legs && !(zero_baselines && no_legs))
        {
            PULSE_LOG_WARN("risk",
                           "Drawdown state {} has an unknown legs value '{}' "
                           "— ignoring it",
                           m_path.string(), legs);
            return corrupt();
        }
        if ("none" == legs)
        {
            legs.clear(); // canonical "no mark-to-market leg" token
        }
    }
    else if (zero_baselines)
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {} has zero baselines without a legs "
                       "field — ignoring it",
                       m_path.string());
        return corrupt();
    }

    // 5. Fail-closed normalisation of inconsistent halt field pairs: a
    //    recorded reason is never dropped, and a halted latch never loses
    //    its reason (3001 DrawdownLimitHit).
    if (halted && 0 == halt_reason)
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {}: halted without a reason — "
                       "normalising to DrawdownLimitHit (3001)",
                       m_path.string());
        halt_reason =
            static_cast<std::uint32_t>(ErrorCode::DrawdownLimitHit);
    }
    else if (!halted && 0 != halt_reason)
    {
        PULSE_LOG_WARN("risk",
                       "Drawdown state {}: halt reason {} recorded while "
                       "halted=false — treating as halted (fail-closed)",
                       m_path.string(), halt_reason);
        halted = true;
    }
    if (!halted)
    {
        halted_at_s = 0;
    }

    DrawdownLoadResult result;
    result.status = DrawdownLoadStatus::Ok;
    DrawdownState state;
    state.utc_day = *day;
    state.peak_equity = *peak;
    state.daily_start_equity = *daily;
    state.flow_applied_through_s = through;
    state.legs = legs;
    state.halted = halted;
    state.halt_reason = halt_reason;
    state.halted_at_s = halted_at_s;
    result.state = std::move(state);
    return result;
}

std::optional<DrawdownState> DrawdownStateStore::load() const
{
    return loadDetailed().state;
}

bool DrawdownStateStore::save(const DrawdownState &state) const
{
    std::lock_guard<std::mutex> io_lock(m_ioMutex);

    // 1. Refuse to write a state that could poison a later restart.
    if (state.flow_applied_through_s < 0 || state.halted_at_s < 0)
    {
        PULSE_LOG_WARN("risk",
                       "Refusing to persist drawdown state with negative "
                       "flow/halt timestamps (flow_through={}, halted_at_s={})",
                       state.flow_applied_through_s, state.halted_at_s);
        return false;
    }

    const bool zero_baselines =
        (0.0 == state.peak_equity && 0.0 == state.daily_start_equity);
    if (zero_baselines)
    {
        // Halt-only / empty v2 state (before the first baseline): the fresh
        // guard's day key is -1, or a real UTC day once one is known.
        if (state.utc_day < -1)
        {
            PULSE_LOG_WARN("risk",
                           "Refusing to persist zero-baseline drawdown state "
                           "with invalid day {}",
                           state.utc_day);
            return false;
        }
    }
    else if (state.utc_day < 0 || !std::isfinite(state.peak_equity)
             || state.peak_equity <= 0.0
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

    // Every state file with baselines must name the leg basis it was summed
    // from so a later wiring change can never compare two different equity
    // bases. A zero-baseline v2 state (halt-only / empty) carries no equity
    // basis, so it may also name no leg ("none" or empty) when the live stack
    // has no mark-to-market leg wired; the halt latch is wiring-independent
    // and must survive a restart on a spot-only profile too. Normalise the
    // explicit "none" token to the canonical empty string.
    const bool known_legs =
        ("futures+cfd" == state.legs || "futures" == state.legs
         || "cfd" == state.legs);
    const bool no_legs = state.legs.empty() || "none" == state.legs;
    if (!known_legs && !(zero_baselines && no_legs))
    {
        PULSE_LOG_WARN("risk",
                       "Refusing to persist drawdown state with invalid "
                       "legs key '{}' (zero_baselines={})",
                       state.legs, zero_baselines);
        return false;
    }
    const std::string legs_token = known_legs ? state.legs : std::string{};

    // Canonical halt fields: an unhalted state never carries a stale reason
    // or timestamp, and a halted state always carries a reason.
    const bool halted = state.halted;
    const std::uint32_t halt_reason =
        halted ? (state.halt_reason != 0
                      ? state.halt_reason
                      : static_cast<std::uint32_t>(
                            ErrorCode::DrawdownLimitHit))
               : 0u;
    const std::int64_t halted_at_s = halted ? state.halted_at_s : 0;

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
            { "legs", legs_token },
            { "halted", halted },
            { "halt_reason", halt_reason },
            { "halted_at_s", halted_at_s },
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

DrawdownState snapshotDrawdownState(const DrawdownGuard &guard,
                                    std::int64_t flow_applied_through_s,
                                    const std::string &legs)
{
    DrawdownState state;
    state.utc_day = guard.dayKey();
    state.peak_equity = guard.peakEquity();
    state.daily_start_equity = guard.dailyStartEquity();
    state.flow_applied_through_s = flow_applied_through_s;
    state.legs = legs;
    state.halted = guard.isHalted();
    state.halt_reason = state.halted
        ? static_cast<std::uint32_t>(guard.haltReason())
        : 0u;
    state.halted_at_s = state.halted ? guard.haltedAtS() : 0;
    return state;
}

DrawdownRestoreResult restoreDrawdownGuard(
    const DrawdownStateStore &store, DrawdownGuard &guard,
    bool futures_enabled, bool cfd_enabled,
    bool accept_legacy_empty_legs)
{
    DrawdownRestoreResult result;

    DrawdownLoadResult loaded = store.loadDetailed();
    result.status = loaded.status;
    result.state = loaded.state;

    if (DrawdownLoadStatus::Corrupt == loaded.status)
    {
        // Fail closed: an existing state file we cannot read may have held a
        // latch. Halt new entries until the operator resumes trading.
        guard.restoreHalt(ErrorCode::DrawdownLimitHit, 0);
        result.corrupt_halted = true;
        return result;
    }

    if (DrawdownLoadStatus::Ok != loaded.status || !loaded.state.has_value())
    {
        // Missing file: fresh install / first run — unhalted, no seed.
        return result;
    }

    const DrawdownState &state = *loaded.state;

    // 1. Restore the latch independently of the baselines: a halt is
    //    wiring-independent and must never be discarded by a leg mismatch,
    //    and a halt-only state carries no baselines at all.
    if (state.halted)
    {
        guard.restoreHalt(static_cast<ErrorCode>(state.halt_reason),
                          state.halted_at_s);
        result.halt_restored = true;
    }

    // 2. Seed baselines only when they exist and were summed from this
    //    wiring (or from a legacy file the caller accepts as this stack's).
    if (state.hasBaselines())
    {
        const bool legs_ok =
            (accept_legacy_empty_legs && state.legs.empty())
            || drawdownLegsMatch(state.legs, futures_enabled, cfd_enabled);
        if (legs_ok)
        {
            guard.seedEquity(state.peak_equity, state.daily_start_equity,
                             state.utc_day);
            result.baselines_seeded = true;
        }
        else
        {
            result.legs_mismatch = true;
        }
    }

    return result;
}

} // namespace pulse::risk
