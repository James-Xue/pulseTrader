// ManualHedgeRegistry.cpp — see the header for the ownership contract.

#include "control/ManualHedgeRegistry.hpp"

#include "logging/Logger.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

namespace pulse::control
{

using namespace pulse::logging;

namespace
{

/// Trim ASCII whitespace. Operator input is pasted from the Gate app, so
/// stray spaces and newlines are common.
std::string trim(std::string value)
{
    const auto is_space = [](unsigned char c)
    { return 0 != std::isspace(c); };
    value.erase(value.begin(),
                std::find_if(value.begin(), value.end(),
                             [&](unsigned char c) { return !is_space(c); }));
    value.erase(std::find_if(value.rbegin(), value.rend(),
                             [&](unsigned char c) { return !is_space(c); })
                    .base(),
                value.end());
    return value;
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

std::int64_t intValue(const nlohmann::json &value)
{
    // Order/position ids are ~7.2e16 — above 2^53 — so they MUST NOT travel
    // through double: rounding would silently address a neighbouring ticket.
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
        return static_cast<std::int64_t>(
            std::llround(value.get<double>()));
    }
    if (value.is_string())
    {
        return std::strtoll(value.get_ref<const std::string &>().c_str(),
                            nullptr, 10);
    }
    return 0;
}

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// Compare two ids that may be decimal integers or arbitrary strings.
/// Numeric comparison avoids the 1e16 precision trap of parsing via double.
bool sameId(const std::string &left, const std::string &right)
{
    if (left.empty() || right.empty())
    {
        return false;
    }
    const auto parse = [](const std::string &text, std::int64_t &out) -> bool
    {
        char *end = nullptr;
        errno = 0;
        const long long parsed = std::strtoll(text.c_str(), &end, 10);
        if (0 != errno || nullptr == end || '\0' != *end)
        {
            return false;
        }
        out = static_cast<std::int64_t>(parsed);
        return true;
    };
    std::int64_t left_number = 0;
    std::int64_t right_number = 0;
    if (parse(left, left_number) && parse(right, right_number))
    {
        return left_number == right_number;
    }
    return left == right;
}

/// The venue's order side is numeric: 1 = sell, 2 = buy.
std::string sideFromOrderSide(int side)
{
    return 2 == side ? "buy" : "sell";
}

/// Extract `data.list` from a raw TradFi reply; nullptr when absent.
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
    return &*list;
}

} // namespace

bool sameHedgeId(const std::string &left, const std::string &right)
{
    return sameId(left, right);
}

ManualHedgeRegistry::ManualHedgeRegistry(std::filesystem::path path)
    : m_path{ std::move(path) }
{
}

