#pragma once
// DrawdownStateStore.hpp — persist the LIVE drawdown baselines across restarts.
//
// The simulated account already stores peak/daily-start in the paper state
// file (PaperAccount). The live guard had no such storage, so every engine
// restart reset the "daily" baseline to the first post-restart heartbeat:
// on 2026-12-10 the 22:31 restart set the baseline to 65.38 while the UTC
// day (which starts at 08:00 Beijing time) had begun near 60, inflating the
// reported daily drawdown.
//
// The file is intentionally tiny and self-describing:
//
//   {"utc_day":20797,"peak_equity":82.18,"daily_start_equity":59.88}
//
// Values are CASH-FLOW ADJUSTED (see exchange/CfdTransfers.hpp): the day's
// net transfer flow is subtracted from the raw account equity before the
// guard sees it, so both baselines are comparable across deposits and
// withdrawals.
//
// Restore rule (enforced by the caller): seed only when the persisted
// utc_day equals the current UTC day. A state from an earlier day is stale
// and must be ignored so the guard rolls a fresh baseline.

#include <cstdint>
#include <filesystem>
#include <optional>

namespace pulse::risk
{

struct DrawdownState
{
    std::int64_t utc_day = 0;          ///< UTC day the baselines belong to.
    double peak_equity = 0.0;          ///< High-water mark (baseline-adjusted).
    double daily_start_equity = 0.0;   ///< Day-start equity (baseline-adjusted).
    /// Newest transfer time already folded into the baselines (epoch seconds).
    /// The next heartbeat applies only transfers after it, so an external
    /// flow is counted exactly once across restarts.
    std::int64_t flow_applied_through_s = 0;
};

/// Read/write one JSON state file with atomic replacement.
///
/// Thread safety: the store itself is stateless apart from the path; callers
/// serialize access (the engine writes it from the heartbeat thread).
class DrawdownStateStore
{
  public:
    explicit DrawdownStateStore(std::filesystem::path path);

    [[nodiscard]] const std::filesystem::path &path() const noexcept
    {
        return m_path;
    }

    /// Read and validate the file.
    ///
    /// Returns std::nullopt when the file is absent, unreadable, malformed or
    /// holds non-positive/non-finite baselines — a bad state must never seed
    /// the guard.
    [[nodiscard]] std::optional<DrawdownState> load() const;

    /// Atomically replace the file (temp file + rename in the same directory).
    /// Returns false on any I/O or validation failure; the caller keeps
    /// running with the in-memory baselines regardless.
    [[nodiscard]] bool save(const DrawdownState &state) const;

  private:
    std::filesystem::path m_path;
};

} // namespace pulse::risk
