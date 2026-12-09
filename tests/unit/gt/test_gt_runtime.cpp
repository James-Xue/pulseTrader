// test_gt_runtime.cpp — embedded CPython host (P4).
//
// One test exercises the whole bridge: interpreter initialization on a
// dedicated thread, sys.path injection, _ptbridge.call into a fake control
// caller, wait_push delivery from a C++ engine thread, the stop flag, and a
// clean Py_FinalizeEx (lastError stays empty).
//
// CPython cannot be initialized twice in one process, so the binary contains
// exactly one TEST.

#include "gt/GtRuntime.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

namespace
{

namespace fs = std::filesystem;

/// The bootstrap asserts every bridge behavior and raises on failure; the
/// C++ side then only needs to check that start() returned without recording
/// an error.
constexpr const char *kBootstrap = R"PY(
import json
import time

import _ptbridge


def start(config_json):
    config = json.loads(config_json)

    if config.get("probe") != "p4":
        raise AssertionError("config was not passed through: %r" % (config,))

    # Liveness snapshot consumed by get_gt_status; published before the first
    # control call so the C++ side can assert it deterministically.
    _ptbridge.publish_status(json.dumps({
        "schema": "gt.runtime/1",
        "components": [{"name": "fake", "alive": True}],
    }))

    reply = json.loads(
        _ptbridge.call("echo", json.dumps({"value": 7}), "sim")
    )
    if reply.get("result", {}).get("value") != 7:
        raise AssertionError("control call failed: %r" % (reply,))

    if _ptbridge.wait_push("other", 10) is not None:
        raise AssertionError("unknown stack must not receive a push")

    line = _ptbridge.wait_push("sim", 5000)
    if not line:
        raise AssertionError("no push arrived within the timeout")

    note = json.loads(line)
    if note.get("method") != "test.push":
        raise AssertionError("unexpected push: %r" % (note,))

    deadline = time.time() + 10.0
    while not _ptbridge.should_stop():
        if time.time() > deadline:
            raise AssertionError("stop flag was never set")
        time.sleep(0.05)
)PY";

fs::path makeTempRoot()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("pulse_gt_runtime_test_" + std::to_string(stamp));
    fs::create_directories(root);
    return root;
}

} // namespace

TEST(GtRuntime, BridgeCallPushAndShutdown)
{
    const fs::path root = makeTempRoot();
    {
        std::ofstream file(root / "gt_runtime.py");
        ASSERT_TRUE(file.good());
        file << kBootstrap;
    }

    pulse::gt::Runtime runtime;

    std::mutex mutex;
    std::condition_variable calledCv;
    bool called = false;
    std::string observedStack;
    std::string observedMethod;
    nlohmann::json observedParams;

    pulse::gt::Runtime::ControlCaller caller = [&](const std::string &stack,
                                                   const std::string &method,
                                                   const nlohmann::json &params) -> pulse::control::RpcResult
    {
        {
            std::lock_guard lock(mutex);
            called = true;
            observedStack = stack;
            observedMethod = method;
            observedParams = params;
        }
        calledCv.notify_all();

        if ("echo" == method)
        {
            return nlohmann::json{ { "value", params.value("value", 0) } };
        }

        return pulse::PulseError{ pulse::ErrorCode::ControlMethodNotFound, "unexpected method" };
    };

    pulse::gt::Options options;
    options.pythonRoot = root.string();
    options.configJson = R"({"probe":"p4"})";

    ASSERT_TRUE(runtime.start(options, caller)) << runtime.lastError();

    {
        std::unique_lock lock(mutex);
        const bool arrived = calledCv.wait_for(lock, std::chrono::seconds(20), [&] { return called; });
        ASSERT_TRUE(arrived) << runtime.lastError();

        EXPECT_EQ("sim", observedStack);
        EXPECT_EQ("echo", observedMethod);
        EXPECT_EQ(7, observedParams.value("value", 0));
    }

    // The Python bootstrap published a liveness snapshot through
    // _ptbridge.publish_status; status() must expose it without entering
    // Python.
    nlohmann::json gtStatus;
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        gtStatus = runtime.status();
        if (!gtStatus["snapshot"].is_null())
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    EXPECT_TRUE(gtStatus.value("running", false));
    EXPECT_EQ("sim", gtStatus.value("stack", ""));
    EXPECT_EQ("gt.status/1", gtStatus.value("schema", ""));
    ASSERT_FALSE(gtStatus["snapshot"].is_null()) << runtime.lastError();
    EXPECT_EQ("fake", gtStatus["snapshot"]["components"][0].value("name", ""));
    EXPECT_TRUE(gtStatus["snapshot"]["components"][0].value("alive", false));

    // The bootstrap is now blocked in wait_push("sim", 5000). Deliver a line
    // the way JsonRpcServer would: complete JSON-RPC notification + '\n'.
    runtime.postPushLine("sim",
        R"({"jsonrpc":"2.0","method":"test.push","params":{"symbol":"XAUUSD"}})"
        "\n");

    // stop() sets the flag; the bootstrap returns, finalizes, and the join
    // completes. Any assertion inside Python would surface in lastError.
    runtime.stop();

    EXPECT_FALSE(runtime.running());
    EXPECT_EQ("", runtime.lastError());

    std::error_code ec;
    fs::remove_all(root, ec);
}