bool ManualHedgeRegistry::load()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries.clear();

    std::error_code ec;
    if (!std::filesystem::exists(m_path, ec))
    {
        return true; // First run: an empty registry is valid.
    }

    std::ifstream input(m_path);
    if (!input.is_open())
    {
        PULSE_LOG_WARN("control",
                       "Manual hedge registry: cannot open {} ({}); starting "
                       "empty",
                       m_path.string(), ec.message());
        return false;
    }

    nlohmann::json document = nlohmann::json::parse(input, nullptr, false);
    if (document.is_discarded() || !document.is_object())
    {
        PULSE_LOG_ERROR("control",
                        "Manual hedge registry: {} is not valid JSON; "
                        "starting empty",
                        m_path.string());
        return false;
    }
    // nlohmann's value<T>() throws when a key exists with another type (a
    // hand-edited `"schema": "1"` or `"volume": "0.02"`). The contract is to
    // fail closed to an empty registry, never to abort the engine at startup.
    std::size_t cleared_engine_ids = 0;
    try
    {
        if (document.value("schema", 0) != 1)
        {
            PULSE_LOG_ERROR(
                "control",
                "Manual hedge registry: {} has unsupported schema {}; "
                "starting empty",
                m_path.string(), document.value("schema", 0));
            return false;
        }

        const auto hedges = document.find("hedges");
        if (hedges == document.end() || !hedges->is_array())
        {
            PULSE_LOG_ERROR("control",
                            "Manual hedge registry: {} has no hedges array; "
                            "starting empty",
                            m_path.string());
            return false;
        }

        for (const auto &row : *hedges)
        {
            if (!row.is_object())
            {
                continue;
            }
            ManualHedgeOrder entry;
            entry.id = row.value("id", std::string{});
            entry.kind = row.value("kind", std::string{});
            entry.symbol = row.value("symbol", std::string{ "XAUUSD" });
            entry.side = row.value("side", std::string{});
            entry.volume = row.value("volume", 0.0);
            entry.order_id = row.value("order_id", std::string{});
            entry.exchange_position_id =
                row.value("exchange_position_id", std::string{});
            entry.engine_position_id =
                row.value("engine_position_id", std::string{});
            entry.status = row.value("status", std::string{ "pending" });
            entry.note = row.value("note", std::string{});
            entry.created_at_ms =
                row.value("created_at_ms", std::int64_t{ 0 });

            const bool kind_ok = ("order" == entry.kind
                                  || "position" == entry.kind);
            const bool status_ok = ("pending" == entry.status
                                    || "bound" == entry.status
                                    || "orphaned" == entry.status);
            if (entry.id.empty() || !kind_ok || !status_ok)
            {
                PULSE_LOG_WARN(
                    "control",
                    "Manual hedge registry: dropping malformed entry "
                    "(id '{}', kind '{}', status '{}')",
                    entry.id, entry.kind, entry.status);
                continue;
            }

            // Engine-local ids are only valid for the process that bound
            // them: venue imports reuse `<symbol>_<side>_sync` across
            // restarts and the generated `_N` counter starts at 1 every
            // process. A persisted engine id is therefore stale by
            // definition (2026-12-16: orphaned entries kept `_sync` ids and
            // re-tagged the next restored XAUUSD position as a hedge). Drop
            // it here; the first sync re-binds it from the durable venue id
            // via bindEnginePosition().
            if (!entry.engine_position_id.empty())
            {
                entry.engine_position_id.clear();
                ++cleared_engine_ids;
            }
            m_entries.push_back(std::move(entry));
        }
    }
    catch (const nlohmann::json::exception &error)
    {
        PULSE_LOG_ERROR("control",
                        "Manual hedge registry: {} holds a malformed field "
                        "({}); starting empty",
                        m_path.string(), error.what());
        m_entries.clear();
        return false;
    }

    if (0 < cleared_engine_ids)
    {
        PULSE_LOG_INFO("control",
                       "Manual hedge registry: cleared {} stale engine-local "
                       "position id{} from {}",
                       cleared_engine_ids,
                       1 == cleared_engine_ids ? "" : "s",
                       m_path.string());
        if (!saveLocked())
        {
            PULSE_LOG_WARN("control",
                           "Manual hedge registry: could not persist cleared "
                           "engine ids to {}",
                           m_path.string());
        }
    }

    PULSE_LOG_INFO("control", "Manual hedge registry: loaded {} entr{} from {}",
                   m_entries.size(), 1 == m_entries.size() ? "y" : "ies",
                   m_path.string());
    return true;
}

bool ManualHedgeRegistry::save() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return saveLocked();
}

bool ManualHedgeRegistry::saveLocked() const
{
    // Atomic replacement so a crash mid-write cannot leave a half file that
    // the next start would refuse to load (and thereby stop protecting the
    // operator's hedge).
    std::error_code ec;
    const auto parent = m_path.parent_path();
    if (!parent.empty())
    {
        std::filesystem::create_directories(parent, ec);
        if (ec)
        {
            PULSE_LOG_ERROR("control",
                            "Manual hedge registry: cannot create {}: {}",
                            parent.string(), ec.message());
            return false;
        }
    }

    nlohmann::json document;
    document["schema"] = 1;
    document["hedges"] = nlohmann::json::array();
    for (const auto &entry : m_entries)
    {
        document["hedges"].push_back(entryJsonLocked(entry));
    }

    std::filesystem::path temporary = m_path;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        if (!output.is_open())
        {
            PULSE_LOG_ERROR("control",
                            "Manual hedge registry: cannot write {}",
                            temporary.string());
            return false;
        }
        output << document.dump(2) << '\n';
        output.flush();
        if (!output.good())
        {
            PULSE_LOG_ERROR("control",
                            "Manual hedge registry: write failed for {}",
                            temporary.string());
            return false;
        }
    }

    std::filesystem::rename(temporary, m_path, ec);
    if (ec)
    {
        std::filesystem::remove(m_path, ec);
        ec.clear();
        std::filesystem::rename(temporary, m_path, ec);
        if (ec)
        {
            std::filesystem::remove(temporary, ec);
            PULSE_LOG_ERROR("control",
                            "Manual hedge registry: rename to {} failed: {}",
                            m_path.string(), ec.message());
            return false;
        }
    }
    return true;
}

