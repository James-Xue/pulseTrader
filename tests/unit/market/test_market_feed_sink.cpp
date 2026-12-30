// test_market_feed_sink.cpp — MarketDataSink dispatch tests (M18)
//
// Exercises the MarketFeed → MarketDataSink plumbing via the public
// onTickerUpdate/onKlineUpdate seams (no live WebSocket needed).

#include "market/MarketDataSink.hpp"
#include "market/MarketFeed.hpp"

#include "logging/Logger.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/callback_sink.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::market;

namespace
{

// ---------------------------------------------------------------------------
// RecordingSink — collects every event the feed dispatches.
// ---------------------------------------------------------------------------
class RecordingSink : public MarketDataSink
{
  public:
    void onTicker(const Symbol &symbol, MarketType market_type,
                  const Ticker &ticker) override
    {
        tickers.push_back({ symbol, market_type, ticker });
    }

    void onKline(const Symbol &symbol, MarketType market_type,
                 const Kline &kline) override
    {
        klines.push_back({ symbol, market_type, kline });
    }

    struct TickerEvent
    {
        std::string symbol;
        MarketType market_type;
        Ticker ticker;
    };
    struct KlineEvent
    {
        std::string symbol;
        MarketType market_type;
        Kline kline;
    };

    std::vector<TickerEvent> tickers;
    std::vector<KlineEvent> klines;
};

// ---------------------------------------------------------------------------
// Helpers — feed construction (no network I/O in ctor; start() is never
// called here, so the REST client is never actually used).
// ---------------------------------------------------------------------------

struct FeedHarness
{
    exchange::GateRestClient rest;
    MarketFeed feed;

    explicit FeedHarness(MarketType market_type)
        : rest{ ExchangeConfig{}, market_type }
        , feed{ nullptr, rest, market_type }
    {
    }
};

// ---------------------------------------------------------------------------
// LogCapture — records messages from the shared "market" logger.
//
// start() logs whether symbol metadata was loaded, skipped or failed; the
// unit test asserts on those operator-visible records without touching files.
// ---------------------------------------------------------------------------
class LogCapture
{
  public:
    struct Message
    {
        spdlog::level::level_enum level;
        std::string text;
    };

    LogCapture()
        : m_logger(pulse::logging::Logger::get("market"))
    {
        m_sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
            [this](const spdlog::details::log_msg &msg)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_messages.push_back(
                    { msg.level, std::string(msg.payload.data(), msg.payload.size()) });
            });
        m_logger->sinks().push_back(m_sink);
    }

    ~LogCapture()
    {
        auto &sinks = m_logger->sinks();
        const auto it = std::find(sinks.begin(), sinks.end(), m_sink);
        if (it != sinks.end())
        {
            sinks.erase(it);
        }
    }

    LogCapture(const LogCapture &) = delete;
    LogCapture &operator=(const LogCapture &) = delete;

    [[nodiscard]] bool has(spdlog::level::level_enum level, const std::string &needle) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::any_of(m_messages.begin(), m_messages.end(),
                           [&](const Message &m)
                           {
                               return m.level == level
                                      && m.text.find(needle) != std::string::npos;
                           });
    }

  private:
    std::shared_ptr<spdlog::logger> m_logger;
    std::shared_ptr<spdlog::sinks::callback_sink_mt> m_sink;
    mutable std::mutex m_mutex;
    std::vector<Message> m_messages;
};

} // anonymous namespace

// ---------------------------------------------------------------------------
// Ticker dispatch
// ---------------------------------------------------------------------------

TEST(MarketFeedSink, SpotTickerDispatchedToSink)
{
    FeedHarness harness{ MarketType::Spot };
    auto &feed = harness.feed;
    RecordingSink sink;
    feed.setMarketDataSink(&sink);

    // Spot ticker: result is an OBJECT with "currency_pair".
    const nlohmann::json frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "spot.tickers",
        "event": "update",
        "result": {
            "currency_pair": "BTC_USDT",
            "last": "50000.5",
            "highest_bid": "49999.0",
            "lowest_ask": "50001.0",
            "base_volume": "1234.56",
            "change_percentage": "0.58"
        }
    })");

    feed.onTickerUpdate(frame["result"], frame);

    ASSERT_EQ(1u, sink.tickers.size());
    const auto &ev = sink.tickers[0];
    EXPECT_EQ("BTC_USDT", ev.symbol);
    EXPECT_EQ(MarketType::Spot, ev.market_type);
    EXPECT_DOUBLE_EQ(50000.5, ev.ticker.last);
    EXPECT_DOUBLE_EQ(49999.0, ev.ticker.bid);
    EXPECT_DOUBLE_EQ(50001.0, ev.ticker.ask);
    EXPECT_DOUBLE_EQ(1234.56, ev.ticker.volume_24h);
    EXPECT_GT(ev.ticker.timestamp, 0); // Stamped with nowMs().
    EXPECT_EQ(0u, sink.klines.size());
}

