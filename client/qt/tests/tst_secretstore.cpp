#include <QtTest>
#include <QVariantList>
#include <QVariantMap>

#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>

#include "engine/EngineLauncher.hpp"
#include "security/SecretStore.hpp"

using namespace pulse::client;

/// Tests the vault cryptography and the engine config generator. No network,
/// no engine process, no Qt GUI: the vault is exercised on a temporary file.
class TestSecretStore : public QObject
{
    Q_OBJECT

private slots:
    void roundTrip();
    void wrongPasswordFails();
    void saveWithCachedKey();
    void corruptVaultFails();
    void fileIsOwnerOnly();
    void configMainnet();
    void configEmitsFollowAccounts();
    void configTestnetForcesFutures();
    void configEscapesSecret();
    void configEmbedsGtRuntime();
    void paperConfigIsCredentialFree();
    void paperConfigEthFuturesProfile();
    void monitorConfigTradesEthPack();

private:
    static QJsonObject samplePayload();
};

QJsonObject TestSecretStore::samplePayload()
{
    QJsonObject profile;
    profile[QStringLiteral("network")] = QStringLiteral("mainnet");
    profile[QStringLiteral("market")] = QStringLiteral("spot");
    profile[QStringLiteral("apiKey")] = QStringLiteral("key-123");
    profile[QStringLiteral("apiSecret")] = QStringLiteral("secret-456");
    profile[QStringLiteral("proxy")] = QString();

    QJsonObject payload;
    payload[QStringLiteral("username")] = QStringLiteral("james");
    payload[QStringLiteral("profile")] = profile;
    return payload;
}

void TestSecretStore::roundTrip()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("vault.bin"));

    QByteArray key;
    QString error;
    QVERIFY2(SecretStore::create(path, samplePayload(), QStringLiteral("correct horse"),
                                 key, &error), qPrintable(error));
    QVERIFY(SecretStore::exists(path));

    QByteArray unlockedKey;
    const auto payload = SecretStore::unlock(path, QStringLiteral("correct horse"),
                                             unlockedKey, &error);
    QVERIFY2(payload.has_value(), qPrintable(error));
    QCOMPARE(payload->value(QStringLiteral("username")).toString(),
             QStringLiteral("james"));
    QCOMPARE(payload->value(QStringLiteral("profile")).toObject()
                 .value(QStringLiteral("apiKey")).toString(),
             QStringLiteral("key-123"));

    // The key handed back must be the same material used to encrypt.
    QCOMPARE(unlockedKey.size(), SecretStore::kKeyBytes);
    QCOMPARE(unlockedKey, key);
}

void TestSecretStore::wrongPasswordFails()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("vault.bin"));

    QByteArray key;
    QString error;
    QVERIFY(SecretStore::create(path, samplePayload(), QStringLiteral("correct horse"),
                                key, &error));

    QByteArray wrongKey;
    const auto payload = SecretStore::unlock(path, QStringLiteral("wrong password"),
                                             wrongKey, &error);
    QVERIFY(!payload.has_value());
    QVERIFY(error.contains(QStringLiteral("wrong password")));
}

void TestSecretStore::saveWithCachedKey()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("vault.bin"));

    QByteArray key;
    QString error;
    QVERIFY(SecretStore::create(path, samplePayload(), QStringLiteral("correct horse"),
                                key, &error));

    // Change the profile and re-encrypt without the password (the account
    // service keeps the derived key while unlocked).
    QJsonObject updated = samplePayload();
    QJsonObject profile = updated.value(QStringLiteral("profile")).toObject();
    profile[QStringLiteral("apiKey")] = QStringLiteral("rotated-key");
    updated[QStringLiteral("profile")] = profile;

    QVERIFY2(SecretStore::save(path, updated, key, &error), qPrintable(error));

    QByteArray reopenedKey;
    const auto payload = SecretStore::unlock(path, QStringLiteral("correct horse"),
                                             reopenedKey, &error);
    QVERIFY2(payload.has_value(), qPrintable(error));
    QCOMPARE(payload->value(QStringLiteral("profile")).toObject()
                 .value(QStringLiteral("apiKey")).toString(),
             QStringLiteral("rotated-key"));
}

