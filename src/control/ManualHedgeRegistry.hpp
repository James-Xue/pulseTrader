#pragma once
// ManualHedgeRegistry.hpp — operator-recorded manual CFD hedge orders
//
// The operator occasionally places a hedge order by hand in the Gate app
// (e.g. 0.02 lots of XAUUSD) and wants the engine to leave it alone: no
// strategy exit may close it, no manager may rewrite its SL/TP, and the
// strategy open-side budget must not count it.
//
// Gate's CFD identity is split (see CfdTicketResolver.hpp):
//   * the positions list reports a position-RECORD id;
//   * order history / the close endpoint key on the OPENING ORDER ticket.
// The operator may paste either one. This registry stores the raw id plus
// the resolved identities, so the sync import and every exit owner can
// match the hedge without another REST call.
//
// Persistence: a small schema-versioned JSON file written atomically
// (tmp + rename) next to the trade database. Origin tagging on risk::Position
// is in-memory only and is re-applied by each position sync, so the registry
// — not the tag — is the restart-stable source of truth.
//
// Identity: only the venue ids (exchange_position_id / order_id) are durable
// across restarts. engine_position_id is process-local — venue imports reuse
// the generic `<symbol>_<side>_sync` name and the generated `_N` counter
// restarts at 1 every process — so it is cleared at load and on orphan, and
// an engine-id match is accepted only for a BOUND entry whose venue id still
// matches the position being tested.
//
// Thread safety: every public method takes the internal mutex. The registry
// is read from control-session threads (add/list/remove), the main-loop sync
// and the exit supervisors.

