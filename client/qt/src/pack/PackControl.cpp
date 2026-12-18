// PackControl.cpp — dashboard switches for the XAU strategy pack executor

#include "pack/PackControl.hpp"

#include "pack/PackPaths.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QStandardPaths>

#include <cmath>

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

/// Valid per-member entries from a control payload. Invalid values are
/// dropped so that member inherits the globals instead of arming a real
/// order; an empty member name cannot be addressed by the Team page.
QVariantMap parseMemberModes(const QJsonObject &object)
{
    QVariantMap modes;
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
            modes.insert(it.key(), mode);
        }
    }
    return modes;
}

/// Serialise the member map back into the payload shape both writers expect.
QJsonObject memberModesObject(const QVariantMap &modes)
{
    QJsonObject members;

    for (auto it = modes.begin(); it != modes.end(); ++it)
    {
        members.insert(it.key(), it.value().toString());
    }
    return members;
}

/// Valid per-member master switches from a control payload (schema 4).
/// Non-boolean values are dropped, which makes the member inherit the default
/// (enabled) rather than storing a value the executor cannot interpret; an
/// empty member name cannot be addressed by the Team page.
QVariantMap parseMembersEnabled(const QJsonObject &object)
{
    QVariantMap enabled;
    const QJsonObject members =
        object.value(QStringLiteral("members_enabled")).toObject();

    for (auto it = members.begin(); it != members.end(); ++it)
    {
        if (!it.key().isEmpty() && it.value().isBool())
        {
            enabled.insert(it.key(), it.value().toBool());
        }
    }
    return enabled;
}

/// Serialise the master-switch map back into the payload shape the executor
/// reads. Every retained entry is an explicit boolean.
QJsonObject membersEnabledObject(const QVariantMap &enabled)
{
    QJsonObject members;

    for (auto it = enabled.begin(); it != enabled.end(); ++it)
    {
        members.insert(it.key(), it.value().toBool());
    }
    return members;
}

/// Valid per-account entries from a control payload (schema 5): id -> {enabled,
/// lot_multiplier}. Malformed entries are dropped as a whole so the account
/// falls back to the executor's fail-safe default (primary enabled, follower
/// disabled), never to a guessed state.
QVariantMap parseAccounts(const QJsonObject &object)
{
    QVariantMap accounts;
    const QJsonObject raw =
        object.value(QStringLiteral("accounts")).toObject();

    for (auto it = raw.begin(); it != raw.end(); ++it)
    {
        if (it.key().isEmpty() || !it.value().isObject())
        {
            continue;
        }

        const QJsonObject entry = it.value().toObject();
        const QJsonValue enabled = entry.value(QStringLiteral("enabled"));

        if (!enabled.isBool())
        {
            continue;
        }

        double multiplier = 1.0;

        if (entry.contains(QStringLiteral("lot_multiplier")))
        {
            const QJsonValue value =
                entry.value(QStringLiteral("lot_multiplier"));

            if (!value.isDouble() || !std::isfinite(value.toDouble()))
            {
                continue;
            }

            multiplier = value.toDouble();

            if (multiplier <= 0.0 || multiplier > 1000.0)
            {
                continue;
            }
        }

        QVariantMap normalized;
        normalized.insert(QStringLiteral("enabled"), enabled.toBool());
        normalized.insert(QStringLiteral("lot_multiplier"), multiplier);
        accounts.insert(it.key(), normalized);
    }

    return accounts;
}

