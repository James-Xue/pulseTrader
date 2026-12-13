// test_config_validator.cpp — Unit tests for PulseConfig semantic validation
//
// Each test constructs a PulseConfig directly (no TOML parsing),
// mutates one field to an invalid value, and asserts the correct error.

#include "core/config_validator.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace pulse
{
namespace
{

// Helper: build a minimal valid PulseConfig for mutation in tests.
PulseConfig valid_config()
{
    PulseConfig cfg;
    cfg.symbols = {"BTC_USDT"};
    cfg.exchange.apiKey = "test_key";
    cfg.exchange.apiSecret = "test_secret";

    // Disable AI by default so tests that don't exercise AI pass cleanly.
    cfg.ai.heartbeatIntervalSec = 0;

    StrategyInstanceConfig inst;
    inst.name = "momentum_scalper";
    inst.symbol = "BTC_USDT";
    inst.order_quantity = 0.001;
    inst.min_confidence = 0.6;
    cfg.strategy.strategies.push_back(inst);

    return cfg;
}

// ---------------------------------------------------------------------------
// Valid config passes
// ---------------------------------------------------------------------------

TEST(ConfigValidator, AcceptsValidConfig)
{
    auto cfg = valid_config();
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

// ---------------------------------------------------------------------------
// Symbols
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsEmptySymbols)
{
    auto cfg = valid_config();
    cfg.symbols.clear();
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("symbols"));
}

// ---------------------------------------------------------------------------
// Exchange credentials
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsEmptyApiKey)
{
    auto cfg = valid_config();
    cfg.exchange.apiKey = "";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("apiKey"));
}

TEST(ConfigValidator, RejectsEmptyApiSecret)
{
    auto cfg = valid_config();
    cfg.exchange.apiSecret = "";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("apiSecret"));
}

TEST(ConfigValidator, RejectsZeroRestTimeout)
{
    auto cfg = valid_config();
    cfg.exchange.restTimeoutMs = 0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("restTimeoutMs"));
}

// ---------------------------------------------------------------------------
// Risk parameters
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsNegativePositionNotional)
{
    auto cfg = valid_config();
    cfg.risk.maxPositionNotional = -100.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("maxPositionNotional"));
}

TEST(ConfigValidator, RejectsNegativePerMarketPositionNotional)
{
    // Each per-market override must be > 0 when set.
    {
        auto cfg = valid_config();
        cfg.risk.maxPositionNotionalFutures = -1.0;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
        EXPECT_NE(std::string::npos,
                  err.message.find("maxPositionNotionalFutures"));
    }
    {
        auto cfg = valid_config();
        cfg.risk.maxPositionNotionalCfd = 0.0;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
        EXPECT_NE(std::string::npos,
                  err.message.find("maxPositionNotionalCfd"));
    }

    // M22: the free-margin-after-stop floor must be non-negative when set.
    {
        auto cfg = valid_config();
        cfg.risk.minAvailableAfterStopUsd = -1.0;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
        EXPECT_NE(std::string::npos,
                  err.message.find("minAvailableAfterStopUsd"));
    }
    {
        auto cfg = valid_config();
        cfg.risk.maxPositionNotionalSpot = -100.0;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
        EXPECT_NE(std::string::npos,
                  err.message.find("maxPositionNotionalSpot"));
    }
}

TEST(ConfigValidator, RejectsZeroMaxOpenPositions)
{
    auto cfg = valid_config();
    cfg.risk.maxOpenPositions = 0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("maxOpenPositions"));
}

TEST(ConfigValidator, RejectsDailyDrawdownOutOfRange)
{
    {
        auto cfg = valid_config();
        cfg.risk.maxDailyDrawdown = 0.0;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    }
    {
        auto cfg = valid_config();
        cfg.risk.maxDailyDrawdown = 1.5;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    }
}

TEST(ConfigValidator, RejectsDrawdownOutOfRange)
{
    auto cfg = valid_config();
    cfg.risk.maxDrawdown = 2.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("maxDrawdown"));
}

TEST(ConfigValidator, RejectsZeroOrdersPerSec)
{
    auto cfg = valid_config();
    cfg.risk.maxOrdersPerSec = 0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("maxOrdersPerSec"));
}

// ---------------------------------------------------------------------------
// Stop-loss
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsInvalidFixedPct)
{
    auto cfg = valid_config();
    cfg.risk.stop_loss.fixed_pct = 0.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("fixed_pct"));
}

