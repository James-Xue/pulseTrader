// test_gate_rest_client.cpp — GateRestClient transport recovery tests.
//
// Regression coverage for the stale-proxy-tunnel failure (2026-12-24):
// libcurl's persistent easy handle kept reusing a blackholed HTTP/2
// connection through the local proxy, so every GET retry timed out on the
// same dead connection while fresh connections worked. A transport failure
// must force a fresh connection for the retry and for the next request.
//
// The mock server speaks cleartext HTTP/2 (h2c, prior knowledge) because
// HTTP/1.1 libcurl already discards a timed-out connection automatically and
// therefore cannot reproduce the production HTTP/2 reuse path.
//
// Log-level coverage for the CFD timeout storm (2026-12-30): the per-attempt
// "retrying in" record is DEBUG only, so a failed request yields a single
// visible ERROR (transport) or WARN (HTTP) line instead of one WARN per
// attempt plus the final error.

#include "core/config.hpp"
#include "exchange/GateRestClient.hpp"
#include "logging/Logger.hpp"
#include "support/H2cMockServer.hpp"
#include "support/HttpMockServer.hpp"

#include <gtest/gtest.h>
#include <spdlog/sinks/base_sink.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::exchange;

namespace
{

template <typename Server>
ExchangeConfig makeLoopbackConfig(
    const Server &server,
    std::uint32_t timeout_ms = 400)
{
    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = server.baseUrl();
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    cfg.maxRetries = 0;
    cfg.restTimeoutMs = timeout_ms;
    return cfg;
}

GateRestClient::RequestPolicy fastTwoAttemptPolicy()
{
    GateRestClient::RequestPolicy policy;
    policy.retry = true;
    policy.maxAttempts = 2;
    policy.timeoutMs = 400;
    policy.connectTimeoutMs = 500;
    policy.backoffBaseMs = 10;
    return policy;
}

GateRestClient::RequestPolicy fastSingleAttemptPolicy()
{
    GateRestClient::RequestPolicy policy = fastTwoAttemptPolicy();
    policy.maxAttempts = 1;
    return policy;
}

/// Config pointing at a freshly-bound-and-closed loopback port: connections
/// fail with ECONNREFUSED (transport error, curl status 0) without any
/// external network or exchange endpoint.
ExchangeConfig makeClosedPortConfig()
{
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io);
    asio::error_code ec;
    acceptor.open(asio::ip::tcp::v4(), ec);
    acceptor.bind(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0), ec);
    const auto port = acceptor.local_endpoint().port();
    acceptor.close(ec);

    ExchangeConfig cfg;
    cfg.apiKey = "test-key";
    cfg.apiSecret = "test-secret";
    cfg.restBaseUrl = "http://127.0.0.1:" + std::to_string(port);
    cfg.proxyUrl.clear();
    cfg.proxyUrlExplicit = true;
    cfg.maxRetries = 0;
    cfg.restTimeoutMs = 400;
    return cfg;
}

/// Captures the formatted payload + level of every record reaching the
/// "exchange" logger while a test runs.
class CaptureSink : public spdlog::sinks::base_sink<std::mutex>
{
  public:
    struct Entry
    {
        spdlog::level::level_enum level = spdlog::level::info;
        std::string message;
    };

    std::vector<Entry> entries() const
    {
        std::lock_guard lock(m_entriesMutex);
        return m_entries;
    }

  protected:
    void sink_it_(const spdlog::details::log_msg &msg) override
    {
        std::lock_guard lock(m_entriesMutex);
        m_entries.push_back(Entry{
            msg.level,
            std::string(msg.payload.data(), msg.payload.size()),
        });
    }
    void flush_() override {}

  private:
    mutable std::mutex m_entriesMutex;
    std::vector<Entry> m_entries;
};

class GateRestClientLogTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_logger = pulse::logging::Logger::get("exchange");
        m_previousLevel = m_logger->level();
        // Let DEBUG pass the logger's own filter; existing sinks keep their
        // own levels, so only CaptureSink sees DEBUG records.
        m_logger->set_level(spdlog::level::debug);
        m_sink = std::make_shared<CaptureSink>();
        m_sink->set_level(spdlog::level::trace);
        m_logger->sinks().push_back(m_sink);
    }

    void TearDown() override
    {
        if (m_logger && m_sink)
        {
            auto &sinks = m_logger->sinks();
            std::erase(sinks, m_sink);
        }
        if (m_logger)
        {
            m_logger->set_level(m_previousLevel);
        }
        m_sink.reset();
        m_logger.reset();
    }

    /// Records at WARN or above: what a default-level operator sees.
    std::vector<CaptureSink::Entry> visibleEntries() const
    {
        std::vector<CaptureSink::Entry> out;
        for (const auto &entry : m_sink->entries())
        {
            if (entry.level >= spdlog::level::warn)
            {
                out.push_back(entry);
            }
        }
        return out;
    }

    std::vector<CaptureSink::Entry> entriesWith(const std::string &needle) const
    {
        std::vector<CaptureSink::Entry> out;
        for (const auto &entry : m_sink->entries())
        {
            if (entry.message.find(needle) != std::string::npos)
            {
                out.push_back(entry);
            }
        }
        return out;
    }

    std::shared_ptr<spdlog::logger> m_logger;
    std::shared_ptr<CaptureSink> m_sink;
    spdlog::level::level_enum m_previousLevel{ spdlog::level::info };
};

} // namespace

TEST(GateRestClientStaleConnectionTest, RetryAfterTimeoutUsesFreshConnection)
{
    pulse::test::H2cMockServer server;
    server.setStallAfterFirstResponseOnFirstConnection(true);

    GateRestClient client(
        makeLoopbackConfig(server), MarketType::Cfd,
        /*http2_prior_knowledge=*/true);

    // 1. Warm keep-alive HTTP/2 connection #1.
    const auto first = client.getCfdAssets();
    ASSERT_TRUE(ok(first)) << error(first).message;
    ASSERT_EQ(1, server.acceptedConnections());
    ASSERT_EQ(1, server.requestsSeen());

    // 2. The next stream reuses #1 and stalls (blackholed proxy tunnel).
    //    Its retry must open connection #2 instead of timing out on #1.
    const auto recovered = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_TRUE(ok(recovered)) << error(recovered).message;
    EXPECT_EQ(2, server.acceptedConnections());
    EXPECT_EQ(3, server.requestsSeen());

    // 3. A successful recovery leaves the handle healthy: the following read
    //    reuses connection #2 (normal keep-alive behaviour is preserved).
    const auto after = client.getCfdAssets();
    ASSERT_TRUE(ok(after)) << error(after).message;
    EXPECT_EQ(2, server.acceptedConnections());
    EXPECT_EQ(4, server.requestsSeen());
}

TEST(GateRestClientStaleConnectionTest,
     SingleAttemptTimeoutForcesNextRequestFresh)
{
    pulse::test::H2cMockServer server;
    server.setStallAfterFirstResponseOnFirstConnection(true);

    GateRestClient client(
        makeLoopbackConfig(server), MarketType::Cfd,
        /*http2_prior_knowledge=*/true);

    // 1. Warm keep-alive HTTP/2 connection #1.
    const auto first = client.getCfdAssets();
    ASSERT_TRUE(ok(first)) << error(first).message;
    ASSERT_EQ(1, server.acceptedConnections());
    ASSERT_EQ(1, server.requestsSeen());

    // 2. One bounded attempt times out on the dead connection; no retry is
    //    allowed here, but the transport failure must poison the cached
    //    connection for the next request.
    const auto failed = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastSingleAttemptPolicy());
    EXPECT_FALSE(ok(failed));
    EXPECT_EQ(1, server.acceptedConnections());
    EXPECT_EQ(2, server.requestsSeen());

    // 3. The next request must start on a fresh connection #2 and succeed.
    const auto next = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "", fastSingleAttemptPolicy());
    ASSERT_TRUE(ok(next)) << error(next).message;
    EXPECT_EQ(2, server.acceptedConnections());
    EXPECT_EQ(3, server.requestsSeen());
}

TEST_F(GateRestClientLogTest,
       TransportRetryThenSuccessIsSilentAtWarnLevel)
{
    pulse::test::H2cMockServer server;
    server.setStallAfterFirstResponseOnFirstConnection(true);

    GateRestClient client(
        makeLoopbackConfig(server), MarketType::Cfd,
        /*http2_prior_knowledge=*/true);

    // Warm connection #1 (first response served normally).
    const auto first = client.getCfdAssets();
    ASSERT_TRUE(ok(first)) << error(first).message;

    // The next stream stalls on #1 (transport timeout), the retry opens a
    // fresh connection #2 and succeeds: failing-then-succeeding stub
    // transport with no exchange endpoint involved.
    const auto recovered = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_TRUE(ok(recovered)) << error(recovered).message;
    EXPECT_EQ(2, server.acceptedConnections());

    // The per-attempt retry must be DEBUG only: nothing is visible at WARN+.
    EXPECT_TRUE(visibleEntries().empty());
    const auto retry_logs = entriesWith("retrying in");
    ASSERT_EQ(1u, retry_logs.size());
    EXPECT_EQ(spdlog::level::debug, retry_logs[0].level);
    EXPECT_NE(std::string::npos,
              retry_logs[0].message.find("attempt 1/2 failed"));
}

