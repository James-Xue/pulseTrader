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
            // Keep the master External orders switch in step with every
            // follower: arm a newly Ready stack from the remembered operator
            // choice, and republish gate/readiness changes for the dashboard.
            EngineController* follower = entry.controller;
            connect(follower, &EngineController::connectionStateChanged, this,
                    [this, follower]()
                    {
                        applyExternalOrders(follower);
                        emit externalOrdersChanged();
                    });
            connect(follower, &EngineController::statusChanged, this,
                    [this]() { emit externalOrdersChanged(); });
            connect(follower,
                    &EngineController::externalOrdersInFlightChanged, this,
                    [this]() { emit externalOrdersChanged(); });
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
    emit externalOrdersChanged();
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

void AccountControllers::setExternalOrdersEnabled(bool enabled)
{
    // 1. Remember the operator's answer so followers that connect after this
    //    click adopt it as soon as they become Ready (connectionStateChanged
    //    in sync() calls applyExternalOrders()).
    m_externalOrdersDesired = enabled;

    // 2. Push the state to every follower that can take it now. A stack still
    //    connecting, or already in step, is skipped until it is applicable.
    for (Entry& entry : m_entries)
    {
        applyExternalOrders(entry.controller);
    }

    emit externalOrdersChanged();
}

void AccountControllers::applyExternalOrders(EngineController* controller)
{
    if (nullptr == controller)
    {
        return;
    }
    if (controller->connectionState()
        != EngineController::ConnectionState::Ready)
    {
        return;
    }
    if (controller->externalOrdersInFlight())
    {
        return;
    }
    if (controller->externalOrdersEnabled() == m_externalOrdersDesired)
    {
        return;
    }
    controller->setExternalOrdersEnabled(m_externalOrdersDesired);
}

bool AccountControllers::externalOrdersEnabled() const
{
    // Uniform posture: true only when every bound follower is Ready and
    // reports its engine gate armed. With no followers the primary alone
    // decides, so the empty set is vacuously true for the dashboard combiner.
    for (const Entry& entry : m_entries)
    {
        const EngineController* controller = entry.controller;
        if (nullptr == controller
            || controller->connectionState()
                != EngineController::ConnectionState::Ready
            || !controller->externalOrdersEnabled())
        {
            return false;
        }
    }
    return true;
}

bool AccountControllers::externalOrdersInFlight() const
{
    for (const Entry& entry : m_entries)
    {
        if (nullptr != entry.controller
            && entry.controller->externalOrdersInFlight())
        {
            return true;
        }
    }
    return false;
}

} // namespace pulse::client
