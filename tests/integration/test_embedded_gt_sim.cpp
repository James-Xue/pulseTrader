// test_embedded_gt_sim.cpp — embedded GT runtime against the real sim stack.
//
// Acceptance slice for P4: no fake registry and no fake bootstrap. This test
// builds a real SimAccountRuntime (its own EngineServices + JsonRpcServer),
// starts the REAL vendored GT runtime (team runner + XAU pack executor) from
// ``gt/gt_runtime.py``, and proves:
//
//   1. _ptbridge.call reaches the sim MethodRegistry (the runner anchors with
//      get_market and polls get_orders/get_positions);
//   2. a JsonRpcServer push observer feeds _ptbridge.wait_push;
//   3. both components stay alive and stop before the sim stack is torn down
//      (lastError stays empty, which is what a dead component would set).
//
// It deliberately does NOT start the live engine: no credentials, no live
// REST, no single-instance lock. The sim feed's REST backfill targets a
// closed local port, so startup spends the documented 15 s warm-up fallback.

#include "control/JsonRpcServer.hpp"
#include "control/SimAccountRuntime.hpp"
#include "core/config.hpp"
#include "gt/GtRuntime.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#ifndef PULSE_GT_SOURCE_DIR
#error "PULSE_GT_SOURCE_DIR must point at the vendored gt/ tree"
#endif

namespace
{

namespace fs = std::filesystem;

fs::path makeTempRoot()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("pulse_gt_sim_test_" + std::to_string(stamp));
    fs::create_directories(root / "sim_data");
    return root;
}

bool waitFor(const fs::path &path, int attempts = 400)
{
    for (int index = 0; index < attempts; ++index)
    {
        if (fs::exists(path))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

} // namespace

TEST(EmbeddedGtSim, RealTeamAndPackAgainstTheSimRegistry)
{
    const fs::path root = makeTempRoot();
    const fs::path gtRoot = fs::path(PULSE_GT_SOURCE_DIR);

    pulse::PulseConfig cfg;
    cfg.symbols = { "XAUUSD" };
    cfg.active_market = pulse::MarketType::Cfd;
    cfg.exchange.restBaseUrl = "http://127.0.0.1:9";
    cfg.exchange.restTimeoutMs = 100;
    cfg.exchange.maxRetries = 0;
    cfg.log.level = "error";
    cfg.log.toConsole = false;
    cfg.log.toFile = false;

    cfg.sim_account.enabled = true;
    cfg.sim_account.account_id = "sim-gt-test";
    cfg.sim_account.db_path = (root / "trades-paper.db").string();
    cfg.sim_account.history_db.clear();
    cfg.sim_account.control_port = 0; // ephemeral; this test does not dial it
    cfg.sim_account.symbols = { "XAUUSD" };
    cfg.sim_account.paper.account_id = "sim-gt-test";
    cfg.sim_account.paper.state_file = (root / "paper-state.json").string();
    cfg.sim_account.paper.lock_file = (root / "engine.paper.lock").string();
    cfg.sim_account.paper.initial_balance_usdt = 10000.0;
    cfg.sim_account.paper.contract_volume["XAUUSD"] = 100.0;
    cfg.sim_account.paper.price_tick["XAUUSD"] = 0.01;

    pulse::control::SimAccountRuntime sim(cfg);
    std::string error;

    ASSERT_TRUE(sim.start(error)) << error;
    ASSERT_NE(nullptr, sim.services());
    ASSERT_NE(nullptr, sim.server());

    const auto registry = pulse::control::makeMethodRegistry(*sim.services());

    pulse::gt::Runtime runtime;

    // Feed the same bytes a socket subscriber would receive into the
    // interpreter's sim queue.
    const auto observer =
        sim.server()->addPushObserver([&runtime](const std::string &line) { runtime.postPushLine("sim", line); });

    pulse::gt::Runtime::ControlCaller caller = [&registry](const std::string &stack,
                                                   const std::string &method,
                                                   const nlohmann::json &params) -> pulse::control::RpcResult
    {
        if ("sim" != stack)
        {
            return pulse::PulseError{ pulse::ErrorCode::ControlMethodNotFound, "this test only serves the sim stack" };
        }

        const auto handler = registry.find(method);

        if (registry.end() == handler)
        {
            return pulse::PulseError{ pulse::ErrorCode::ControlMethodNotFound, "method not found: " + method };
        }

        return handler->second(params);
    };

    const fs::path ledger = root / "ledger.db";
    const fs::path control = root / "control.json";
    const fs::path externalState = root / "sim_data" / "external_state.json";

    nlohmann::json gtConfig = {
        { "stack", "sim" },
        { "log_dir", (root / "logs").string() },
        { "team",
            {
                { "enabled", true },
                { "config_path", (gtRoot / "config/team.paper.json").string() },
                { "ledger_path", ledger.string() },
                { "risk_state_path", (root / "team-risk.json").string() },
                { "fee_bp", 0.0 },
                { "tick_interval_sec", 0.5 },
            } },
        { "xau_pack",
            {
                { "enabled", true },
                { "config_path", (gtRoot / "config/xau_pack.json").string() },
                { "control_file", control.string() },
                { "state_file", (root / "state.json").string() },
                { "sim_data_dir", (root / "sim_data").string() },
            } },
    };

    pulse::gt::Options options;
    options.pythonRoot = gtRoot.string();
    options.configJson = gtConfig.dump();

    ASSERT_TRUE(runtime.start(options, caller)) << runtime.lastError();

    // Both components create their state files only after they are running.
    const bool started = waitFor(ledger) && waitFor(control) && waitFor(externalState);
    ASSERT_TRUE(started) << runtime.lastError();
    ASSERT_TRUE(runtime.running()) << runtime.lastError();

    // A complete bar: the transport filters by symbol, then the client's
    // dispatch builds a Kline and queues it for the team runner.
    const auto nowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    sim.server()->publish({ "kline", "XAUUSD", "cfd" },
        "market.kline",
        { { "symbol", "XAUUSD" },
            { "market_type", "cfd" },
            { "open_time", nowMs - 60'000 },
            { "close_time", nowMs - 1 },
            { "open", 4000.0 },
            { "high", 4001.0 },
            { "low", 3999.0 },
            { "close", 4000.5 },
            { "volume", 1.0 },
            { "closed", true } });

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // A dead component would have been surfaced by gt_runtime's liveness
    // check; stop() then joins both Python threads before finalizing.
    runtime.stop();

    EXPECT_FALSE(runtime.running());
    EXPECT_EQ("", runtime.lastError());

    sim.server()->removePushObserver(observer);
    sim.stop();

    std::error_code ec;
    fs::remove_all(root, ec);
}