void TestSecretStore::corruptVaultFails()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("vault.bin"));

    QByteArray key;
    QString error;
    QVERIFY(SecretStore::create(path, samplePayload(), QStringLiteral("correct horse"),
                                key, &error));

    // Flip one byte inside the ciphertext: the GCM tag must reject it.
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite));
    QByteArray blob = file.readAll();
    QVERIFY(blob.size() > 60);
    blob[blob.size() - 1] = static_cast<char>(blob.at(blob.size() - 1) ^ 0x01);
    file.seek(0);
    QVERIFY(file.write(blob) == blob.size());
    file.close();

    QByteArray reopenedKey;
    const auto payload = SecretStore::unlock(path, QStringLiteral("correct horse"),
                                             reopenedKey, &error);
    QVERIFY(!payload.has_value());
}

void TestSecretStore::fileIsOwnerOnly()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("vault.bin"));

    QByteArray key;
    QString error;
    QVERIFY(SecretStore::create(path, samplePayload(), QStringLiteral("correct horse"),
                                key, &error));

    const QFile::Permissions permissions = QFile::permissions(path);
    QVERIFY(permissions.testFlag(QFile::ReadOwner));
    QVERIFY(permissions.testFlag(QFile::WriteOwner));
    QVERIFY(!permissions.testFlag(QFile::ReadGroup));
    QVERIFY(!permissions.testFlag(QFile::ReadOther));
}

void TestSecretStore::configMainnet()
{
    const QString dir = QStringLiteral("/run/user/1000/pulseTrader");
    const QString config = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("spot"),
        QStringLiteral("http://127.0.0.1:7897"),
        QStringLiteral("btc_usdt, ETH_USDT, XAUT_USDT, XAUT_USDT"), 8081, dir);

    QVERIFY(config.contains(QStringLiteral("testnet = false")));
    QVERIFY(config.contains(QStringLiteral("active_market = \"spot\"")));
    QVERIFY(config.contains(QStringLiteral("signal_only = true")));
    // The LIVE stack carries no strategy instance; [execution] keeps the
    // profile market wired for manual orders and external runtimes.
    QVERIFY(!config.contains(QStringLiteral("[[strategy.instances]]")));
    QVERIFY(config.contains(QStringLiteral("[execution]")));
    QVERIFY(config.contains(QStringLiteral("markets = [\"spot\"]")));
    // The watchlist is uppercased, deduplicated and kept separate from the
    // fallback `symbols` array.
    QVERIFY(config.contains(
        QStringLiteral("watch_symbols = [\"BTC_USDT\", \"ETH_USDT\", \"XAUT_USDT\"]")));
    QVERIFY(config.contains(QStringLiteral("proxyUrl = \"http://127.0.0.1:7897\"")));
    QVERIFY(config.contains(QStringLiteral("port = 8081")));
    QVERIFY(config.contains(dir + QStringLiteral("/trades.db")));

    // With a repository root the live journal is the persistent
    // data/trades.db (continuing the external engine's history), not the
    // tmpfs runtime directory.
    const QString rooted = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"),
        QStringLiteral("/repo"));
    QVERIFY(rooted.contains(
        QStringLiteral("dbPath = \"/repo/data/trades.db\"")));
    QVERIFY(rooted.contains(QStringLiteral("markets = [\"cfd\"]")));
    // The live aggregate stop-risk gate must match the deliberate 12% setting
    // (2026-12-17: Main follower equity ~47.8 USD; 10% cap rejected a 4.97
    // USD-stop mirror open).
    QVERIFY(rooted.contains(
        QStringLiteral("maxAggregateStopRiskFraction = 0.12")));

    // P0 risk/cost alignment (2026-12-23): the generated [sim_account] must
    // carry the XAU CFD spread slippage and the 40% cross-margin stop-out.
    QVERIFY(rooted.contains(QStringLiteral("slippage_bps = 0.12")));
    QVERIFY(rooted.contains(QStringLiteral("cfd_stop_out_level = 0.4")));
    QVERIFY(rooted.contains(QStringLiteral("stop_out_enabled = true")));
}