TEST(ConfigValidator, RejectsInvalidTrailingPct)
{
    auto cfg = valid_config();
    cfg.risk.stop_loss.trailing_pct = 0.6;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("trailing_pct"));
}

// ---------------------------------------------------------------------------
// Take-profit
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsTakeProfitSizeMismatch)
{
    auto cfg = valid_config();
    cfg.risk.take_profit.targets_pct = {0.005, 0.01};
    cfg.risk.take_profit.fractions = {0.5};
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("same length"));
}

TEST(ConfigValidator, RejectsTakeProfitFractionSumOverOne)
{
    auto cfg = valid_config();
    cfg.risk.take_profit.fractions = {0.5, 0.5, 0.5};
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("sum"));
}

// ---------------------------------------------------------------------------
// Strategy instances
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsEmptyStrategyList)
{
    auto cfg = valid_config();
    cfg.strategy.strategies.clear();
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("strategy"));
}

TEST(ConfigValidator, AcceptsGoldTraderWithoutStrategies)
{
    // The gold trader is an L7 position supervisor, not a StrategyBase
    // instance: a gold-only deployment is valid.
    auto cfg = valid_config();
    cfg.strategy.strategies.clear();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.symbol = "XAUUSD";
    cfg.gold_trader.market_type = MarketType::Cfd;

    EXPECT_EQ(ErrorCode::Ok, validateConfig(cfg).code);
}

TEST(ConfigValidator, RejectsStrategyWithEmptyName)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].name = "";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("name"));
}

TEST(ConfigValidator, RejectsStrategySymbolNotInList)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].symbol = "DOGE_USDT";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("DOGE_USDT"));
}

TEST(ConfigValidator, RejectsDuplicateRuntimeId)
{
    // Two instances of the same class on the same symbol share
    // "<name>_<symbol>" — the signal board / attribution key would collide.
    auto cfg = valid_config();
    cfg.strategy.strategies.push_back(cfg.strategy.strategies[0]);
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("duplicates runtime id"));
}

TEST(ConfigValidator, AcceptsSameNameOnDifferentSymbols)
{
    auto cfg = valid_config();
    cfg.symbols.push_back("ETH_USDT");
    auto inst = cfg.strategy.strategies[0];
    inst.symbol = "ETH_USDT";
    cfg.strategy.strategies.push_back(inst);
    EXPECT_EQ(ErrorCode::Ok, validateConfig(cfg).code);
}

TEST(ConfigValidator, RejectsNegativeOrderQuantity)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].order_quantity = -0.001;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("order_quantity"));
}

TEST(ConfigValidator, RejectsConfidenceOutOfRange)
{
    {
        auto cfg = valid_config();
        cfg.strategy.strategies[0].min_confidence = -0.1;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    }
    {
        auto cfg = valid_config();
        cfg.strategy.strategies[0].min_confidence = 1.1;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    }
}

TEST(ConfigValidator, RejectsInvalidAggregatorThreshold)
{
    auto cfg = valid_config();
    cfg.strategy.signal_aggregator_threshold = 1.5;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos,
              err.message.find("signal_aggregator_threshold"));
}

// ---------------------------------------------------------------------------
// AI config
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsInvalidAiBackend)
{
    auto cfg = valid_config();
    cfg.ai.heartbeatIntervalSec = 300; // AI enabled.
    cfg.ai.backend = "gemini";
    cfg.ai.model = "some-model";
    cfg.ai.apiKey = "some-key";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("backend"));
}

TEST(ConfigValidator, SkipsAiValidationWhenDisabled)
{
    auto cfg = valid_config();
    cfg.ai.heartbeatIntervalSec = 0; // AI disabled.
    cfg.ai.backend = "invalid";      // Should not be checked.
    cfg.ai.model = "";
    cfg.ai.apiKey = "";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

// ---------------------------------------------------------------------------
// Log level
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsInvalidLogLevel)
{
    auto cfg = valid_config();
    cfg.log.level = "verbose";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("log.level"));
}

TEST(ConfigValidator, AcceptsAllValidLogLevels)
{
    for (const auto &level :
         {"trace", "debug", "info", "warn", "error", "critical", "off"})
    {
        auto cfg = valid_config();
        cfg.log.level = level;
        auto err = validateConfig(cfg);
        EXPECT_EQ(ErrorCode::Ok, err.code)
            << "log level '" << level << "' should be valid";
    }
}

// ---------------------------------------------------------------------------
// Futures-specific validation tests
// ---------------------------------------------------------------------------