std::ptrdiff_t ManualHedgeRegistry::findLocked(const std::string &id) const
{
    for (std::size_t index = 0; index < m_entries.size(); ++index)
    {
        const auto &entry = m_entries[index];
        // Engine-local ids are only a usable identity while the entry is
        // bound in this process. An orphaned or stale value must not resolve
        // to a registration (and must never be what a removal acts on).
        const bool by_engine =
            "bound" == entry.status && sameId(entry.engine_position_id, id);
        if (sameId(entry.id, id) || sameId(entry.order_id, id)
            || sameId(entry.exchange_position_id, id) || by_engine)
        {
            return static_cast<std::ptrdiff_t>(index);
        }
    }
    return -1;
}

nlohmann::json ManualHedgeRegistry::entryJsonLocked(
    const ManualHedgeOrder &entry) const
{
    return nlohmann::json{
        { "id", entry.id },
        { "kind", entry.kind },
        { "symbol", entry.symbol },
        { "side", entry.side },
        { "volume", entry.volume },
        { "order_id", entry.order_id },
        { "exchange_position_id", entry.exchange_position_id },
        { "engine_position_id", entry.engine_position_id },
        { "status", entry.status },
        { "note", entry.note },
        { "created_at_ms", entry.created_at_ms },
    };
}

Result<nlohmann::json> ManualHedgeRegistry::add(
    const nlohmann::json &params)
{
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: params must be an object" };
    }

    const std::string order_id = trim(params.value("order_id", ""));
    const std::string position_id = trim(params.value("position_id", ""));
    const std::string generic_id = trim(params.value("id", ""));
    std::string kind = trim(params.value("kind", ""));

    if (order_id.empty() && position_id.empty() && generic_id.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: an order_id or position_id is "
                           "required" };
    }

    std::string raw_id;
    if (!position_id.empty())
    {
        raw_id = position_id;
    }
    else if (!order_id.empty())
    {
        raw_id = order_id;
    }
    else
    {
        raw_id = generic_id;
    }

    if (kind.empty())
    {
        if (!position_id.empty())
        {
            kind = "position";
        }
        else if (!order_id.empty())
        {
            kind = "order";
        }
        else
        {
            // A bare id is an opening-order ticket by default; the caller
            // (EngineServices) flips it to "position" when it matches an open
            // position's exchange id.
            kind = "order";
        }
    }
    if ("order" != kind && "position" != kind)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: kind must be 'order' or "
                           "'position'" };
    }

    std::string side = trim(params.value("side", ""));
    std::transform(side.begin(), side.end(), side.begin(),
                   [](unsigned char c)
                   { return static_cast<char>(std::tolower(c)); });
    if (!side.empty() && "buy" != side && "sell" != side)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: side must be 'buy' or 'sell'" };
    }

    const double volume = params.value("volume", 0.0);
    if (volume < 0.0)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: volume must be >= 0" };
    }

    std::string symbol = trim(params.value("symbol", "XAUUSD"));
    if (symbol.empty())
    {
        symbol = "XAUUSD";
    }

    std::lock_guard<std::mutex> lock(m_mutex);

    const auto existing = findLocked(raw_id);
    if (existing >= 0)
    {
        // Idempotent re-add: refresh the operator-supplied fields only.
        auto &entry = m_entries[static_cast<std::size_t>(existing)];
        if (volume > 0.0)
        {
            entry.volume = volume;
        }
        if (!side.empty())
        {
            entry.side = side;
        }
        if (params.contains("note"))
        {
            entry.note = params.value("note", std::string{});
        }
        (void)saveLocked();
        return entryJsonLocked(entry);
    }

    ManualHedgeOrder entry;
    entry.id = raw_id;
    entry.kind = kind;
    entry.symbol = symbol;
    entry.side = side;
    entry.volume = volume;
    entry.note = params.value("note", std::string{});
    // engine_position_id is deliberately NOT read from params: it is
    // process-local identity and may only be assigned by bindEnginePosition()
    // after the engine resolves a live position. Trusting a caller-supplied
    // value let add_hedge_order carry a forged engine id into the sync
    // adoption path and re-tag an unrelated position as a hedge.
    entry.created_at_ms = nowMs();
    if ("position" == kind)
    {
        entry.exchange_position_id = raw_id;
    }
    else
    {
        entry.order_id = raw_id;
    }
    m_entries.push_back(std::move(entry));

    if (!saveLocked())
    {
        // Roll back the in-memory insert: a registration the operator was
        // told failed must not silently take effect until restart.
        m_entries.pop_back();
        return PulseError{ ErrorCode::InternalError,
                           "add_hedge_order: could not persist the registry" };
    }
    return entryJsonLocked(m_entries.back());
}