TEST(MarketFeedSink, FuturesTickerArrayDispatched)
{
    FeedHarness harness{ MarketType::Futures };
    auto &feed = harness.feed;
    RecordingSink sink;
    feed.setMarketDataSink(&sink);

    // Futures ticker: result is an ARRAY with one element carrying "contract".
    const nlohmann::json frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "futures.tickers",
        "event": "update",
        "result": [{
            "contract": "BTC_USDT",
            "last": "50000.5",
            "mark_price": "50001.2",
            "index_price": "50000.9",
            "funding_rate": "0.0001",
            "volume_24h": "1000",
            "change_percentage": "-0.42"
        }]
    })");

    feed.onTickerUpdate(frame["result"], frame);

    ASSERT_EQ(1u, sink.tickers.size());
    const auto &ev = sink.tickers[0];
    EXPECT_EQ("BTC_USDT", ev.symbol);
    EXPECT_EQ(MarketType::Futures, ev.market_type);
    EXPECT_DOUBLE_EQ(50000.5, ev.ticker.last);
    EXPECT_DOUBLE_EQ(50001.2, ev.ticker.mark_price);
    EXPECT_DOUBLE_EQ(50000.9, ev.ticker.index_price);
    EXPECT_DOUBLE_EQ(0.0001, ev.ticker.funding_rate);
    EXPECT_GT(ev.ticker.timestamp, 0);
}

// ---------------------------------------------------------------------------
// Kline dispatch
// ---------------------------------------------------------------------------

TEST(MarketFeedSink, SpotKlineDispatchedToSink)
{
    FeedHarness harness{ MarketType::Spot };
    auto &feed = harness.feed;
    RecordingSink sink;
    feed.setMarketDataSink(&sink);

    // Spot kline: symbol in the outer frame as "currency_pair".
    const nlohmann::json frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "spot.candlesticks",
        "event": "update",
        "result": { "t": 1542162480, "o": "6350.1", "c": "6350.2",
                    "h": "6350.2", "l": "6350.1", "v": "120", "n": "1m" },
        "currency_pair": "BTC_USDT"
    })");

    feed.onKlineUpdate(frame["result"], frame);

    ASSERT_EQ(1u, sink.klines.size());
    const auto &ev = sink.klines[0];
    EXPECT_EQ("BTC_USDT", ev.symbol);
    EXPECT_EQ(MarketType::Spot, ev.market_type);
    EXPECT_DOUBLE_EQ(6350.1, ev.kline.open);
    EXPECT_DOUBLE_EQ(6350.2, ev.kline.high);
    EXPECT_DOUBLE_EQ(6350.1, ev.kline.low);
    EXPECT_DOUBLE_EQ(6350.2, ev.kline.close);
    EXPECT_DOUBLE_EQ(120.0, ev.kline.volume);
    EXPECT_EQ(0u, sink.tickers.size());
}