TEST(ConfigValidator, AcceptsFuturesStrategyWithLeverage)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Futures;
    cfg.strategy.strategies[0].leverage = 5.0;
    cfg.risk.max_leverage = 10.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code);
}

TEST(ConfigValidator, RejectsLeverageBelowOne)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].leverage = 0.5;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("leverage"));
}

TEST(ConfigValidator, RejectsLeverageExceedingMaxLeverage)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].leverage = 20.0;
    cfg.risk.max_leverage = 10.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("exceeds"));
}

TEST(ConfigValidator, RejectsMaxLeverageOutOfRange)
{
    auto cfg = valid_config();
    cfg.risk.max_leverage = 1001.0; // > 1000.0 (paper CFD ladder tops out here)
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("max_leverage"));
}

TEST(ConfigValidator, RejectsMaxMarginUsedOutOfRange)
{
    auto cfg = valid_config();
    cfg.risk.max_margin_used = 1.5; // > 1.0
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("max_margin_used"));
}

TEST(ConfigValidator, AcceptsDefaultLeverageOne)
{
    auto cfg = valid_config();
    // Default leverage is 1.0 — should pass for both spot and futures
    EXPECT_DOUBLE_EQ(1.0, cfg.strategy.strategies[0].leverage);
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code);
}

TEST(ConfigValidator, AcceptsMaxLeverageBoundary1000)
{
    auto cfg = valid_config();
    cfg.risk.max_leverage = 1000.0; // boundary value (paper CFD ladder maximum)
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code);
}

// ---------------------------------------------------------------------------
// Testnet validation tests
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsTestnetWithSpotStrategy)
{
    auto cfg = valid_config();
    cfg.exchange.testnet = true;
    cfg.strategy.strategies[0].market_type = MarketType::Spot;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("testnet"));
}

TEST(ConfigValidator, AcceptsTestnetWithFuturesStrategy)
{
    auto cfg = valid_config();
    cfg.exchange.testnet = true;
    cfg.strategy.strategies[0].market_type = MarketType::Futures;
    cfg.strategy.strategies[0].leverage = 5.0;
    cfg.risk.max_leverage = 10.0;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

TEST(ConfigValidator, AcceptsMainnetWithSpotStrategy)
{
    auto cfg = valid_config();
    cfg.exchange.testnet = false;
    cfg.strategy.strategies[0].market_type = MarketType::Spot;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code);
}

// ---------------------------------------------------------------------------
// order_type / maker_timeout_ms
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsCfdWithPostOnly)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Cfd;
    cfg.strategy.strategies[0].order_type = OrderType::PostOnly;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("order_type"));
}

TEST(ConfigValidator, RejectsCfdWithMakerFirst)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Cfd;
    cfg.strategy.strategies[0].order_type = OrderType::MakerFirst;
    cfg.strategy.strategies[0].maker_timeout_ms = 500;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("order_type"));
}

TEST(ConfigValidator, AcceptsFuturesWithMakerFirst)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Futures;
    cfg.strategy.strategies[0].order_type = OrderType::MakerFirst;
    cfg.strategy.strategies[0].maker_timeout_ms = 500;
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

TEST(ConfigValidator, RejectsMakerFirstWithoutTimeout)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Futures;
    cfg.strategy.strategies[0].order_type = OrderType::MakerFirst;
    cfg.strategy.strategies[0].maker_timeout_ms = 0;   // must be > 0
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("maker_timeout_ms"));
}

TEST(ConfigValidator, AcceptsPostOnlyWithoutTimeout)
{
    auto cfg = valid_config();
    cfg.strategy.strategies[0].market_type = MarketType::Futures;
    cfg.strategy.strategies[0].order_type = OrderType::PostOnly;
    cfg.strategy.strategies[0].maker_timeout_ms = 0;   // resting order, no fallback
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

// ---------------------------------------------------------------------------
// M27 — [grid] section validation
// ---------------------------------------------------------------------------

TEST(ConfigValidator, GridDisabledSkipsChecks)
{
    auto cfg = valid_config();
    cfg.grid.enabled = false;
    cfg.grid.symbol = "";        // would be invalid if enabled
    cfg.grid.levels = 0;         // would be invalid if enabled
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

TEST(ConfigValidator, GridEnabledAcceptsValidConfig)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.symbol = "ETH_USDT";
    cfg.grid.levels = 12;
    cfg.grid.qty_per_level = 0.02;
    cfg.grid.step_mode = "atr";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::Ok, err.code) << err.message;
}

