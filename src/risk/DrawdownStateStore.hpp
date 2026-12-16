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
//   {"utc_day":20797,"peak_equity":82.18,"daily_start_equity":59.88,
//    "flow_applied_through_s":1796910488,"legs":"cfd"}
//
// The baselines are RAW account equity, cash-flow adjusted by shifting the
// baselines through DrawdownGuard::applyExternalFlow() (see CfdTransfers.hpp)
// rather than by subtracting a day-scoped flow from the equity.
//
// Restore rule (enforced by the caller): seed the peak continuously across
// days and stamp the persisted utc_day so the first update rolls the daily
// baseline when the day changed. `legs` records the enabled mark-to-market
// set the baselines were summed from ("cfd", "futures", "futures+cfd"): a
// wiring change must not compare one leg set's peak against another leg set's
// equity. A legacy file written before the field existed has no `legs` key;
// the pre-2026-12-16 implementation always summed both legs when both reads
// succeeded, so callers treat a missing key as the two-leg basis.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace pulse::risk
{

struct DrawdownState
{
    std::int64_t utc_day = 0;          ///< UTC day the baselines belong to.
    double peak_equity = 0.0;          ///< High-water mark (raw equity).
    double daily_start_equity = 0.0;   ///< Day-start equity (raw equity).
    /// Newest transfer time already folded into the baselines (epoch seconds).
    /// The next heartbeat applies only transfers after it, so an external
    /// flow is counted exactly once across restarts.
    std::int64_t flow_applied_through_s = 0;
    /// Enabled mark-to-market legs the baselines were summed from, produced
    /// by drawdownLegsKey(). Empty = legacy file with unknown leg basis.
    std::string legs;
};

/// Stable identifier of the enabled mark-to-market leg set, persisted with the
/// drawdown baselines ("futures+cfd", "futures" or "cfd"; empty when no
/// mark-to-market leg is wired).
[[nodiscard]] std::string drawdownLegsKey(bool futures_enabled, bool cfd_enabled);

/// Whether persisted baselines may seed the current wiring.
///
/// A stored key must match the current enabled legs exactly: a peak summed
/// from futures + CFD must never be compared against CFD-only equity
/// (switching a profile's market would otherwise read as a sudden >50% drop
/// and halt on the next heartbeat). An empty stored key is a legacy file
/// written before the field existed — the old implementation summed both legs
/// — so it matches only a two-leg wiring. A wiring with no mark-to-market leg
/// never seeds.
[[nodiscard]] bool drawdownLegsMatch(const std::string &stored_legs,
                                     bool futures_enabled, bool cfd_enabled);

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
