// PackControl.cpp — dashboard switches for the XAU strategy pack executor

#include "pack/PackControl.hpp"

#include "pack/PackPaths.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QStandardPaths>

namespace pulse::client
{

namespace
{

/// Default location of the gold-trader-mind workspace. The resolver lives in
/// PackPaths.hpp so EngineLauncher's generated [gt] section points at the
/// same control file.
QString defaultControlPath()
{
    return pulse::client::pack_paths::controlPath();
}

} // namespace

PackControl::PackControl(QObject *parent)
    : QObject(parent)
    , m_path(defaultControlPath())
{
    load();

    // Poll so the CLI (`scripts/run_xau_pack.py --set-control`) and the GT
    // desktop app's checkboxes are reflected here too. The file is tiny; a
    // 2 s read is cheaper than keeping a socket open for two booleans.
    m_pollTimer.setInterval(2000);
    connect(&m_pollTimer, &QTimer::timeout, this, &PackControl::load);
    m_pollTimer.start();
}

void PackControl::setReverse(bool enabled)
{
    if (enabled == m_reverse && (!enabled || !m_syncReal))
    {
        return;
    }

    const bool previousReverse = m_reverse;
    const bool previousSyncReal = m_syncReal;
    m_reverse = enabled;

    // The switches are mutually exclusive: both place real orders, one in
    // the strategy's direction and one opposite. Turning reverse on turns
    // sync-real off so the control file can never ask for both.
    if (m_reverse)
    {
        m_syncReal = false;
    }

    // A failed write must not leave the checkbox claiming a state the
    // executor will never see; revert and let lastError explain it.
    if (!save())
    {
        m_reverse = previousReverse;
        m_syncReal = previousSyncReal;
    }
    emit changed();
}

void PackControl::setSyncReal(bool enabled)
{
    if (enabled == m_syncReal && (!enabled || !m_reverse))
    {
        return;
    }

    const bool previousReverse = m_reverse;
    const bool previousSyncReal = m_syncReal;
    m_syncReal = enabled;

    if (m_syncReal)
    {
        m_reverse = false;
    }

    if (!save())
    {
        m_reverse = previousReverse;
        m_syncReal = previousSyncReal;
    }
    emit changed();
}

void PackControl::setMemberMode(const QString &member, const QString &mode)
{
    const QString trimmed = member.trimmed();

    // 1. The file is the only channel; reject anything the executor would
    //    drop, so the checkbox can never show a state that was not persisted.
    if (trimmed.isEmpty()
        || (QStringLiteral("sync") != mode
            && QStringLiteral("reverse") != mode
            && QStringLiteral("off") != mode))
    {
        setError(tr("Invalid mirror mode for %1: %2").arg(member, mode));
        return;
    }

    // 2. No-op when the member already carries this exact entry; a poll-driven
    //    reload must not rewrite the file for nothing.
    if (m_memberModes.value(trimmed).toString() == mode)
    {
        return;
    }

    // 3. A failed write must not leave the checkbox claiming a state the
    //    executor will never see; restore the previous map and let the error
    //    surface through lastError.
    const QVariantMap previous = m_memberModes;
    m_memberModes.insert(trimmed, mode);

    if (!save())
    {
        m_memberModes = previous;
    }

    emit changed();
}

void PackControl::setError(const QString &message)
{
    if (message == m_lastError)
    {
        return;
    }

    m_lastError = message;
    emit changed();
}

void PackControl::load()
{
    QFile file(m_path);

    if (!file.exists())
    {
        // The executor creates the file on its first run. Keep the last known
        // values instead of silently flipping the switches off.
        return;
    }

    if (!file.open(QIODevice::ReadOnly))
    {
        setError(tr("Cannot read %1: %2").arg(m_path, file.errorString()));
        return;
    }

    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());

    if (!document.isObject())
    {
        setError(tr("%1 is not a JSON object").arg(m_path));
        return;
    }

    const QJsonObject object = document.object();
    const QString schema =
        object.value(QStringLiteral("schema")).toString();
    bool reverse = object.value(QStringLiteral("reverse")).toBool(m_reverse);
    bool syncReal = object.value(QStringLiteral("sync_real")).toBool(m_syncReal);
    // Version 2 introduced the mutually-exclusive pair; version 3 adds the
    // per-member overrides. Both carry the same global semantics.
    const bool currentSchema =
        (schema == QStringLiteral("gt.xau_pack.control/3"))
        || (schema == QStringLiteral("gt.xau_pack.control/2"));

    setError(QString());

    // Migrate every older generation to the current semantics; the executor
    // applies the same rules (see _migrate_control in the pack executor):
    //   * version 1 both on   -> reverse (the old real mirror's orientation)
    //   * version 1 reverse   -> both off (it never placed real orders)
    //   * version 2/3 both on -> reverse (mutual exclusion, reverse wins)
    bool rewrite = false;

    if (!currentSchema)
    {
        if (reverse && syncReal)
        {
            syncReal = false;
        }
        else if (reverse)
        {
            reverse = false;
        }
        rewrite = true;
    }
    else if (reverse && syncReal)
    {
        syncReal = false;
        rewrite = true;
    }

    // Per-member overrides exist from version 3 on. Unknown modes are
    // dropped so a malformed entry inherits the globals instead of arming a
    // real order; an empty member name cannot be addressed by the Team page.
    QVariantMap memberModes;

    if (currentSchema)
    {
        const QJsonObject members =
            object.value(QStringLiteral("members")).toObject();

        for (auto it = members.begin(); it != members.end(); ++it)
        {
            const QString mode = it.value().toString();

            if (!it.key().isEmpty()
                && (QStringLiteral("sync") == mode
                    || QStringLiteral("reverse") == mode
                    || QStringLiteral("off") == mode))
            {
                memberModes.insert(it.key(), mode);
            }
        }
    }

    if (reverse != m_reverse || syncReal != m_syncReal
        || memberModes != m_memberModes)
    {
        m_reverse = reverse;
        m_syncReal = syncReal;
        m_memberModes = memberModes;
        emit changed();
    }

    if (rewrite)
    {
        // A failed rewrite leaves lastError set; the poll retries it.
        if (!save())
        {
            return;
        }
    }
}

bool PackControl::save()
{
    const QDir directory = QFileInfo(m_path).absoluteDir();

    if (!directory.exists() && !directory.mkpath(QStringLiteral(".")))
    {
        setError(tr("Cannot create %1").arg(directory.absolutePath()));
        return false;
    }

    QJsonObject object;
    object[QStringLiteral("schema")] =
        QStringLiteral("gt.xau_pack.control/3");
    object[QStringLiteral("reverse")] = m_reverse;
    object[QStringLiteral("sync_real")] = m_syncReal;

    QJsonObject members;

    for (auto it = m_memberModes.begin(); it != m_memberModes.end(); ++it)
    {
        members.insert(it.key(), it.value().toString());
    }

    object[QStringLiteral("members")] = members;
    object[QStringLiteral("updated_at")] =
        QDateTime::currentDateTime().toString(Qt::ISODate);

    // QSaveFile: write to a temporary file, then rename, so the executor can
    // never read a half-written control file.
    QSaveFile file(m_path);

    if (!file.open(QIODevice::WriteOnly))
    {
        setError(tr("Cannot write %1: %2").arg(m_path, file.errorString()));
        return false;
    }

    file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));

    if (!file.commit())
    {
        setError(tr("Cannot replace %1: %2").arg(m_path, file.errorString()));
        return false;
    }

    setError(QString());
    return true;
}

} // namespace pulse::client
