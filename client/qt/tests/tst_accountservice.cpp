#include <QtTest>
#include <QVariantList>
#include <QVariantMap>

#include <QCoreApplication>
#include <QDir>
#include <QStandardPaths>

#include "account/AccountService.hpp"

using pulse::client::AccountService;

/// AccountService profile validation, specifically the market-aware watch
/// symbol rule.
///
/// The one-click gold preset writes "XAUUSD", a Gate TradFi CFD name with no
/// underscore. The old normaliser dropped every token without '_', so the
/// preset silently produced an empty watchlist and the save was rejected.
/// These tests pin both sides of the rule: CFD accepts exchange-native names,
/// spot/futures still require BASE_QUOTE.
class TestAccountService : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void symbolNormalisationIsMarketAware();
    void cfdRejectsGarbageAndEmpty();
    void followAccountsCrud();
    void changePasswordReencryptsVault();

private:
    QString m_vaultDirectory;
};

void TestAccountService::initTestCase()
{
    // Keep the test vault away from the operator's real ~/.config/pulseTrader.
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setOrganizationName(QStringLiteral("pulseTrader-tests"));
    QCoreApplication::setApplicationName(QStringLiteral("accountservice"));

    m_vaultDirectory =
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QVERIFY2(!m_vaultDirectory.isEmpty(), "no writable test config directory");
    QDir(m_vaultDirectory).removeRecursively();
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

QTEST_GUILESS_MAIN(TestAccountService)
#include "tst_accountservice.moc"