void TestSecretStore::configEmitsFollowAccounts()
{
    QVariantMap good;
    good[QStringLiteral("id")] = QStringLiteral("acct-abc12345");
    good[QStringLiteral("name")] = QStringLiteral("Gold Two");
    good[QStringLiteral("apiKey")] = QStringLiteral("k2");
    good[QStringLiteral("apiSecret")] = QStringLiteral("s\"2");
    good[QStringLiteral("port")] = 8083;

    // Unsafe ids and colliding ports are skipped defensively.
    QVariantMap traversal;
    traversal[QStringLiteral("id")] = QStringLiteral("../evil");
    traversal[QStringLiteral("apiKey")] = QStringLiteral("k3");
    traversal[QStringLiteral("apiSecret")] = QStringLiteral("s3");
    traversal[QStringLiteral("port")] = 8084;

    QVariantMap duplicatePort;
    duplicatePort[QStringLiteral("id")] = QStringLiteral("acct-dup00000");
    duplicatePort[QStringLiteral("apiKey")] = QStringLiteral("k4");
    duplicatePort[QStringLiteral("apiSecret")] = QStringLiteral("s4");
    duplicatePort[QStringLiteral("port")] = 8083;

    const QVariantList followers{ good, traversal, duplicatePort };
    const QString config = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"),
        QStringLiteral("/repo"), followers);

    QVERIFY(config.contains(QStringLiteral("trade_db_by_account = true")));
    QVERIFY(config.contains(QStringLiteral("[[real_accounts]]")));
    QCOMPARE(config.count(QStringLiteral("[[real_accounts]]")), 1);
    QVERIFY(config.contains(QStringLiteral("id = \"acct-abc12345\"")));
    QVERIFY(config.contains(QStringLiteral("name = \"Gold Two\"")));
    QVERIFY(config.contains(QStringLiteral("api_key = \"k2\"")));
    QVERIFY(config.contains(QStringLiteral("api_secret = \"s\\\"2\"")));
    QVERIFY(config.contains(QStringLiteral("control_port = 8083")));
    QVERIFY(config.contains(QStringLiteral(
        "db_path = \"/repo/data/accounts/acct-abc12345/trades.db\"")));
    QVERIFY(!config.contains(QStringLiteral("../evil")));
    QVERIFY(!config.contains(QStringLiteral("acct-dup00000")));

    // A profile without followers emits no array-of-tables block.
    const QString plain = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"),
        QStringLiteral("/repo"));
    QVERIFY(!plain.contains(QStringLiteral("[[real_accounts]]")));
}

void TestSecretStore::configTestnetForcesFutures()
{
    // Gate.io testnet is futures-only; a testnet profile that selected spot
    // must still produce a config the validator accepts.
    const QString config = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("testnet"), QStringLiteral("spot"),
        QString(), QString(), 8081, QStringLiteral("/tmp/rt"));

    QVERIFY(config.contains(QStringLiteral("testnet = true")));
    QVERIFY(config.contains(QStringLiteral("active_market = \"futures\"")));
    QVERIFY(!config.contains(QStringLiteral("[[strategy.instances]]")));
    QVERIFY(config.contains(QStringLiteral("markets = [\"futures\"]")));
    QVERIFY(!config.contains(QStringLiteral("proxyUrl")));
}

void TestSecretStore::configEscapesSecret()
{
    const QString config = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("sec\"ret\\x"),
        QStringLiteral("mainnet"), QStringLiteral("futures"),
        QString(), QString(), 8081, QStringLiteral("/tmp/rt"));

    QVERIFY(config.contains(QStringLiteral("apiSecret = \"sec\\\"ret\\\\x\"")));
}