/// Serialise the account map back into the payload shape the executor reads.
QJsonObject accountsObject(const QVariantMap &accounts)
{
    QJsonObject out;

    for (auto it = accounts.begin(); it != accounts.end(); ++it)
    {
        const QVariantMap entry = it.value().toMap();
        QJsonObject object;
        object.insert(QStringLiteral("enabled"),
                      entry.value(QStringLiteral("enabled"), false).toBool());
        object.insert(QStringLiteral("lot_multiplier"),
                      entry.value(QStringLiteral("lot_multiplier"), 1.0).toDouble());
        out.insert(it.key(), object);
    }

    return out;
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

    // Read-modify-write on the file as it is now: the Team page or a Python
    // writer may have changed the member map since this instance's last poll.
    // A failed commit leaves the cache untouched, so the checkbox reverts; the
    // failure is reported through lastError, so the result is not consumed.
    (void)commit([enabled](QJsonObject &object)
    {
        object[QStringLiteral("reverse")] = enabled;

        // The switches are mutually exclusive: both place real orders, one
        // in the strategy's direction and one opposite. Turning reverse on
        // clears sync-real so the file can never ask for both.
        if (enabled)
        {
            object[QStringLiteral("sync_real")] = false;
        }
    });
}

void PackControl::setSyncReal(bool enabled)
{
    if (enabled == m_syncReal && (!enabled || !m_reverse))
    {
        return;
    }

    (void)commit([enabled](QJsonObject &object)
    {
        object[QStringLiteral("sync_real")] = enabled;

        if (enabled)
        {
            object[QStringLiteral("reverse")] = false;
        }
    });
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

    // 3. Apply to the FRESH member map: another surface may have changed a
    //    different member since this instance's last poll. A failed commit
    //    leaves the cache untouched, so the checkbox reverts.
    (void)commit([trimmed, mode](QJsonObject &object)
    {
        QJsonObject members =
            object.value(QStringLiteral("members")).toObject();
        members.insert(trimmed, mode);
        object[QStringLiteral("members")] = members;
    });
}

bool PackControl::memberEnabled(const QString &member) const
{
    // Missing map or missing entry means enabled, matching the executor; only
    // an explicit false disables the member.
    return m_membersEnabled.value(member.trimmed(), true).toBool();
}

void PackControl::setMemberEnabled(const QString &member, bool enabled)
{
    const QString trimmed = member.trimmed();

    // 1. The file is the only channel; an empty name cannot be addressed by
    //    the Team page, so refuse it instead of writing an orphan entry.
    if (trimmed.isEmpty())
    {
        setError(tr("Cannot toggle the mirror master switch for an empty member"));
        return;
    }

    // 2. No-op when the effective state already matches, so a poll-driven
    //    reload never rewrites the file. An absent entry resolves to enabled.
    if (m_membersEnabled.value(trimmed, true).toBool() == enabled)
    {
        return;
    }

    // 3. Read-modify-write only the master-switch map: the member's
    //    sync/reverse entry, the globals and every other member survive. A
    //    failed commit leaves the cache untouched, so the checkbox reverts.
    (void)commit([trimmed, enabled](QJsonObject &object)
    {
        QJsonObject membersEnabled =
            object.value(QStringLiteral("members_enabled")).toObject();
        membersEnabled.insert(trimmed, enabled);
        object[QStringLiteral("members_enabled")] = membersEnabled;
    });
}

bool PackControl::accountEnabled(const QString &id) const
{
    const QString trimmed = id.trimmed();

    if (m_accounts.contains(trimmed))
    {
        return m_accounts.value(trimmed).toMap()
            .value(QStringLiteral("enabled"), false).toBool();
    }

    // Same default as the Python executor: legacy files leave the primary
    // "live" account following; followers stay off until explicitly enabled.
    return QStringLiteral("live") == trimmed;
}

double PackControl::accountLotMultiplier(const QString &id) const
{
    const QString trimmed = id.trimmed();

    if (!m_accounts.contains(trimmed))
    {
        return 1.0;
    }

    return m_accounts.value(trimmed).toMap()
        .value(QStringLiteral("lot_multiplier"), 1.0).toDouble();
}

