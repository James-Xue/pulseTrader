// test_real_account_runtime.cpp — construction, control plane and teardown of
// the co-hosted [[real_accounts]] follower stack.
//
// Uses an unreachable REST endpoint ("127.0.0.1:9") so the background tick's
// position sync fails fast without touching Gate. Verifies the stack starts,
// reports its own account identity with the external-order gate armed, and
// stops cleanly.

#include "control/EngineServices.hpp"
#include "control/RealAccountRuntime.hpp"
#include "core/AccountScope.hpp"
#include "core/config.hpp"
#include "exchange/GateRestClient.hpp"
#include "market/MarketFeed.hpp"
#include "market/SymbolRegistry.hpp"
#include "risk/DrawdownStateStore.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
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
            / ("pulse_real_runtime_test_"
               + std::to_string(::getpid()));
        std::filesystem::remove_all(m_path);
        std::filesystem::create_directories(m_path);
    }

    ~TempDir() { std::filesystem::remove_all(m_path); }

    [[nodiscard]] const std::filesystem::path &path() const { return m_path; }

  private:
    std::filesystem::path m_path;
};

/// Bind an ephemeral loopback port and return it (closed before the stack
/// binds it; a collision in the tiny window only fails this test).
int freeLoopbackPort()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
    {
        return 0;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (0 != ::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)))
    {
        ::close(fd);
        return 0;
    }

    socklen_t len = sizeof(addr);

    if (0 != ::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len))
    {
        ::close(fd);
        return 0;
    }

    const int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

} // namespace

TEST(RealAccountRuntimeTest, StartsServesStatusAndScopesItsTradeDb)
{
    TempDir dir;
    const int port = freeLoopbackPort();
    ASSERT_GT(port, 0);

    PulseConfig main_cfg;
    main_cfg.symbols = { "XAUUSD" };
    main_cfg.exchange.apiKey = "primary-key";
    main_cfg.exchange.apiSecret = "primary-secret";
    // Fail fast: no real Gate traffic during the test.
    main_cfg.exchange.restBaseUrl = "http://127.0.0.1:9";
    main_cfg.exchange.proxyUrl.clear();
    main_cfg.exchange.proxyUrlExplicit = true;
    main_cfg.exchange.restTimeoutMs = 200;
    main_cfg.exchange.maxRetries = 1;
    main_cfg.sqlite.enabled = true;
    main_cfg.sqlite.dbPath = (dir.path() / "data/trades.db").string();

    std::mutex rest_mutex;
    exchange::GateRestClient shared_rest(main_cfg.exchange, MarketType::Cfd);
    market::MarketFeed feed(nullptr, shared_rest, MarketType::Cfd, &rest_mutex);
    auto registry =
        std::make_shared<market::SymbolRegistry>(shared_rest, MarketType::Cfd);

    RealAccountConfig account;
    account.id = "acct-test";
    account.name = "Test follower";
    account.apiKey = "follower-key";
    account.apiSecret = "follower-secret";
    account.bind_address = "127.0.0.1";
    account.control_port = port;
    account.db_path =
        (dir.path() / "data/accounts/acct-test/trades.db").string();

    control::RealAccountRuntime runtime(main_cfg, account, &feed, registry, {});
    std::string error;

    ASSERT_TRUE(runtime.start(error)) << error;
    EXPECT_TRUE(runtime.running());
    EXPECT_EQ("acct-test", runtime.id());
    EXPECT_EQ(port, runtime.port());
    ASSERT_NE(nullptr, runtime.services());

    const nlohmann::json status = runtime.services()->status();
    EXPECT_EQ("acct-test", status.value("account_id", ""));
    EXPECT_EQ("live", status.value("mode", ""));
    // Followers inherit the primary [control] default (false) instead of
    // forcing the gate open: the operator's External orders confirmation must
    // arm primary and followers alike (2026-12-17).
    EXPECT_FALSE(status.value("external_orders_enabled", true));
    runtime.services()->setExternalOrdersEnabled(true);
    EXPECT_TRUE(runtime.services()->status().value(
        "external_orders_enabled", false));

    const auto positions = runtime.services()->positions(/*reconcile=*/false);
    EXPECT_TRUE(positions.contains("positions"));

    // The effective trade DB is nested under the API-key fingerprint of the
    // follower's configured account directory.
    const AccountTradeDb expected =
        resolveFollowerTradeDb(account.db_path, account.apiKey);
    EXPECT_TRUE(std::filesystem::exists(expected.dbPath))
        << expected.dbPath;
    EXPECT_NE(std::string::npos, expected.dbPath.find("acct-test/key-"));

    runtime.stop();
    EXPECT_FALSE(runtime.running());

    // A second stop is a safe no-op.
    runtime.stop();
}

