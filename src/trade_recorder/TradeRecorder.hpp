#pragma once
// trade_recorder.hpp — SQLite-backed trade persistence (Phase 2)
//
// Records every completed order (Filled / Cancelled) into a SQLite database
// for post-trade analysis. Thread-safe via mutex; WAL mode for concurrent reads.

#include "core/PulseError.hpp"
#include "core/types.hpp"
#include "execution/ExecutionReport.hpp"
#include "trade_recorder/TradeRecord.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Forward-declare SQLite to avoid leaking it into the public header.
namespace SQLite
{
class Database;
}

namespace pulse::trade_recorder
{

// ---------------------------------------------------------------------------
// TradeRecorder — RAII wrapper around a SQLite database connection
//
// Usage:
//   auto result = TradeRecorder::open("data/trades.db");
//   if (ok(result)) {
//       auto &recorder = value(result);
//       recorder.recordTrade(report, pnl, "momentum_scalper");
//   }
// ---------------------------------------------------------------------------
class TradeRecorder
{
  public:
    /// Open or create the SQLite database at db_path.
    /// Creates the trades table + indexes if they don't exist.
    /// Enables WAL mode + PRAGMA synchronous=NORMAL.
    [[nodiscard]] static Result<TradeRecorder> open(
        const std::string &db_path);

    ~TradeRecorder();

    TradeRecorder(TradeRecorder &&) noexcept;
    TradeRecorder &operator=(TradeRecorder &&) noexcept;
    TradeRecorder(const TradeRecorder &) = delete;
    TradeRecorder &operator=(const TradeRecorder &) = delete;

    /// Record a completed trade. Thread-safe (mutex-guarded).
    /// Returns true on success, PulseError on failure.
    ///
    /// market_type / leverage / quanto_multiplier identify the trading market
    /// (defaults = spot semantics). leverage <= 0 is normalized to 1.0.
    ///
    /// attribution_class / attribution_key carry the recorded provenance
    /// (schema v5, requirement #27): "strategy" | "manual" and the canonical
    /// key stamped from the live opening origin. Empty = legacy/inferred.
    [[nodiscard]] Result<bool> recordTrade(
        const execution::ExecutionReport &report,
        double pnl,
        const std::string &strategy_name,
        MarketType market_type = MarketType::Spot,
        double leverage = 1.0,
        double quanto_multiplier = 1.0,
        const std::string &position_id = std::string{},
        const std::string &attribution_class = std::string{},
        const std::string &attribution_key = std::string{});

    /// Backfill the venue position id on the open row for `client_order_id`.
    ///
    /// CFD fills report the ORDER id in ExecutionReport.exchange_position_id
    /// (the order response does not echo the venue position id), while the
    /// history view pairs an entry with its exit by exchange_position_id.
    /// Once position sync learns the real position id, the entry row must be
    /// corrected or the pair renders as two separate trades. Targets only the
    /// newest row for the client id with pnl == 0 (the entry); close rows
    /// keep the id they were recorded with. No-op for empty inputs, and safe
    /// to call repeatedly (idempotent).
    [[nodiscard]] Result<bool> setExchangePositionId(
        const std::string &client_order_id,
        const std::string &exchange_position_id);

    /// Query trades filtered by symbol and/or time range.
    /// Empty symbol + zero timestamps returns all trades.
    [[nodiscard]] Result<std::vector<TradeRecord>> getTrades(
        const std::string &symbol = "",
        std::int64_t from_ns = 0,
        std::int64_t to_ns = 0) const;

    /// Query trades by strategy name.
    [[nodiscard]] Result<std::vector<TradeRecord>> getTradesByStrategy(
        const std::string &strategy_name) const;

    /// Aggregate summary (count, pnl, win_rate, fees) over a time range.
    [[nodiscard]] Result<TradeSummary> getSummary(
        std::int64_t from_ns = 0,
        std::int64_t to_ns = 0) const;

    /// Daily PnL for a given date (UTC midnight boundaries).
    [[nodiscard]] Result<double> getDailyPnl(
        std::int64_t date_ns) const;

    /// Per-strategy aggregates over a time range — the AI tuning feedback
    /// signal (GROUP BY strategy_name, market_type). Empty window = all.
    [[nodiscard]] Result<std::vector<StrategyTradeSummary>> getStrategySummary(
        std::int64_t from_ns = 0,
        std::int64_t to_ns = 0) const;

    /// Total number of recorded trades.
    [[nodiscard]] std::int64_t tradeCount() const;

    /// Capital epoch stamped on every new row (2026-11-27 audit P3/P4).
    /// 0 = the pre-audit epoch; the control plane bumps it on a capital event.
    /// Atomic: callers are the control thread, readers are the recorder itself.
    void setEpoch(std::int64_t epoch) noexcept
    {
        m_epoch.store(epoch, std::memory_order_relaxed);
    }

    [[nodiscard]] std::int64_t epoch() const noexcept
    {
        return m_epoch.load(std::memory_order_relaxed);
    }

    /// Flush WAL frames to main DB file (call before shutdown).
    void checkpoint();

    /// Close the database connection (optional — destructor does this).
    void close();

  private:
    explicit TradeRecorder(std::unique_ptr<SQLite::Database> db);

    [[nodiscard]] Result<bool> createSchema();

    /// Versioned schema migration (v0 → v1: market_type/leverage/quanto;
    /// v1 → v2: exchange_position_id/epoch; v2 → v3: mfe_usd/mae_usd;
    /// v3 → v4: engine-local position_id; v4 → v5: attribution_class/key).
    /// Idempotent — safe on fresh and already-migrated databases.
    [[nodiscard]] Result<bool> migrateSchema();

    mutable std::mutex m_mutex;
    std::unique_ptr<SQLite::Database> m_db;
    std::atomic<std::int64_t> m_epoch{ 0 };
};

} // namespace pulse::trade_recorder
