#include <QtTest>
#include <QVariantList>
#include <QVariantMap>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>

#include "account/AccountService.hpp"

using pulse::client::AccountService;

namespace
{

QFileDevice::Permissions ownerReadWrite()
{
    return QFileDevice::ReadOwner | QFileDevice::WriteOwner;
}

/// QFileInfo::permissions() reports the ReadUser/WriteUser alias flags for
/// owner bits on Unix, so exact flag equality against ownerReadWrite() does
/// not work; check the effective owner-only 0600 shape instead.
bool isOwnerReadWriteOnly(const QFileInfo& info)
{
    const QFileDevice::Permissions permissions = info.permissions();

    return permissions.testFlag(QFileDevice::ReadOwner)
        && permissions.testFlag(QFileDevice::WriteOwner)
        && !permissions.testFlag(QFileDevice::ExeOwner)
        && !permissions.testFlag(QFileDevice::ReadGroup)
        && !permissions.testFlag(QFileDevice::WriteGroup)
        && !permissions.testFlag(QFileDevice::ExeGroup)
        && !permissions.testFlag(QFileDevice::ReadOther)
        && !permissions.testFlag(QFileDevice::WriteOther)
        && !permissions.testFlag(QFileDevice::ExeOther);
}

QString passwordFilePathIn(const QString& directory)
{
    return directory + QStringLiteral("/vault.pass");
}

bool writePasswordFile(const QString& path, const QByteArray& content,
                       QFileDevice::Permissions permissions = ownerReadWrite())
{
    QFile file(path);

    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        return false;
    }

    if (!file.setPermissions(permissions))
    {
        return false;
    }

    const bool written = (file.write(content) == content.size());
    file.close();
    return written;
}

void resetVaultDirectory(const QString& directory)
{
    QDir(directory).removeRecursively();
    QDir().mkpath(directory);
    QFile::setPermissions(directory,
                          QFile::ReadOwner | QFile::WriteOwner
                              | QFile::ExeOwner);
}

} // namespace

/// AccountService profile validation and local vault auto-unlock.
///
/// The watch-symbol tests pin the market-aware rule: CFD accepts
/// exchange-native names (XAUUSD), spot/futures still require BASE_QUOTE.
/// The auto-unlock tests use dummy passwords in temporary test-mode
/// directories only and cover the owner-only password file preconditions.
class TestAccountService : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void symbolNormalisationIsMarketAware();
    void cfdRejectsGarbageAndEmpty();
    void followAccountsCrud();
    void changePasswordReencryptsVault();
    void autoUnlocksFromOwnerOnlyPasswordFile();
    void autoUnlockRejectsUnsafeFile();
    void autoUnlockRespectsEnvOverride();
    void changePasswordUpdatesPasswordFile();

private:
    QString m_vaultDirectory;
};

void TestAccountService::initTestCase()
{
    // Keep the test vault away from the operator's real ~/.config/pulseTrader.
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setOrganizationName(QStringLiteral("pulseTrader-tests"));
    QCoreApplication::setApplicationName(QStringLiteral("accountservice"));

    // Never inherit an operator override that could point at a real password
    // file outside the test-mode directory.
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");

    m_vaultDirectory =
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QVERIFY2(!m_vaultDirectory.isEmpty(), "no writable test config directory");
    QDir(m_vaultDirectory).removeRecursively();
}

void TestAccountService::init()
{
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
}

void TestAccountService::cleanup()
{
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
}

void TestAccountService::symbolNormalisationIsMarketAware()
{
    AccountService service;
    QVERIFY(!service.hasAccount());

    service.createAccount(QStringLiteral("tester"),
                          QStringLiteral("password123"),
                          QStringLiteral("password123"));
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));

    // 1. CFD: exchange-native names survive; separators, case and duplicates
    //    normalise; punctuation is still rejected.
    QVERIFY2(service.saveProfile(QStringLiteral("mainnet"),
                                 QStringLiteral("cfd"),
                                 QStringLiteral("key"),
                                 QStringLiteral("secret"),
                                 QString(),
                                 QStringLiteral(" xauusd, xagusd, XAUUSD, bad-name ")),
             qPrintable(service.lastError()));
    QCOMPARE(service.profileSymbols(), QStringLiteral("XAUUSD, XAGUSD"));
    QCOMPARE(service.profileMarket(), QStringLiteral("cfd"));

    // 2. Spot/futures: the BASE_QUOTE rule is unchanged, so a bare token is
    //    still dropped instead of producing SYMBOL_NOT_EXISTS traffic.
    QVERIFY2(service.saveProfile(QStringLiteral("mainnet"),
                                 QStringLiteral("futures"),
                                 QStringLiteral("key"),
                                 QStringLiteral("secret"),
                                 QString(),
                                 QStringLiteral("btc_usdt, badname, eth_usdt")),
             qPrintable(service.lastError()));
    QCOMPARE(service.profileSymbols(), QStringLiteral("BTC_USDT, ETH_USDT"));
}