// ---------------------------------------------------------------------------
// Requirement #29: follower halt/latch persistence across restarts.
// ---------------------------------------------------------------------------

namespace
{

PulseConfig followerTestMainConfig(const TempDir &dir)
{
    PulseConfig main_cfg;
    main_cfg.symbols = { "XAUUSD" };
    main_cfg.exchange.apiKey = "primary-key";
    main_cfg.exchange.apiSecret = "primary-secret";
    // Fail fast: no real Gate traffic during the test.
    main_cfg.exchange.restBaseUrl = "http://127.0.0.1:9";
    main_cfg.exchange.proxyUrl.clear();
    main_cfg.exchange.proxyUrlExplicit = true;
    main_cfg.exchange.restTimeoutMs = 200;
    main_cfg.exchange.maxRetries = 1;
    main_cfg.sqlite.enabled = true;
    main_cfg.sqlite.dbPath = (dir.path() / "data/trades.db").string();
    return main_cfg;
}

RealAccountConfig followerTestAccount(const TempDir &dir, int port)
{
    RealAccountConfig account;
    account.id = "acct-test";
    account.name = "Test follower";
    account.apiKey = "follower-key";
    account.apiSecret = "follower-secret";
    account.bind_address = "127.0.0.1";
    account.control_port = port;
    account.db_path =
        (dir.path() / "data/accounts/acct-test/trades.db").string();
    return account;
}

std::filesystem::path followerDrawdownStatePath(const RealAccountConfig &account)
{
    const AccountTradeDb scoped =
        resolveFollowerTradeDb(account.db_path, account.apiKey);
    return std::filesystem::path(scoped.stateDir) / "drawdown-state.json";
}

} // namespace

