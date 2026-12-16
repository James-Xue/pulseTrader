// test_real_accounts.cpp — [[real_accounts]] config + per-API-key trade scoping.
//
// Covers two tightly coupled pieces of the multi-account mirror:
//   1. core/AccountScope.hpp — each distinct API key gets its own trade DB
//      and drawdown/manual-hedge state directory, with a durable legacy
//      owner marker for the pre-existing [sqlite].dbPath history;
//   2. [[real_accounts]] parsing and isolation validation (unique ids/ports,
//      private data directories, loopback control sockets, CFD wiring).

#include "core/AccountScope.hpp"
#include "core/config.hpp"
#include "core/config_loader.hpp"
#include "core/config_validator.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace pulse;

namespace
{

class TempDir
{
  public:
    TempDir()
    {
        m_path = std::filesystem::temp_directory_path()
            / ("pulse_real_accounts_test_" + std::to_string(::getpid()) + "_"
               + std::to_string(m_counter++));
        std::filesystem::remove_all(m_path);
        std::filesystem::create_directories(m_path);
    }

    ~TempDir() { std::filesystem::remove_all(m_path); }

    [[nodiscard]] const std::filesystem::path &path() const { return m_path; }

  private:
    std::filesystem::path m_path;
    static inline int m_counter = 0;
};

PulseConfig makeLiveCfdConfig()
{
    PulseConfig cfg;
    cfg.symbols = { "XAUUSD" };
    cfg.exchange.apiKey = "primary-key";
    cfg.exchange.apiSecret = "primary-secret";
    cfg.exchange.testnet = false;
    cfg.control.port = 8081;
    cfg.sqlite.dbPath = "data/trades.db";
    cfg.sqlite.enabled = true;

    StrategyInstanceConfig inst;
    inst.name = "gold_cfd";
    inst.symbol = "XAUUSD";
    inst.market_type = MarketType::Cfd;
    inst.leverage = 10.0;
    inst.enabled = true;
    cfg.strategy.strategies.push_back(inst);

    cfg.sim_account.enabled = false;
    return cfg;
}

RealAccountConfig makeRealAccount(const std::string &id,
                                  const std::string &port_suffix = "")
{
    RealAccountConfig account;
    account.id = id;
    account.name = "Account " + id;
    account.enabled = true;
    account.apiKey = "key-" + id;
    account.apiSecret = "secret-" + id;
    account.bind_address = "127.0.0.1";
    account.control_port = 8083;
    account.db_path = "data/accounts/" + id + "/trades.db";
    (void)port_suffix;
    return account;
}

void expectValid(const PulseConfig &cfg)
{
    const PulseError err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

void expectInvalid(const PulseConfig &cfg, const std::string &needle)
{
    const PulseError err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find(needle))
        << "actual message: " << err.message;
}

} // namespace

// ---------------------------------------------------------------------------
// AccountScope
// ---------------------------------------------------------------------------

TEST(AccountScopeTest, ScopeIdIsStableAndKeySpecific)
{
    const std::string a = accountScopeFromApiKey("key-alpha");
    const std::string b = accountScopeFromApiKey("key-beta");

    EXPECT_EQ(20U, a.size());
    EXPECT_EQ(0U, a.rfind("key-", 0));
    EXPECT_EQ(a, accountScopeFromApiKey("key-alpha"));
    EXPECT_NE(a, b);
    EXPECT_TRUE(accountScopeFromApiKey("").empty());
}

TEST(AccountScopeTest, FollowerStorageIsNestedUnderTheKeyScope)
{
    TempDir dir;
    const std::string configured =
        (dir.path() / "data/accounts/acct-1/trades.db").string();
    const AccountTradeDb first =
        resolveFollowerTradeDb(configured, "key-one");

    EXPECT_EQ(dir.path().string() + "/data/accounts/acct-1/"
                  + accountScopeFromApiKey("key-one") + "/trades.db",
              first.dbPath);
    EXPECT_EQ(dir.path().string() + "/data/accounts/acct-1/"
                  + accountScopeFromApiKey("key-one"),
              first.stateDir);
    EXPECT_TRUE(std::filesystem::exists(first.stateDir));

    const AccountTradeDb second =
        resolveFollowerTradeDb(configured, "key-two");
    EXPECT_NE(first.dbPath, second.dbPath);
    EXPECT_NE(first.stateDir, second.stateDir);
}

