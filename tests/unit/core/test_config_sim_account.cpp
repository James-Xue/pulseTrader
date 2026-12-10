// test_config_sim_account.cpp — Fail-closed rules for [sim_account].
//
// The simulated account rides inside a CREDENTIALED live process, so these
// rules are the opposite of [paper]'s:
//   1. live credentials are required (the engine is live)
//   2. [paper] and [sim_account] are mutually exclusive
//   3. testnet is rejected (no TradFi CFD venue there)
//   4. the sim control port / state / DB / lock must not collide with live
//   5. every simulated symbol must carry a contract size
//   6. an unknown key inside [sim_account] is a hard parse error
//
// A regression here is a real-money hazard: a sim stack sharing the live
// position book or the live control port is exactly what this section exists
// to prevent.

#include "core/config.hpp"
#include "core/config_loader.hpp"
#include "core/config_validator.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace pulse;

namespace
{

PulseConfig makeSimConfig()
{
    PulseConfig cfg;
    cfg.symbols = { "BTC_USDT" };
    cfg.exchange.apiKey = "live-key";
    cfg.exchange.apiSecret = "live-secret";
    cfg.exchange.testnet = false;

    cfg.control.port = 8081;
    cfg.sqlite.dbPath = "data/trades.db";

    // validateConfig requires at least one strategy instance unless the gold
    // trader or [sim_account] is enabled. The fixture keeps one so the live
    // half stays realistic; StrategyFreeLiveSideIsValidWithAHostedSim covers
    // the SPC shape (live side empty, sim carries the strategies).
    StrategyInstanceConfig inst;
    inst.name = "btc_test";
    inst.symbol = "BTC_USDT";
    inst.market_type = MarketType::Futures;
    inst.leverage = 10.0;
    inst.enabled = true;
    cfg.strategy.strategies.push_back(inst);

    cfg.sim_account.enabled = true;
    cfg.sim_account.account_id = "sim-test";
    cfg.sim_account.db_path = "data/trades-paper.db";
    cfg.sim_account.history_db = "data/trades.db";
    cfg.sim_account.bind_address = "127.0.0.1";
    cfg.sim_account.control_port = 8082;
    cfg.sim_account.symbols = { "XAUUSD" };

    cfg.sim_account.paper.enabled = false; // never a process mode
    cfg.sim_account.paper.account_id = "sim-test";
    cfg.sim_account.paper.state_file = "data/paper-state.json";
    cfg.sim_account.paper.lock_file = "data/engine.paper.lock";
    cfg.sim_account.paper.contract_volume["XAUUSD"] = 100.0;
    cfg.sim_account.paper.price_tick["XAUUSD"] = 0.01;

    return cfg;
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

TEST(ConfigSimAccountTest, ValidLivePlusSimConfigPasses)
{
    expectValid(makeSimConfig());
}

TEST(ConfigSimAccountTest, StrategyFreeLiveSideIsValidWithAHostedSim)
{
    // The single-process client runs every strategy on the simulated
    // account; the live side legitimately carries no strategy instance.
    PulseConfig cfg = makeSimConfig();
    cfg.strategy.strategies.clear();
    expectValid(cfg);
}

TEST(ConfigSimAccountTest, LiveCredentialsAreRequired)
{
    PulseConfig cfg = makeSimConfig();
    cfg.exchange.apiKey.clear();
    expectInvalid(cfg, "exchange.apiKey must not be empty");
}

TEST(ConfigSimAccountTest, PaperAndSimAreMutuallyExclusive)
{
    PulseConfig cfg = makeSimConfig();

    // A valid standalone paper profile: no credentials, its own port/DB/log.
    cfg.exchange.apiKey.clear();
    cfg.exchange.apiSecret.clear();
    cfg.control.port = 8082;
    cfg.sqlite.dbPath = "data/trades-paper.db";
    cfg.log.logDir = "logs/paper";
    cfg.paper.enabled = true;

    // The sim account stays enabled: the two simulation identities must not
    // coexist in one process.
    expectInvalid(cfg, "mutually exclusive");
}

TEST(ConfigSimAccountTest, TestnetIsRejected)
{
    PulseConfig cfg = makeSimConfig();
    cfg.exchange.testnet = true;
    expectInvalid(cfg, "testnet = false");
}

TEST(ConfigSimAccountTest, SimPortMustDifferFromLivePort)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.control_port = cfg.control.port;
    expectInvalid(cfg, "must differ from the live [control].port");
}

TEST(ConfigSimAccountTest, SimMustBindLoopback)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.bind_address = "0.0.0.0";
    expectInvalid(cfg, "loopback");
}

TEST(ConfigSimAccountTest, SimDatabaseMustDifferFromLive)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.db_path = cfg.sqlite.dbPath;
    expectInvalid(cfg, "db_path must differ");
}

TEST(ConfigSimAccountTest, SimStateMustDifferFromLiveDatabase)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.paper.state_file = cfg.sqlite.dbPath;
    expectInvalid(cfg, "state_file must differ");
}

TEST(ConfigSimAccountTest, SimLockMustDifferFromLiveLock)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.paper.lock_file = "data/engine.lock";
    expectInvalid(cfg, "lock_file must differ");
}

TEST(ConfigSimAccountTest, SimSymbolNeedsContractVolume)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.paper.contract_volume.clear();
    expectInvalid(cfg, "contract_volume");
}