#include "core/PulseError.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pulse::control
{

/// Numeric-aware comparison for Gate ids (leading zeros / whitespace are
/// tolerated; ids above 2^53 never travel through double). Shared with the
/// control plane so registry matching and position un-tagging agree.
[[nodiscard]] bool sameHedgeId(const std::string &left,
                               const std::string &right);

/// One operator-recorded manual hedge.
struct ManualHedgeOrder
{
    /// Raw id the operator supplied (kept for display / removal).
    std::string id;
    /// "order" (opening-order ticket) or "position" (venue record id).
    std::string kind;
    /// Instrument, default XAUUSD.
    std::string symbol{ "XAUUSD" };
    /// "buy" / "sell" / "" (unknown).
    std::string side;
    /// Lots when the operator supplied them (0 = learn from the venue).
    double volume{ 0.0 };
    /// Opening-order ticket once known.
    std::string order_id;
    /// Venue position-record id once known.
    std::string exchange_position_id;
    /// Engine-local position id while the hedge is in the book. Process-local:
    /// cleared at load and on orphan; never used as durable identity.
    std::string engine_position_id;
    /// "pending" (not matched yet), "bound" (matched to a venue position), or
    /// "orphaned" (the venue row vanished; the registration is kept so a
    /// reappearing row is re-tagged and the operator can still remove it).
    std::string status{ "pending" };
    /// Free-form operator note.
    std::string note;
    /// Creation time (epoch milliseconds) for display / audit.
    std::int64_t created_at_ms{ 0 };
};

/// A venue position reduced to the fields the binder needs.
struct VenuePositionRow
{
    std::string exchange_position_id;
    std::string symbol;
    std::string side; ///< "buy" / "sell" (engine convention).
    double volume{ 0.0 };
    std::int64_t open_time_ms{ 0 };
};

/// Persistent registry of operator-placed manual hedges.
class ManualHedgeRegistry
{
  public:
    /// \param path JSON file (may not exist on first run).
    explicit ManualHedgeRegistry(std::filesystem::path path);

    /// Load the file. A missing file is an empty registry (true). A corrupt
    /// or wrong-schema file logs an error, leaves the registry empty and
    /// returns false: failing closed here would be worse (no hedge is ever
    /// protected by a guessed record). Persisted engine-local ids are stale
    /// by definition and are cleared (and written back) during load.
    bool load();

    /// Serialize to disk atomically (tmp + rename). Returns false on I/O
    /// failure; the in-memory state is unchanged.
    bool save() const;

    /// Record one hedge. Params:
    ///   id / order_id / position_id — one is required
    ///   kind ("order" | "position") — optional; inferred from which id is set
    ///   symbol (default XAUUSD), side, volume, note
    /// engine_position_id is NOT accepted from params: it is process-local
    /// and assigned only by bindEnginePosition() after the engine resolves a
    /// live position. Re-adding an id already present is idempotent and
    /// returns the existing entry. Returns the entry as JSON.
    [[nodiscard]] Result<nlohmann::json> add(const nlohmann::json &params);

    /// Remove a hedge by a durable identity (raw id, order id, venue record
    /// id) or the process-local engine position id of a currently BOUND
    /// entry. Returns true when an entry was erased.
    bool remove(const std::string &id);

    /// Atomically erase an entry by any identity and return the entry that
    /// was actually removed (nullopt when absent or when the save failed).
    /// The control plane uses this so its un-tag step cannot operate on a
    /// pre-merge/pre-removal snapshot.
    [[nodiscard]] std::optional<ManualHedgeOrder>
    take(const std::string &id);

    /// `{"schema":1,"hedges":[...]}` for the control plane / Qt card.
    [[nodiscard]] nlohmann::json list() const;

    /// True when the venue position-record id belongs to a registered hedge.
    [[nodiscard]] bool isHedgeExchangeId(const std::string &exchange_id) const;

    /// True when `id` is the engine-local position id of a BOUND entry whose
    /// venue identity also matches `exchange_position_id` (record id or
    /// opening ticket). Engine-local ids are not durable across restarts and
    /// `<symbol>_<side>_sync` is reused in a process, so an engine-id-only
    /// match must never tag an unrelated position as a hedge.
    [[nodiscard]] bool isHedgeEnginePositionId(
        const std::string &id, const std::string &exchange_position_id) const;

    /// True when a venue row matches a PENDING order-kind declaration by
    /// symbol/side/volume (volume 0 = wildcard). Such a row must not be
    /// adopted into an engine position until the ticket resolves: doing so
    /// could fuse a strategy fill with the operator's hedge.
    [[nodiscard]] bool matchesPendingOrder(const VenuePositionRow &row) const;

    /// Bind unresolved entries against the current venue book and order
    /// history. `history` is the raw GET /tradfi/orders/history reply (may be
    /// empty). This covers pending entries, ticket-only bound entries whose
    /// venue record id is still unknown, and orphaned ticket-keyed entries
    /// retrying after a history outage. Returns the number newly bound.
    int bindPending(const std::vector<VenuePositionRow> &rows,
                    const nlohmann::json &history);

    /// Record the engine-local id once a bound venue position is imported.
    /// Returns true when an entry matched. Also promotes an orphaned entry
    /// back to "bound" when its row reappears.
    bool bindEnginePosition(const std::string &exchange_position_id,
                            const std::string &engine_position_id);

    /// Rewrite the venue record id of an entry still pointing at
    /// `exchange_position_id` (record id or opening ticket). Used when the
    /// CFD sync adopts a fill-created position from its opening ticket into
    /// the venue position-record id. Matching is venue-id only: an empty old
    /// id is rejected, because engine-local ids are stale/recycled and must
    /// never retarget a registration onto an unrelated position.
    bool retargetExchangePosition(const std::string &exchange_position_id,
                                  const std::string &new_exchange_position_id);

    /// The venue row vanished from a snapshot: keep the registration (so a
    /// reappearing row is re-tagged by its venue id) but mark it orphaned for
    /// the operator and clear the process-local engine id.
    bool markOrphaned(const std::string &exchange_position_id);

    /// The entry bound to a venue position id, if any.
    [[nodiscard]] std::optional<ManualHedgeOrder>
    findByExchangeId(const std::string &exchange_position_id) const;

    /// The entry matching any of its identities (raw / order / venue id or,
    /// for a bound entry, the process-local engine id), if any.
    [[nodiscard]] std::optional<ManualHedgeOrder>
    find(const std::string &id) const;

    /// Remove the entry bound to a venue position id (ghost prune path).
    bool removeByExchangeId(const std::string &exchange_position_id);

    /// Copy of every entry (sync / diagnostics).
    [[nodiscard]] std::vector<ManualHedgeOrder> snapshot() const;

    [[nodiscard]] bool empty() const;

    [[nodiscard]] const std::filesystem::path &path() const { return m_path; }

  private:
    /// Write while the caller already holds m_mutex.
    bool saveLocked() const;

    /// Find the index of an entry matching any identity. -1 when absent.
    [[nodiscard]] std::ptrdiff_t findLocked(const std::string &id) const;

    [[nodiscard]] nlohmann::json entryJsonLocked(
        const ManualHedgeOrder &entry) const;

    std::filesystem::path m_path;
    mutable std::mutex m_mutex;
    std::vector<ManualHedgeOrder> m_entries;
};

} // namespace pulse::control
