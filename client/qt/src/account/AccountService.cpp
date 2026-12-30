#include "account/AccountService.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>
#include <QUuid>
#include <QtGlobal>

#include <algorithm>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#include "security/SecretStore.hpp"

namespace pulse::client
{

namespace
{

constexpr int kMinPasswordLength = 2;
constexpr int kMinUsernameLength = 2;

/// Sections of the profile JSON. Kept as constants so a typo cannot silently
/// read an empty value.
constexpr char kProfileKey[] = "profile";
constexpr char kFollowAccountsKey[] = "follow_accounts";

/// Control-port pool for follower accounts. 8081 is the primary stack, 8082
/// the co-hosted sim stack, 8090 the data server and 8095 the embedded MCP
/// server; followers start at 8083 and stop before 8100 to stay clear of all
/// fixed ports.
constexpr int kFirstFollowerPort = 8083;
constexpr int kLastFollowerPort = 8099;
constexpr int kMaxFollowAccounts = 17;

/// Upper bound for the first line of the auto-unlock password file. A longer
/// line is rejected rather than read into memory without limit.
constexpr qint64 kMaxPasswordFileBytes = 4096;

/// Path of the local auto-unlock password file. PULSE_VAULT_PASSWORD_FILE, when
/// set and non-empty, is the full path to that password file — never the vault
/// (`vault.bin`); otherwise it defaults to `vault.pass` next to the vault
/// (`~/.config/pulseTrader/pulseTrader/vault.pass` on Linux). Only the path is
/// handled here; no password value is ever logged.
QString unlockPasswordFilePath(const QString& vaultFilePath)
{
    const QByteArray overridePath = qgetenv("PULSE_VAULT_PASSWORD_FILE");

    if (!overridePath.isEmpty())
    {
        return QString::fromLocal8Bit(overridePath);
    }

    return QFileInfo(vaultFilePath).absolutePath()
        + QStringLiteral("/vault.pass");
}

/// Outcome of the shared owner-only guard for the local password file.
enum class PasswordFileStatus
{
    Ready,
    Missing,
    Unsafe,
};

/// Apply the auto-unlock password file policy: a regular, non-symlink file
/// owned by the current effective user with no group/other permission bits.
/// `reason` receives a short, non-secret explanation when the file is not
/// ready. Shared by tryAutoUnlock() and changePassword() so both enforce the
/// same rules.
PasswordFileStatus passwordFileStatus(const QFileInfo& info, QString* reason)
{
    // Check the link first: exists() and permissions would otherwise follow it
    // to the target and validate the wrong file.
    if (info.isSymLink())
    {
        if (reason)
        {
            *reason = QStringLiteral("password file must not be a symlink");
        }
        return PasswordFileStatus::Unsafe;
    }

    if (!info.exists())
    {
        if (reason)
        {
            *reason = QStringLiteral("password file is missing");
        }
        return PasswordFileStatus::Missing;
    }

    if (!info.isFile())
    {
        if (reason)
        {
            *reason = QStringLiteral("password file is not a regular file");
        }
        return PasswordFileStatus::Unsafe;
    }

#ifdef Q_OS_UNIX
    if (info.ownerId() != static_cast<uint>(::geteuid()))
    {
        if (reason)
        {
            *reason = QStringLiteral(
                "password file is not owned by the current user");
        }
        return PasswordFileStatus::Unsafe;
    }
#endif

    const QFileDevice::Permissions permissions = info.permissions();

    if (permissions.testFlag(QFileDevice::ReadGroup)
        || permissions.testFlag(QFileDevice::WriteGroup)
        || permissions.testFlag(QFileDevice::ExeGroup)
        || permissions.testFlag(QFileDevice::ReadOther)
        || permissions.testFlag(QFileDevice::WriteOther)
        || permissions.testFlag(QFileDevice::ExeOther))
    {
        if (reason)
        {
            *reason = QStringLiteral(
                "password file permissions are not owner-only");
        }
        return PasswordFileStatus::Unsafe;
    }

    return PasswordFileStatus::Ready;
}

/// Atomically replace the local password file with the password plus LF. The
/// 0600 mode is set on the temporary file before commit so the rename cannot
/// expose a wider mode; the temporary byte buffer is wiped afterwards. `error`
/// receives a non-secret reason on failure, and the password is never logged.
bool writeUnlockPasswordFile(const QString& path, const QString& password,
                             QString* error)
{
    QByteArray content = password.toUtf8();
    content.append('\n');

    QSaveFile out(path);

    if (!out.open(QIODevice::WriteOnly))
    {
        SecretStore::wipe(content);
        if (error)
        {
            *error = out.errorString();
        }
        return false;
    }

    if (!out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
    {
        out.cancelWriting();
        SecretStore::wipe(content);
        if (error)
        {
            *error = QStringLiteral("cannot set owner-only permissions");
        }
        return false;
    }

    const bool written = (out.write(content) == content.size());
    SecretStore::wipe(content);

    if (!written)
    {
        const QString message = out.errorString();
        out.cancelWriting();
        if (error)
        {
            *error = message;
        }
        return false;
    }

    if (!out.commit())
    {
        if (error)
        {
            *error = out.errorString();
        }
        return false;
    }

    return true;
}

QString profileString(const QJsonObject& payload, const char* key)
{
    return payload.value(QString::fromLatin1(kProfileKey))
        .toObject()
        .value(QString::fromLatin1(key))
        .toString();
}

/// Normalize the active-market watchlist: uppercase, comma/space separated,
/// deduplicated, capped at 12 entries. Malformed tokens are dropped instead
/// of failing the whole save; the caller rejects an empty result.
///
/// The shape rule is market-aware: spot and futures pairs are BASE_QUOTE,
/// but Gate's TradFi CFD names are exchange-native and carry no underscore
/// (XAUUSD, XAGUSD). Requiring '_' there rejected the product's own one-click
/// gold preset, which is why `market` is part of the contract.
QString normalizeWatchSymbols(const QString& input, const QString& market)
{
    QString text = input;
    text.replace(QLatin1Char(','), QLatin1Char(' '));

    const QStringList parts = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const bool tradfi = (QStringLiteral("cfd") == market);
    QStringList symbols;

    for (QString part : parts)
    {
        part = part.trimmed().toUpper();

        if (part.isEmpty() || part.startsWith(QLatin1Char('_'))
            || part.endsWith(QLatin1Char('_')))
        {
            continue;
        }

        // 1. Spot/futures: a Gate pair is BASE_QUOTE. Anything else would only
        //    produce SYMBOL_NOT_EXISTS noise in the engine log.
        if (!tradfi && !part.contains(QLatin1Char('_')))
        {
            continue;
        }

        // 2. TradFi: the exchange names the instrument directly. Reject only
        //    characters that cannot appear in such a name, so a typo still
        //    fails here instead of at the engine.
        if (tradfi)
        {
            bool clean = true;
            for (const QChar character : part)
            {
                if (!character.isLetterOrNumber())
                {
                    clean = false;
                    break;
                }
            }
            if (!clean)
            {
                continue;
            }
        }

        if (!symbols.contains(part))
        {
            symbols.append(part);
        }

        if (symbols.size() >= 12)
        {
            break;
        }
    }

    return symbols.join(QStringLiteral(", "));
}

/// Strictly validated follower-account entries from the decrypted payload.
/// Malformed records are dropped rather than handed to the engine (a missing
/// credential would start a stack that can never sign a request).
QList<QJsonObject> parseFollowAccounts(const QJsonObject& payload)
{
    QList<QJsonObject> list;
    const QJsonArray raw =
        payload.value(QString::fromLatin1(kFollowAccountsKey)).toArray();
    QSet<QString> seenIds;

    for (const QJsonValue& value : raw)
    {
        if (!value.isObject())
        {
            continue;
        }

        const QJsonObject object = value.toObject();
        const QString id = object.value(QStringLiteral("id")).toString().trimmed();
        const QString apiKey =
            object.value(QStringLiteral("apiKey")).toString().trimmed();
        const QString apiSecret =
            object.value(QStringLiteral("apiSecret")).toString().trimmed();
        const int port = object.value(QStringLiteral("port")).toInt(0);
        QString name = object.value(QStringLiteral("name")).toString().trimmed();

        if (id.isEmpty() || apiKey.isEmpty() || apiSecret.isEmpty()
            || port < 1 || port > 65535 || seenIds.contains(id))
        {
            continue;
        }

        if (name.isEmpty())
        {
            name = id;
        }

        seenIds.insert(id);
        QJsonObject normalized;
        normalized[QStringLiteral("id")] = id;
        normalized[QStringLiteral("name")] = name;
        normalized[QStringLiteral("apiKey")] = apiKey;
        normalized[QStringLiteral("apiSecret")] = apiSecret;
        normalized[QStringLiteral("port")] = port;
        list.append(normalized);
    }

    return list;
}

QJsonArray followAccountsToArray(const QList<QJsonObject>& list)
{
    QJsonArray array;

    for (const QJsonObject& entry : list)
    {
        array.append(entry);
    }

    return array;
}

} // namespace

AccountService::AccountService(QObject* parent)
    : QObject(parent)
{
    m_hasAccount = SecretStore::exists(vaultPath());

    if (m_hasAccount)
    {
        tryAutoUnlock();
    }
}

AccountService::~AccountService()
{
    SecretStore::wipe(m_key);
}

void AccountService::tryAutoUnlock()
{
    const QString path = unlockPasswordFilePath(vaultPath());
    const QFileInfo info(path);
    QString reason;
    const PasswordFileStatus status = passwordFileStatus(info, &reason);

    // 1. Fail closed unless the file passes the shared owner-only guard.
    //    Deleting or renaming the file is the supported opt-out, so a missing
    //    file is debug-only; unsafe files and failures warn without ever
    //    logging the password or file contents.
    if (status == PasswordFileStatus::Missing)
    {
        qDebug() << "vault auto-unlock skipped: password file is missing";
        return;
    }

    if (status != PasswordFileStatus::Ready)
    {
        qWarning().noquote() << "vault auto-unlock skipped:" << reason;
        return;
    }

    // 2. Read the first line only. Spaces are part of the password; only the
    //    line terminator (LF or CRLF) is stripped.
    QFile file(path);

    if (!file.open(QIODevice::ReadOnly))
    {
        qWarning() << "vault auto-unlock skipped: password file could not be opened";
        return;
    }

    QByteArray line = file.readLine(kMaxPasswordFileBytes);

    if (!file.atEnd() && !line.endsWith('\n'))
    {
        qWarning() << "vault auto-unlock skipped: password file first line is too long";
        return;
    }

    file.close();

    while (line.endsWith('\n') || line.endsWith('\r'))
    {
        line.chop(1);
    }

    if (line.isEmpty())
    {
        qWarning() << "vault auto-unlock skipped: password file is empty";
        return;
    }

    // 3. One decryption attempt with the derived key kept in memory for this
    //    session. A failure (wrong password, tampered vault, I/O error) leaves
    //    manual login available.
    QString error;
    QByteArray key;
    const QString password = QString::fromUtf8(line);
    SecretStore::wipe(line);

    const auto payload = SecretStore::unlock(vaultPath(), password, key, &error);

    if (!payload.has_value())
    {
        SecretStore::wipe(key);
        qWarning() << "vault auto-unlock skipped: stored password did not unlock the vault";
        return;
    }

    m_key = key;
    m_payload = *payload;
    m_username = payload->value(QStringLiteral("username")).toString();
    m_unlocked = true;
    refreshProfile();
    emit stateChanged();
}

QString AccountService::vaultPath()
{
    // 1. AppConfigLocation is ~/.config/pulseTrader/pulseTrader on Linux,
    //    derived from the application and organisation names set in main.cpp.
    QString directory = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);