TEST(MarketFeedSink, FuturesKlineRoutesToPerSymbolBuffer)
{
    // Futures candlestick pushes carry the contract in "n" as
    // "<interval>_<contract>" (see FuturesKlineFrameCarriesSymbolInInterval
    // Field) — each pushed candle must land in ITS OWN buffer. Regression
    // for the 08-21 bug where every futures kline fell into the first
    // subscribed symbol's buffer.
    FeedHarness harness{ MarketType::Futures };
    auto &feed = harness.feed;

    const nlohmann::json eth_frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "futures.candlesticks",
        "event": "update",
        "result": [ { "t": 1542162480, "o": "6350.1", "c": "6350.2",
                      "h": "6350.2", "l": "6350.1", "v": 120,
                      "n": "1m_ETH_USDT", "w": false } ]
    })");
    const nlohmann::json sndk_frame = nlohmann::json::parse(R"({
        "time": 1542162490,
        "channel": "futures.candlesticks",
        "event": "update",
        "result": [ { "t": 1542162480, "o": "98.1", "c": "98.9",
                      "h": "99.1", "l": "98.0", "v": 120,
                      "n": "1m_SNDK_USDT", "w": false } ]
    })");

    // No fallback symbol passed — the "n" field must route each candle.
    feed.onKlineUpdate(eth_frame["result"], eth_frame);
    feed.onKlineUpdate(sndk_frame["result"], sndk_frame);

    const auto eth = feed.getKlineBuffer("ETH_USDT").snapshot(1);
    const auto sndk = feed.getKlineBuffer("SNDK_USDT").snapshot(1);
    ASSERT_EQ(1u, eth.size());
    ASSERT_EQ(1u, sndk.size());
    EXPECT_DOUBLE_EQ(6350.2, eth[0].close);
    EXPECT_DOUBLE_EQ(98.9, sndk[0].close);

    // No stray candle in the other buffers.
    EXPECT_TRUE(feed.getKlineBuffer("BTC_USDT").snapshot(1).empty());
}

// ---------------------------------------------------------------------------
// Null sink
// ---------------------------------------------------------------------------

TEST(MarketFeedSink, NullSinkIsSafe)
{
    // Default feed has no sink — dispatch must be a silent no-op.
    FeedHarness harness{ MarketType::Spot };
    auto &feed = harness.feed;

    const nlohmann::json ticker_frame = nlohmann::json::parse(R"({
        "result": { "currency_pair": "BTC_USDT", "last": "50000.5",
                    "highest_bid": "49999.0", "lowest_ask": "50001.0",
                    "base_volume": "1234.56", "change_percentage": "0.58" }
    })");
    const nlohmann::json kline_frame = nlohmann::json::parse(R"({
        "result": { "t": 1542162480, "o": "6350.1", "c": "6350.2",
                    "h": "6350.2", "l": "6350.1", "v": "120", "n": "1m" },
        "currency_pair": "BTC_USDT"
    })");

    EXPECT_NO_THROW(feed.onTickerUpdate(ticker_frame["result"], ticker_frame));
    EXPECT_NO_THROW(feed.onKlineUpdate(kline_frame["result"], kline_frame));

    // Counter stats still advance (dispatch is decoupled from caching).
    const auto stats = feed.stats();
    EXPECT_EQ(1u, stats.ticker_count);
    EXPECT_EQ(1u, stats.kline_count);
}

// ---------------------------------------------------------------------------
// CFD REST failure backoff (timeout-storm damping)
// ---------------------------------------------------------------------------

TEST(MarketFeedBackoff, DefaultCapAndBase)
{
    // 10 s cap (not 30 s): worst-case quote-recovery lag stays small while a
    // timeout storm is still cut to ~one failing round per 10 s.
    EXPECT_EQ(10000, MarketFeed::kCfdFailureBackoffCapMs);
    EXPECT_EQ(1000, MarketFeed::kCfdFailureBackoffBaseMs);
}

TEST(MarketFeedBackoff, BackoffSequenceFollowsPow2FromSecondFailure)
{
    // Fewer than two consecutive failures never delay the next poll round.
    EXPECT_EQ(0, MarketFeed::cfdFailureBackoffMs(0));
    EXPECT_EQ(0, MarketFeed::cfdFailureBackoffMs(1));

    // min(2^(n-2) * 1000 ms, 10000 ms) for n = 2, 3, 4, 5, 6, 7.
    EXPECT_EQ(1000, MarketFeed::cfdFailureBackoffMs(2));
    EXPECT_EQ(2000, MarketFeed::cfdFailureBackoffMs(3));
    EXPECT_EQ(4000, MarketFeed::cfdFailureBackoffMs(4));
    EXPECT_EQ(8000, MarketFeed::cfdFailureBackoffMs(5));
    EXPECT_EQ(10000, MarketFeed::cfdFailureBackoffMs(6));
    EXPECT_EQ(10000, MarketFeed::cfdFailureBackoffMs(7));

    // A long outage stays clamped at the cap (no shift overflow / unbounded sleep).
    EXPECT_EQ(10000, MarketFeed::cfdFailureBackoffMs(100));
    EXPECT_EQ(10000, MarketFeed::cfdFailureBackoffMs(1000000));
}