TEST(AccountScopeTest, PrimaryLegacyDbIsAdoptedByTheFirstKeyOnly)
{
    TempDir dir;
    const std::string legacy =
        (dir.path() / "data/trades.db").string();
    std::filesystem::create_directories(dir.path() / "data");
    {
        std::ofstream legacyFile(legacy);
        legacyFile << "existing history\n";
    }

    // First key adopts the pre-existing DB and records ownership.
    const AccountTradeDb first =
        resolvePrimaryTradeDb(legacy, /*scopeByAccount=*/true, "key-old");
    EXPECT_EQ(legacy, first.dbPath);
    EXPECT_EQ((dir.path() / "data").string(), first.stateDir);

    const std::string owner =
        (dir.path() / "data/trade-db-legacy-owner").string();
    EXPECT_TRUE(std::filesystem::exists(owner));

    // The same key keeps the legacy DB; a new key starts its own scoped DB.
    EXPECT_EQ(legacy,
              resolvePrimaryTradeDb(legacy, true, "key-old").dbPath);
    const AccountTradeDb other =
        resolvePrimaryTradeDb(legacy, true, "key-new");
    EXPECT_EQ(dir.path().string() + "/data/accounts/"
                  + accountScopeFromApiKey("key-new") + "/trades.db",
              other.dbPath);
    EXPECT_NE(legacy, other.dbPath);
    EXPECT_EQ(dir.path().string() + "/data/accounts/"
                  + accountScopeFromApiKey("key-new"),
              other.stateDir);
}

TEST(AccountScopeTest, FreshInstallNeverAdoptsAMarketOnlyDb)
{
    TempDir dir;
    const std::string configured =
        (dir.path() / "data/trades.db").string();

    // No legacy DB exists yet: the first key gets a scoped path and the marker
    // records "none" so a later-created market DB is never mistaken for trades.
    const AccountTradeDb first =
        resolvePrimaryTradeDb(configured, true, "key-one");
    EXPECT_NE(configured, first.dbPath);
    EXPECT_EQ(dir.path().string() + "/data/accounts/"
                  + accountScopeFromApiKey("key-one") + "/trades.db",
              first.dbPath);

    // Simulate the market recorder creating the shared DB afterwards.
    std::filesystem::create_directories(dir.path() / "data");
    std::ofstream(configured) << "kline data\n";
    const AccountTradeDb second =
        resolvePrimaryTradeDb(configured, true, "key-one");
    EXPECT_EQ(first.dbPath, second.dbPath);
}

TEST(AccountScopeTest, DisabledScopingKeepsHistoricalLayout)
{
    TempDir dir;
    const std::string configured =
        (dir.path() / "data/trades.db").string();

    const AccountTradeDb result =
        resolvePrimaryTradeDb(configured, false, "key-any");
    EXPECT_EQ(configured, result.dbPath);
    EXPECT_EQ((dir.path() / "data").string(), result.stateDir);
    EXPECT_FALSE(std::filesystem::exists(
        dir.path() / "data/trade-db-legacy-owner"));

    const AccountTradeDb noKey =
        resolvePrimaryTradeDb(configured, true, "");
    EXPECT_EQ(configured, noKey.dbPath);
}

// ---------------------------------------------------------------------------
// [[real_accounts]] parsing
// ---------------------------------------------------------------------------

TEST(RealAccountsConfigTest, ParsesEntriesAndScopedTradeFlag)
{
    TempDir dir;
    const auto file = dir.path() / "config.toml";
    {
        std::ofstream out(file);
        out << "symbols = [\"XAUUSD\"]\n"
               "[exchange]\n"
               "apiKey = \"pk\"\n"
               "apiSecret = \"ps\"\n"
               "[sqlite]\n"
               "enabled = true\n"
               "dbPath = \"data/trades.db\"\n"
               "trade_db_by_account = true\n"
               "[[real_accounts]]\n"
               "id = \"acct-1a2b\"\n"
               "name = \"Gold Two\"\n"
               "enabled = true\n"
               "api_key = \"k2\"\n"
               "api_secret = \"s2\"\n"
               "bind_address = \"127.0.0.1\"\n"
               "control_port = 8083\n"
               "db_path = \"data/accounts/acct-1a2b/trades.db\"\n"
               "[[real_accounts]]\n"
               "id = \"acct-3c4d\"\n"
               "api_key = \"k3\"\n"
               "api_secret = \"s3\"\n"
               "control_port = 8084\n"
               "db_path = \"data/accounts/acct-3c4d/trades.db\"\n";
    }

    const auto loaded = loadConfigFile(file);
    ASSERT_TRUE(ok(loaded)) << error(loaded).message;
    const PulseConfig &cfg = value(loaded);

    ASSERT_EQ(2U, cfg.real_accounts.size());
    EXPECT_TRUE(cfg.sqlite.tradeDbByAccount);
    EXPECT_EQ("acct-1a2b", cfg.real_accounts[0].id);
    EXPECT_EQ("Gold Two", cfg.real_accounts[0].name);
    EXPECT_EQ("k2", cfg.real_accounts[0].apiKey);
    EXPECT_EQ("127.0.0.1", cfg.real_accounts[0].bind_address);
    EXPECT_EQ(8083, cfg.real_accounts[0].control_port);
    EXPECT_EQ("acct-3c4d", cfg.real_accounts[1].id);
    // Missing name defaults to the id.
    EXPECT_EQ("acct-3c4d", cfg.real_accounts[1].name);
    EXPECT_TRUE(cfg.real_accounts[1].enabled);
}