void PackControl::setAccountEnabled(const QString &id, bool enabled)
{
    const QString trimmed = id.trimmed();

    if (trimmed.isEmpty())
    {
        setError(tr("Cannot toggle follow for an empty account id"));
        return;
    }

    // No cache-based no-op: a stale 2 s cache must never swallow the write.
    (void)commit([trimmed, enabled](QJsonObject &object)
    {
        QJsonObject accounts =
            object.value(QStringLiteral("accounts")).toObject();
        QJsonObject entry = accounts.value(trimmed).toObject();

        if (!entry.contains(QStringLiteral("lot_multiplier")))
        {
            entry.insert(QStringLiteral("lot_multiplier"), 1.0);
        }

        entry.insert(QStringLiteral("enabled"), enabled);
        accounts.insert(trimmed, entry);
        object[QStringLiteral("accounts")] = accounts;
    });
}

void PackControl::setAccountLotMultiplier(const QString &id, double multiplier)
{
    const QString trimmed = id.trimmed();

    if (trimmed.isEmpty())
    {
        setError(tr("Cannot set the lot multiplier for an empty account id"));
        return;
    }

    if (!std::isfinite(multiplier) || multiplier <= 0.0 || multiplier > 1000.0)
    {
        setError(tr("Lot multiplier must be between 0 and 1000"));
        return;
    }

    // A new entry inherits the account's current default follow state: the
    // primary "live" account defaults ON, followers default OFF. Creating the
    // entry must not silently flip the primary off just because its multiplier
    // was edited first.
    const bool defaultEnabled = accountEnabled(trimmed);

    // No cache-based no-op: a stale cache must never swallow the write.
    (void)commit([trimmed, multiplier, defaultEnabled](QJsonObject &object)
    {
        QJsonObject accounts =
            object.value(QStringLiteral("accounts")).toObject();
        QJsonObject entry = accounts.value(trimmed).toObject();

        if (!entry.contains(QStringLiteral("enabled")))
        {
            entry.insert(QStringLiteral("enabled"), defaultEnabled);
        }

        entry.insert(QStringLiteral("lot_multiplier"), multiplier);
        accounts.insert(trimmed, entry);
        object[QStringLiteral("accounts")] = accounts;
    });
}

void PackControl::removeAccount(const QString &id)
{
    const QString trimmed = id.trimmed();

    if (trimmed.isEmpty())
    {
        return;
    }

    (void)commit([trimmed](QJsonObject &object)
    {
        QJsonObject accounts =
            object.value(QStringLiteral("accounts")).toObject();
        accounts.remove(trimmed);
        object[QStringLiteral("accounts")] = accounts;
    });
}

bool PackControl::mirrorArmed() const
{
    // 1. Would any account follow if a direction were armed? A missing
    //    "live" entry defaults ON in the executor; missing followers default
    //    OFF. A disabled account makes every member effectively "off".
    bool anyAccount = !m_accounts.contains(QStringLiteral("live"))
                      || m_accounts.value(QStringLiteral("live"))
                             .toMap()
                             .value(QStringLiteral("enabled"), false)
                             .toBool();

    if (!anyAccount)
    {
        for (auto it = m_accounts.constBegin(); it != m_accounts.constEnd();
             ++it)
        {
            if (QStringLiteral("live") != it.key()
                && it.value().toMap()
                       .value(QStringLiteral("enabled"), false)
                       .toBool())
            {
                anyAccount = true;
                break;
            }
        }
    }

    if (!anyAccount)
    {
        return false;
    }

    // 2. A global direction arms every non-explicit member.
    if (m_syncReal || m_reverse)
    {
        return true;
    }

    // 3. Explicit per-member directions override the globals; only an
    //    explicit members_enabled=false suppresses them.
    for (auto it = m_memberModes.constBegin(); it != m_memberModes.constEnd();
         ++it)
    {
        const QString mode = it.value().toString();

        if (QStringLiteral("sync") != mode
            && QStringLiteral("reverse") != mode)
        {
            continue;
        }

        if (m_membersEnabled.value(it.key(), true).toBool())
        {
            return true;
        }
    }

    return false;
}

