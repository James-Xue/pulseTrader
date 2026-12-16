#include "engine/AccountControllers.hpp"

#include "engine/EngineController.hpp"

#include <QSet>

namespace pulse::client
{

namespace
{

/// Validated follower metadata from one vault entry.
struct FollowMeta
{
    QString id;
    QString name;
    int port{ 0 };
};

QVariantMap normalizedMeta(const FollowMeta& meta)
{
    QVariantMap map;
    map.insert(QStringLiteral("id"), meta.id);
    map.insert(QStringLiteral("name"), meta.name);
    map.insert(QStringLiteral("port"), meta.port);
    return map;
}

} // namespace

AccountControllers::AccountControllers(QObject* parent)
    : QObject(parent)
{
}

void AccountControllers::sync(const QVariantList& accounts)
{
    QList<FollowMeta> incoming;
    QSet<QString> seenIds;
    QSet<int> seenPorts;

    for (const QVariant& raw : accounts)
    {
        const QVariantMap map = raw.toMap();
        const QString id = map.value(QStringLiteral("id")).toString().trimmed();
        QString name = map.value(QStringLiteral("name")).toString().trimmed();
        const int port = map.value(QStringLiteral("port")).toInt(0);

        if (id.isEmpty() || port < 1 || port > 65535
            || seenIds.contains(id) || seenPorts.contains(port))
        {
            continue;
        }

        if (name.isEmpty())
        {
            name = id;
        }

        seenIds.insert(id);
        seenPorts.insert(port);
        incoming.append(FollowMeta{ id, name, port });
    }

    QList<Entry> next;
    QList<Entry> previous = m_entries;

    for (const FollowMeta& meta : incoming)
    {
        Entry entry;

        for (const Entry& candidate : previous)
        {
            if (candidate.controller
                && candidate.controller->accountId() == meta.id)
            {
                entry = candidate;
                entry.meta = normalizedMeta(meta);
                break;
            }
        }

        if (nullptr == entry.controller)
        {
            entry.controller = new EngineController(this);
            // Follower controllers never honour PULSE_CLIENT_HOST: only the
            // primary controller owns the headless auto-connect path.
            entry.controller->setAutoConnectEnabled(false);
            entry.controller->setAccountId(meta.id);
            entry.controller->setAccountName(meta.name);
            entry.controller->setAccountPort(meta.port);
            connect(entry.controller,
                    &EngineController::closePositionFinished, this,
                    [this](bool ok, const QString& message)
                    { emit closeFinished(ok, message); });
            entry.meta = normalizedMeta(meta);
        }
        else
        {
            entry.controller->setAccountName(meta.name);
            entry.controller->setAccountPort(meta.port);
        }

        next.append(entry);
        previous.removeIf([&meta](const Entry& candidate)
        {
            return candidate.controller
                && candidate.controller->accountId() == meta.id;
        });
    }

    // Anything left in `previous` was removed from the vault: detach and free.
    for (Entry& stale : previous)
    {
        if (nullptr != stale.controller)
        {
            stale.controller->disconnectFromEngine();
            stale.controller->deleteLater();
        }
    }

    m_entries = next;
    emit changed();
}

void AccountControllers::connectAll()
{
    for (Entry& entry : m_entries)
    {
        if (nullptr == entry.controller
            || entry.controller->connectionState()
                != EngineController::ConnectionState::Disconnected)
        {
            continue;
        }

        entry.controller->connectToEngine(QStringLiteral("127.0.0.1"),
                                          entry.controller->accountPort(),
                                          false, QString());
    }
}

void AccountControllers::disconnectAll()
{
    for (Entry& entry : m_entries)
    {
        if (nullptr != entry.controller)
        {
            entry.controller->disconnectFromEngine();
        }
    }
}

QObject* AccountControllers::controllerFor(const QString& id) const
{
    const QString trimmed = id.trimmed();

    for (const Entry& entry : m_entries)
    {
        if (entry.controller && entry.controller->accountId() == trimmed)
        {
            return entry.controller;
        }
    }

    return nullptr;
}

QVariantList AccountControllers::controllers() const
{
    QVariantList result;
    result.reserve(m_entries.size());

    for (const Entry& entry : m_entries)
    {
        if (nullptr != entry.controller)
        {
            result.append(QVariant::fromValue(
                static_cast<QObject*>(entry.controller)));
        }
    }

    return result;
}

} // namespace pulse::client
