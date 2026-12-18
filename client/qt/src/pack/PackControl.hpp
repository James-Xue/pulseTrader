#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariant>
#include <QtQml/qqmlregistration.h>

#include <functional>

namespace pulse::client
{

/// File bridge for the XAU strategy pack's operator switches.
///
/// The executor lives in the gold-trader-mind repository and watches
/// `<repo>/data/xau_pack/control.json`. QML has no file I/O, so the Dashboard
/// checkboxes go through this object: it reads the file at construction,
/// rewrites it atomically on every toggle, and polls it so a change made by
/// the executor's CLI or the GT desktop app is reflected here as well.
///
/// Both switches default OFF and are mutually exclusive: `syncReal` mirrors
/// the simulated orders onto the REAL account (8081) in the same direction,
/// while `reverse` mirrors them onto the REAL account on the opposite side
/// (stop/target reflected). The simulated account always follows the strategy
/// unchanged. Either switch places real orders, so the dashboard asks for
/// confirmation before enabling it, and turning one on clears the other.
///
/// `memberModes` carries the per-member direction overrides (control-file
/// schema 4): member -> "sync" | "reverse" | "off". A member absent from the
/// map inherits the two global switches above; an explicit "off" disables that
/// member even while a global switch is on. The Team page edits this map.
///
/// `membersEnabled` is the per-member master switch (schema 4): member -> bool.
/// A disabled member is effectively "off" for the real mirror while its
/// sync/reverse choice is preserved for when it is re-enabled, and it wins
/// over both the member map and the global switches. Neither map being present
/// (schemas 2 and 3) means every member is enabled.
class PackControl : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(bool reverse READ reverse WRITE setReverse NOTIFY changed)
    Q_PROPERTY(bool syncReal READ syncReal WRITE setSyncReal NOTIFY changed)
    /// Per-member overrides: member name -> "sync" | "reverse" | "off".
    /// Members not present inherit the global switches.
    Q_PROPERTY(QVariantMap memberModes READ memberModes NOTIFY changed)
    /// Per-member master switches: member name -> bool. Members not present
    /// are enabled (the contract's default for a missing entry).
    Q_PROPERTY(QVariantMap membersEnabled READ membersEnabled NOTIFY changed)
    /// Per-account follow switches and lot multipliers (control schema 5):
    /// account id -> {"enabled": bool, "lot_multiplier": number}. A missing
    /// entry means the primary "live" account is enabled and every follower
    /// stays off (the executor's fail-safe default).
    Q_PROPERTY(QVariantMap accounts READ accounts NOTIFY changed)
    /// True when the executor would actually place real orders somewhere:
    /// at least one account may follow AND either a global direction switch
    /// is on or an explicit per-member direction is armed. Explicit member
    /// entries override the globals (executor `_member_effective_mode`), so
    /// checking `syncReal || reverse` alone under-reports an armed mirror.
    Q_PROPERTY(bool mirrorArmed READ mirrorArmed NOTIFY changed)
    /// Absolute path of the control file (shown as a tooltip).
    Q_PROPERTY(QString path READ path CONSTANT)
    /// Last read/write error, empty when healthy.
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)

  public:
    explicit PackControl(QObject *parent = nullptr);

    [[nodiscard]] bool reverse() const { return m_reverse; }
    [[nodiscard]] bool syncReal() const { return m_syncReal; }
    void setReverse(bool enabled);
    void setSyncReal(bool enabled);

    [[nodiscard]] QVariantMap memberModes() const { return m_memberModes; }
    /// Set one member's explicit mirror mode ("sync", "reverse" or "off").
    /// Writing "off" is how a member overrides an enabled global switch;
    /// there is deliberately no UI that returns a member to inheriting.
    Q_INVOKABLE void setMemberMode(const QString &member, const QString &mode);

    [[nodiscard]] QVariantMap membersEnabled() const { return m_membersEnabled; }
    /// True unless the member carries an explicit `members_enabled` false.
    /// A missing map or a missing member is enabled (the executor's default),
    /// so an untouched roster behaves exactly as before schema 4.
    Q_INVOKABLE bool memberEnabled(const QString &member) const;
    /// Flip one member's master switch. The member's sync/reverse entry and the
    /// global switches are preserved untouched: disabling is the safe state,
    /// and re-enabling restores the direction that was already chosen.
    Q_INVOKABLE void setMemberEnabled(const QString &member, bool enabled);

    /// True unless the account carries an explicit `accounts` entry with
    /// enabled=false. A missing entry resolves to the executor's default: the
    /// primary "live" account follows, followers stay off.
    Q_INVOKABLE bool accountEnabled(const QString &id) const;
    /// Per-account quantity multiplier; 1.0 when unset.
    Q_INVOKABLE double accountLotMultiplier(const QString &id) const;
    /// Create/update one account's follow switch (creates the entry with a
    /// 1.0 multiplier when absent).
    Q_INVOKABLE void setAccountEnabled(const QString &id, bool enabled);
    /// Set one account's lot multiplier (0 < value <= 1000; creates a
    /// disabled entry when absent).
    Q_INVOKABLE void setAccountLotMultiplier(const QString &id, double multiplier);
    /// Remove one account's entry (when an account is deleted from the vault).
    Q_INVOKABLE void removeAccount(const QString &id);

    /// Atomically disarm the whole real mirror: clear both global directions
    /// and switch every account's follow flag off (creating an explicit
    /// `live: {enabled:false}` entry when the file had none, so the primary's
    /// legacy default cannot leave it armed). Per-account lot multipliers and
    /// the member maps are preserved. Returns true only when the write landed
    /// and the resulting effective state is disarmed.
    Q_INVOKABLE bool disarmMirror();

    /// Effective arming state as the executor computes it (see the
    /// `mirrorArmed` property above).
    [[nodiscard]] bool mirrorArmed() const;

    [[nodiscard]] QVariantMap accounts() const { return m_accounts; }
    [[nodiscard]] QString path() const { return m_path; }
    [[nodiscard]] QString lastError() const { return m_lastError; }

  signals:
    void changed();

  private:
    /// Read the file and update the properties when they differ.
    void load();
    /// Write the current cache atomically (migration rewrites only; normal
    /// edits go through commit()). Returns false with lastError set.
    [[nodiscard]] bool save();
    /// Read-modify-write one change: re-read the file as it is NOW, apply
    /// `mutate` to that fresh object, normalise the exclusivity rule, then
    /// commit atomically. The cache is adopted from the committed payload.
    ///
    /// Whole-file writes from a cached copy are wrong here: the Dashboard,
    /// the Team page (and its popup window) and the external Python writers
    /// all edit this one file, and a 2 s stale cache would silently discard
    /// whichever change landed last (2026-12-10 review).
    [[nodiscard]] bool commit(const std::function<void(QJsonObject &)> &mutate);
    /// Atomic replace guarded by a lock file. No state is adopted here.
    [[nodiscard]] bool writeObject(const QJsonObject &object);
    void setError(const QString &message);

    QString m_path;
    bool m_reverse{false};
    bool m_syncReal{false};
    QVariantMap m_memberModes;
    QVariantMap m_membersEnabled;
    QVariantMap m_accounts;
    QString m_lastError;
    QTimer m_pollTimer;
};

} // namespace pulse::client