bool ManualHedgeRegistry::remove(const std::string &id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto index = findLocked(id);
    if (index < 0)
    {
        return false;
    }
    const auto offset = static_cast<std::size_t>(index);
    const auto removed = std::move(m_entries[offset]);
    m_entries.erase(m_entries.begin() + offset);
    if (!saveLocked())
    {
        // Keep the in-memory state consistent with the file.
        m_entries.insert(m_entries.begin() + offset, removed);
        PULSE_LOG_ERROR("control",
                        "Manual hedge registry: remove failed to persist; "
                        "entry kept");
        return false;
    }
    return true;
}

std::optional<ManualHedgeOrder> ManualHedgeRegistry::take(
    const std::string &id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto index = findLocked(id);
    if (index < 0)
    {
        return std::nullopt;
    }
    const auto offset = static_cast<std::size_t>(index);
    const auto removed = std::move(m_entries[offset]);
    m_entries.erase(m_entries.begin() + offset);
    if (!saveLocked())
    {
        m_entries.insert(m_entries.begin() + offset, removed);
        PULSE_LOG_ERROR("control",
                        "Manual hedge registry: take failed to persist; "
                        "entry kept");
        return std::nullopt;
    }
    return removed;
}

nlohmann::json ManualHedgeRegistry::list() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json result;
    result["schema"] = 1;
    result["hedges"] = nlohmann::json::array();
    for (const auto &entry : m_entries)
    {
        result["hedges"].push_back(entryJsonLocked(entry));
    }
    return result;
}

