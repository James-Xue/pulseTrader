// TradeAttribution.cpp — canonical trade/account-level attribution
// (requirement #27). See TradeAttribution.hpp and recon-27.md §2/§4.

#include "trade_recorder/TradeAttribution.hpp"

#include "trade_recorder/AttributionRules.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace pulse::trade_recorder
{

namespace
{

/// Pick recorded (schema v5) provenance among a trip's entry or exit legs.
/// Manual wins over strategy for mixed scale-ins; among strategy legs the
/// first in time order wins.
const TradeRecord *selectRecorded(const AttributionTrip &trip, bool exits_only,
                                  std::string &cls, std::string &key)
{
    const TradeRecord *strategy_leg = nullptr;
    for (std::size_t i = 0; i < trip.legs.size(); ++i)
    {
        if (trip.is_exit[i] != exits_only)
        {
            continue;
        }
        const TradeRecord &leg = *trip.legs[i];
        const std::string recorded_cls =
            attribution::normalizeClass(leg.attribution_class);
        if ("manual" == recorded_cls)
        {
            cls = "manual";
            key = "manual";
            return &leg;
        }
        if ("strategy" == recorded_cls && nullptr == strategy_leg)
        {
            strategy_leg = &leg;
        }
    }
    if (nullptr == strategy_leg)
    {
        return nullptr;
    }
    cls = "strategy";
    key = strategy_leg->attribution_key;
    if (!attribution::isUsableStrategyTag(key))
    {
        key = attribution::strategyKeyFor("", strategy_leg->strategy_name,
                                          strategy_leg->client_order_id);
    }
    return strategy_leg;
}

/// First usable canonical strategy key among a trip's exit legs.
std::string keyFromExitLegs(const AttributionTrip &trip)
{
    for (std::size_t i = 0; i < trip.legs.size(); ++i)
    {
        if (!trip.is_exit[i])
        {
            continue;
        }
        const TradeRecord &leg = *trip.legs[i];
        const std::string key = attribution::strategyKeyFor(
            "", leg.strategy_name, leg.client_order_id);
        if ("unattributed" != key)
        {
            return key;
        }
    }
    return "unattributed";
}

/// Assign one binary class/key/source to a trip (recon-27 §2.3).
void classifyTrip(AttributionTrip &trip)
{
    const auto finish = [&trip](std::string cls, std::string key,
                                std::string source, bool ambiguous,
                                bool recorded)
    {
        trip.attribution_class = std::move(cls);
        if ("manual" == trip.attribution_class)
        {
            key = "manual";
        }
        if (key.empty())
        {
            key = "unattributed";
        }
        trip.attribution_key = key;
        trip.attribution_family = "manual" == trip.attribution_class
                                      ? std::string("manual")
                                      : attribution::familyForKey(key);
        trip.attribution_source = std::move(source);
        trip.ambiguous = ambiguous;
        trip.recorded = recorded;
    };

    // 1. Recorded provenance on any entry leg.
    if (!trip.orphan)
    {
        std::string cls;
        std::string key;
        if (nullptr != selectRecorded(trip, /*exits_only=*/false, cls, key))
        {
            finish(cls, key, "recorded", false, true);
            return;
        }
    }

    // 2. Entry-leg evidence (pre-v5 / legacy rows).
    bool unclassified = false;
    if (!trip.orphan)
    {
        const TradeRecord &entry = *trip.entry_leg;

        // 2a. Synthetic app/sync/hedge opening leg.
        if (entry.order_id.starts_with("ext_open_"))
        {
            finish("manual", "manual", "entry_ext_open", false, false);
            return;
        }
        // 2b. Manual trace in the entry's attribution fields.
        if (attribution::isManualTrace(entry.strategy_name)
            || attribution::isManualTrace(entry.client_order_id))
        {
            finish("manual", "manual", "entry_manual_trace", false, false);
            return;
        }
        // 2c. Team / pack tag — strategy_name first, then client_order_id.
        for (int pass = 0; pass < 2; ++pass)
        {
            const std::string &probe =
                0 == pass ? entry.strategy_name : entry.client_order_id;
            if (!attribution::isUsableStrategyTag(probe))
            {
                continue;
            }
            const attribution::ParsedTag parsed =
                attribution::parseStrategyTag(probe);
            if (parsed.found && "sim_mirror" != parsed.family)
            {
                finish("strategy", parsed.key,
                       "pack" == parsed.family ? "entry_pack_tag"
                                               : "entry_team_tag",
                       false, false);
                return;
            }
        }
        // 2d. Pre-attribution mirror marker only.
        for (const std::string *probe :
             { &entry.strategy_name, &entry.client_order_id })
        {
            if (!attribution::isUsableStrategyTag(*probe))
            {
                continue;
            }
            const attribution::ParsedTag parsed =
                attribution::parseStrategyTag(*probe);
            if (parsed.found && "sim_mirror" == parsed.family)
            {
                finish("strategy", "sim_mirror", "entry_sim_mirror", false,
                       false);
                return;
            }
        }
        // 2e. Plain strategy name (engine instance / signal contributor).
        if (attribution::isUsableStrategyTag(entry.strategy_name))
        {
            finish("strategy", entry.strategy_name, "entry_strategy_name",
                   false, false);
            return;
        }
        // 2f. Plain client order tag.
        if (attribution::isUsableStrategyTag(entry.client_order_id))
        {
            finish("strategy", entry.client_order_id, "entry_client_id", false,
                   false);
            return;
        }
        // 2g. Nothing proves the origin.
        unclassified = true;
    }

    // 3. Ambiguous entry confirmed by the exit's recorded provenance.
    if (unclassified)
    {
        std::string cls;
        std::string key;
        if (nullptr != selectRecorded(trip, /*exits_only=*/true, cls, key))
        {
            finish(cls, key, "exit_recorded_origin", false, true);
            return;
        }
    }

    // 4. Orphan trips (no entry leg).
    if (trip.orphan)
    {
        std::string cls;
        std::string key;
        if (nullptr != selectRecorded(trip, /*exits_only=*/true, cls, key))
        {
            finish(cls, key, "orphan_recorded", false, true);
            return;
        }
        bool any_ext_close = false;
        bool any_manual_trace = false;
        bool any_strategy_close = false;
        for (std::size_t i = 0; i < trip.legs.size(); ++i)
        {
            if (!trip.is_exit[i])
            {
                continue;
            }
            const TradeRecord &leg = *trip.legs[i];
            if (leg.order_id.starts_with("ext_close_"))
            {
                any_ext_close = true;
            }
            if (attribution::isManualTrace(leg.strategy_name)
                || attribution::isManualTrace(leg.client_order_id))
            {
                any_manual_trace = true;
            }
            if (leg.order_id.starts_with("close_")
                || leg.order_id.starts_with("paper_exit_"))
            {
                any_strategy_close = true;
            }
        }
        if (any_ext_close)
        {
            finish("manual", "manual", "orphan_ext_close", false, false);
            return;
        }
        if (any_manual_trace)
        {
            finish("manual", "manual", "orphan_manual_trace", false, false);
            return;
        }
        if (any_strategy_close)
        {
            const std::string orphan_key = keyFromExitLegs(trip);
            finish("strategy", orphan_key, "orphan_strategy_close",
                   "unattributed" == orphan_key, false);
            return;
        }
        const std::string orphan_key = keyFromExitLegs(trip);
        if ("unattributed" != orphan_key)
        {
            finish("strategy", orphan_key, "orphan_exit_strategy", false,
                   false);
            return;
        }
        finish("strategy", "unattributed", "legacy_orphan_untagged", true,
               false);
        return;
    }

    // 2g with no exit provenance to resolve it: keep the historical strategy
    // default, but flag the ambiguity instead of hiding it.
    finish("strategy", "unattributed", "legacy_unclassified", true, false);
}

} // namespace

std::string beijingDayKey(std::int64_t timestamp_ns)
{
    constexpr std::int64_t kNsPerSec = 1'000'000'000LL;
    std::int64_t secs = timestamp_ns / kNsPerSec;
    if (timestamp_ns < 0 && 0 != timestamp_ns % kNsPerSec)
    {
        --secs; // floor division for pre-epoch timestamps
    }
    secs += 8 * 3600; // Beijing is UTC+8 (no DST)
    std::int64_t days = secs / 86400;
    if (secs < 0 && 0 != secs % 86400)
    {
        --days;
    }

    // Howard Hinnant's civil_from_days: days since 1970-01-01 -> y/m/d.
    const std::int64_t z = days + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::uint64_t doe =
        static_cast<std::uint64_t>(z - era * 146097);
    const std::uint64_t yoe =
        (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t year = static_cast<std::int64_t>(yoe) + era * 400;
    const std::uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::uint64_t mp = (5 * doy + 2) / 153;
    const std::uint64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::uint64_t month = mp < 10 ? mp + 3 : mp - 9;
    year += (month <= 2 ? 1 : 0);

    const auto two_digits = [](std::uint64_t value)
    {
        return value < 10 ? "0" + std::to_string(value)
                          : std::to_string(value);
    };
    return std::to_string(year) + "-" + two_digits(month) + "-"
           + two_digits(day);
}

std::vector<AttributionTrip>
buildTrips(const std::vector<TradeRecord> &rows)
{
    std::map<std::string, std::vector<const TradeRecord *>> groups;
    for (const auto &row : rows)
    {
        if ("filled" != row.final_status)
        {
            continue; // cancelled / non-filled rows count in reconciliation only
        }
        std::string key;
        if (!row.exchange_position_id.empty())
        {
            key = row.exchange_position_id;
        }
        else if (!row.position_id.empty())
        {
            key = row.position_id;
        }
        else
        {
            key = "row:" + row.order_id;
        }
        groups[key].push_back(&row);
    }

    std::vector<AttributionTrip> trips;
    trips.reserve(groups.size());
    for (auto &[key, legs] : groups)
    {
        std::sort(legs.begin(), legs.end(),
                  [](const TradeRecord *a, const TradeRecord *b)
                  {
                      if (a->timestamp_ns != b->timestamp_ns)
                      {
                          return a->timestamp_ns < b->timestamp_ns;
                      }
                      return a->id < b->id;
                  });

        AttributionTrip trip;
        trip.key = key;
        trip.legs = legs;
        trip.unpaired = key.starts_with("row:");
        trip.multi_leg = legs.size() > 2;

        // Leg roles: close prefixes, legacy opposite-side inference, then the
        // lone untagged leg carrying a realised pnl (an orphan close).
        std::vector<bool> is_exit(legs.size(), false);
        std::string entry_side;
        for (std::size_t i = 0; i < legs.size(); ++i)
        {
            if (attribution::isExitOrderId(legs[i]->order_id))
            {
                is_exit[i] = true;
            }
            else if (entry_side.empty())
            {
                entry_side = legs[i]->side;
            }
        }
        if (!entry_side.empty())
        {
            for (std::size_t i = 0; i < legs.size(); ++i)
            {
                if (!is_exit[i] && legs[i]->side != entry_side)
                {
                    is_exit[i] = true;
                }
            }
        }
        if (1 == legs.size() && !is_exit[0] && 0.0 != legs[0]->pnl)
        {
            is_exit[0] = true;
        }
        trip.is_exit = is_exit;

        std::int64_t entry_ns = legs.front()->timestamp_ns;
        std::int64_t exit_ns = 0;
        bool has_exit = false;
        for (std::size_t i = 0; i < legs.size(); ++i)
        {
            const TradeRecord &leg = *legs[i];
            trip.fees += leg.fees;
            trip.gross += leg.pnl;
            if (is_exit[i])
            {
                ++trip.exit_count;
                trip.exit_qty += leg.filled_qty;
                has_exit = true;
                exit_ns = leg.timestamp_ns;
            }
            else
            {
                ++trip.entry_count;
                trip.entry_qty += leg.filled_qty;
                entry_ns = leg.timestamp_ns;
                if (nullptr == trip.entry_leg)
                {
                    trip.entry_leg = legs[i];
                }
            }
        }
        trip.net = trip.gross - trip.fees;
        trip.orphan = nullptr == trip.entry_leg;
        trip.closed = has_exit && trip.exit_qty + 1e-9 >= trip.entry_qty;
        trip.partial = has_exit && !trip.closed;
        trip.when_ns = has_exit ? exit_ns : entry_ns;
        if (!trip.closed)
        {
            double entry_pnl = 0.0;
            for (std::size_t i = 0; i < legs.size(); ++i)
            {
                if (!is_exit[i])
                {
                    entry_pnl += legs[i]->pnl;
                }
            }
            trip.pnl_on_open_trip = std::fabs(entry_pnl) > 1e-12;
        }
        classifyTrip(trip);
        trips.push_back(std::move(trip));
    }
    return trips;
}

AttributionSummary summarize(const std::vector<AttributionTrip> &trips,
                             const std::vector<TradeRecord> &rows,
                             const AttributionScope &scope)
{
    AttributionSummary out;
    std::vector<const AttributionTrip *> selected;
    selected.reserve(trips.size());
    for (const auto &trip : trips)
    {
        if (scope.inWindow(trip.when_ns))
        {
            selected.push_back(&trip);
        }
    }

    // Non-filled rows inside the window are reported, never summed.
    std::int64_t non_filled = 0;
    for (const auto &row : rows)
    {
        if ("filled" != row.final_status && scope.inWindow(row.timestamp_ns))
        {
            ++non_filled;
        }
    }

    // Independent DB side: sum the raw rows belonging to the selected trips,
    // not the trip buckets, so a grouping bug surfaces as a residual.
    AttributionDbSide db;
    for (const AttributionTrip *trip : selected)
    {
        for (const TradeRecord *leg : trip->legs)
        {
            ++db.filled_rows;
            db.gross += leg->pnl;
            db.fees += leg->fees;
        }
    }
    db.net = db.gross - db.fees;
    db.non_filled_rows = non_filled;
    db.rows = db.filled_rows + db.non_filled_rows;

    AttributionScopeTotals &tot = out.totals;
    AttributionReconciliation &rec = out.reconciliation;
    rec.db = db;

    out.by_class.push_back(AttributionClassBucket{ "strategy" });
    out.by_class.push_back(AttributionClassBucket{ "manual" });
    std::map<std::string, std::size_t> strategy_index;
    std::map<std::string, std::size_t> manual_index;
    std::map<std::string, std::size_t> day_index;

    for (const AttributionTrip *trip : selected)
    {
        ++tot.trips;
        tot.gross += trip->gross;
        tot.fees += trip->fees;
        tot.net += trip->net;

        const bool won = trip->closed && trip->net > 0.0;
        if (trip->closed)
        {
            ++tot.closed_trips;
            tot.closed_gross += trip->gross;
            tot.closed_fees += trip->fees;
            tot.closed_net += trip->net;

            AttributionClassBucket &cls_bucket =
                "manual" == trip->attribution_class ? out.by_class[1]
                                                    : out.by_class[0];
            ++cls_bucket.trips;
            cls_bucket.gross += trip->gross;
            cls_bucket.fees += trip->fees;
            cls_bucket.net += trip->net;
            if (won)
            {
                ++cls_bucket.wins;
            }

            if ("manual" == trip->attribution_class)
            {
                auto found = manual_index.find(trip->attribution_source);
                if (found == manual_index.end())
                {
                    manual_index.emplace(trip->attribution_source,
                                         out.by_manual_origin.size());
                    out.by_manual_origin.push_back(
                        AttributionManualBucket{ trip->attribution_source });
                    found = manual_index.find(trip->attribution_source);
                }
                AttributionManualBucket &bucket =
                    out.by_manual_origin[found->second];
                ++bucket.trips;
                bucket.gross += trip->gross;
                bucket.fees += trip->fees;
                bucket.net += trip->net;
            }
            else
            {
                auto found = strategy_index.find(trip->attribution_key);
                if (found == strategy_index.end())
                {
                    strategy_index.emplace(trip->attribution_key,
                                           out.by_strategy.size());
                    out.by_strategy.push_back(AttributionStrategyBucket{
                        "strategy", trip->attribution_key,
                        trip->attribution_family });
                    found = strategy_index.find(trip->attribution_key);
                }
                AttributionStrategyBucket &bucket =
                    out.by_strategy[found->second];
                ++bucket.trips;
                bucket.gross += trip->gross;
                bucket.fees += trip->fees;
                bucket.net += trip->net;
                if (won)
                {
                    ++bucket.wins;
                }
                bucket.ambiguous = bucket.ambiguous || trip->ambiguous;
            }
        }
        else
        {
            ++tot.open_trips;
            tot.open_gross += trip->gross;
            tot.open_fees += trip->fees;
            tot.open_net += trip->net;
        }

        if (trip->ambiguous)
        {
            ++rec.ambiguous_trips;
            rec.ambiguous_net += trip->net;
            ++rec.legacy_ambiguous_trips;
            rec.legacy_ambiguous_net += trip->net;
        }
        if (trip->unpaired)
        {
            ++rec.unpaired_trips;
            rec.unpaired_net += trip->net;
        }
        if (trip->orphan)
        {
            ++rec.orphan_trips;
        }
        if (trip->multi_leg)
        {
            ++rec.multi_leg_trips;
        }

        // Beijing day bucket (trip belongs to its close day, else entry day).
        const std::string day_key = beijingDayKey(trip->when_ns);
        auto found_day = day_index.find(day_key);
        if (found_day == day_index.end())
        {
            day_index.emplace(day_key, out.by_day.size());
            out.by_day.push_back(AttributionDayBucket{ day_key });
            found_day = day_index.find(day_key);
        }
        AttributionDayBucket &day = out.by_day[found_day->second];
        day.fees += trip->fees;
        if (trip->closed)
        {
            ++day.trips;
            if (won)
            {
                ++day.wins;
            }
            day.net += trip->net;
            if ("manual" == trip->attribution_class)
            {
                day.manual_net += trip->net;
            }
            else
            {
                day.strategy_net += trip->net;
            }
            if (trip->ambiguous)
            {
                day.ambiguous_net += trip->net;
            }
        }
        else
        {
            ++day.open;
            ++day.open_trips;
            day.open_fees += trip->fees;
        }
    }

    tot.filled_rows = db.filled_rows;
    tot.non_filled_rows = db.non_filled_rows;
    tot.rows = db.rows;

    rec.attributed_gross = tot.gross;
    rec.attributed_fees = tot.fees;
    rec.attributed_net = tot.net;
    rec.closed_net = tot.closed_net;
    rec.open_net = tot.open_net;
    rec.residual_usd = db.net - tot.net;
    rec.ok = std::fabs(rec.residual_usd) <= rec.tolerance_usd + 1e-9
             && db.filled_rows == tot.filled_rows && db.rows == tot.rows;

    // Deterministic output order.
    std::sort(out.by_strategy.begin(), out.by_strategy.end(),
              [](const AttributionStrategyBucket &a,
                 const AttributionStrategyBucket &b)
              { return a.key < b.key; });
    std::sort(out.by_manual_origin.begin(), out.by_manual_origin.end(),
              [](const AttributionManualBucket &a,
                 const AttributionManualBucket &b)
              { return a.source < b.source; });
    std::sort(out.by_day.begin(), out.by_day.end(),
              [](const AttributionDayBucket &a, const AttributionDayBucket &b)
              { return a.date_key > b.date_key; }); // newest day first

    return out;
}

} // namespace pulse::trade_recorder