TEST_F(GateRestClientLogTest,
       TransportFailureRetryIsDebugAndFailureLogsSingleError)
{
    // Nothing listens on this loopback port, so every attempt fails at the
    // transport layer (ECONNREFUSED -> curl error, status_code = 0).
    GateRestClient client(makeClosedPortConfig(), MarketType::Cfd);

    const auto failed = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_FALSE(ok(failed));
    EXPECT_EQ(ErrorCode::NetworkDisconnected, error(failed).code);

    // One failed request = exactly one visible line: the final ERROR. The
    // per-attempt "attempt 1/2 ... retrying in 10ms" record is DEBUG only.
    const auto visible = visibleEntries();
    ASSERT_EQ(1u, visible.size());
    EXPECT_EQ(spdlog::level::err, visible[0].level);
    EXPECT_NE(std::string::npos,
              visible[0].message.find(
                  "GET /api/v4/tradfi/users/assets failed after"));
    EXPECT_NE(std::string::npos, visible[0].message.find("curl error"));

    const auto retry_logs = entriesWith("retrying in");
    ASSERT_EQ(1u, retry_logs.size());
    EXPECT_EQ(spdlog::level::debug, retry_logs[0].level);
    EXPECT_NE(std::string::npos,
              retry_logs[0].message.find("attempt 1/2 failed"));
    EXPECT_NE(std::string::npos,
              retry_logs[0].message.find("retrying in 10ms"));

    // A second failed request adds exactly one more visible ERROR: visible
    // line count grows per failure, never per attempt.
    const auto failed_again = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_FALSE(ok(failed_again));
    EXPECT_EQ(2u, visibleEntries().size());
    EXPECT_EQ(2u, entriesWith("retrying in").size());
}

TEST_F(GateRestClientLogTest,
       HttpRetryIsDebugAndFinalHttpFailureKeepsOneVisibleWarning)
{
    pulse::test::HttpMockServer server;
    std::atomic<int> request_count{ 0 };
    std::atomic<bool> always_fail{ false };
    server.setHandler([&request_count, &always_fail](
                          const pulse::test::HttpMockRequest &)
        {
            if (always_fail.load() || 0 == request_count.fetch_add(1))
            {
                return pulse::test::HttpMockResponse{ 503, "{}" };
            }
            return pulse::test::HttpMockResponse{ 200, R"({"data":{}})" };
        });

    GateRestClient client(makeLoopbackConfig(server), MarketType::Cfd);

    // 1. Retryable 503 followed by 200: success path is unchanged and the
    //    retried attempt is DEBUG only, so nothing is visible at WARN+.
    const auto result = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_TRUE(ok(result)) << error(result).message;
    EXPECT_EQ(2, request_count.load());
    EXPECT_TRUE(visibleEntries().empty());
    auto retry_logs = entriesWith("retrying in");
    ASSERT_EQ(1u, retry_logs.size());
    EXPECT_EQ(spdlog::level::debug, retry_logs[0].level);
    EXPECT_NE(std::string::npos, retry_logs[0].message.find("status=503"));

    // 2. Both attempts fail with 503: the final HTTP failure stays a single
    //    visible WARN (not one per attempt), and the retry detail stays DEBUG.
    always_fail.store(true);
    const auto failed = client.request(
        "GET", "/api/v4/tradfi/users/assets", "", "",
        fastTwoAttemptPolicy());
    ASSERT_FALSE(ok(failed));
    EXPECT_EQ(ErrorCode::HttpError, error(failed).code);
    const auto visible = visibleEntries();
    ASSERT_EQ(1u, visible.size());
    EXPECT_EQ(spdlog::level::warn, visible[0].level);
    EXPECT_NE(std::string::npos, visible[0].message.find("HTTP 503"));
    retry_logs = entriesWith("retrying in");
    ASSERT_EQ(2u, retry_logs.size());
    EXPECT_EQ(spdlog::level::debug, retry_logs.back().level);
}
