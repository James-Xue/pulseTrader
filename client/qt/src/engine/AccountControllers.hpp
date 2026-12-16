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

    [[nodiscard]] QVariantList controllers() const;

signals:
    void changed();
    /// Forwarded closePositionFinished from any follower controller, so a
    /// page can show one shared close-status line for every account.
    void closeFinished(bool ok, const QString& message);

private:
    struct Entry
    {
        EngineController* controller{ nullptr };
        QVariantMap meta;
    };

    QList<Entry> m_entries;
};

} // namespace pulse::client
