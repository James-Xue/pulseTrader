// test_embedded_paper_engine.cpp — embedded paper mode (P5).
//
// The single-process client's paper selection must start an engine, not wait
// for a socket that nobody opened. This test drives the exact entry point the
// client uses: runEmbedded(config, ready, paper=true). It proves the paper
// stack is published (port from [control]), its registry answers, and
// get_status reports mode=paper.
//
// The profile points every network endpoint at a closed local port; the paper
// engine still boots because its execution venue is in-process. No real orders
// and no credentials are involved.

#include "embedded_api.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

namespace
{

namespace fs = std::filesystem;

fs::path makeTempRoot()
{
    const auto stamp = std::chrono::steady_clock::now()
                           .time_since_epoch()
                           .count();
    const fs::path root =
        fs::temp_directory_path() / ("pulse_paper_engine_" + std::to_string(stamp));
    fs::create_directories(root);
    return root;
}

std::string paperConfig(const fs::path &root, int port)
{
    std::ostringstream out;
    out << "symbols = [\"XAUUSD\"]\n"
        << "watch_symbols = []\n"
        << "active_market = \"cfd\"\n\n"
        << "[exchange]\n"
        << "testnet = false\n"
        << "apiKey = \"\"\n"
        << "apiSecret = \"\"\n"
        << "restBaseUrl = \"http://127.0.0.1:9\"\n"
        << "wsUrl = \"ws://127.0.0.1:9\"\n"
        << "futuresWsUrl = \"ws://127.0.0.1:9\"\n"
        << "\n[log]\n"
        << "level = \"error\"\n"
        << "logDir = \"" << (root / "logs").string() << "\"\n"
        << "toConsole = false\n"
        << "toFile = false\n"
        << "\n[strategy]\n"
        << "signal_only = true\n"
        << "signal_aggregator_threshold = 0.7\n"
        << "signal_cooldown_sec = 30\n"
        << "\n[[strategy.instances]]\n"
        << "name = \"momentum_scalper\"\n"
        << "symbol = \"XAUUSD\"\n"
        << "market_type = \"cfd\"\n"
        << "order_quantity = 0.01\n"
        << "min_confidence = 0.6\n"
        << "enabled = true\n"
        << "poll_interval_ms = 500\n"
        << "\n[control]\n"
        << "enabled = true\n"
        << "bindAddress = \"127.0.0.1\"\n"
        << "port = " << port << "\n"
        << "\n[sqlite]\n"
        << "enabled = true\n"
        << "dbPath = \"" << (root / "trades-paper.db").string() << "\"\n"
        << "record_signals = false\n"
        << "\n[paper]\n"
        << "enabled = true\n"
        << "account_id = \"paper-test\"\n"
        << "initial_balance_usdt = 10000.0\n"
        << "state_file = \"" << (root / "paper-state.json").string() << "\"\n"
        << "lock_file = \"" << (root / "engine.paper.lock").string() << "\"\n"
        << "maker_fee_rate = 0.0002\n"
        << "taker_fee_rate = 0.0005\n"
        << "spot_fee_rate = 0.001\n"
        << "cfd_commission_usdt_per_lot = 6.0\n"
        << "cfd_swap_usdt_per_lot_per_day = 0.0\n"
        << "slippage_bps = 0.0\n"
        << "fill_ratio = 1.0\n"
        << "max_mark_age_ms = 5000\n"
        << "maintenance_rate = 0.005\n"
        << "cfd_stop_out_level = 0.5\n"
        << "stop_out_enabled = true\n"
        << "snapshot_interval_ms = 1000\n"
        << "\n[paper.contract_volume]\n"
        << "XAUUSD = 100.0\n"
        << "\n[paper.price_tick]\n"
        << "XAUUSD = 0.01\n";
    return out.str();
}

} // namespace

TEST(EmbeddedPaperEngine, StartsAsPaperAndStops)
{
    const fs::path root = makeTempRoot();
    const fs::path config = root / "paper.toml";
    constexpr int kPort = 18082;

    {
        std::ofstream file(config);
        ASSERT_TRUE(file.good());
        file << paperConfig(root, kPort);
    }

    std::mutex mutex;
    std::condition_variable readyCv;
    std::optional<pulse::engine::EmbeddedStack> stack;
    int exitCode = -1;

    std::thread engine([&]()
    {
        exitCode = pulse::engine::runEmbedded(
            config.string(),
            [&](const pulse::engine::EmbeddedStack &published)
            {
                {
                    std::lock_guard lock(mutex);
                    stack = published;
                }
                readyCv.notify_all();
            },
            // This harness never dispatches locally, so it has no in-flight
            // calls to drain before the registry frames die.
            []() {},
            /*paper=*/true);
    });

    // A failing assertion must not leave the engine thread running forever.
    struct StopGuard
    {
        std::thread &thread;
        ~StopGuard()
        {
            pulse::engine::requestStop();
            if (thread.joinable())
            {
                thread.join();
            }
        }
    } guard{ engine };

    {
        std::unique_lock lock(mutex);
        const bool arrived = readyCv.wait_for(
            lock, std::chrono::seconds(30), [&] { return stack.has_value(); });
        ASSERT_TRUE(arrived) << "paper engine never published a stack";
    }

    ASSERT_NE(nullptr, stack->registry);
    EXPECT_EQ(kPort, stack->port);
    EXPECT_FALSE(stack->simulated);

    const auto statusHandler = stack->registry->find("get_status");
    ASSERT_NE(stack->registry->end(), statusHandler);

    const auto statusReply = statusHandler->second(nlohmann::json::object());
    ASSERT_TRUE(pulse::ok(statusReply));
    const auto status = pulse::value(statusReply);
    EXPECT_EQ("paper", status.value("mode", ""));
    EXPECT_TRUE(status.value("simulated", false));

    // The paper ledger is attached and answers without REST.
    const auto accountHandler = stack->registry->find("get_account");
    ASSERT_NE(stack->registry->end(), accountHandler);
    const auto accountReply =
        accountHandler->second(nlohmann::json{ { "include_spot_balances", false } });
    ASSERT_TRUE(pulse::ok(accountReply));

    pulse::engine::requestStop();
    engine.join();

    EXPECT_EQ(0, exitCode);

    std::error_code ec;
    fs::remove_all(root, ec);
}
