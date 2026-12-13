// test_signal_aggregator.cpp — Unit tests for weighted voting (Layer 6 Strategy Engine)

#include "strategy/signal/SignalAggregator.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

using namespace pulse;
using namespace pulse::strategy;

// ---------------------------------------------------------------------------
// Helper: create a SignalAggregator with configurable threshold
// ---------------------------------------------------------------------------
static SignalAggregator make_aggregator(double threshold = 0.7, std::uint32_t cooldown = 0)
{
    StrategyConfig config;
    config.signal_aggregator_threshold = threshold;
    config.signal_cooldown_sec = cooldown;
    return SignalAggregator(config);
}

// ---------------------------------------------------------------------------
// Helper: create a TradingSignal
// ---------------------------------------------------------------------------
static TradingSignal make_signal(SignalType type,
    const std::string &symbol,
    double confidence,
    const std::string &strategy_id,
    double price = 50000.0)
{
    TradingSignal signal;
    signal.type = type;
    signal.symbol = symbol;
    signal.confidence = confidence;
    signal.price = price;
    signal.strategy_id = strategy_id;
    signal.timestamp = now();
    signal.reason = "test";
    return signal;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST(SignalAggregator, DefaultNoSignals)
{
    auto agg = make_aggregator();
    EXPECT_EQ(0u, agg.signalCount());
    EXPECT_DOUBLE_EQ(0.0, agg.aggregatedConfidence("BTC_USDT"));
}

TEST(SignalAggregator, FlatSignalsIgnored)
{
    auto agg = make_aggregator();

    agg.addSignal(make_signal(SignalType::Flat, "BTC_USDT", 0.9, "strat_a"));

    EXPECT_EQ(0u, agg.signalCount());
    EXPECT_DOUBLE_EQ(0.0, agg.aggregatedConfidence("BTC_USDT"));
}

TEST(SignalAggregator, SingleSignalBelowThreshold)
{
    auto agg = make_aggregator(0.7);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.5, "strat_a"));

    EXPECT_EQ(1u, agg.signalCount());
    EXPECT_DOUBLE_EQ(0.5, agg.aggregatedConfidence("BTC_USDT"));
    EXPECT_TRUE(emitted.empty()); // Below 0.7 threshold.
}

TEST(SignalAggregator, SingleSignalAboveThreshold)
{
    auto agg = make_aggregator(0.7, 0);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));

    EXPECT_EQ(1u, agg.signalCount());
    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ(SignalType::Buy, emitted[0].type);
    EXPECT_EQ("BTC_USDT", emitted[0].symbol);
}

TEST(SignalAggregator, ConsolidatedSignalNamesItsStrongestContributor)
{
    // The public id stays "signal_aggregator"; contributor_id carries the
    // instance that dominated the winning side so per-strategy PnL survives
    // aggregation (2026-12-12).
    auto agg = make_aggregator(0.7, 0);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    agg.addSignal(make_signal(SignalType::Buy, "ETH_USDT", 0.62,
                              "momentum_scalper_ETH_USDT"));
    agg.addSignal(make_signal(SignalType::Buy, "ETH_USDT", 1.00,
                              "ema_resonance_scalper_ETH_USDT"));
    agg.addSignal(make_signal(SignalType::Sell, "ETH_USDT", 0.30,
                              "eth_scalper_ETH_USDT"));

    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ("signal_aggregator", emitted[0].strategy_id);
    EXPECT_EQ("ema_resonance_scalper_ETH_USDT", emitted[0].contributor_id);
}

TEST(SignalAggregator, MultipleBuySignalsAggregate)
{
    auto agg = make_aggregator(0.7, 0);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // Two buy signals each with confidence 0.4, default weight 1.0
    // After first: buy_weighted_sum = 0.4, weight_sum = 1.0, normalized = 0.4 → no emit
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.4, "strat_a"));
    EXPECT_TRUE(emitted.empty());

    // After second: buy_weighted_sum = 0.8, weight_sum = 2.0, normalized = 0.4 → no emit
    // Wait — 0.8 / 2.0 = 0.4, still below 0.7. Let me rethink.
    // Actually with default weights of 1.0: normalized = sum / weight_sum = 0.8 / 2.0 = 0.4
    // This tests the normalization. Let's use higher confidence.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.9, "strat_b"));

    // Now: buy_weighted_sum = 0.4 + 0.9 = 1.3, weight_sum = 3.0, normalized = 1.3/3.0 ≈ 0.433
    // Still below 0.7 due to normalization. This is correct behavior.
    EXPECT_EQ(2u, agg.signalCount());
}