void TestAccountService::cfdRejectsGarbageAndEmpty()
{
    AccountService service;
    service.unlock(QStringLiteral("tester"), QStringLiteral("password123"));
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));

    // A CFD save with nothing usable must fail with the gold-shaped hint, not
    // silently persist an empty watchlist the engine cannot subscribe.
    QVERIFY(!service.saveProfile(QStringLiteral("mainnet"),
                                 QStringLiteral("cfd"),
                                 QStringLiteral("key"),
                                 QStringLiteral("secret"),
                                 QString(),
                                 QStringLiteral("bad-name, ***")));
    QVERIFY2(service.lastError().contains(QStringLiteral("XAUUSD")),
             qPrintable(service.lastError()));
}

void TestAccountService::followAccountsCrud()
{
    AccountService service;
    service.unlock(QStringLiteral("tester"), QStringLiteral("password123"));
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    QVERIFY2(service.saveProfile(QStringLiteral("mainnet"),
                                 QStringLiteral("cfd"),
                                 QStringLiteral("primary-key"),
                                 QStringLiteral("primary-secret"), QString(),
                                 QStringLiteral("XAUUSD")),
             qPrintable(service.lastError()));

    // 1. A fresh vault has no followers; a newly added account gets a stable
    //    id and the first free control port.
    QVERIFY(service.followAccounts().isEmpty());
    const QString firstId =
        service.addFollowAccount(QStringLiteral("Gold Two"), QStringLiteral("k2"),
                                 QStringLiteral("s2"));
    QVERIFY2(!firstId.isEmpty(), qPrintable(service.lastError()));
    QVERIFY(firstId.startsWith(QStringLiteral("acct-")));
    QVERIFY(!service.addFollowAccount(QStringLiteral("Dup key"),
                                      QStringLiteral("primary-key"),
                                      QStringLiteral("x"))
                 .size());
    QVERIFY(service.lastError().contains(QStringLiteral("already bound")));
    QVERIFY(!service.addFollowAccount(QStringLiteral("Dup secret"),
                                      QStringLiteral("k2"), QStringLiteral("x"))
                 .size());

    QVariantList followers = service.followAccounts();
    QCOMPARE(followers.size(), 1);
    QVariantMap entry = followers.at(0).toMap();
    QCOMPARE(entry.value(QStringLiteral("id")).toString(), firstId);
    QCOMPARE(entry.value(QStringLiteral("name")).toString(),
             QStringLiteral("Gold Two"));
    QCOMPARE(entry.value(QStringLiteral("port")).toInt(), 8083);
    QCOMPARE(entry.value(QStringLiteral("apiKey")).toString(),
             QStringLiteral("k2"));

    const QString secondId =
        service.addFollowAccount(QStringLiteral("Gold Three"),
                                 QStringLiteral("k3"), QStringLiteral("s3"));
    QVERIFY2(!secondId.isEmpty(), qPrintable(service.lastError()));
    QCOMPARE(service.followAccounts().size(), 2);
    QCOMPARE(service.followAccounts().at(1).toMap()
                 .value(QStringLiteral("port")).toInt(),
             8084);

    // 2. The vault persists the follower list across unlock.
    {
        AccountService reader;
        reader.unlock(QStringLiteral("tester"), QStringLiteral("password123"));
        QVERIFY2(reader.unlocked(), qPrintable(reader.lastError()));
        QCOMPARE(reader.followAccounts().size(), 2);
        QCOMPARE(reader.followAccounts().at(0).toMap()
                     .value(QStringLiteral("apiKey")).toString(),
                 QStringLiteral("k2"));
    }

    // 3. Editing keeps the id/port and enforces API-key uniqueness against
    //    both the primary account and the other follower.
    QVERIFY(service.updateFollowAccount(firstId, QStringLiteral("Renamed"),
                                        QStringLiteral("k2b"),
                                        QStringLiteral("s2b")));
    entry = service.followAccounts().at(0).toMap();
    QCOMPARE(entry.value(QStringLiteral("name")).toString(),
             QStringLiteral("Renamed"));
    QCOMPARE(entry.value(QStringLiteral("apiKey")).toString(),
             QStringLiteral("k2b"));
    QCOMPARE(entry.value(QStringLiteral("port")).toInt(), 8083);
    QVERIFY(!service.updateFollowAccount(firstId, QStringLiteral("Renamed"),
                                         QStringLiteral("k3"),
                                         QStringLiteral("s2b")));
    QVERIFY(service.lastError().contains(QStringLiteral("already bound")));

    // 4. The primary account can be renamed/re-keyed without touching the
    //    network/market/watchlist settings; duplicate keys are rejected.
    QVERIFY2(service.savePrimaryAccount(QStringLiteral("Main"),
                                        QStringLiteral("primary-key-2"),
                                        QStringLiteral("primary-secret-2")),
             qPrintable(service.lastError()));
    QCOMPARE(service.profileName(), QStringLiteral("Main"));
    QCOMPARE(service.profileApiKey(), QStringLiteral("primary-key-2"));
    QCOMPARE(service.profileMarket(), QStringLiteral("cfd"));
    QVERIFY(!service.savePrimaryAccount(QStringLiteral("Main"),
                                        QStringLiteral("k2b"),
                                        QStringLiteral("x")));

    // 5. Removal drops only the selected account.
    QVERIFY(service.removeFollowAccount(firstId));
    QCOMPARE(service.followAccounts().size(), 1);
    QCOMPARE(service.followAccounts().at(0).toMap()
                 .value(QStringLiteral("id")).toString(),
             secondId);
    QVERIFY(!service.removeFollowAccount(firstId));
    QVERIFY(!service.removeFollowAccount(QStringLiteral("unknown")));
}