TEST(MarketFeedBackoff, CustomCapAndInvalidInputs)
{
    EXPECT_EQ(500, MarketFeed::cfdFailureBackoffMs(2, 500));
    EXPECT_EQ(500, MarketFeed::cfdFailureBackoffMs(10, 500));
    EXPECT_EQ(0, MarketFeed::cfdFailureBackoffMs(2, 0));
    EXPECT_EQ(0, MarketFeed::cfdFailureBackoffMs(-3));
    // A caller may raise the cap (e.g. 30 s) without changing the ramp.
    EXPECT_EQ(16000, MarketFeed::cfdFailureBackoffMs(6, 30000));
    EXPECT_EQ(30000, MarketFeed::cfdFailureBackoffMs(20, 30000));
}

TEST(MarketFeedBackoff, GateResetsOnSuccess)
{
    MarketFeed::CfdFailureGate gate;
    EXPECT_EQ(0, gate.consecutive_failures);
    EXPECT_EQ(0, gate.backoffMs());

    gate.recordFailure();
    EXPECT_EQ(1, gate.consecutive_failures);
    EXPECT_EQ(0, gate.backoffMs()); // First failure: no backoff yet.

    gate.recordFailure();
    EXPECT_EQ(2, gate.consecutive_failures);
    EXPECT_EQ(1000, gate.backoffMs()); // Second consecutive failure: 1 s.

    gate.recordFailure();
    EXPECT_EQ(2000, gate.backoffMs()); // Third: 2 s.

    // Any successful poll round clears the counter; the next failure starts
    // the ramp again from zero backoff.
    gate.recordSuccess();
    EXPECT_EQ(0, gate.consecutive_failures);
    EXPECT_EQ(0, gate.backoffMs());
    gate.recordFailure();
    EXPECT_EQ(0, gate.backoffMs());
    gate.recordFailure();
    EXPECT_EQ(1000, gate.backoffMs());
    EXPECT_EQ(500, gate.backoffMs(500)); // Cap clamps the 1 s step.
}

// ---------------------------------------------------------------------------
// Symbol metadata load switch (sim/paper stack, requirement #10)
// ---------------------------------------------------------------------------

TEST(MarketFeedSink, SymbolMetadataLoadDisabledSkipsRegistryFetch)
{
    // Explicit switch: load_symbol_metadata=false must skip the
    // SymbolRegistry::loadFromRest() REST attempt entirely — no "Failed to
    // load symbol registry" WARN and no registry fetch. Spot with a null
    // ws_client returns from start() before any WS/poll thread is spawned.
    ExchangeConfig cfg;
    cfg.proxyUrlExplicit = true; // independent of ambient HTTP(S)_PROXY
    // Malformed port: curl rejects the URL before opening any socket, so a
    // regression that still fetches fails fast and visibly (WARN).
    cfg.restBaseUrl = "http://127.0.0.1:bad";
    cfg.maxRetries = 0;
    exchange::GateRestClient rest{ cfg, MarketType::Spot };
    MarketFeed feed{ nullptr, rest, MarketType::Spot, nullptr,
                     /*load_symbol_metadata=*/false };

    LogCapture logs;
    feed.start({ "BTC_USDT" });

    EXPECT_TRUE(logs.has(spdlog::level::info, "Symbol metadata load disabled"));
    EXPECT_FALSE(logs.has(spdlog::level::warn, "Failed to load symbol registry"));
    EXPECT_FALSE(logs.has(spdlog::level::warn, "Failed to fetch currency pairs"));
    EXPECT_EQ(0u, feed.symbolRegistry().size());
}

TEST(MarketFeedSink, SymbolMetadataLoadDefaultStillWarnsOnFetchFailure)
{
    // Default (live/paper) feeds keep loading metadata; a genuine fetch
    // failure must still WARN. Malformed base URL fails before any socket.
    ExchangeConfig cfg;
    cfg.proxyUrlExplicit = true;
    cfg.restBaseUrl = "http://127.0.0.1:bad";
    cfg.maxRetries = 0;
    exchange::GateRestClient rest{ cfg, MarketType::Spot };
    MarketFeed feed{ nullptr, rest, MarketType::Spot }; // default: load enabled

    LogCapture logs;
    feed.start({ "BTC_USDT" });

    EXPECT_FALSE(logs.has(spdlog::level::info, "Symbol metadata load disabled"));
    EXPECT_TRUE(logs.has(spdlog::level::warn, "Failed to fetch currency pairs"));
    EXPECT_TRUE(logs.has(spdlog::level::warn, "Failed to load symbol registry"));
}