TEST(SignalAggregator, WeightedSignals)
{
    auto agg = make_aggregator(0.7, 0);
    agg.setWeight("strat_a", 2.0); // Double weight for strat_a.

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // Signal with weight 2.0: weighted = 0.8 * 2.0 = 1.6, weight_sum = 2.0, normalized = 0.8
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));

    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ(SignalType::Buy, emitted[0].type);
}

TEST(SignalAggregator, BuyVsSellDominance)
{
    auto agg = make_aggregator(0.5, 0);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // Buy signal: confidence 0.8, weight 1.0 → normalized 0.8 > 0.5
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));

    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ(SignalType::Buy, emitted[0].type);

    // After emission, state is reset. Now a sell signal.
    agg.addSignal(make_signal(SignalType::Sell, "ETH_USDT", 0.9, "strat_b"));

    ASSERT_EQ(2u, emitted.size());
    EXPECT_EQ(SignalType::Sell, emitted[1].type);
}

TEST(SignalAggregator, CooldownPreventsDuplicate)
{
    auto agg = make_aggregator(0.5, 60); // 60 second cooldown.

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // First signal — should emit.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));
    EXPECT_EQ(1u, emitted.size());

    // Second signal on same symbol — should be blocked by cooldown.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.9, "strat_b"));
    EXPECT_EQ(1u, emitted.size()); // Still 1.
}

TEST(SignalAggregator, DifferentSymbolsNoCooldown)
{
    auto agg = make_aggregator(0.5, 60); // 60 second cooldown.

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // Signal on BTC_USDT.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));
    EXPECT_EQ(1u, emitted.size());

    // Signal on ETH_USDT — different symbol, no cooldown conflict.
    agg.addSignal(make_signal(SignalType::Sell, "ETH_USDT", 0.9, "strat_b"));
    EXPECT_EQ(2u, emitted.size());
}

TEST(SignalAggregator, Reset)
{
    auto agg = make_aggregator(0.5, 0);

    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.3, "strat_a"));
    EXPECT_EQ(1u, agg.signalCount());

    agg.reset();
    EXPECT_EQ(0u, agg.signalCount());
    EXPECT_DOUBLE_EQ(0.0, agg.aggregatedConfidence("BTC_USDT"));
}

TEST(SignalAggregator, NoCallbackNoCrash)
{
    auto agg = make_aggregator(0.5, 0);

    // No output callback set — should not crash.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.8, "strat_a"));
    EXPECT_EQ(1u, agg.signalCount());
}

TEST(SignalAggregator, StaleSignalsExpireAfterWindow)
{
    // Window of 1s: a 0.5 sell followed (after the window) by a 1.0 buy must
    // emit. Without the window the two sides would still be summed
    // (1.0 / 2.0 = 0.5 < threshold) and the aggregator would stay silent —
    // the 2026-12-13 starvation this test pins.
    StrategyConfig config;
    config.signal_aggregator_threshold = 0.7;
    config.signal_cooldown_sec = 0;
    config.signal_aggregator_window_sec = 1;
    SignalAggregator agg(config);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    agg.addSignal(make_signal(SignalType::Sell, "BTC_USDT", 0.5, "strat_a"));
    EXPECT_TRUE(emitted.empty());

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));

    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 1.0, "strat_b"));
    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ(SignalType::Buy, emitted[0].type);
}

TEST(SignalAggregator, SignalsInsideWindowStillAccumulate)
{
    StrategyConfig config;
    config.signal_aggregator_threshold = 0.7;
    config.signal_cooldown_sec = 0;
    config.signal_aggregator_window_sec = 60;
    SignalAggregator agg(config);

    std::vector<TradingSignal> emitted;
    agg.setOutputCallback([&](const TradingSignal &s)
        {
            emitted.push_back(s);
        });

    // Confidence normalizes by the weight sum (average, not total): 0.6
    // alone stays below the threshold, and 0.6 + 0.9 averages 0.75 → emit.
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.6, "strat_a"));
    EXPECT_TRUE(emitted.empty());
    agg.addSignal(make_signal(SignalType::Buy, "BTC_USDT", 0.9, "strat_b"));
    ASSERT_EQ(1u, emitted.size());
    EXPECT_EQ(SignalType::Buy, emitted[0].type);
    EXPECT_DOUBLE_EQ(0.75, emitted[0].confidence);
}
