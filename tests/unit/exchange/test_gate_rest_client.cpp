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

#include "core/config.hpp"
#include "exchange/GateRestClient.hpp"
#include "support/H2cMockServer.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

using namespace pulse;
using namespace pulse::exchange;

namespace
{

ExchangeConfig makeLoopbackConfig(
    const pulse::test::H2cMockServer &server,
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