void TestAccountService::changePasswordReencryptsVault()
{
    AccountService service;
    service.unlock(QStringLiteral("tester"), QStringLiteral("password123"));
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));

    const QString apiKey = service.profileApiKey();
    const QString apiSecret = service.profileApiSecret();

    // A wrong current password and a too-short new one are refused without
    // touching the vault or locking the session.
    QVERIFY(!service.changePassword(QStringLiteral("wrong"),
                                    QStringLiteral("12"),
                                    QStringLiteral("12")));
    QVERIFY(!service.lastError().isEmpty());
    // One character is below the two-character floor.
    QVERIFY(!service.changePassword(QStringLiteral("password123"),
                                    QStringLiteral("x"),
                                    QStringLiteral("x")));
    QVERIFY(service.unlocked());

    // Re-encrypt under a two-character password; the profile survives.
    QVERIFY2(service.changePassword(QStringLiteral("password123"),
                                    QStringLiteral("12"),
                                    QStringLiteral("12")),
             qPrintable(service.lastError()));
    QVERIFY(service.unlocked());
    QCOMPARE(service.profileApiKey(), apiKey);
    QCOMPARE(service.profileApiSecret(), apiSecret);

    // The old password no longer opens the vault; the new one does.
    {
        AccountService oldReader;
        oldReader.unlock(QStringLiteral("tester"),
                         QStringLiteral("password123"));
        QVERIFY(!oldReader.unlocked());
    }
    {
        AccountService newReader;
        newReader.unlock(QStringLiteral("tester"),
                         QStringLiteral("12"));
        QVERIFY2(newReader.unlocked(), qPrintable(newReader.lastError()));
        QCOMPARE(newReader.profileApiKey(), apiKey);
        QCOMPARE(newReader.profileApiSecret(), apiSecret);
    }
}

void TestAccountService::autoUnlocksFromOwnerOnlyPasswordFile()
{
    resetVaultDirectory(m_vaultDirectory);

    const QString password = QStringLiteral("dummy-auto-unlock");
    {
        AccountService creator;
        QVERIFY(!creator.hasAccount());
        creator.createAccount(QStringLiteral("tester"), password, password);
        QVERIFY2(creator.unlocked(), qPrintable(creator.lastError()));
        QVERIFY2(creator.saveProfile(QStringLiteral("mainnet"),
                                     QStringLiteral("cfd"),
                                     QStringLiteral("key"),
                                     QStringLiteral("secret"), QString(),
                                     QStringLiteral("XAUUSD")),
                 qPrintable(creator.lastError()));
    }

    // The dummy password file is owner-only and CRLF-terminated.
    QVERIFY(writePasswordFile(passwordFilePathIn(m_vaultDirectory),
                              password.toUtf8() + "\r\n"));

    AccountService service;
    QVERIFY(service.hasAccount());
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    QCOMPARE(service.username(), QStringLiteral("tester"));
    QCOMPARE(service.profileMarket(), QStringLiteral("cfd"));
    QCOMPARE(service.profileSymbols(), QStringLiteral("XAUUSD"));

    // signOut wipes the session and must not re-run the constructor-only
    // auto-unlock even though the password file is still on disk.
    service.signOut();
    QVERIFY(!service.unlocked());
    QVERIFY(service.username().isEmpty());
    QCoreApplication::processEvents();
    QVERIFY(!service.unlocked());
}