TEST(ConfigSimAccountTest, SimSymbolsMustNotBeEmpty)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.symbols.clear();
    expectInvalid(cfg, "symbols must not be empty");
}

TEST(ConfigSimAccountTest, DisabledSimIgnoresItsSettings)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.enabled = false;
    cfg.sim_account.control_port = cfg.control.port; // would be invalid if on
    expectValid(cfg);
}

TEST(ConfigSimAccountTest, FeeRatesMustMatchThePaperRanges)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.paper.taker_fee_rate = 0.5; // 50% — a typo
    expectInvalid(cfg, "fee rates");
}

TEST(ConfigSimAccountTest, MarkAgeAndSnapshotIntervalAreRangeChecked)
{
    PulseConfig cfg = makeSimConfig();
    cfg.sim_account.paper.max_mark_age_ms = 10;
    expectInvalid(cfg, "max_mark_age_ms");

    PulseConfig cfg2 = makeSimConfig();
    cfg2.sim_account.paper.snapshot_interval_ms = 10;
    expectInvalid(cfg2, "snapshot_interval_ms");
}

TEST(ConfigSimAccountTest, PathsAreComparedAfterNormalization)
{
    PulseConfig cfg = makeSimConfig();
    // The same live database, spelled differently: raw string equality would
    // let this through and the sim recorder would open the live file.
    cfg.sim_account.db_path = "./data/trades.db";
    expectInvalid(cfg, "db_path must differ");
}

TEST(ConfigSimAccountTest, ParserFillsTheVenueEconomics)
{
    const auto path = std::filesystem::temp_directory_path()
        / "pulse-sim-config-parser.toml";
    {
        std::ofstream out(path, std::ios::trunc);
        out << "symbols = [\"BTC_USDT\"]\n"
            << "[exchange]\n"
            << "apiKey = \"live-key\"\n"
            << "apiSecret = \"live-secret\"\n"
            << "[sim_account]\n"
            << "enabled = true\n"
            << "account_id = \"sim-1\"\n"
            << "db_path = \"data/trades-paper.db\"\n"
            << "history_db = \"data/history-test.db\"\n"
            << "symbols = [\"XAUUSD\"]\n"
            << "state_file = \"data/paper-state.json\"\n"
            << "initial_balance_usdt = 500.0\n"
            << "seed_from_live = true\n"
            << "[sim_account.control]\n"
            << "port = 8082\n"
            << "[sim_account.contract_volume]\n"
            << "XAUUSD = 100.0\n"
            << "[sim_account.price_tick]\n"
            << "XAUUSD = 0.01\n";
    }

    const auto result = loadConfigFile(path.string());
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ASSERT_TRUE(ok(result)) << error(result).message;

    const PulseConfig &cfg = value(result);
    EXPECT_TRUE(cfg.sim_account.enabled);
    EXPECT_EQ("sim-1", cfg.sim_account.account_id);
    EXPECT_EQ(8082, cfg.sim_account.control_port);
    EXPECT_EQ("XAUUSD", cfg.sim_account.symbols.at(0));
    EXPECT_EQ("data/history-test.db", cfg.sim_account.history_db);
    EXPECT_DOUBLE_EQ(500.0, cfg.sim_account.paper.initial_balance_usdt);
    EXPECT_TRUE(cfg.sim_account.seed_from_live);
    EXPECT_FALSE(cfg.sim_account.paper.enabled);
    EXPECT_DOUBLE_EQ(100.0, cfg.sim_account.paper.contract_volume.at("XAUUSD"));
    EXPECT_EQ("sim-1", cfg.sim_account.paper.account_id);
}

TEST(ConfigSimAccountTest, UnknownKeyInsideSimIsAHardParseError)
{
    const auto path = std::filesystem::temp_directory_path()
        / "pulse-sim-config-unknown-key.toml";
    {
        std::ofstream out(path, std::ios::trunc);
        // `enable` (missing 'd') is the exact typo the strict parser exists
        // for: it must not silently leave the simulated account disabled.
        out << "[sim_account]\nenable = true\n";
    }

    const auto result = loadConfigFile(path.string());
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos, error(result).message.find("unknown key"))
        << "actual message: " << error(result).message;
}

TEST(ConfigSimAccountTest, UnknownKeyInsideSimControlIsAHardParseError)
{
    const auto path = std::filesystem::temp_directory_path()
        / "pulse-sim-config-control-key.toml";
    {
        std::ofstream out(path, std::ios::trunc);
        out << "[sim_account]\n"
            << "enabled = true\n"
            << "[sim_account.control]\n"
            << "portt = 8083\n";
    }

    const auto result = loadConfigFile(path.string());
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos, error(result).message.find("unknown key"))
        << "actual message: " << error(result).message;
}

TEST(ConfigSimAccountTest, WrongTypedValueIsAHardParseError)
{
    const auto path = std::filesystem::temp_directory_path()
        / "pulse-sim-config-wrong-type.toml";
    {
        std::ofstream out(path, std::ios::trunc);
        out << "[sim_account]\nenabled = \"yes\"\n";
    }

    const auto result = loadConfigFile(path.string());
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ASSERT_FALSE(ok(result));
    EXPECT_NE(std::string::npos, error(result).message.find("wrong TOML type"))
        << "actual message: " << error(result).message;
}
