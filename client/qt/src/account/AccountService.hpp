#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

namespace pulse::client
{

/// Local account and exchange-profile state for the Qt client.
///
/// The vault is a single encrypted file under the application config
/// directory. It holds one local account and the Gate.io profile belonging to
/// it. The password unlocks the vault; there is no separate password hash, so
/// a wrong password and a tampered file are indistinguishable (both fail the
/// AES-GCM tag check).
///
/// Thread affinity: GUI thread only. The derived key lives in memory only
/// while the account is unlocked and is wiped on sign-out.
///
/// Auto-unlock: when a vault exists at construction time and a local password
/// file is present, the constructor makes one attempt to unlock the vault. The
/// vault is then already unlocked when QML is created, so ProfilePage (the
/// initial visible StackLayout child) auto-connects on startup without
/// operator input. The password file defaults to `vault.pass` next to
/// `vault.bin` in the owner-only application config directory
/// (`~/.config/pulseTrader/pulseTrader/vault.pass` on Linux). The
/// PULSE_VAULT_PASSWORD_FILE environment variable overrides the full path of
/// that password file when set and non-empty; it must point at the PASSWORD
/// file, never at `vault.bin`. Only the first line is read (spaces are kept;
/// trailing CR/LF are stripped). The attempt fails closed, leaving the vault
/// locked and manual login fully functional, unless the file is a regular file,
/// is not a symlink, is owned by the current effective user (POSIX), and has
/// no group/other permission bits. Skip and failure reasons are logged without
/// the password or file content. The password value is never logged or cached:
/// it is used for this one attempt and discarded. changePassword() keeps an
/// existing file that passes these guards in sync atomically (0600) with the
/// new password; pointing PULSE_VAULT_PASSWORD_FILE at `vault.bin` is
/// unsupported, because that sync would replace the vault with the plaintext
/// password. Deleting or renaming the file disables auto-unlock. Auto-unlock
/// runs once in the constructor only; signOut() does not re-trigger it, so
/// after signing out the user stays on the login page until the next process
/// start.
class AccountService : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(bool hasAccount READ hasAccount NOTIFY stateChanged)
    Q_PROPERTY(bool unlocked READ unlocked NOTIFY stateChanged)
    Q_PROPERTY(QString username READ username NOTIFY stateChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)

    // Profile fields, populated after unlock and after every save. QML uses
    // them only to prefill the profile form.
    /// Operator-facing label of the primary (live) Gate account. Empty for
    /// vaults created before multi-account support; the UI supplies a default.
    Q_PROPERTY(QString profileName READ profileName NOTIFY profileChanged)
    Q_PROPERTY(QString profileNetwork READ profileNetwork NOTIFY profileChanged)
    Q_PROPERTY(QString profileMarket READ profileMarket NOTIFY profileChanged)
    Q_PROPERTY(QString profileApiKey READ profileApiKey NOTIFY profileChanged)
    Q_PROPERTY(QString profileApiSecret READ profileApiSecret NOTIFY profileChanged)
    Q_PROPERTY(QString profileProxy READ profileProxy NOTIFY profileChanged)
    /// Active-market watchlist as a comma-separated string, e.g.
    /// "BTC_USDT, ETH_USDT, XAU_USDT".
    Q_PROPERTY(QString profileSymbols READ profileSymbols NOTIFY profileChanged)
    /// Additional bound Gate accounts (each with its own API key/secret).
    /// One QVariantMap per entry: {id, name, apiKey, apiSecret, port}. Empty
    /// while the vault is locked.
    Q_PROPERTY(QVariantList followAccounts READ followAccounts NOTIFY profileChanged)

public:
    explicit AccountService(QObject* parent = nullptr);
    ~AccountService() override;

    /// Create the local account. Refuses when a vault already exists or the
    /// two password fields differ.
    Q_INVOKABLE void createAccount(const QString& username,
                                   const QString& password,
                                   const QString& confirm);

    /// Unlock the vault. The decrypted username must match the one typed.
    Q_INVOKABLE void unlock(const QString& username, const QString& password);