void TestAccountService::autoUnlockRejectsUnsafeFile()
{
    resetVaultDirectory(m_vaultDirectory);

    const QString password = QStringLiteral("dummy-reject");
    {
        AccountService creator;
        creator.createAccount(QStringLiteral("tester"), password, password);
        QVERIFY2(creator.unlocked(), qPrintable(creator.lastError()));
    }

    const QString defaultPath = passwordFilePathIn(m_vaultDirectory);

    // 1. Wrong password in a safe file: stays locked, no misleading error.
    QVERIFY(writePasswordFile(defaultPath,
                              QByteArrayLiteral("wrong-dummy-password\n")));
    {
        AccountService service;
        QVERIFY(service.hasAccount());
        QVERIFY(!service.unlocked());
        QVERIFY(service.lastError().isEmpty());
    }

    // 2. Group/other-readable file: refused even with the correct password.
    QVERIFY(writePasswordFile(
        defaultPath, password.toUtf8() + "\n",
        ownerReadWrite() | QFileDevice::ReadGroup | QFileDevice::ReadOther));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 3. Symlink to a 0600 file holding the correct password: refused.
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QString target = tempDir.filePath(QStringLiteral("real.pass"));
    QVERIFY(writePasswordFile(target, password.toUtf8() + "\n"));
    QVERIFY(QFile::remove(defaultPath));
    QVERIFY(QFile::link(target, defaultPath));
    QVERIFY(QFileInfo(defaultPath).isSymLink());
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 4. Empty file: stays locked.
    QVERIFY(QFile::remove(defaultPath));
    QVERIFY(writePasswordFile(defaultPath, QByteArray()));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 5. Missing password file: stays locked, and manual login still works.
    QVERIFY(QFile::remove(defaultPath));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
        service.unlock(QStringLiteral("tester"), password);
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    }
}

void TestAccountService::autoUnlockRespectsEnvOverride()
{
    resetVaultDirectory(m_vaultDirectory);

    // Spaces are part of the password: only the line terminator is stripped.
    const QString password = QStringLiteral("  dummy-env-pass  ");
    {
        AccountService creator;
        creator.createAccount(QStringLiteral("envtester"), password, password);
        QVERIFY2(creator.unlocked(), qPrintable(creator.lastError()));
    }

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QString overridePath =
        tempDir.filePath(QStringLiteral("override.pass"));
    QVERIFY(writePasswordFile(overridePath, password.toUtf8()));

    // A decoy default file with a wrong password proves the override wins.
    QVERIFY(writePasswordFile(passwordFilePathIn(m_vaultDirectory),
                              QByteArrayLiteral("wrong-dummy-password")));

    QVERIFY(qputenv("PULSE_VAULT_PASSWORD_FILE", overridePath.toLocal8Bit()));

    AccountService service;
    QVERIFY(service.hasAccount());
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    QCOMPARE(service.username(), QStringLiteral("envtester"));

    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
}