TEST(RealAccountsConfigTest, UnknownKeyIsAHardError)
{
    TempDir dir;
    const auto file = dir.path() / "config.toml";
    {
        std::ofstream out(file);
        out << "[[real_accounts]]\n"
               "id = \"acct-1\"\n"
               "api_key = \"k\"\n"
               "api_secret = \"s\"\n"
               "control_port = 8083\n"
               "db_path = \"data/accounts/acct-1/trades.db\"\n"
               "api_secrett = \"typo\"\n";
    }

    const auto loaded = loadConfigFile(file);
    ASSERT_FALSE(ok(loaded));
    EXPECT_NE(std::string::npos, error(loaded).message.find("unknown key"));
}

// ---------------------------------------------------------------------------
// Validator
// ---------------------------------------------------------------------------

TEST(RealAccountsValidatorTest, ValidExtraAccountPasses)
{
    PulseConfig cfg = makeLiveCfdConfig();
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));

    expectValid(cfg);
}

TEST(RealAccountsValidatorTest, RejectsDuplicateIdsAndPorts)
{
    PulseConfig cfg = makeLiveCfdConfig();
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    expectInvalid(cfg, "duplicate id");

    cfg = makeLiveCfdConfig();
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    RealAccountConfig second = makeRealAccount("acct-2");
    second.control_port = 8083;
    cfg.real_accounts.push_back(second);
    expectInvalid(cfg, "duplicate control_port");
}

TEST(RealAccountsValidatorTest, RejectsReservedIdAndPrimaryPortCollision)
{
    PulseConfig cfg = makeLiveCfdConfig();
    cfg.real_accounts.push_back(makeRealAccount("live"));
    expectInvalid(cfg, "reserved");

    cfg = makeLiveCfdConfig();
    RealAccountConfig account = makeRealAccount("acct-1");
    account.control_port = 8081;
    cfg.real_accounts.push_back(account);
    expectInvalid(cfg, "primary [control].port");
}

TEST(RealAccountsValidatorTest, RejectsSharedDataDirectory)
{
    PulseConfig cfg = makeLiveCfdConfig();
    RealAccountConfig account = makeRealAccount("acct-1");
    account.db_path = "data/trades-acct1.db"; // same directory as data/trades.db
    cfg.real_accounts.push_back(account);
    expectInvalid(cfg, "parent directory");

    cfg = makeLiveCfdConfig();
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    RealAccountConfig duplicateDb = makeRealAccount("acct-2");
    duplicateDb.control_port = 8084;
    duplicateDb.db_path = "data/accounts/acct-1/trades.db";
    cfg.real_accounts.push_back(duplicateDb);
    expectInvalid(cfg, "db_path is shared");
}

TEST(RealAccountsValidatorTest, RejectsNonLoopbackAndMissingCredentials)
{
    PulseConfig cfg = makeLiveCfdConfig();
    RealAccountConfig account = makeRealAccount("acct-1");
    account.bind_address = "0.0.0.0";
    cfg.real_accounts.push_back(account);
    expectInvalid(cfg, "loopback");

    cfg = makeLiveCfdConfig();
    account = makeRealAccount("acct-1");
    account.apiSecret.clear();
    cfg.real_accounts.push_back(account);
    expectInvalid(cfg, "api_secret are required");
}

TEST(RealAccountsValidatorTest, RequiresMainnetPaperFreeCfdWiring)
{
    PulseConfig cfg = makeLiveCfdConfig();
    cfg.exchange.testnet = true;
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    expectInvalid(cfg, "testnet");

    cfg = makeLiveCfdConfig();
    cfg.paper.enabled = true;
    cfg.exchange.apiKey.clear();
    cfg.exchange.apiSecret.clear();
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    expectInvalid(cfg, "[paper]");

    cfg = makeLiveCfdConfig();
    cfg.strategy.strategies.clear(); // no CFD path at all
    cfg.real_accounts.push_back(makeRealAccount("acct-1"));
    expectInvalid(cfg, "CFD execution path");
}
