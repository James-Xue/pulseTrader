#pragma once
// DrawdownStateStore.hpp — persist the LIVE drawdown baselines + halt latch
// across restarts.
//
// The simulated account already stores peak/daily-start in the paper state
// file (PaperAccount). The live guard had no such storage, so every engine
// restart reset the "daily" baseline to the first post-restart heartbeat:
// on 2026-12-10 the 22:31 restart set the baseline to 65.38 while the UTC
// day (which starts at 08:00 Beijing time) had begun near 60, inflating the
// reported daily drawdown.
//
// Requirement #29 (P1-5d) also persists the circuit-breaker LATCH: a manual
// or automatic halt must survive a restart instead of failing open, and an
// existing state file that cannot be read must halt (fail-closed) rather than
// silently look like a fresh, unhalted account.
//
// The file is intentionally tiny and self-describing (schema v2):
//
//   {"utc_day":20797,"peak_equity":87.68,"daily_start_equity":59.88,
//    "flow_applied_through_s":1796910488,"legs":"futures+cfd",
//    "halted":true,"halt_reason":3007,"halted_at_s":1796910999}
//
// The baselines are RAW account equity, cash-flow adjusted by shifting the
// baselines through DrawdownGuard::applyExternalFlow() (see CfdTransfers.hpp)
// rather than by subtracting a day-scoped flow from the equity.
//
// Restore rule (enforced by restoreDrawdownGuard): seed the peak continuously
// across days and stamp the persisted utc_day so the first update rolls the
// daily baseline when the day changed. `legs` records the enabled
// mark-to-market set the baselines were summed from ("cfd", "futures",
// "futures+cfd"): a wiring change must not compare one leg set's peak against
// another leg set's equity. A legacy file written before the field existed has
// no `legs` key; the pre-2026-12-16 implementation always summed both legs
// when both reads succeeded, so callers treat a missing key as the two-leg
// basis.
//
// Halt fields (all additive; a legacy v1 file without them loads as NOT
// halted, per requirement):
//   halted        — latch state at save time (bool; required key for a
//                   zero-baseline v2 state)
//   halt_reason   — pulse::ErrorCode numeric (0 = Ok); arbitrary codes are
//                   preserved; 3001 DrawdownLimitHit and 3007 ManualHalt are
//                   the codes the engine itself arms
//   halted_at_s   — epoch seconds the latch was set (0 = unknown/not halted);
//                   audit only, never used by the order gate
//
// Load categories:
//   Missing  — file absent (first run). Returned as not-halted.
//   Ok       — parsed and validated (normal baselines, halt-only 0/0 halted,
//              or empty 0/0 unhalted v2 state).
//   Corrupt  — file exists but is unreadable/malformed/invalid. Callers MUST
//              fail closed: restoreDrawdownGuard halts the guard with
//              DrawdownLimitHit (3001) until the operator resumes trading.
//              Zero baselines are accepted only for a v2 file that carries
//              the `halted` key and a `legs` token; a zero-baseline state may
//              name no mark-to-market leg ("" or "none") because the halt
//              latch is wiring-independent (spot-only live profiles persist
//              it too). A file with positive baselines still requires a known
//              mark-to-market leg token and utc_day >= 0.

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace pulse::risk
{

class DrawdownGuard;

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
    /// by drawdownLegsKey(). Empty = legacy positive-baseline file with
    /// unknown leg basis, OR a zero-baseline state on a stack with no
    /// mark-to-market leg wired ("none" is normalised to empty on load/save).
    std::string legs;
    // --- requirement #29: persisted halt/latch (additive, schema v2) ---
    bool halted = false;           ///< Latch state at save time.
    std::uint32_t halt_reason = 0; ///< pulse::ErrorCode numeric; 0 = Ok.
    std::int64_t halted_at_s = 0;  ///< Epoch seconds the latch was set; 0 = unknown.

    [[nodiscard]] bool hasBaselines() const noexcept
    {
        return peak_equity > 0.0 && daily_start_equity > 0.0;
    }
};

