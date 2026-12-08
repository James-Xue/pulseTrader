// PackControl.cpp — dashboard switches for the XAU strategy pack executor

#include "pack/PackControl.hpp"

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

/// Default location of the gold-trader-mind workspace. The two repositories
/// are siblings under ~/1_Code; the environment variable wins for a relocated
/// checkout.
QString defaultControlPath()
{
    const QString override =
        qEnvironmentVariable("PULSE_XAU_PACK_CONTROL").trimmed();

    if (!override.isEmpty())
    {
        return override;
    }

    return QDir::home().filePath(
        QStringLiteral("1_Code/11_gold-trader-mind/data/xau_pack/"
                       "control.json"));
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
    if (enabled == m_reverse)
    {
        return;
    }

    const bool previous = m_reverse;
    m_reverse = enabled;

    // A failed write must not leave the checkbox claiming a state the
    // executor will never see; revert and let lastError explain it.
    if (!save())
    {
        m_reverse = previous;
    }
    emit changed();
}

void PackControl::setSyncReal(bool enabled)
{
    if (enabled == m_syncReal)
    {
        return;
    }

    const bool previous = m_syncReal;
    m_syncReal = enabled;

    if (!save())
    {
        m_syncReal = previous;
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
    const bool reverse = object.value(QStringLiteral("reverse"))
                             .toBool(m_reverse);
    const bool syncReal = object.value(QStringLiteral("sync_real"))
                              .toBool(m_syncReal);

    setError(QString());

    if (reverse != m_reverse || syncReal != m_syncReal)
    {
        m_reverse = reverse;
        m_syncReal = syncReal;
        emit changed();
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
        QStringLiteral("gt.xau_pack.control/1");
    object[QStringLiteral("reverse")] = m_reverse;
    object[QStringLiteral("sync_real")] = m_syncReal;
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