    /// Re-encrypt the vault under a new password. Requires an unlocked vault
    /// and the current password; the decrypted exchange profile is preserved.
    /// When the configured auto-unlock password file already exists and passes
    /// the owner-only guards, it is rewritten atomically (0600) with the new
    /// password so auto-unlock stays in sync; a missing or unsafe file is left
    /// untouched. The override is not checked against the vault path, so
    /// pointing PULSE_VAULT_PASSWORD_FILE at `vault.bin` would overwrite the
    /// vault. Returns false (and sets lastError) on a wrong current password, a
    /// too-short or mismatched new password, or an I/O error.
    Q_INVOKABLE bool changePassword(const QString& currentPassword,
                                    const QString& newPassword,
                                    const QString& confirm);

    /// Wipe the derived key and every cached secret, returning to the login
    /// screen. The vault file itself is untouched. Does not re-trigger the
    /// constructor-only auto-unlock; the user stays logged out until restart.
    Q_INVOKABLE void signOut();

    /// Validate and persist the Gate.io profile. Requires an unlocked vault.
    Q_INVOKABLE bool saveProfile(const QString& network,
                                 const QString& market,
                                 const QString& apiKey,
                                 const QString& apiSecret,
                                 const QString& proxy,
                                 const QString& symbols);

    /// Update the primary account's display name and API credentials without
    /// touching the network/market/watchlist settings. Rejects an API key
    /// already bound to a follower account.
    Q_INVOKABLE bool savePrimaryAccount(const QString& name,
                                        const QString& apiKey,
                                        const QString& apiSecret);

    /// Bind another Gate account. Returns the generated stable id
    /// ("acct-<8 hex>"), or an empty string with lastError() on failure.
    /// The control port is assigned from the first free slot in 8083..8099.
    Q_INVOKABLE QString addFollowAccount(const QString& name,
                                         const QString& apiKey,
                                         const QString& apiSecret);

    /// Edit one bound follower account (name and/or credentials). Rejects a
    /// duplicate API key; the port stays unchanged.
    Q_INVOKABLE bool updateFollowAccount(const QString& id,
                                         const QString& name,
                                         const QString& apiKey,
                                         const QString& apiSecret);

    /// Remove one bound follower account from the vault. Open positions on
    /// the exchange are untouched.
    Q_INVOKABLE bool removeFollowAccount(const QString& id);

    [[nodiscard]] bool hasAccount() const { return m_hasAccount; }
    [[nodiscard]] bool unlocked() const { return m_unlocked; }
    [[nodiscard]] QString username() const { return m_username; }
    [[nodiscard]] QString lastError() const { return m_lastError; }
    [[nodiscard]] QString profileName() const;
    [[nodiscard]] QString profileNetwork() const;
    [[nodiscard]] QString profileMarket() const;
    [[nodiscard]] QString profileApiKey() const;
    [[nodiscard]] QString profileApiSecret() const;
    [[nodiscard]] QString profileProxy() const;
    [[nodiscard]] QString profileSymbols() const;
    [[nodiscard]] QVariantList followAccounts() const;

signals:
    void stateChanged();
    void profileChanged();
    void lastErrorChanged();

private:
    /// Path of the encrypted vault, created on first use.
    [[nodiscard]] static QString vaultPath();

    /// Best-effort one-shot auto-unlock from the owner-only local password
    /// file. Called from the constructor when a vault exists; leaves the
    /// service locked on any failed precondition or decryption.
    void tryAutoUnlock();

    void setError(const QString& message);
    void clearError();
    void refreshProfile();
    /// Raw follower-account objects from the decrypted payload (invalid
    /// entries dropped). Empty when locked.
    [[nodiscard]] QList<QJsonObject> followAccountObjects() const;
    [[nodiscard]] bool isDuplicateKey(const QString& apiKey,
                                      const QString& exceptId,
                                      bool includePrimary = true) const;
    [[nodiscard]] int nextFreeFollowerPort(
        const QList<QJsonObject>& accounts) const;
    [[nodiscard]] bool persistPayload();

    QByteArray m_key;                 ///< Derived key, valid only when unlocked.
    QJsonObject m_payload;            ///< Decrypted vault contents.
    bool m_hasAccount = false;
    bool m_unlocked = false;
    QString m_username;
    QString m_lastError;
};

} // namespace pulse::client
