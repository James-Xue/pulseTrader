// test_market_feed_stats.cpp — Unit tests for MarketFeed event counters (Layer 3)

#include "market/MarketFeed.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace pulse;
using namespace pulse::market;

// ---------------------------------------------------------------------------
// FeedStats struct — initialization contract
// ---------------------------------------------------------------------------

TEST(MarketFeedStats, DefaultInitialization)
{
    // A value-initialized FeedStats must have all counters at zero.
    FeedStats stats{};
    EXPECT_EQ(0u, stats.ticker_count);
    EXPECT_EQ(0u, stats.orderbook_count);
    EXPECT_EQ(0u, stats.kline_count);
}

TEST(MarketFeedStats, AggregateInitialization)
{
    // FeedStats supports aggregate initialization with designated initializers.
    FeedStats stats{ .ticker_count = 100, .orderbook_count = 50, .kline_count = 25 };
    EXPECT_EQ(100u, stats.ticker_count);
    EXPECT_EQ(50u, stats.orderbook_count);
    EXPECT_EQ(25u, stats.kline_count);
}

// ---------------------------------------------------------------------------
// Atomic counter pattern — thread-safety under concurrent increment
// ---------------------------------------------------------------------------

TEST(MarketFeedStats, ConcurrentIncrement)
{
    // Simulate the same access pattern as MarketFeed callbacks:
    // multiple threads incrementing a relaxed atomic counter.
    // This validates the counter pattern itself (lock xadd on x86).
    std::atomic<std::uint64_t> counter{ 0 };

    constexpr int kThreadCount         = 4;
    constexpr int kIncrementsPerThread = 10000;

    std::vector<std::jthread> threads;
    threads.reserve(kThreadCount);

    for (int i = 0; i < kThreadCount; ++i)
    {
        threads.emplace_back([&counter]()
        {
            for (int j = 0; j < kIncrementsPerThread; ++j)
            {
                counter.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // jthread destructor joins — all threads complete before we read.
    threads.clear();

    EXPECT_EQ(static_cast<std::uint64_t>(kThreadCount * kIncrementsPerThread),
              counter.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------------
// FeedStats delta computation — the pattern used by logSystemHeartbeat
// ---------------------------------------------------------------------------

TEST(MarketFeedStats, DeltaComputation)
{
    // Verify the delta math used by the heartbeat logger.
    FeedStats prev{ .ticker_count = 1000, .orderbook_count = 500, .kline_count = 100 };
    FeedStats cur { .ticker_count = 7000, .orderbook_count = 5300, .kline_count = 700 };

    const auto tick_delta  = cur.ticker_count    - prev.ticker_count;
    const auto ob_delta    = cur.orderbook_count - prev.orderbook_count;
    const auto kline_delta = cur.kline_count     - prev.kline_count;

    // 6000 ticks, 4800 orderbook updates, 600 klines over 60 seconds.
    EXPECT_EQ(6000u, tick_delta);
    EXPECT_EQ(4800u, ob_delta);
    EXPECT_EQ(600u,  kline_delta);

    // Rate computation (events per second).
    constexpr double kIntervalSec = 60.0;
    EXPECT_DOUBLE_EQ(100.0, tick_delta / kIntervalSec);
    EXPECT_DOUBLE_EQ(80.0,  ob_delta / kIntervalSec);
    EXPECT_DOUBLE_EQ(10.0,  kline_delta / kIntervalSec);
}

TEST(MarketFeedStats, DeltaComputationZeroActivity)
{
    // When no events occur, delta is zero — no division-by-zero or NaN.
    FeedStats prev{ .ticker_count = 500, .orderbook_count = 200, .kline_count = 50 };
    FeedStats cur  = prev; // No change.

    const auto tick_delta  = cur.ticker_count    - prev.ticker_count;
    const auto ob_delta    = cur.orderbook_count - prev.orderbook_count;
    const auto kline_delta = cur.kline_count     - prev.kline_count;

    EXPECT_EQ(0u, tick_delta);
    EXPECT_EQ(0u, ob_delta);
    EXPECT_EQ(0u, kline_delta);

    constexpr double kIntervalSec = 60.0;
    EXPECT_DOUBLE_EQ(0.0, tick_delta / kIntervalSec);
    EXPECT_DOUBLE_EQ(0.0, ob_delta / kIntervalSec);
    EXPECT_DOUBLE_EQ(0.0, kline_delta / kIntervalSec);
}

// ---------------------------------------------------------------------------
// Kline JSON format — symbol extraction differences between spot and futures
//
// These tests validate the JSON structure assumptions used by
// MarketFeed::onKlineUpdate(). The symbol field location differs:
//   Spot:    full_frame["currency_pair"] = "BTC_USDT"
//   Futures: result["n"] = "BTC_USDT"
// ---------------------------------------------------------------------------

TEST(MarketFeedStats, SpotKlineFrameHasCurrencyPairInOuterFrame)
{
    // Spot kline frame: symbol is in the outer frame as "currency_pair".
    // The result object does NOT contain the contract name in "n" — it's the interval.
    const nlohmann::json frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "spot.candlesticks",
        "event": "update",
        "result": { "t": 1542162480, "o": "6350.1", "c": "6350.2", "h": "6350.2", "l": "6350.1", "v": "120", "n": "1m", "a": "762012" },
        "currency_pair": "BTC_USDT"
    })");

    const auto &result = frame["result"];

    // Spot: symbol comes from outer frame.
    EXPECT_TRUE(frame.contains("currency_pair"));
    EXPECT_EQ("BTC_USDT", frame["currency_pair"].get<std::string>());

    // In spot, result["n"] is the interval, NOT the contract name.
    EXPECT_TRUE(result.contains("n"));
    EXPECT_EQ("1m", result["n"].get<std::string>());
}

TEST(MarketFeedStats, FuturesKlineFrameCarriesSymbolInIntervalField)
{
    // Futures kline frame (probed 08-21): NEITHER the outer frame NOR a
    // "contract" field carries the symbol — the contract rides in "n" as
    // "<interval>_<contract>" (e.g. "1m_ETH_USDT"). The 08-21 bug: the
    // parser never looked there, so every futures kline fell into the first
    // subscribed symbol's buffer.
    const nlohmann::json frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "futures.candlesticks",
        "event": "update",
        "result": [ { "t": 1542162480, "o": "6350.1", "c": "6350.2", "h": "6350.2", "l": "6350.1", "v": 120, "n": "1m_ETH_USDT", "w": false } ]
    })");

    const auto &result = frame["result"];

    // Futures: outer frame has NO symbol fields, element has NO "contract".
    EXPECT_FALSE(frame.contains("currency_pair"));
    EXPECT_FALSE(frame.contains("contract"));
    EXPECT_FALSE(result[0].contains("contract"));

    // "n" = "<interval>_<contract>" — the parser strips the "1m_" prefix.
    EXPECT_EQ("1m_ETH_USDT", result[0]["n"].get<std::string>());
}

TEST(MarketFeedStats, FuturesKlineSubscriptionPerSymbol)
{
    // Gate.io parses the candlesticks payload positionally as
    // [interval, timezone, contract] — batching multiple symbols in one
    // payload puts the second symbol into the timezone slot ("invalid
    // timezone provided: <symbol>", 2026-08-18 regression with SNDK_USDT).
    // Subscribe per symbol with exactly two elements.
    const std::vector<std::string> symbols = { "BTC_USDT", "SNDK_USDT" };

    for (const auto &symbol : symbols)
    {
        const std::vector<std::string> payload = { "1m", symbol };
        ASSERT_EQ(2u, payload.size());
        EXPECT_EQ("1m",      payload[0]); // Interval first.
        EXPECT_EQ(symbol,   payload[1]);
    }
}

// ---------------------------------------------------------------------------
// M15: TradFi CFD feed parsers (pure static functions, no network)
// ---------------------------------------------------------------------------

TEST(MarketFeedCfd, ParseCfdTicker)
{
    // Probe-verified shape (2026-08-15): strings under data.
    const nlohmann::json ticker = {
        { "last_price", "4376.45" },
        { "bid_price", "4376.35" },
        { "ask_price", "4376.55" },
        { "price_change", "0.58" },
        { "status", "open" },
    };

    const auto parsed = MarketFeed::parseCfdTicker(ticker, "XAUUSD");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ("XAUUSD", parsed->symbol);
    EXPECT_DOUBLE_EQ(4376.45, parsed->last);
    EXPECT_DOUBLE_EQ(4376.35, parsed->bid);
    EXPECT_DOUBLE_EQ(4376.55, parsed->ask);
    EXPECT_DOUBLE_EQ(0.58, parsed->change_pct);
    EXPECT_DOUBLE_EQ(0.0, parsed->volume_24h); // no volume in TradFi tickers
}

TEST(MarketFeedCfd, ParseCfdTickerRejectsMissingLast)
{
    EXPECT_FALSE(MarketFeed::parseCfdTicker(
                     nlohmann::json{ { "bid_price", "4376.35" } }, "XAUUSD")
                     .has_value());
    EXPECT_FALSE(MarketFeed::parseCfdTicker(
                     nlohmann::json{ { "last_price", "0" } }, "XAUUSD")
                     .has_value());
}

TEST(MarketFeedCfd, ParseCfdKline)
{
    // Probe-verified shape: {o,h,l,c,t} with t in Unix seconds.
    const nlohmann::json candle = {
        { "o", "4375.88" },
        { "h", "4375.91" },
        { "l", "4375.40" },
        { "c", "4375.62" },
        { "t", 1786740960 },
    };

    const auto parsed = MarketFeed::parseCfdKline(candle);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(1786740960LL * 1000, parsed->open_time);
    EXPECT_EQ(1786740960LL * 1000 + 60000, parsed->close_time);
    EXPECT_DOUBLE_EQ(4375.88, parsed->open);
    EXPECT_DOUBLE_EQ(4375.91, parsed->high);
    EXPECT_DOUBLE_EQ(4375.40, parsed->low);
    EXPECT_DOUBLE_EQ(4375.62, parsed->close);
    EXPECT_DOUBLE_EQ(0.0, parsed->volume); // no volume field
    EXPECT_TRUE(parsed->closed);
}

TEST(MarketFeedCfd, ParseCfdKlineRejectsMissingFields)
{
    EXPECT_FALSE(MarketFeed::parseCfdKline(
                     nlohmann::json{ { "o", "1" }, { "h", "2" } })
                     .has_value());
}

// ---------------------------------------------------------------------------
// Kline finality anchor
// ---------------------------------------------------------------------------

TEST(MarketFeedStats, LastKlineFetchStartsEmpty)
{
    // Consumers (the gold trader's SuperTrend leg) must not trust any bar
    // until the first successful fetch has been recorded.
    exchange::GateRestClient rest{ ExchangeConfig{}, MarketType::Cfd };
    MarketFeed feed{ nullptr, rest, MarketType::Cfd };
    EXPECT_FALSE(feed.lastKlineFetchMs("XAUUSD").has_value());
}

// ---------------------------------------------------------------------------
// Thread-safe per-symbol K-line buffer map (lazy insert race)
// ---------------------------------------------------------------------------

TEST(MarketFeedThreadSafety, GetKlineBufferReferenceStableAcrossLazyInserts)
{
    exchange::GateRestClient rest{ ExchangeConfig{}, MarketType::Cfd };
    MarketFeed feed{ nullptr, rest, MarketType::Cfd };

    auto &xau = feed.getKlineBuffer("XAUUSD");
    Kline k;
    k.open_time = 1000;
    k.close_time = 61000;
    k.open = 4000.0;
    k.high = 4001.0;
    k.low = 3999.0;
    k.close = 4000.0;
    k.closed = true;
    ASSERT_TRUE(xau.updateOrPush(k));

    for (int i = 0; i < 1000; ++i)
    {
        (void)feed.getKlineBuffer("SYM_" + std::to_string(i));
    }

    EXPECT_EQ(&xau, &feed.getKlineBuffer("XAUUSD"));
    const auto latest = xau.latest();
    ASSERT_TRUE(latest.has_value());
    EXPECT_DOUBLE_EQ(4000.0, latest->close);
    EXPECT_EQ(nullptr, feed.findKlineBuffer("UNKNOWN"));
}

TEST(MarketFeedThreadSafety, FindKlineBufferDoesNotInsert)
{
    exchange::GateRestClient rest{ ExchangeConfig{}, MarketType::Cfd };
    MarketFeed feed{ nullptr, rest, MarketType::Cfd };

    EXPECT_EQ(nullptr, feed.findKlineBuffer("BTC_USDT"));
    EXPECT_EQ(nullptr, feed.findKlineBuffer("BTC_USDT"));

    auto &created = feed.getKlineBuffer("BTC_USDT");
    EXPECT_EQ(&created, feed.findKlineBuffer("BTC_USDT"));
}

TEST(MarketFeedThreadSafety, ConcurrentLazyCreationKeepsExistingData)
{
    exchange::GateRestClient rest{ ExchangeConfig{}, MarketType::Cfd };
    MarketFeed feed{ nullptr, rest, MarketType::Cfd };

    auto &xau = feed.getKlineBuffer("XAUUSD");
    Kline k;
    k.open_time = 1000;
    k.close_time = 61000;
    k.open = 4000.0;
    k.high = 4001.0;
    k.low = 3999.0;
    k.close = 4000.0;
    k.closed = true;
    ASSERT_TRUE(xau.updateOrPush(k));

    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back([&feed, t]()
        {
            for (int i = 0; i < 250; ++i)
            {
                (void)feed.getKlineBuffer(
                    "SYM_" + std::to_string(t * 1000 + i));
            }
        });
    }
    for (int t = 0; t < 2; ++t)
    {
        threads.emplace_back([&feed]()
        {
            for (int i = 0; i < 500; ++i)
            {
                const auto snap =
                    feed.getKlineBuffer("XAUUSD").snapshot(10);
                (void)snap;
            }
        });
    }
    threads.clear(); // jthread joins

    const auto latest = feed.getKlineBuffer("XAUUSD").latest();
    ASSERT_TRUE(latest.has_value());
    EXPECT_DOUBLE_EQ(4000.0, latest->close);
}