/// Outcome of reading the state file.
enum class DrawdownLoadStatus
{
    Missing, ///< File does not exist (first run) — not an error, not halted.
    Ok,      ///< Parsed and validated; `state` is set.
    Corrupt, ///< File exists but cannot be trusted — callers fail closed.
};

struct DrawdownLoadResult
{
    DrawdownLoadStatus status = DrawdownLoadStatus::Missing;
    std::optional<DrawdownState> state; ///< Set only when status == Ok.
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
/// Thread safety: loadDetailed()/save() serialize on an internal I/O mutex so
/// two writers can never collide on the temp file. Callers that combine a
/// guard snapshot and the flow checkpoint (heartbeat vs. control-plane persist
/// hook) still need their own stack mutex for snapshot consistency.
class DrawdownStateStore
{
  public:
    explicit DrawdownStateStore(std::filesystem::path path);

    [[nodiscard]] const std::filesystem::path &path() const noexcept
    {
        return m_path;
    }

    /// Read and validate the file, distinguishing Missing from Corrupt.
    ///
    /// `Ok` carries the parsed state; `Missing` and `Corrupt` carry no state.
    /// Inconsistent halt fields are normalised fail-closed (a recorded reason
    /// is never dropped; halted=true with reason 0 becomes 3001).
    [[nodiscard]] DrawdownLoadResult loadDetailed() const;

    /// Read and validate the file.
    ///
    /// Returns std::nullopt when the file is absent, unreadable, malformed or
    /// holds invalid baselines — a bad state must never seed the guard.
    /// Preserved for existing callers/tests; delegates to loadDetailed().
    [[nodiscard]] std::optional<DrawdownState> load() const;

    /// Atomically replace the file (temp file + rename in the same directory).
    /// Returns false on any I/O or validation failure; the caller keeps
    /// running with the in-memory state regardless (a failed save is logged as
    /// an error by the primary live caller so it cannot go unnoticed).
    [[nodiscard]] bool save(const DrawdownState &state) const;

  private:
    std::filesystem::path m_path;
    mutable std::mutex m_ioMutex;
};

/// Snapshot the guard's persistable state (baselines, day, halt latch) plus
/// the caller's flow checkpoint and leg key into one DrawdownState.
[[nodiscard]] DrawdownState snapshotDrawdownState(
    const DrawdownGuard &guard, std::int64_t flow_applied_through_s,
    const std::string &legs);

/// Outcome of restoring the drawdown guard from its state store at startup.
struct DrawdownRestoreResult
{
    DrawdownLoadStatus status = DrawdownLoadStatus::Missing;
    std::optional<DrawdownState> state; ///< Set when status == Ok.
    bool baselines_seeded = false;      ///< Guard seeded from persisted baselines.
    bool halt_restored = false;         ///< Persisted halt latch restored.
    bool corrupt_halted = false;        ///< Existing unreadable state forced a fail-closed halt.
    bool legs_mismatch = false;         ///< Baselines present but written for different legs.
};

/// Restore `guard` from `store` (requirement #29).
///
/// Semantics:
///   - Missing: guard unchanged (unhalted), no seed.
///   - Corrupt: guard restoreHalt(DrawdownLimitHit, 0) — fail-closed, no seed.
///   - Ok: a persisted halt (any category, any leg basis) is restored FIRST
///     via DrawdownGuard::restoreHalt(); baselines are seeded only when they
///     exist and match the current wiring. A legacy file with empty `legs`
///     matches the two-leg wiring only, unless `accept_legacy_empty_legs` is
///     true (the CFD-only follower stack accepts its own legacy files).
///   - A halt-only / empty v2 state (zero baselines) never seeds; the halt is
///     still restored when present.
///
/// Callers must set their flow checkpoint fields only when
/// `baselines_seeded` is true and `state` is set.
[[nodiscard]] DrawdownRestoreResult restoreDrawdownGuard(
    const DrawdownStateStore &store, DrawdownGuard &guard,
    bool futures_enabled, bool cfd_enabled,
    bool accept_legacy_empty_legs = false);

} // namespace pulse::risk
