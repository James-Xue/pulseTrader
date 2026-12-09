#include <QtTest>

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
                                    QStringLiteral("123456"),
                                    QStringLiteral("123456")));
    QVERIFY(!service.lastError().isEmpty());
    // Five characters is below the six-character floor.
    QVERIFY(!service.changePassword(QStringLiteral("password123"),
                                    QStringLiteral("short"),
                                    QStringLiteral("short")));
    QVERIFY(service.unlocked());

    // Re-encrypt under a six-character password; the profile survives.
    QVERIFY2(service.changePassword(QStringLiteral("password123"),
                                    QStringLiteral("123456"),
                                    QStringLiteral("123456")),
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
                         QStringLiteral("123456"));
        QVERIFY2(newReader.unlocked(), qPrintable(newReader.lastError()));
        QCOMPARE(newReader.profileApiKey(), apiKey);
        QCOMPARE(newReader.profileApiSecret(), apiSecret);
    }
}

QTEST_GUILESS_MAIN(TestAccountService)
#include "tst_accountservice.moc"
