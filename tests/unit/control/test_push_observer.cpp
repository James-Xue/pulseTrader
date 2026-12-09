// test_push_observer.cpp — in-process push observers (P4 embedded GT).
//
// The GT runtime receives the same bytes socket subscribers get, without a
// socket. These tests pin the contract: exact line, removal, isolation of a
// throwing observer, and concurrent publishers.

#include "control/JsonRpcServer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{

pulse::control::MethodRegistry makeRegistry()
{
    pulse::control::MethodRegistry registry;

    registry["ping"] = [](const nlohmann::json &)
    { return pulse::control::RpcResult{ nlohmann::json{ { "pong", true } } }; };

    return registry;
}

nlohmann::json parseNote(const std::string &line)
{
    return nlohmann::json::parse(line);
}

} // namespace

TEST(PushObserver, ReceivesTheExactSocketNotificationLine)
{
    pulse::control::JsonRpcServer server("127.0.0.1", 0, makeRegistry());

    std::mutex mutex;
    std::vector<std::string> received;

    const auto id = server.addPushObserver(
        [&](const std::string &line)
        {
            std::lock_guard lock(mutex);
            received.push_back(line);
        });
    (void)id;

    server.publish({ "kline", "XAUUSD", "cfd" }, "market.kline", { { "symbol", "XAUUSD" }, { "close", 4012.5 } });

    std::lock_guard lock(mutex);
    ASSERT_EQ(1u, received.size());

    // The observer line is a complete JSON-RPC notification with a trailing
    // newline: exactly what a socket subscriber reads.
    EXPECT_EQ('\n', received.front().back());

    const auto note = parseNote(received.front());
    EXPECT_EQ("2.0", note["jsonrpc"].get<std::string>());
    EXPECT_EQ("market.kline", note["method"].get<std::string>());
    EXPECT_EQ("XAUUSD", note["params"]["symbol"].get<std::string>());
    EXPECT_DOUBLE_EQ(4012.5, note["params"]["close"].get<double>());
    EXPECT_FALSE(note.contains("id"));
}

TEST(PushObserver, RemoveStopsFutureDeliveries)
{
    pulse::control::JsonRpcServer server("127.0.0.1", 0, makeRegistry());

    std::atomic<int> count{ 0 };
    const auto id = server.addPushObserver([&](const std::string &) { count.fetch_add(1); });

    server.publish({ "order", "XAUUSD", "cfd" }, "order.update", { { "event", "submitted" } });
    EXPECT_EQ(1, count.load());

    server.removePushObserver(id);

    server.publish({ "order", "XAUUSD", "cfd" }, "order.update", { { "event", "completed" } });
    EXPECT_EQ(1, count.load());
}

TEST(PushObserver, AThrowingObserverDoesNotBlockTheOthers)
{
    pulse::control::JsonRpcServer server("127.0.0.1", 0, makeRegistry());

    std::atomic<int> healthy{ 0 };

    const auto bad = server.addPushObserver([](const std::string &) { throw std::runtime_error("boom"); });
    const auto good = server.addPushObserver([&](const std::string &) { healthy.fetch_add(1); });

    server.publish({ "kline", "XAUUSD", "cfd" }, "market.kline", { { "symbol", "XAUUSD" } });

    EXPECT_EQ(1, healthy.load());
    EXPECT_NE(0u, bad);
    EXPECT_NE(0u, good);
}

TEST(PushObserver, ConcurrentPublishersInvokeSafely)
{
    pulse::control::JsonRpcServer server("127.0.0.1", 0, makeRegistry());

    std::atomic<int> count{ 0 };
    const auto id = server.addPushObserver([&](const std::string &) { count.fetch_add(1); });

    constexpr int kThreads = 4;
    constexpr int kPerThread = 100;
    std::vector<std::thread> threads;

    for (int index = 0; index < kThreads; ++index)
    {
        threads.emplace_back(
            [&server, index]()
            {
                for (int n = 0; n < kPerThread; ++n)
                {
                    server.publish({ "kline", "XAUUSD", "cfd" },
                        "market.kline",
                        { { "symbol", "XAUUSD" }, { "seq", n }, { "thread", index } });
                }
            });
    }

    for (auto &thread : threads)
    {
        thread.join();
    }

    EXPECT_EQ(kThreads * kPerThread, count.load());
    server.removePushObserver(id);
}

TEST(PushObserver, RegistrationSurvivesStartAndStop)
{
    // The embedded client registers observers right after the server is
    // constructed, potentially before start(); they must keep working after
    // stop() because the runtime may still drain a final event.
    pulse::control::JsonRpcServer server("127.0.0.1", 0, makeRegistry());

    std::atomic<int> count{ 0 };
    const auto id = server.addPushObserver([&](const std::string &) { count.fetch_add(1); });
    (void)id;

    server.publish({ "kline", "XAUUSD", "cfd" }, "market.kline", { { "symbol", "XAUUSD" } });
    EXPECT_EQ(1, count.load());

    server.stop();

    server.publish({ "kline", "XAUUSD", "cfd" }, "market.kline", { { "symbol", "XAUUSD" } });
    EXPECT_EQ(2, count.load());
}