    if (directory.isEmpty())
    {
        directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    }

    // 2. Create it 0700 so another local user cannot even list the vault.
    QDir().mkpath(directory);
    QFile::setPermissions(directory,
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

    return directory + QStringLiteral("/vault.bin");
}

void AccountService::createAccount(const QString& username,
                                   const QString& password,
                                   const QString& confirm)
{
    clearError();

    // 1. Refuse to overwrite an existing vault: that would destroy the only
    //    copy of the saved exchange credentials.
    if (SecretStore::exists(vaultPath()))
    {
        setError(tr("An account already exists on this machine."));
        return;
    }

    // 2. Validate the typed values. The username is cosmetic, but it is stored
    //    inside the vault and checked on unlock so two people cannot silently
    //    share one vault.
    const QString accountName = username.trimmed();

    if (accountName.size() < kMinUsernameLength)
    {
        setError(tr("Username must be at least %1 characters.").arg(kMinUsernameLength));
        return;
    }

    if (password.size() < kMinPasswordLength)
    {
        setError(tr("Password must be at least %1 characters.").arg(kMinPasswordLength));
        return;
    }

    if (password != confirm)
    {
        setError(tr("The two passwords do not match."));
        return;
    }

    // 3. Start with a mainnet, spot profile and empty credentials; the profile
    //    screen fills them in before the first engine start.
    QJsonObject profile;
    profile[QStringLiteral("name")] = QString();
    profile[QStringLiteral("network")] = QStringLiteral("mainnet");
    profile[QStringLiteral("market")] = QStringLiteral("spot");
    profile[QStringLiteral("apiKey")] = QString();
    profile[QStringLiteral("apiSecret")] = QString();
    profile[QStringLiteral("proxy")] = QString();
    profile[QStringLiteral("symbols")] = QStringLiteral("BTC_USDT, ETH_USDT");

    QJsonObject payload;
    payload[QStringLiteral("username")] = accountName;
    payload[QStringLiteral("profile")] = profile;
    payload[QString::fromLatin1(kFollowAccountsKey)] = QJsonArray();

    QString error;

    if (!SecretStore::create(vaultPath(), payload, password, m_key, &error))
    {
        setError(error);
        return;
    }

    m_payload = payload;
    m_username = accountName;
    m_hasAccount = true;
    m_unlocked = true;
    refreshProfile();
    emit stateChanged();
}

bool AccountService::changePassword(const QString& currentPassword,
                                    const QString& newPassword,
                                    const QString& confirm)
{
    clearError();

    // 1. Only an unlocked session may rotate the vault key.
    if (!m_unlocked)
    {
        setError(tr("Unlock the vault before changing its password."));
        return false;
    }

    // 2. Reuse the create-account policy: two characters minimum, and the
    //    confirmation must match exactly.
    if (newPassword.size() < kMinPasswordLength)
    {
        setError(tr("Password must be at least %1 characters.")
                     .arg(kMinPasswordLength));
        return false;
    }
    if (newPassword != confirm)
    {
        setError(tr("The two passwords do not match."));
        return false;
    }

    // 3. Verify the CURRENT password against the on-disk vault, not just the
    //    cached session key: an unattended unlocked client must not be able
    //    to rotate the password silently.
    QString error;
    QByteArray checkKey;
    const auto payload =
        SecretStore::unlock(vaultPath(), currentPassword, checkKey, &error);
    SecretStore::wipe(checkKey);
    if (!payload.has_value())
    {
        setError(error.isEmpty() ? tr("Wrong current password.") : error);
        return false;
    }

    // 4. Re-encrypt the decrypted payload with a fresh salt/IV. create()
    //    writes atomically; a failure leaves the old vault untouched and the
    //    old session key valid.
    QByteArray newKey;
    if (!SecretStore::create(vaultPath(), m_payload, newPassword, newKey,
                             &error))
    {
        setError(error);
        return false;
    }

    SecretStore::wipe(m_key);
    m_key = newKey;

    // 5. Keep an existing owner-only local password file in sync so a
    //    restarted client can still auto-unlock. Never create it: deleting or
    //    renaming the file is how the operator disables auto-unlock, and an
    //    unsafe file is left untouched. A sync failure does not undo the
    //    successful rotation above; only a warning without the password or
    //    file contents is emitted, and the next start falls back to manual
    //    login. The override must name the password file: if
    //    PULSE_VAULT_PASSWORD_FILE points at vault.bin, the write below
    //    replaces the vault with the plaintext password (known residual, not
    //    guarded here; the default path cannot collide with the vault).
    const QString passwordPath = unlockPasswordFilePath(vaultPath());
    const PasswordFileStatus passwordFile =
        passwordFileStatus(QFileInfo(passwordPath), nullptr);

    if (passwordFile == PasswordFileStatus::Ready)
    {
        QString writeError;

        if (!writeUnlockPasswordFile(passwordPath, newPassword, &writeError))
        {
            qWarning().noquote()
                << "vault password file not updated after password change:"
                << writeError;
        }
    }

    emit stateChanged();
    return true;
}

void AccountService::unlock(const QString& username, const QString& password)
{
    clearError();

    if (!SecretStore::exists(vaultPath()))
    {
        setError(tr("No local account exists yet."));
        return;
    }

    QString error;
    QByteArray key;
    const auto payload = SecretStore::unlock(vaultPath(), password, key, &error);

    if (!payload.has_value())
    {
        setError(error);
        return;
    }

    // 1. The username is inside the encrypted payload, so a mismatch means the
    //    caller typed another profile's name — the password was still correct.
    const QString storedName = payload->value(QStringLiteral("username")).toString();
    const QString typedName = username.trimmed();

    if (!typedName.isEmpty() && typedName != storedName)
    {
        setError(tr("Wrong account name for this vault."));
        return;
    }

    // 2. Keep the derived key for profile saves. unlock() handed it over
    //    without wiping it, precisely so this costs one PBKDF2 pass.
    m_key = key;
    m_payload = *payload;
    m_username = storedName;
    m_unlocked = true;
    refreshProfile();
    emit stateChanged();
}

void AccountService::signOut()
{
    SecretStore::wipe(m_key);
    m_payload = QJsonObject{};
    m_unlocked = false;
    m_username.clear();
    refreshProfile();
    emit stateChanged();
}

bool AccountService::saveProfile(const QString& network,
                                 const QString& market,
                                 const QString& apiKey,
                                 const QString& apiSecret,
                                 const QString& proxy,
                                 const QString& symbols)
{
    clearError();

    if (!m_unlocked)
    {
        setError(tr("Unlock the local account first."));
        return false;
    }

    // 1. Constrain the selectors to what the engine accepts. The engine
    //    validates too, but failing here gives a precise message.
    if (network != QStringLiteral("mainnet") && network != QStringLiteral("testnet"))
    {
        setError(tr("Network must be mainnet or testnet."));
        return false;
    }

    if (market != QStringLiteral("spot") && market != QStringLiteral("futures")
        && market != QStringLiteral("cfd"))
    {
        setError(tr("Market must be spot, futures or cfd."));
        return false;
    }

    if (apiKey.trimmed().isEmpty() || apiSecret.trimmed().isEmpty())
    {
        setError(tr("API key and secret are required."));
        return false;
    }

    // 1b. The engine requires at least one symbol for its feed subscriptions;
    //     the watchlist replaces the fixed default here.
    const QString normalizedSymbols = normalizeWatchSymbols(symbols, market);

    if (normalizedSymbols.isEmpty())
    {
        setError(QStringLiteral("cfd") == market
                     ? tr("Enter at least one watch symbol, e.g. XAUUSD.")
                     : tr("Enter at least one watch symbol, e.g. BTC_USDT."));
        return false;
    }

    // 2. Update the decrypted payload and re-encrypt it with a fresh IV.
    //    The same API key may not be bound twice: two stacks signing with one
    //    account would trade independently against the same funds.
    if (isDuplicateKey(apiKey.trimmed(), QString(), false))
    {
        setError(tr("This API key is already bound to another account."));
        return false;
    }

    const QJsonObject previous =
        m_payload.value(QString::fromLatin1(kProfileKey)).toObject();
    QJsonObject profile;
    profile[QStringLiteral("name")] =
        previous.value(QStringLiteral("name")).toString();
    profile[QStringLiteral("network")] = network;
    profile[QStringLiteral("market")] = market;
    profile[QStringLiteral("apiKey")] = apiKey.trimmed();
    profile[QStringLiteral("apiSecret")] = apiSecret.trimmed();
    profile[QStringLiteral("proxy")] = proxy.trimmed();
    profile[QStringLiteral("symbols")] = normalizedSymbols;

    m_payload[QStringLiteral("profile")] = profile;

    QString error;

    if (!SecretStore::save(vaultPath(), m_payload, m_key, &error))
    {
        setError(error);
        return false;
    }

    refreshProfile();
    return true;
}

bool AccountService::savePrimaryAccount(const QString& name,
                                          const QString& apiKey,
                                          const QString& apiSecret)
{
    clearError();

    if (!m_unlocked)
    {
        setError(tr("Unlock the local account first."));
        return false;
    }

    const QString trimmedKey = apiKey.trimmed();
    const QString trimmedSecret = apiSecret.trimmed();

    if (trimmedKey.isEmpty() || trimmedSecret.isEmpty())
    {
        setError(tr("API key and secret are required."));
        return false;
    }

    if (isDuplicateKey(trimmedKey, QString(), false))
    {
        setError(tr("This API key is already bound to another account."));
        return false;
    }

    QJsonObject profile =
        m_payload.value(QString::fromLatin1(kProfileKey)).toObject();
    profile[QStringLiteral("name")] = name.trimmed();
    profile[QStringLiteral("apiKey")] = trimmedKey;
    profile[QStringLiteral("apiSecret")] = trimmedSecret;
    m_payload[QStringLiteral("profile")] = profile;

    if (!persistPayload())
    {
        return false;
    }

    refreshProfile();
    return true;
}

QString AccountService::addFollowAccount(const QString& name,
                                         const QString& apiKey,
                                         const QString& apiSecret)
{
    clearError();

    if (!m_unlocked)
    {
        setError(tr("Unlock the local account first."));
        return {};
    }

    const QString trimmedKey = apiKey.trimmed();
    const QString trimmedSecret = apiSecret.trimmed();

    if (trimmedKey.isEmpty() || trimmedSecret.isEmpty())
    {
        setError(tr("API key and secret are required."));
        return {};
    }

    if (isDuplicateKey(trimmedKey, QString()))
    {
        setError(tr("This API key is already bound to another account."));
        return {};
    }

    QList<QJsonObject> list = followAccountObjects();

    if (list.size() >= kMaxFollowAccounts)
    {
        setError(tr("At most %1 follower accounts can be bound.")
                     .arg(kMaxFollowAccounts));
        return {};
    }

    const int port = nextFreeFollowerPort(list);

    if (0 == port)
    {
        setError(tr("No free control port for another account (%1-%2).")
                     .arg(kFirstFollowerPort)
                     .arg(kLastFollowerPort));
        return {};
    }

    // Stable, never-reused account id: it names the mirror state file and the
    // per-account data directory, so a deleted account's history/state can
    // never be inherited by a new one.
    QString id;

    do
    {
        id = QStringLiteral("acct-")
            + QUuid::createUuid()
                  .toString(QUuid::WithoutBraces)
                  .remove(QLatin1Char('-'))
                  .left(8);
    } while (std::any_of(list.cbegin(), list.cend(),
                         [&id](const QJsonObject& entry)
                         { return entry.value(QStringLiteral("id")).toString() == id; }));

    QString trimmedName = name.trimmed();

    if (trimmedName.isEmpty())
    {
        trimmedName = tr("Account %1").arg(list.size() + 2);
    }

    QJsonObject entry;
    entry[QStringLiteral("id")] = id;
    entry[QStringLiteral("name")] = trimmedName;
    entry[QStringLiteral("apiKey")] = trimmedKey;
    entry[QStringLiteral("apiSecret")] = trimmedSecret;
    entry[QStringLiteral("port")] = port;
    list.append(entry);

    m_payload[QString::fromLatin1(kFollowAccountsKey)] =
        followAccountsToArray(list);

    if (!persistPayload())
    {
        return {};
    }

    refreshProfile();
    return id;
}

bool AccountService::updateFollowAccount(const QString& id,
                                         const QString& name,
                                         const QString& apiKey,
                                         const QString& apiSecret)
{
    clearError();

    if (!m_unlocked)
    {
        setError(tr("Unlock the local account first."));
        return false;
    }

    const QString trimmedId = id.trimmed();
    const QString trimmedKey = apiKey.trimmed();
    const QString trimmedSecret = apiSecret.trimmed();

    if (trimmedId.isEmpty())
    {
        setError(tr("Unknown account id."));
        return false;
    }

    if (trimmedKey.isEmpty() || trimmedSecret.isEmpty())
    {
        setError(tr("API key and secret are required."));
        return false;
    }

    if (isDuplicateKey(trimmedKey, trimmedId))
    {
        setError(tr("This API key is already bound to another account."));
        return false;
    }

    QList<QJsonObject> list = followAccountObjects();
    bool found = false;

    for (QJsonObject& entry : list)
    {
        if (entry.value(QStringLiteral("id")).toString() != trimmedId)
        {
            continue;
        }

        QString trimmedName = name.trimmed();

        if (trimmedName.isEmpty())
        {
            trimmedName = trimmedId;
        }

        entry[QStringLiteral("name")] = trimmedName;
        entry[QStringLiteral("apiKey")] = trimmedKey;
        entry[QStringLiteral("apiSecret")] = trimmedSecret;
        found = true;
        break;
    }

    if (!found)
    {
        setError(tr("Unknown account id."));
        return false;
    }

    m_payload[QString::fromLatin1(kFollowAccountsKey)] =
        followAccountsToArray(list);

    if (!persistPayload())
    {
        return false;
    }

    refreshProfile();
    return true;
}

bool AccountService::removeFollowAccount(const QString& id)
{
    clearError();

    if (!m_unlocked)
    {
        setError(tr("Unlock the local account first."));
        return false;
    }

    const QString trimmedId = id.trimmed();
    QList<QJsonObject> list = followAccountObjects();
    const auto before = list.size();

    list.erase(std::remove_if(list.begin(), list.end(),
                              [&trimmedId](const QJsonObject& entry)
                              {
                                  return entry.value(QStringLiteral("id"))
                                             .toString()
                                      == trimmedId;
                              }),
               list.end());

    if (list.size() == before)
    {
        setError(tr("Unknown account id."));
        return false;
    }

    m_payload[QString::fromLatin1(kFollowAccountsKey)] =
        followAccountsToArray(list);

    if (!persistPayload())
    {
        return false;
    }

    refreshProfile();
    return true;
}

QString AccountService::profileName() const
{
    return profileString(m_payload, "name");
}

QList<QJsonObject> AccountService::followAccountObjects() const
{
    return parseFollowAccounts(m_payload);
}

QVariantList AccountService::followAccounts() const
{
    QVariantList result;

    for (const QJsonObject& entry : followAccountObjects())
    {
        result.append(entry.toVariantMap());
    }

    return result;
}

bool AccountService::isDuplicateKey(const QString& apiKey,
                                    const QString& exceptId,
                                    bool includePrimary) const
{
    if (apiKey.isEmpty())
    {
        return false;
    }

    if (includePrimary)
    {
        const QJsonObject profile =
            m_payload.value(QString::fromLatin1(kProfileKey)).toObject();

        if (profile.value(QStringLiteral("apiKey")).toString().trimmed()
            == apiKey)
        {
            return true;
        }
    }

    for (const QJsonObject& entry : followAccountObjects())
    {
        if (!exceptId.isEmpty()
            && entry.value(QStringLiteral("id")).toString() == exceptId)
        {
            continue;
        }

        if (entry.value(QStringLiteral("apiKey")).toString().trimmed() == apiKey)
        {
            return true;
        }
    }

    return false;
}

int AccountService::nextFreeFollowerPort(
    const QList<QJsonObject>& accounts) const
{
    QSet<int> used;

    for (const QJsonObject& entry : accounts)
    {
        used.insert(entry.value(QStringLiteral("port")).toInt(0));
    }

    for (int port = kFirstFollowerPort; port <= kLastFollowerPort; ++port)
    {
        if (!used.contains(port))
        {
            return port;
        }
    }

    return 0;
}

bool AccountService::persistPayload()
{
    QString error;

    if (!SecretStore::save(vaultPath(), m_payload, m_key, &error))
    {
        setError(error);
        return false;
    }

    clearError();
    return true;
}

QString AccountService::profileNetwork() const
{
    return profileString(m_payload, "network");
}

QString AccountService::profileMarket() const
{
    return profileString(m_payload, "market");
}

QString AccountService::profileApiKey() const
{
    return profileString(m_payload, "apiKey");
}

QString AccountService::profileApiSecret() const
{
    return profileString(m_payload, "apiSecret");
}

QString AccountService::profileProxy() const
{
    return profileString(m_payload, "proxy");
}

QString AccountService::profileSymbols() const
{
    const QString stored = profileString(m_payload, "symbols");

    // Vaults created before the watchlist existed have no stored value; the
    // engine still needs at least one symbol, so hand back the default rather
    // than an empty field that would fail validation on the next Connect.
    return stored.isEmpty() ? QStringLiteral("BTC_USDT, ETH_USDT") : stored;
}

void AccountService::setError(const QString& message)
{
    m_lastError = message;
    emit lastErrorChanged();
}

void AccountService::clearError()
{
    if (!m_lastError.isEmpty())
    {
        m_lastError.clear();
        emit lastErrorChanged();
    }
}

void AccountService::refreshProfile()
{
    emit profileChanged();
}

} // namespace pulse::client