bool ManualHedgeRegistry::isHedgeExchangeId(
    const std::string &exchange_id) const
{
    if (exchange_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    // Match the venue record id AND the opening ticket: a fill-created
    // position carries the ticket as its exchange_position_id until the next
    // sync adopts it into the record id.
    return std::ranges::any_of(
        m_entries,
        [&](const auto &entry)
        {
            return sameId(entry.exchange_position_id, exchange_id)
                || sameId(entry.order_id, exchange_id);
        });
}

bool ManualHedgeRegistry::isHedgeEnginePositionId(
    const std::string &id, const std::string &exchange_position_id) const
{
    if (id.empty() || exchange_position_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    // Engine-local ids are not durable: a venue import is named
    // `<symbol>_<side>_sync` and the `_sync` slot is reused when a position
    // closes and another appears. Accept an engine id only while the entry is
    // still BOUND and its venue identity (record id or opening ticket) agrees
    // with the position being tested. This stops an orphaned registration
    // such as `XAUUSD_Sell_sync` from re-tagging an unrelated position.
    return std::ranges::any_of(
        m_entries,
        [&](const auto &entry)
        {
            return "bound" == entry.status
                && sameId(entry.engine_position_id, id)
                && (sameId(entry.exchange_position_id, exchange_position_id)
                    || sameId(entry.order_id, exchange_position_id));
        });
}

int ManualHedgeRegistry::bindPending(
    const std::vector<VenuePositionRow> &rows, const nlohmann::json &history)
{
    // Bind in three ways:
    //   1. A position-kind entry already carries the venue record id; bind as
    //      soon as that id appears in the book.
    //   2. A bare id recorded as an order ticket may actually be a venue
    //      position-record id whose position was not imported yet.
    //   3. An order-kind entry carries the opening ticket; match it to the
    //      FILLED order in the history, then to the venue row with the same
    //      symbol/side/volume and the closest open time (the inverse of
    //      resolveCfdOpeningTicket).
    //
    // When two entries resolve to the same venue position (the operator
    // recorded the same hedge by ticket and by position id), the later one is
    // merged into the earlier instead of being left pending: otherwise a
    // remove could delete one entry while the other re-tags the position.
    constexpr std::int64_t kOpenTimeToleranceMs = 180'000;
    constexpr double kQtyEps = 1e-9;

    std::lock_guard<std::mutex> lock(m_mutex);

    const nlohmann::json *orders = historyList(history);
    int bound = 0;
    std::vector<std::string> merged_ids;

    const auto partnerIndex = [&](const std::string &exchange_id,
                                  std::size_t self)
        -> std::optional<std::size_t>
    {
        for (std::size_t index = 0; index < m_entries.size(); ++index)
        {
            if (index == self)
            {
                continue;
            }
            if (sameId(m_entries[index].exchange_position_id, exchange_id))
            {
                return index;
            }
        }
        return std::nullopt;
    };

    const auto mergeInto = [](ManualHedgeOrder &partner,
                              const ManualHedgeOrder &entry)
    {
        if (partner.order_id.empty())
        {
            partner.order_id = entry.order_id;
        }
        // Engine-local ids are never inherited from a venue binding; the
        // next relabel assigns the surviving entry's current-process id.
        if (partner.volume <= 0.0)
        {
            partner.volume = entry.volume;
        }
        if (partner.side.empty())
        {
            partner.side = entry.side;
        }
        if (partner.note.empty())
        {
            partner.note = entry.note;
        }
        partner.status = "bound";
    };

    const auto bindRow = [](ManualHedgeOrder &entry,
                            const VenuePositionRow &row)
    {
        entry.exchange_position_id = row.exchange_position_id;
        entry.status = "bound";
        // A venue-row binding only knows the durable venue id; any earlier
        // engine id belongs to a previous binding/process and must not
        // survive the rekey.
        entry.engine_position_id.clear();
        if (entry.volume <= 0.0)
        {
            entry.volume = row.volume;
        }
        if (entry.side.empty())
        {
            entry.side = row.side;
        }
    };

    for (std::size_t index = 0; index < m_entries.size(); ++index)
    {
        auto &entry = m_entries[index];

        // The opening-ticket candidate matched through the order history.
        // Empty when this entry has no history-resolvable ticket.
        std::string history_ticket;
        bool ticket_from_exchange_id = false;

        if (!entry.exchange_position_id.empty())
        {
            const auto row = std::ranges::find_if(
                rows,
                [&](const VenuePositionRow &candidate)
                {
                    return sameId(candidate.exchange_position_id,
                                  entry.exchange_position_id);
                });
            if (row != rows.end())
            {
                if ("bound" != entry.status)
                {
                    if (const auto partner =
                            partnerIndex(row->exchange_position_id, index);
                        partner.has_value())
                    {
                        mergeInto(m_entries[*partner], entry);
                        merged_ids.push_back(entry.id);
                    }
                    else
                    {
                        bindRow(entry, *row);
                        ++bound;
                    }
                }
                continue;
            }

            // The venue snapshot does not list this exchange id. A bound
            // order-kind entry (or a position-kind entry that already carries
            // an order_id) has resolved its venue identity; do not rebind it
            // from a partial snapshot. A position-kind entry with no order_id
            // may be a fill-created twin whose exchange id is the OPENING
            // TICKET — resolve that ticket through history, and when it binds
            // keep the ticket in order_id so the sync adoption can still
            // recognise the twin. Orphaned ticket-keyed entries keep retrying
            // too, so a transient history outage cannot strand them.
            if (("bound" == entry.status
                 && ("order" == entry.kind || !entry.order_id.empty()))
                || ("position" != entry.kind)
                || !entry.order_id.empty())
            {
                continue;
            }
            history_ticket = entry.exchange_position_id;
            ticket_from_exchange_id = true;
        }
        else
        {
            if ("order" != entry.kind || entry.order_id.empty())
            {
                continue;
            }

            // A bare id is recorded as an order ticket when it did not match
            // the book at add time, but it may in fact be a venue
            // position-record id whose position had not been imported yet
            // (the client sync cadence is ~10 s). Match the rows by id before
            // consulting the order history, or such an entry would never bind.
            {
                const auto row = std::ranges::find_if(
                    rows,
                    [&](const VenuePositionRow &candidate)
                    {
                        return sameId(candidate.exchange_position_id,
                                      entry.order_id)
                            || sameId(candidate.exchange_position_id,
                                      entry.id);
                    });
                if (row != rows.end())
                {
                    if (const auto partner =
                            partnerIndex(row->exchange_position_id, index);
                        partner.has_value())
                    {
                        mergeInto(m_entries[*partner], entry);
                        merged_ids.push_back(entry.id);
                    }
                    else
                    {
                        bindRow(entry, *row);
                        ++bound;
                        PULSE_LOG_INFO(
                            "control",
                            "Manual hedge {} bound to venue position {} "
                            "(bare id matched the book)",
                            entry.id, entry.exchange_position_id);
                    }
                    continue;
                }
            }
            history_ticket = entry.order_id;
        }

        if (history_ticket.empty() || nullptr == orders)
        {
            continue;
        }

        for (const auto &order : *orders)
        {
            if (!order.is_object())
            {
                continue;
            }
            // An id token with a decimal point/exponent has already lost its
            // low bits in the JSON parser; it cannot be matched safely.
            const auto order_id_value =
                order.value("order_id", nlohmann::json{});
            if (order_id_value.is_number_float())
            {
                continue;
            }
            const std::string order_id =
                std::to_string(intValue(order_id_value));
            if (!sameId(order_id, history_ticket))
            {
                continue;
            }
            // Only a FILLED opening order can own a position; trigger
            // orders (SL/TP) are not position tickets.
            if (4 != intValue(order.value("state", nlohmann::json{}))
                || 4 == intValue(order.value("order_opt_type",
                                             nlohmann::json{})))
            {
                continue;
            }
            const std::string symbol =
                order.value("symbol", std::string{});
            if (!entry.symbol.empty() && symbol != entry.symbol)
            {
                continue;
            }
            const std::string side = sideFromOrderSide(
                static_cast<int>(intValue(order.value("side",
                                                     nlohmann::json{}))));
            if (!entry.side.empty() && side != entry.side)
            {
                continue;
            }
            const double volume = numberValue(
                order.value("volume", nlohmann::json{}));
            if (entry.volume > 0.0
                && std::abs(volume - entry.volume) > kQtyEps)
            {
                continue;
            }
            const std::int64_t setup_ms = intValue(order.value(
                "time_setup", nlohmann::json{})) * 1000;

            const VenuePositionRow *best = nullptr;
            std::int64_t best_gap = kOpenTimeToleranceMs + 1;
            for (const auto &row : rows)
            {
                if (row.symbol != symbol || row.side != side
                    || std::abs(row.volume - volume) > kQtyEps)
                {
                    continue;
                }
                const std::int64_t gap = std::llabs(
                    row.open_time_ms - setup_ms);
                if (gap <= kOpenTimeToleranceMs && gap < best_gap)
                {
                    best_gap = gap;
                    best = &row;
                }
            }
            if (nullptr == best)
            {
                continue;
            }

            // When the ticket came from a fill twin's exchange id, preserve it
            // in order_id before bindRow() replaces exchange_position_id with
            // the venue record id.
            if (ticket_from_exchange_id)
            {
                entry.order_id = history_ticket;
            }
            if (const auto partner =
                    partnerIndex(best->exchange_position_id, index);
                partner.has_value())
            {
                mergeInto(m_entries[*partner], entry);
                merged_ids.push_back(entry.id);
            }
            else
            {
                bindRow(entry, *best);
                ++bound;
                PULSE_LOG_INFO("control",
                               "Manual hedge {} bound to venue position {}",
                               entry.id, entry.exchange_position_id);
            }
            break;
        }
    }

    if (!merged_ids.empty())
    {
        m_entries.erase(
            std::remove_if(
                m_entries.begin(), m_entries.end(),
                [&](const ManualHedgeOrder &entry)
                {
                    return std::ranges::any_of(
                        merged_ids, [&](const std::string &id)
                        { return sameId(entry.id, id); });
                }),
            m_entries.end());
    }

    if ((bound > 0 || !merged_ids.empty()) && !saveLocked())
    {
        PULSE_LOG_ERROR("control",
                        "Manual hedge registry: bound {} entr{} but could not "
                        "persist",
                        bound, 1 == bound ? "y" : "ies");
    }
    return bound;
}

bool ManualHedgeRegistry::bindEnginePosition(
    const std::string &exchange_position_id,
    const std::string &engine_position_id)
{
    if (exchange_position_id.empty() || engine_position_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto &entry : m_entries)
    {
        if (sameId(entry.exchange_position_id, exchange_position_id)
            || sameId(entry.order_id, exchange_position_id))
        {
            const bool changed =
                entry.engine_position_id != engine_position_id
                || "bound" != entry.status;
            entry.engine_position_id = engine_position_id;
            entry.status = "bound";
            if (changed)
            {
                (void)saveLocked();
            }
            return true;
        }
    }
    return false;
}

bool ManualHedgeRegistry::retargetExchangePosition(
    const std::string &exchange_position_id,
    const std::string &new_exchange_position_id)
{
    if (exchange_position_id.empty() || new_exchange_position_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto &entry : m_entries)
    {
        // Venue identity (record id or opening ticket) is the durable link.
        // Engine-local ids are recycled (`_sync`, `_N`) and are never
        // consulted here, so a stale engine id cannot retarget a
        // registration onto an unrelated position.
        const bool by_old =
            sameId(entry.exchange_position_id, exchange_position_id)
            || sameId(entry.order_id, exchange_position_id);
        if (!by_old)
        {
            continue;
        }
        if (sameId(entry.exchange_position_id, new_exchange_position_id))
        {
            return true;
        }
        entry.exchange_position_id = new_exchange_position_id;
        entry.status = "bound";
        (void)saveLocked();
        return true;
    }
    return false;
}

bool ManualHedgeRegistry::matchesPendingOrder(
    const VenuePositionRow &row) const
{
    constexpr double kQtyEps = 1e-9;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &entry : m_entries)
    {
        if ("pending" != entry.status || "order" != entry.kind)
        {
            continue;
        }
        if (!entry.symbol.empty() && entry.symbol != row.symbol)
        {
            continue;
        }
        if (!entry.side.empty() && entry.side != row.side)
        {
            continue;
        }
        if (entry.volume > 0.0
            && std::abs(entry.volume - row.volume) > kQtyEps)
        {
            continue;
        }
        return true;
    }
    return false;
}

std::optional<ManualHedgeOrder> ManualHedgeRegistry::findByExchangeId(
    const std::string &exchange_position_id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &entry : m_entries)
    {
        if (sameId(entry.exchange_position_id, exchange_position_id)
            || sameId(entry.order_id, exchange_position_id))
        {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<ManualHedgeOrder> ManualHedgeRegistry::find(
    const std::string &id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto index = findLocked(id);
    if (index < 0)
    {
        return std::nullopt;
    }
    return m_entries[static_cast<std::size_t>(index)];
}

bool ManualHedgeRegistry::markOrphaned(
    const std::string &exchange_position_id)
{
    if (exchange_position_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto &entry : m_entries)
    {
        // The durable venue record id wins when present: an entry bound to
        // venue P (order_id = opening ticket T) is still live when a stale
        // fill twin carrying T is pruned. Only fall back to the opening
        // ticket when the entry has no venue record id yet.
        const bool by_exchange =
            sameId(entry.exchange_position_id, exchange_position_id);
        const bool by_ticket = entry.exchange_position_id.empty()
            && sameId(entry.order_id, exchange_position_id);
        if ((!by_exchange && !by_ticket) || "orphaned" == entry.status)
        {
            continue;
        }
        entry.status = "orphaned";
        // The venue id is what revives the registration when its row
        // reappears (bindEnginePosition). The engine-local id belongs to this
        // process and may be recycled by another position; keeping it here is
        // what let a stale registration re-tag an unrelated `_sync` row.
        entry.engine_position_id.clear();
        (void)saveLocked();
        return true;
    }
    return false;
}

bool ManualHedgeRegistry::removeByExchangeId(
    const std::string &exchange_position_id)
{
    if (exchange_position_id.empty())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
    {
        if (sameId(it->exchange_position_id, exchange_position_id)
            || sameId(it->order_id, exchange_position_id))
        {
            const auto removed = std::move(*it);
            const auto offset = it - m_entries.begin();
            m_entries.erase(it);
            if (!saveLocked())
            {
                // Keep the in-memory state consistent with the file.
                m_entries.insert(m_entries.begin() + offset, removed);
                PULSE_LOG_ERROR("control",
                                "Manual hedge registry: remove failed to "
                                "persist; entry kept");
                return false;
            }
            return true;
        }
    }
    return false;
}

std::vector<ManualHedgeOrder> ManualHedgeRegistry::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_entries;
}

bool ManualHedgeRegistry::empty() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_entries.empty();
}

} // namespace pulse::control