bool PackControl::disarmMirror()
{
    // One atomic read-modify-write closes every real-order path: the global
    // pair AND every account follow switch. Clearing only the globals was
    // not enough when explicit member overrides or the primary's legacy
    // default kept the mirror armed (the ETH weekend switch promises the
    // mirror stays off until the operator re-enables it).
    const bool written = commit([](QJsonObject &object)
    {
        object[QStringLiteral("sync_real")] = false;
        object[QStringLiteral("reverse")] = false;

        QJsonObject accounts =
            object.value(QStringLiteral("accounts")).toObject();

        for (auto it = accounts.begin(); it != accounts.end(); ++it)
        {
            QJsonObject entry = it.value().toObject();
            entry.insert(QStringLiteral("enabled"), false);

            if (!entry.contains(QStringLiteral("lot_multiplier")))
            {
                entry.insert(QStringLiteral("lot_multiplier"), 1.0);
            }

            accounts.insert(it.key(), entry);
        }

        // An absent "live" entry means the primary follows; write an
        // explicit off so the disarmed state survives in the file.
        if (!accounts.contains(QStringLiteral("live")))
        {
            QJsonObject live;
            live.insert(QStringLiteral("enabled"), false);
            live.insert(QStringLiteral("lot_multiplier"), 1.0);
            accounts.insert(QStringLiteral("live"), live);
        }

        object[QStringLiteral("accounts")] = accounts;
    });

    return written && !mirrorArmed();
}