void TestSecretStore::configEmbedsGtRuntime()
{
#ifdef PULSE_EMBEDDED_GT
    // A profile with a repository root carries the embedded GT runtime. It is
    // emitted next to [sim_account] and pinned to the SIM stack.
    const QString config = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"),
        QStringLiteral("/repo"));

    QVERIFY(config.contains(QStringLiteral("[gt]")));
    QVERIFY(config.contains(QStringLiteral("enabled = true")));
    QVERIFY(config.contains(QStringLiteral("stack = \"sim\"")));
    QVERIFY(config.contains(QStringLiteral("root = \"/repo/gt\"")));
    QVERIFY(config.contains(QStringLiteral("team_config = ")));
    QVERIFY(config.contains(QStringLiteral("xau_pack_config = ")));
    QVERIFY(config.contains(QStringLiteral("control_file = ")));

    // Without a repository root there is no [sim_account] block, so GT must
    // not be emitted either (the validator requires the sim stack).
    const QString noRoot = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"));

    QVERIFY(!noRoot.contains(QStringLiteral("[gt]")));

    // The migration kill-switch keeps the section but disables the runtime.
    qputenv("PULSE_GT_DISABLE", "1");
    const QString disabled = EngineLauncher::buildConfig(
        QStringLiteral("KEY"), QStringLiteral("SECRET"),
        QStringLiteral("mainnet"), QStringLiteral("cfd"), QString(),
        QStringLiteral("XAUUSD"), 8081, QStringLiteral("/tmp/rt"),
        QStringLiteral("/repo"));
    qunsetenv("PULSE_GT_DISABLE");

    QVERIFY(disabled.contains(QStringLiteral("[gt]")));
    QVERIFY(disabled.contains(QStringLiteral("enabled = false")));
#else
    QSKIP("This build does not link the embedded GT runtime");
#endif
}

void TestSecretStore::paperConfigIsCredentialFree()
{
    // The embedded paper engine gets a generated profile: no credentials, its
    // own [paper] identity on 8082, and no [gt]/[sim_account] sections (GT is
    // hosted by the live profile's co-hosted sim stack).
    const QString config = EngineLauncher::buildPaperConfig(
        QStringLiteral("http://127.0.0.1:7897"), QStringLiteral("/repo"));

    QVERIFY(config.contains(QStringLiteral("[paper]\nenabled = true")));
    QVERIFY(config.contains(QStringLiteral("apiKey = \"\"")));
    QVERIFY(config.contains(QStringLiteral("apiSecret = \"\"")));
    QVERIFY(config.contains(
        QStringLiteral("proxyUrl = \"http://127.0.0.1:7897\"")));
    QVERIFY(config.contains(QStringLiteral("port = 8082")));
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/paper-state.json")));
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/engine.paper.lock")));
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/trades-paper.db")));
    QVERIFY(config.contains(QStringLiteral("symbols = [\"XAUUSD\"]")));
    QVERIFY(config.contains(QStringLiteral("active_market = \"cfd\"")));
    QVERIFY(config.contains(QStringLiteral("cfd_stop_out_level = 0.4")));
    QVERIFY(!config.contains(QStringLiteral("[gt]")));
    QVERIFY(!config.contains(QStringLiteral("[sim_account]")));
}

