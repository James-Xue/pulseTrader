#include "account/AccountService.hpp"

#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QStringList>

#include "security/SecretStore.hpp"

namespace pulse::client
{

namespace
{

constexpr int kMinPasswordLength = 8;
constexpr int kMinUsernameLength = 2;

/// Sections of the profile JSON. Kept as constants so a typo cannot silently
/// read an empty value.
constexpr char kProfileKey[] = "profile";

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

} // namespace

AccountService::AccountService(QObject* parent)
    : QObject(parent)
{
    m_hasAccount = SecretStore::exists(vaultPath());
}

AccountService::~AccountService()
{
    SecretStore::wipe(m_key);
}

QString AccountService::vaultPath()
{
    // 1. AppConfigLocation is ~/.config/pulseTrader on Linux, derived from the
    //    application and organisation names set in main.cpp.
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
    profile[QStringLiteral("network")] = QStringLiteral("mainnet");
    profile[QStringLiteral("market")] = QStringLiteral("spot");
    profile[QStringLiteral("apiKey")] = QString();
    profile[QStringLiteral("apiSecret")] = QString();
    profile[QStringLiteral("proxy")] = QString();
    profile[QStringLiteral("symbols")] = QStringLiteral("BTC_USDT, ETH_USDT");

    QJsonObject payload;
    payload[QStringLiteral("username")] = accountName;
    payload[QStringLiteral("profile")] = profile;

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

    // 2. Reuse the create-account policy: eight characters minimum, and the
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
    QJsonObject profile;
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