void PackControl::setError(const QString &message)
{
    if (message == m_lastError)
    {
        // A repeated failure still needs a notification. A setter whose write
        // failed must make the bound checkbox re-read the unchanged cache;
        // otherwise a second identical failure leaves the box showing the
        // clicked value. The 2 s poll may repeat this, but the cost is one
        // binding re-evaluation on an error path only.
        emit changed();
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
    // per-member directions; version 4 adds the per-member master switches.
    // All three carry the same global semantics.
    const bool v5 = (schema == QStringLiteral("gt.xau_pack.control/5"));
    const bool v4 = (schema == QStringLiteral("gt.xau_pack.control/4"));
    const bool currentSchema =
        v5 || v4
        || (schema == QStringLiteral("gt.xau_pack.control/3"))
        || (schema == QStringLiteral("gt.xau_pack.control/2"));

    setError(QString());

    // Migrate every older generation to the current semantics; the executor
    // applies the same rules (see _migrate_control in the pack executor):
    //   * version 1 both on   -> reverse (the old real mirror's orientation)
    //   * version 1 reverse   -> both off (it never placed real orders)
    //   * version 2/3/4 both  -> reverse (mutual exclusion, reverse wins)
    //   * version 2/3         -> rewritten as version 4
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

    // Schema 2/3/4 predate the per-account map; a rewrite migrates the file
    // to version 5 (an older file carries no accounts, which leaves the
    // primary following and followers off).
    if (currentSchema && !v5)
    {
        rewrite = true;
    }

    // Per-member overrides exist from version 3 on; a v1/v2 file has none.
    // Unknown modes are dropped so that member inherits the globals instead
    // of arming a real order.
    const QVariantMap memberModes =
        currentSchema ? parseMemberModes(object) : QVariantMap{};

    // Master switches exist from version 4 on. A /2 or /3 file may already
    // carry the map (the Python executor accepts that state); read it for any
    // current schema so the migration rewrite below cannot drop it. Missing
    // entries stay absent in the cache, which memberEnabled() resolves to
    // enabled.
    const QVariantMap membersEnabled =
        currentSchema ? parseMembersEnabled(object) : QVariantMap{};

    // Per-account follow switches + lot multipliers exist from version 5 on.
    const QVariantMap accounts =
        currentSchema ? parseAccounts(object) : QVariantMap{};

    if (reverse != m_reverse || syncReal != m_syncReal
        || memberModes != m_memberModes
        || membersEnabled != m_membersEnabled
        || accounts != m_accounts)
    {
        m_reverse = reverse;
        m_syncReal = syncReal;
        m_memberModes = memberModes;
        m_membersEnabled = membersEnabled;
        m_accounts = accounts;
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
    // Migration rewrites only: the cache was just parsed from this file, so
    // writing it back verbatim is safe. Normal edits go through commit(),
    // which re-reads first.
    QJsonObject object;
    object[QStringLiteral("schema")] =
        QStringLiteral("gt.xau_pack.control/5");
    object[QStringLiteral("reverse")] = m_reverse;
    object[QStringLiteral("sync_real")] = m_syncReal;
    object[QStringLiteral("members")] = memberModesObject(m_memberModes);
    object[QStringLiteral("members_enabled")] =
        membersEnabledObject(m_membersEnabled);
    object[QStringLiteral("accounts")] = accountsObject(m_accounts);
    object[QStringLiteral("updated_at")] =
        QDateTime::currentDateTime().toString(Qt::ISODate);
    return writeObject(object);
}

bool PackControl::commit(const std::function<void(QJsonObject &)> &mutate)
{
    // 1. Start from the file as it is right now, never from this instance's
    //    cached copy: the Dashboard, the Team page (and its popup window) and
    //    the external Python writers all edit this one file.
    QJsonObject object;
    QFile file(m_path);

    if (file.exists())
    {
        if (!file.open(QIODevice::ReadOnly))
        {
            setError(tr("Cannot read %1: %2").arg(m_path, file.errorString()));
            return false;
        }

        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());

        if (document.isObject())
        {
            object = document.object();
        }
    }

    // 2. Apply this instance's change to the fresh payload.
    if (mutate)
    {
        mutate(object);
    }

    // 3. Normalise the contract every reader assumes: schema 5, one global
    //    direction (reverse wins, matching the executor's migration), and
    //    sanitised member/account maps. Unknown members/accounts survive;
    //    invalid modes, non-boolean switches and malformed account entries do
    //    not.
    bool reverse = object.value(QStringLiteral("reverse")).toBool(m_reverse);
    bool syncReal = object.value(QStringLiteral("sync_real")).toBool(m_syncReal);

    if (reverse && syncReal)
    {
        syncReal = false;
    }

    const QVariantMap memberModes = parseMemberModes(object);
    const QVariantMap membersEnabled = parseMembersEnabled(object);
    const QVariantMap accounts = parseAccounts(object);

    object[QStringLiteral("schema")] = QStringLiteral("gt.xau_pack.control/5");
    object[QStringLiteral("reverse")] = reverse;
    object[QStringLiteral("sync_real")] = syncReal;
    object[QStringLiteral("members")] = memberModesObject(memberModes);
    object[QStringLiteral("members_enabled")] =
        membersEnabledObject(membersEnabled);
    object[QStringLiteral("accounts")] = accountsObject(accounts);
    object[QStringLiteral("updated_at")] =
        QDateTime::currentDateTime().toString(Qt::ISODate);

    if (!writeObject(object))
    {
        return false;
    }

    // 4. Adopt exactly what was committed so every surface converges on it.
    const bool didChange = (reverse != m_reverse || syncReal != m_syncReal
                            || memberModes != m_memberModes
                            || membersEnabled != m_membersEnabled
                            || accounts != m_accounts);
    m_reverse = reverse;
    m_syncReal = syncReal;
    m_memberModes = memberModes;
    m_membersEnabled = membersEnabled;
    m_accounts = accounts;

    if (didChange)
    {
        emit changed();
    }
    return true;
}

bool PackControl::writeObject(const QJsonObject &object)
{
    const QDir directory = QFileInfo(m_path).absoluteDir();

    if (!directory.exists() && !directory.mkpath(QStringLiteral(".")))
    {
        setError(tr("Cannot create %1").arg(directory.absolutePath()));
        return false;
    }

    // Serialise the Qt writers (Dashboard + Team page + popup). The Python
    // writers do not take this lock, but their os.replace() is atomic and the
    // read-modify-write window here is tiny; the lock removes the realistic
    // same-machine race between two UI surfaces.
    QLockFile lock(m_path + QStringLiteral(".lock"));
    lock.setStaleLockTime(5000);

    if (!lock.tryLock(2000))
    {
        setError(tr("Cannot lock %1 for writing").arg(m_path));
        return false;
    }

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
