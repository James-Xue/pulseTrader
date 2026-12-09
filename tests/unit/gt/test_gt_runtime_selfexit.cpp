// test_gt_runtime_selfexit.cpp — interpreter thread that exits on its own.
//
// Regression guard: if gt_runtime.start() returns before anyone calls
// Runtime::stop() (for example a Python error path), stop() must still JOIN
// the finished thread. A joinable std::thread destroyed without join() calls
// std::terminate, which would turn a benign Python error into a process
// crash.
//
// This lives in its own binary because CPython cannot be initialized twice in
// one process.

#include "gt/GtRuntime.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace
{

namespace fs = std::filesystem;

constexpr const char *kBootstrap = R"PY(
import json

import _ptbridge


def start(config_json):
    # Exercise the bridge once, then return WITHOUT waiting for should_stop.
    reply = json.loads(_ptbridge.call("noop", "{}", "sim"))
    if reply.get("result", {}).get("ok") is not True:
        raise AssertionError("unexpected reply: %r" % (reply,))
)PY";

} // namespace

TEST(GtRuntime, SelfExitingInterpreterIsJoinedByStop)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("pulse_gt_selfexit_" + std::to_string(stamp));
    fs::create_directories(root);

    {
        std::ofstream file(root / "gt_runtime.py");
        ASSERT_TRUE(file.good());
        file << kBootstrap;
    }

    {
        pulse::gt::Runtime runtime;

        pulse::gt::Runtime::ControlCaller caller =
            [](const std::string &, const std::string &, const nlohmann::json &) -> pulse::control::RpcResult
        { return nlohmann::json{ { "ok", true } }; };

        pulse::gt::Options options;
        options.pythonRoot = root.string();
        options.configJson = "{}";

        ASSERT_TRUE(runtime.start(options, caller)) << runtime.lastError();

        // The bootstrap returns immediately; wait for the interpreter thread
        // to record completion.
        bool finished = false;
        for (int attempt = 0; attempt < 400; ++attempt)
        {
            if (!runtime.running())
            {
                finished = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }

        ASSERT_TRUE(finished) << runtime.lastError();
        EXPECT_EQ("", runtime.lastError());

        // Must join the already-finished thread (old code returned early and
        // the destructor terminated the process).
        runtime.stop();
        EXPECT_FALSE(runtime.running());
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}
