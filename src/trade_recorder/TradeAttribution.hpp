#pragma once
// TradeAttribution.hpp — canonical trade/account-level strategy vs manual PnL
// attribution and DB reconciliation (requirement #27).
//
// Pure module: takes `trades` rows (TradeRecord) and returns attributed round
// trips plus per-class / per-strategy / per-day / reconciliation aggregates.
// No SQLite, no Qt, no logging: deterministic and unit-testable on vectors and
// on files opened through TradeRecorder.
//
// Identity (see recon-27.md §2 and §4):
//   every filled row belongs to exactly one trip
//   gross = sum(pnl over all legs), fees = sum(fees), net = gross - fees
//   closed trips are partitioned into class "strategy" | "manual"
//   strategy_net + manual_net == closed_net
//   closed_net + open_net == attributed_net
//   residual = db_net - attributed_net, tolerance 0.01 USD
//
// summarize() computes the "db" side from the raw rows vector directly
// (never from trip buckets/legs) and checks row coverage (no dropped or
// duplicated filled-row leg), the class partition, the closed+open partition
// and the residual in `reconciliation.ok`; the counts are exposed so a
// grouping bug cannot hide behind a zero residual.
//
// Honest limits (recon-27 §4.6): the trades schema has no swap / financing /
// funding column, so DB net = sum(pnl) - sum(fees) (commission only). This
// module proves internal DB-rows <-> attribution consistency; it cannot
// reconcile broker-statement swap charges or missing venue fills (that needs
// the separate side-ledger + statement, requirement #18). Rows with neither
// venue nor engine position id are unpaired single-row trips: their entry
// fees stay in open_net, and the identity is closed + open == DB (not
// strategy + manual == DB) for those legacy datasets. Ambiguous pre-v5 rows
// keep the historical strategy default and are surfaced via `ambiguous`.