TEST(ConfigValidator, GridEnabledRejectsEmptySymbol)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.symbol = "";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("grid.symbol"));
}

TEST(ConfigValidator, GridEnabledRejectsNonFuturesMarket)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.market_type = "cfd";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("futures"));
}

TEST(ConfigValidator, GridEnabledRejectsBadLevels)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.levels = 25; // > 24
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("levels"));
}

TEST(ConfigValidator, GridEnabledRejectsBadStepMode)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.step_mode = "warp";
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("step_mode"));
}

TEST(ConfigValidator, GridEnabledRejectsInvertedAtrClamps)
{
    auto cfg = valid_config();
    cfg.grid.enabled = true;
    cfg.grid.step_mode = "atr";
    cfg.grid.step_min = 8.0;
    cfg.grid.step_max = 3.0; // min > max
    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("step_min"));
}

// ---------------------------------------------------------------------------
// Exchange-side protective stop (audit B1, 2026-11-13)
// ---------------------------------------------------------------------------

TEST(ConfigValidator, RejectsExchangeStopPctOutOfRange)
{
    auto cfg = valid_config();
    cfg.risk.exchange_stop.enabled = true;
    cfg.risk.exchange_stop.pct = 1.5;

    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("exchange_stop_pct"));
}

TEST(ConfigValidator, IgnoresExchangeStopPctWhenDisabled)
{
    auto cfg = valid_config();
    cfg.risk.exchange_stop.enabled = false;
    cfg.risk.exchange_stop.pct = 5.0;

    EXPECT_EQ(ErrorCode::Ok, validateConfig(cfg).code);
}

// ---------------------------------------------------------------------------
// Gold trader dynamic stop supervisor (strategy 1, 2026-11-13)
// ---------------------------------------------------------------------------

TEST(ConfigValidator, AcceptsValidGoldTrader)
{
    auto cfg = valid_config();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.symbol = "XAUUSD";
    cfg.gold_trader.market_type = MarketType::Cfd;

    EXPECT_EQ(ErrorCode::Ok, validateConfig(cfg).code);
}

TEST(ConfigValidator, RejectsGoldTraderNonCfdMarket)
{
    auto cfg = valid_config();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.market_type = MarketType::Futures;

    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("market_type"));
}

TEST(ConfigValidator, RejectsGoldTraderNonPositiveThresholds)
{
    auto cfg = valid_config();
    cfg.gold_trader.enabled = true;

    cfg.gold_trader.hard_stop_usd = 0.0;
    EXPECT_EQ(ErrorCode::ConfigValidationError, validateConfig(cfg).code);

    cfg = valid_config();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.breakeven_trigger_usd = -1.0;
    EXPECT_EQ(ErrorCode::ConfigValidationError, validateConfig(cfg).code);

    cfg = valid_config();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.peak_drawdown_usd = 0.0;
    EXPECT_EQ(ErrorCode::ConfigValidationError, validateConfig(cfg).code);
}

TEST(ConfigValidator, RejectsGoldTraderBadSupertrendSettings)
{
    auto cfg = valid_config();
    cfg.gold_trader.enabled = true;
    cfg.gold_trader.supertrend_period = 0.0;

    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("supertrend_period"));

    // The KlineBuffer capacity is 500, so a larger period can never produce
    // a SuperTrend point; reject it instead of silently disabling the leg.
    cfg.gold_trader.supertrend_period = 600.0;
    err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("supertrend_period"));
}

TEST(ConfigValidator, IgnoresGoldTraderWhenDisabled)
{
    auto cfg = valid_config();
    cfg.gold_trader.enabled = false;
    cfg.gold_trader.hard_stop_usd = 0.0;
    cfg.gold_trader.market_type = MarketType::Futures;

    EXPECT_EQ(ErrorCode::Ok, validateConfig(cfg).code);
}

TEST(ConfigValidator, RejectsUnknownPaperFundedLeg)
{
    // A typo in funded_legs would silently leave a wallet unfunded, so the
    // validator refuses unknown leg names instead of ignoring them.
    auto cfg = valid_config();
    cfg.paper.enabled = true;
    cfg.exchange.apiKey.clear();
    cfg.exchange.apiSecret.clear();
    cfg.paper.funded_legs = { "futures", "wallet" };

    auto err = validateConfig(cfg);
    EXPECT_EQ(ErrorCode::ConfigValidationError, err.code);
    EXPECT_NE(std::string::npos, err.message.find("funded_legs"))
        << err.message;
}
} // namespace
} // namespace pulse
