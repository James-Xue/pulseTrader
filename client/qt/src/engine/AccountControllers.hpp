#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

namespace pulse::client
{

class EngineController;

/// Owns one EngineController per bound follower Gate account
/// ([[real_accounts]]).
///
/// The vault (AccountService::followAccounts) is the source of the account
/// list; QML mirrors it here with sync(). Each follower controller attaches to
/// its account stack's loopback control port (8083+) exactly like the primary
/// controller attaches to 8081 — in-process through RpcClient's local
/// dispatchers when the engine is embedded, over TCP in a standalone build.
///
/// QML consumes `controllers` as a model: every entry is an EngineController
/// with accountId/accountName/accountPort set and the full read-only poll
/// surface (positions, account, trade history, …) for that account.
///
/// Thread affinity: GUI thread only.
class AccountControllers : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    /// Follower controllers in the same order as AccountService::followAccounts.
    Q_PROPERTY(QVariantList controllers READ controllers NOTIFY changed)

    /// True when every follower controller is Ready and reports its
    /// external-order gate armed. The gate starts closed on every real stack
    /// (primary and followers alike) and the client's External orders switch
    /// arms or disarms them together, so this property flips only after all
    /// followers are armed — the same uniform posture the primary enforces.
    Q_PROPERTY(bool externalOrdersEnabled READ externalOrdersEnabled
               NOTIFY externalOrdersChanged)
    /// True while any follower's set_external_orders write is in flight.
    Q_PROPERTY(bool externalOrdersInFlight READ externalOrdersInFlight
               NOTIFY externalOrdersChanged)

public:
    explicit AccountControllers(QObject* parent = nullptr);

    /// Reconcile the owned controllers with the vault's follower list. Each
    /// entry map carries {id, name, apiKey, apiSecret, port}; missing fields are
    /// skipped. Removed accounts are disconnected and deleted.
    Q_INVOKABLE void sync(const QVariantList& accounts);

    /// Attach every follower controller that is currently Disconnected. Call
    /// when the primary engine becomes Ready (or has just been started).
    Q_INVOKABLE void connectAll();

    /// Detach every follower controller (engine stopped / vault locked).
    Q_INVOKABLE void disconnectAll();

    /// Controller for one account id, or null when the account is unknown.
    Q_INVOKABLE QObject* controllerFor(const QString& id) const;

    /// Arm or disarm the engine-side external-order gate on every follower
    /// stack. The choice is remembered for followers that connect after the
    /// operator's click: a controller that becomes Ready later receives the
    /// same gate state automatically. Primary and followers are armed from
    /// one External orders switch; no stack bypasses the startup confirmation.
    Q_INVOKABLE void setExternalOrdersEnabled(bool enabled);

    [[nodiscard]] QVariantList controllers() const;
    [[nodiscard]] bool externalOrdersEnabled() const;
    [[nodiscard]] bool externalOrdersInFlight() const;

signals:
    void changed();
    /// Forwarded closePositionFinished from any follower controller, so a
    /// page can show one shared close-status line for every account.
    void closeFinished(bool ok, const QString& message);
    /// Emitted when any follower's gate state, connection readiness or
    /// in-flight write changes. The dashboard's master External orders switch
    /// re-reads every real account on this signal.
    void externalOrdersChanged();

private:
    struct Entry
    {
        EngineController* controller{ nullptr };
        QVariantMap meta;
    };

    /// Send the remembered gate choice to one follower when it is Ready and
    /// out of step (no-op while disconnected, in flight, or already matching).
    void applyExternalOrders(EngineController* controller);

    QList<Entry> m_entries;
    /// Last operator choice; false until the External orders prompt/switch
    /// arms the followers. Newly connected followers adopt this value.
    bool m_externalOrdersDesired{ false };
};

} // namespace pulse::client