TEST(RealAccountRuntimeTest, RestoresPersistedHaltAndPersistsResumeAndHalt)
{
    TempDir dir;
    const int port = freeLoopbackPort();
    ASSERT_GT(port, 0);

    PulseConfig main_cfg = followerTestMainConfig(dir);
    RealAccountConfig account = followerTestAccount(dir, port);

    const std::filesystem::path state_path =
        followerDrawdownStatePath(account);
    std::filesystem::create_directories(state_path.parent_path());
    {
        std::ofstream out(state_path, std::ios::trunc);
        out << R"({"utc_day":20797,"peak_equity":87.68,)"
               R"("daily_start_equity":82.18,"flow_applied_through_s":1796910488,)"
               R"("legs":"cfd","halted":true,"halt_reason":3007,)"
               R"("halted_at_s":1796910999})";
    }

    std::mutex rest_mutex;
    exchange::GateRestClient shared_rest(main_cfg.exchange, MarketType::Cfd);
    market::MarketFeed feed(nullptr, shared_rest, MarketType::Cfd, &rest_mutex);
    auto registry =
        std::make_shared<market::SymbolRegistry>(shared_rest, MarketType::Cfd);

    control::RealAccountRuntime runtime(main_cfg, account, &feed, registry, {});
    std::string error;
    ASSERT_TRUE(runtime.start(error)) << error;
    ASSERT_NE(nullptr, runtime.services());

    // The persisted halt is active BEFORE any refresh/traffic.
    const auto status = runtime.services()->status();
    EXPECT_TRUE(status.value("trading_halted", false));
    {
        const auto risk = runtime.services()->risk();
        EXPECT_TRUE(risk.value("trading_halted", false));
        EXPECT_EQ(3007u, risk.value("haltReason", 0u));
        // Baselines were seeded too (peak 87.68 > daily start 82.18).
        EXPECT_GT(risk.value("maxDrawdown", 0.0), 0.0);
        EXPECT_DOUBLE_EQ(0.0, risk.value("dailyDrawdown", -1.0));
    }

    // resume_trading persists immediately (halted=false, reason 0) while
    // keeping the baselines.
    runtime.services()->resumeTrading();
    EXPECT_FALSE(runtime.services()->risk().value("trading_halted", true));
    {
        const risk::DrawdownStateStore store(state_path);
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_FALSE(loaded->halted);
        EXPECT_EQ(0u, loaded->halt_reason);
        EXPECT_EQ(0, loaded->halted_at_s);
        EXPECT_DOUBLE_EQ(87.68, loaded->peak_equity);
        EXPECT_DOUBLE_EQ(82.18, loaded->daily_start_equity);
        EXPECT_EQ("cfd", loaded->legs);
    }

    // halt_trading persists immediately (halted=true, ManualHalt, timestamp).
    runtime.services()->haltTrading();
    EXPECT_TRUE(runtime.services()->risk().value("trading_halted", false));
    EXPECT_EQ(3007u, runtime.services()->risk().value("haltReason", 0u));
    {
        const risk::DrawdownStateStore store(state_path);
        const auto loaded = store.load();
        ASSERT_TRUE(loaded.has_value());
        EXPECT_TRUE(loaded->halted);
        EXPECT_EQ(3007u, loaded->halt_reason);
        EXPECT_GT(loaded->halted_at_s, 0);
        EXPECT_DOUBLE_EQ(87.68, loaded->peak_equity);
        EXPECT_DOUBLE_EQ(82.18, loaded->daily_start_equity);
    }

    runtime.stop();
    EXPECT_FALSE(runtime.running());
}

TEST(RealAccountRuntimeTest, CorruptDrawdownStateStartsHaltedNoSeed)
{
    TempDir dir;
    const int port = freeLoopbackPort();
    ASSERT_GT(port, 0);

    PulseConfig main_cfg = followerTestMainConfig(dir);
    RealAccountConfig account = followerTestAccount(dir, port);

    const std::filesystem::path state_path =
        followerDrawdownStatePath(account);
    std::filesystem::create_directories(state_path.parent_path());
    {
        std::ofstream out(state_path, std::ios::trunc);
        out << "{";
    }

    std::mutex rest_mutex;
    exchange::GateRestClient shared_rest(main_cfg.exchange, MarketType::Cfd);
    market::MarketFeed feed(nullptr, shared_rest, MarketType::Cfd, &rest_mutex);
    auto registry =
        std::make_shared<market::SymbolRegistry>(shared_rest, MarketType::Cfd);

    control::RealAccountRuntime runtime(main_cfg, account, &feed, registry, {});
    std::string error;
    ASSERT_TRUE(runtime.start(error)) << error;
    ASSERT_NE(nullptr, runtime.services());

    // An existing corrupt state file fails closed: halted with 3001, no seed.
    const auto status = runtime.services()->status();
    EXPECT_TRUE(status.value("trading_halted", false));
    const auto risk = runtime.services()->risk();
    EXPECT_TRUE(risk.value("trading_halted", false));
    EXPECT_EQ(3001u, risk.value("haltReason", 0u));
    EXPECT_DOUBLE_EQ(0.0, risk.value("dailyDrawdown", -1.0));
    EXPECT_DOUBLE_EQ(0.0, risk.value("maxDrawdown", -1.0));

    runtime.stop();
    EXPECT_FALSE(runtime.running());
}