void TestAccountService::changePasswordUpdatesPasswordFile()
{
    resetVaultDirectory(m_vaultDirectory);

    const QString oldPassword = QStringLiteral("dummy-old-pass");
    const QString rotatedPassword = QStringLiteral("dummy-new-pass");
    const QString nextPassword = QStringLiteral("dummy-next-pass");
    const QString finalPassword = QStringLiteral("dummy-final-pass");
    const QString overridePassword = QStringLiteral("dummy-override-pass");

    {
        AccountService creator;
        creator.createAccount(QStringLiteral("tester"), oldPassword,
                              oldPassword);
        QVERIFY2(creator.unlocked(), qPrintable(creator.lastError()));
        QVERIFY2(creator.saveProfile(QStringLiteral("mainnet"),
                                     QStringLiteral("cfd"),
                                     QStringLiteral("key"),
                                     QStringLiteral("secret"), QString(),
                                     QStringLiteral("XAUUSD")),
                 qPrintable(creator.lastError()));
    }

    const QString defaultPath = passwordFilePathIn(m_vaultDirectory);

    // 1. An existing owner-only password file is atomically replaced with
    //    the new password and stays owner-only (0600).
    QVERIFY(writePasswordFile(defaultPath, oldPassword.toUtf8() + '\n'));
    {
        AccountService service;
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QVERIFY2(service.changePassword(oldPassword, rotatedPassword,
                                        rotatedPassword),
                 qPrintable(service.lastError()));
        QVERIFY(service.unlocked());
    }
    QVERIFY(!QFileInfo(defaultPath).isSymLink());
    QVERIFY2(isOwnerReadWriteOnly(QFileInfo(defaultPath)),
             "password file must stay owner-only 0600 after rotation");
    {
        QFile rewritten(defaultPath);
        QVERIFY(rewritten.open(QIODevice::ReadOnly));
        QCOMPARE(rewritten.readAll(),
                 QByteArray(rotatedPassword.toUtf8() + '\n'));
    }

    // A fresh service auto-unlocks with the rotated password: stale file
    // content would fail the GCM tag check and leave it locked.
    {
        AccountService service;
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QCOMPARE(service.profileMarket(), QStringLiteral("cfd"));
    }

    // 2. A missing password file is not created by a rotation; deleting it
    //    disables auto-unlock and leaves manual login in charge.
    QVERIFY(QFile::remove(defaultPath));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
        service.unlock(QStringLiteral("tester"), rotatedPassword);
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QVERIFY2(service.changePassword(rotatedPassword, nextPassword,
                                        nextPassword),
                 qPrintable(service.lastError()));
    }
    QVERIFY(!QFileInfo::exists(defaultPath));

    // 3. A file that fails the owner-only guards is left untouched while the
    //    vault rotation itself still succeeds.
    const QByteArray unsafeContent =
        QByteArrayLiteral("dummy-unsafe-old-password\n");
    const QFileDevice::Permissions unsafePermissions =
        ownerReadWrite() | QFileDevice::ReadGroup;
    QVERIFY(writePasswordFile(defaultPath, unsafeContent, unsafePermissions));
    const QFileDevice::Permissions unsafePermissionsBefore =
        QFileInfo(defaultPath).permissions();
    QVERIFY(unsafePermissionsBefore.testFlag(QFileDevice::ReadGroup));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
        service.unlock(QStringLiteral("tester"), nextPassword);
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QVERIFY2(service.changePassword(nextPassword, finalPassword,
                                        finalPassword),
                 qPrintable(service.lastError()));
    }
    {
        QFile stillUnsafe(defaultPath);
        QVERIFY(stillUnsafe.open(QIODevice::ReadOnly));
        QCOMPARE(stillUnsafe.readAll(), unsafeContent);
        QFileInfo info(defaultPath);
        info.refresh();
        QCOMPARE(info.permissions(), unsafePermissionsBefore);
    }

    // 4. PULSE_VAULT_PASSWORD_FILE overrides the default path, so only the
    //    configured file is kept in sync.
    QVERIFY(QFile::remove(defaultPath));
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QString overridePath =
        tempDir.filePath(QStringLiteral("override.pass"));
    QVERIFY(writePasswordFile(overridePath, finalPassword.toUtf8() + '\n'));
    QVERIFY(qputenv("PULSE_VAULT_PASSWORD_FILE", overridePath.toLocal8Bit()));
    {
        AccountService service;
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QVERIFY2(service.changePassword(finalPassword, overridePassword,
                                        overridePassword),
                 qPrintable(service.lastError()));
    }
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");

    {
        QFile overrideFile(overridePath);
        QVERIFY(overrideFile.open(QIODevice::ReadOnly));
        QCOMPARE(overrideFile.readAll(),
                 QByteArray(overridePassword.toUtf8() + '\n'));
    }
    QVERIFY2(isOwnerReadWriteOnly(QFileInfo(overridePath)),
             "overridden password file must be owner-only 0600 after rotation");
    QVERIFY(!QFileInfo::exists(defaultPath));

    QVERIFY(qputenv("PULSE_VAULT_PASSWORD_FILE", overridePath.toLocal8Bit()));
    {
        AccountService service;
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    }
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
}

QTEST_GUILESS_MAIN(TestAccountService)
#include "tst_accountservice.moc"