#include "trade_recorder/TradeRecord.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace pulse::trade_recorder
{

/// Effective scope of one get_trade_history request. `from_ns`/`to_ns` are 0
/// when unbounded. Trips are selected by `when_ns` (last exit, else entry),
/// the same rule the summary and the client's Daily P&L use.
struct AttributionScope
{
    std::string symbol;
    std::string market_type;
    std::int64_t from_ns{ 0 };
    std::int64_t to_ns{ 0 };

    [[nodiscard]] bool inWindow(std::int64_t ts) const noexcept
    {
        return (0 >= from_ns || ts >= from_ns)
               && (0 >= to_ns || ts <= to_ns);
    }
};

/// One round trip (trade) folded from the fills that share a venue position
/// id, else an engine position id, else a single legacy row.
struct AttributionTrip
{
    std::string key;            ///< exchange_position_id / position_id / row:<order_id>
    std::vector<const TradeRecord *> legs; ///< ascending (timestamp_ns, id)
    std::vector<bool> is_exit;  ///< parallel to legs
    std::size_t entry_count{ 0 };
    std::size_t exit_count{ 0 };
    double entry_qty{ 0.0 };
    double exit_qty{ 0.0 };
    double gross{ 0.0 };        ///< sum pnl over ALL legs
    double fees{ 0.0 };         ///< sum fees over ALL legs
    double net{ 0.0 };          ///< gross - fees
    std::int64_t when_ns{ 0 };  ///< last exit timestamp, else last entry timestamp
    bool closed{ false };       ///< exits non-empty && exit_qty >= entry_qty
    bool orphan{ false };       ///< no entry leg
    bool unpaired{ false };     ///< no venue/engine position id (single-row trip)
    bool partial{ false };      ///< has exits but exit_qty < entry_qty (open)
    bool ambiguous{ false };    ///< class inferred without positive evidence
    bool multi_leg{ false };    ///< more than two legs
    bool recorded{ false };     ///< recorded v5 provenance was used
    bool pnl_on_open_trip{ false }; ///< a non-exit leg carries non-zero pnl
    std::string attribution_class;  ///< "strategy" | "manual"
    std::string attribution_key;    ///< canonical per-strategy / manual key
    std::string attribution_family; ///< team | eth_team | pack | sim_mirror | engine | manual | unattributed
    std::string attribution_source; ///< evidence code (see recon-27 §2.3)
    const TradeRecord *entry_leg{ nullptr }; ///< first non-exit leg, null if orphan
};

struct AttributionClassBucket
{
    std::string cls;
    std::int64_t trips{ 0 };
    double gross{ 0.0 };
    double fees{ 0.0 };
    double net{ 0.0 };
    std::int64_t wins{ 0 };
};

struct AttributionStrategyBucket
{
    std::string cls; ///< "strategy"
    std::string key;
    std::string family;
    std::int64_t trips{ 0 };
    double gross{ 0.0 };
    double fees{ 0.0 };
    double net{ 0.0 };
    std::int64_t wins{ 0 };
    bool ambiguous{ false };
};

struct AttributionManualBucket
{
    std::string source;
    std::int64_t trips{ 0 };
    double gross{ 0.0 };
    double fees{ 0.0 };
    double net{ 0.0 };
};

struct AttributionDayBucket
{
    std::string date_key; ///< Beijing (UTC+8) calendar day "yyyy-MM-dd"
    std::int64_t trips{ 0 };   ///< closed round trips (Daily P&L `trades`)
    std::int64_t open{ 0 };    ///< open round trips
    std::int64_t wins{ 0 };    ///< closed round trips with net > 0
    std::int64_t open_trips{ 0 };
    double strategy_net{ 0.0 };
    double manual_net{ 0.0 };
    double net{ 0.0 };         ///< closed realised net
    double fees{ 0.0 };        ///< every trip that day (open included)
    double open_fees{ 0.0 };
    double ambiguous_net{ 0.0 }; ///< closed net of ambiguous trips
};

struct AttributionScopeTotals
{
    std::int64_t rows{ 0 };
    std::int64_t filled_rows{ 0 };
    std::int64_t non_filled_rows{ 0 };
    std::int64_t trips{ 0 };
    std::int64_t closed_trips{ 0 };
    std::int64_t open_trips{ 0 };
    double gross{ 0.0 };
    double fees{ 0.0 };
    double net{ 0.0 };
    double closed_gross{ 0.0 };
    double closed_fees{ 0.0 };
    double closed_net{ 0.0 };
    double open_gross{ 0.0 };
    double open_fees{ 0.0 };
    double open_net{ 0.0 };
};

struct AttributionDbSide
{
    std::int64_t rows{ 0 };
    std::int64_t filled_rows{ 0 };
    std::int64_t non_filled_rows{ 0 };
    double gross{ 0.0 };
    double fees{ 0.0 };
    double net{ 0.0 };
};

struct AttributionReconciliation
{
    AttributionDbSide db;
    /// Leg references summed across the selected trips (must equal
    /// db.filled_rows; differs when a leg is dropped/duplicated).
    std::int64_t attributed_rows{ 0 };
    /// Filled raw rows that appear in no trip leg (grouping dropped them).
    std::int64_t unmapped_filled_rows{ 0 };
    /// Filled raw rows referenced by more than one trip leg (grouping
    /// duplicated them).
    std::int64_t duplicate_filled_rows{ 0 };
    /// Leg pointers that are not filled rows of the supplied rows vector.
    std::int64_t stray_legs{ 0 };
    /// Legs whose row group key differs from the trip key that contains them
    /// (a cross-trip mis-grouping).
    std::int64_t misgrouped_legs{ 0 };
    double attributed_gross{ 0.0 };
    double attributed_fees{ 0.0 };
    double attributed_net{ 0.0 };
    double closed_net{ 0.0 };
    double open_net{ 0.0 };
    double residual_usd{ 0.0 };
    double tolerance_usd{ 0.01 };
    /// True only when the residual is within tolerance AND every filled row
    /// maps to exactly one leg AND strategy+manual==closed AND
    /// closed+open==attributed.
    bool ok{ true };
    std::int64_t ambiguous_trips{ 0 };
    double ambiguous_net{ 0.0 };
    std::int64_t unpaired_trips{ 0 };
    double unpaired_net{ 0.0 };
    std::int64_t orphan_trips{ 0 };
    std::int64_t multi_leg_trips{ 0 };
    std::int64_t legacy_ambiguous_trips{ 0 };
    double legacy_ambiguous_net{ 0.0 };
};

struct AttributionSummary
{
    AttributionScopeTotals totals;
    std::vector<AttributionClassBucket> by_class;
    std::vector<AttributionStrategyBucket> by_strategy;
    std::vector<AttributionManualBucket> by_manual_origin;
    std::vector<AttributionDayBucket> by_day;
    AttributionReconciliation reconciliation;
};

/// Beijing (UTC+8) calendar day key "yyyy-MM-dd" for an epoch-nanosecond
/// timestamp. Same rule as EngineController.cpp's beijingDayKey().
[[nodiscard]] std::string beijingDayKey(std::int64_t timestamp_ns);

/// Fold every filled row into exactly one round trip and classify it.
/// Non-filled (cancelled) rows are ignored here; summarize() counts them.
[[nodiscard]] std::vector<AttributionTrip>
buildTrips(const std::vector<TradeRecord> &rows);

/// Attribute all trips whose when_ns falls inside `scope` and reconcile the
/// attributed sums against the raw DB rows (summed independently from `rows`:
/// unbounded = every filled row; windowed = filled rows whose group key belongs
/// to a selected trip). `ok` also requires exact row coverage (every filled
/// row in exactly one trip leg), strategy+manual == closed, and
/// closed+open == attributed.
[[nodiscard]] AttributionSummary
summarize(const std::vector<AttributionTrip> &trips,
          const std::vector<TradeRecord> &rows,
          const AttributionScope &scope);

} // namespace pulse::trade_recorder