void TestSecretStore::paperConfigEthFuturesProfile()
{
    // The weekend ETH simulation is the same paper engine with a futures
    // profile: ETH_USDT, the five built-in ETH strategies auto-trading, a
    // 100 USDT ledger and its own state/db/lock so it never mixes with the
    // gold paper ledger.
    const QString config = EngineLauncher::buildPaperConfig(
        QString(), QStringLiteral("/repo"), QStringLiteral("futures"),
        QStringLiteral("ETH_USDT"));

    QVERIFY(config.contains(QStringLiteral("symbols = [\"ETH_USDT\"]")));
    QVERIFY(config.contains(QStringLiteral("active_market = \"futures\"")));
    QVERIFY(config.contains(QStringLiteral("signal_only = false")));

    // All five strategies, each on the futures market.
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("[[strategy.instances]]"))),
             5);
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("market_type = \"futures\""))),
             5);
    // Phase 0 identity split: every ETH instance uses its eth_* name.
    QVERIFY(config.contains(QStringLiteral("name = \"eth_scalper\"")));
    QVERIFY(config.contains(
        QStringLiteral("name = \"eth_ema_resonance_scalper\"")));
    QVERIFY(config.contains(
        QStringLiteral("name = \"eth_momentum_scalper\"")));
    QVERIFY(config.contains(
        QStringLiteral("name = \"eth_mean_reversion_scalper\"")));
    QVERIFY(config.contains(
        QStringLiteral("name = \"eth_supertrend_scalper\"")));
    QVERIFY(config.contains(
        QStringLiteral("eth_min_confidence_scale = 20.0")));

    // Operator decisions 2026-12-12: 200x cross leverage and mandatory
    // post-only maker execution on every ETH instance (no taker fallback).
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("\nleverage = 200"))),
             5);
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("order_type = \"post_only\""))),
             5);
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("family = \"eth\""))),
             5);
    QVERIFY(config.contains(QStringLiteral("max_leverage = 200")));
    QVERIFY(config.contains(QStringLiteral("margin_mode = \"cross\"")));

    // Conservative risk envelope and venue economics.
    QVERIFY(config.contains(
        QStringLiteral("maxPositionNotionalFutures = 600")));
    QVERIFY(config.contains(QStringLiteral("maxSymbolNotional = 600")));
    // 10 contracts (= 0.1 ETH) is the ETH pack's basic order unit.
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("order_quantity = 10"))),
             5);
    QVERIFY(config.contains(QStringLiteral("maxOpenPositions = 2")));
    QVERIFY(config.contains(
        QStringLiteral("futures_catastrophe_stop_pct = 0.05")));
    QVERIFY(config.contains(QStringLiteral("ETH_USDT = 0.01")));
    QVERIFY(config.contains(QStringLiteral("initial_balance_usdt = 100.0")));

    // Isolated ledger files: a weekend ETH run must not overwrite the gold
    // paper state or database.
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/eth-paper-state.json")));
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/engine.eth-paper.lock")));
    QVERIFY(config.contains(
        QStringLiteral("/repo/data/eth-trades-paper.db")));
    QVERIFY(!config.contains(QStringLiteral("[gt]")));
    QVERIFY(!config.contains(QStringLiteral("[sim_account]")));
}

void TestSecretStore::monitorConfigTradesEthPack()
{
    // The ETH LIVE engine trades the five-strategy pack against the real
    // account (operator decision 2026-12-12): 200x cross, post-only, 10
    // contracts. It must never carry the gold GT/sim stack, and its risk
    // envelope must admit 200x.
    const QString config = EngineLauncher::buildMonitorConfig(
        QStringLiteral("key-123"), QStringLiteral("secret-456"),
        QStringLiteral("mainnet"), QStringLiteral("http://127.0.0.1:7897"),
        8081, QStringLiteral("/run/user/1000/pulseTrader"));

    QVERIFY(config.contains(QStringLiteral("symbols = [\"ETH_USDT\"]")));
    QVERIFY(config.contains(QStringLiteral("active_market = \"futures\"")));
    QVERIFY(config.contains(QStringLiteral("testnet = false")));
    QVERIFY(config.contains(QStringLiteral("apiKey = \"key-123\"")));
    QVERIFY(config.contains(QStringLiteral("apiSecret = \"secret-456\"")));
    QVERIFY(config.contains(QStringLiteral("signal_only = false")));
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("[[strategy.instances]]"))),
             5);
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("\nleverage = 200"))),
             5);
    QCOMPARE(static_cast<int>(
                 config.count(QStringLiteral("order_type = \"post_only\""))),
             5);
    QVERIFY(config.contains(QStringLiteral("max_leverage = 200")));
    QVERIFY(config.contains(QStringLiteral("maxOpenPositions = 2")));
    QVERIFY(config.contains(QStringLiteral("markets = [\"futures\"]")));
    QVERIFY(config.contains(QStringLiteral("port = 8081")));
    QVERIFY(config.contains(
        QStringLiteral("proxyUrl = \"http://127.0.0.1:7897\"")));

    // The gold stack stays stopped in ETH mode.
    QVERIFY(!config.contains(QStringLiteral("[gt]")));
    QVERIFY(!config.contains(QStringLiteral("[sim_account]")));
    QVERIFY(!config.contains(QStringLiteral("[paper]")));
}

QTEST_MAIN(TestSecretStore)

#include "tst_secretstore.moc"
