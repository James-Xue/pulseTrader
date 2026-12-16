// config_loader.cpp — TOML configuration file loader
//
// Four-stage pipeline:
//   1. Check file existence
//   2. Parse TOML syntax via toml11
//   3. Resolve "from_env:VAR_NAME" string values
//   4. Map TOML sections to PulseConfig struct fields
//
// All fields are optional — omitted fields retain config.hpp defaults.
// Unknown keys are silently ignored for forward compatibility.

#include "core/config_loader.hpp"
#include "core/TimeUtil.hpp"

#include <toml.hpp>

#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace pulse
{

namespace
{

// ---------------------------------------------------------------------------
// from_env: prefix constant
// ---------------------------------------------------------------------------
constexpr std::string_view kEnvPrefix = "from_env:";

// ---------------------------------------------------------------------------
// resolveEnvVars — recursively walk TOML tree, replacing "from_env:VAR"
// ---------------------------------------------------------------------------
PulseError resolveEnvVars(toml::value &node, const std::string &path)
{
    if (node.is_string())
    {
        std::string &s = node.as_string();
        if (s.size() > kEnvPrefix.size()
            && 0 == s.compare(0, kEnvPrefix.size(), kEnvPrefix))
        {
            const std::string var_name = s.substr(kEnvPrefix.size());
            const char *env_val = std::getenv(var_name.c_str());

            // Unset or empty env vars resolve to empty string.
            // Runtime validation (validateConfig) will catch missing
            // credentials for enabled sections.
            s = (env_val && env_val[0]) ? env_val : "";
        }
        return {};
    }

    if (node.is_table())
    {
        for (auto &[key, child] : node.as_table())
        {
            std::string child_path = path.empty() ? key : path + "." + key;
            auto err = resolveEnvVars(child, child_path);

            if (ErrorCode::Ok != err.code)
            {
                return err;
            }
        }
        return {};
    }

    if (node.is_array())
    {
        auto &arr = node.as_array();

        for (std::size_t i = 0; i < arr.size(); ++i)
        {
            std::string child_path =
                path + "[" + std::to_string(i) + "]";
            auto err = resolveEnvVars(arr[i], child_path);

            if (ErrorCode::Ok != err.code)
            {
                return err;
            }
        }
    }

    return {};
}

// ---------------------------------------------------------------------------
// findDouble — extract a double from TOML, accepting both integer and float
//
// toml11 v4 distinguishes TOML integer (int64_t) from float (double).
// toml::find_or<double>() fails if the TOML value is an integer (e.g. 500
// instead of 500.0). This helper handles both cases.
// ---------------------------------------------------------------------------
double findDouble(const toml::value &tbl, const std::string &key,
                   double fallback)
{
    if (!tbl.contains(key))
    {
        return fallback;
    }

    try
    {
        return toml::find<double>(tbl, key);
    }
    catch (...)
    {
        try
        {
            return static_cast<double>(toml::find<std::int64_t>(tbl, key));
        }
        catch (...)
        {
            return fallback;
        }
    }
}

// ---------------------------------------------------------------------------
// findOptionalDouble — optional numeric field: std::nullopt when absent,
// otherwise the TOML value (int or float) via findDouble.
// ---------------------------------------------------------------------------
std::optional<double> findOptionalDouble(const toml::value &tbl,
                                         const std::string &key)
{
    if (!tbl.contains(key))
    {
        return std::nullopt;
    }
    return findDouble(tbl, key, 0.0);
}

// ---------------------------------------------------------------------------
// parseStopMode — string to StopMode enum
// ---------------------------------------------------------------------------
PulseError parseStopMode(const std::string &str, StopMode &out)
{
    if ("Fixed" == str)
    {
        out = StopMode::Fixed;
        return {};
    }
    if ("Trailing" == str)
    {
        out = StopMode::Trailing;
        return {};
    }
    if ("TimeBased" == str)
    {
        out = StopMode::TimeBased;
        return {};
    }

    return PulseError{
        ErrorCode::ConfigInvalidValue,
        "risk.stop_loss.mode must be \"Fixed\", \"Trailing\", or "
        "\"TimeBased\", got \""
            + str + "\""};
}

// ---------------------------------------------------------------------------
// parseMarketType — string to MarketType enum
// ---------------------------------------------------------------------------
PulseError parseMarketType(const std::string &str, MarketType &out)
{
    if ("spot" == str)
    {
        out = MarketType::Spot;
        return {};
    }
    if ("futures" == str)
    {
        out = MarketType::Futures;
        return {};
    }
    if ("cfd" == str)
    {
        out = MarketType::Cfd;
        return {};
    }

    return PulseError{
        ErrorCode::ConfigInvalidValue,
        "market_type must be \"spot\", \"futures\" or \"cfd\", got \""
            + str + "\""};
}

// ---------------------------------------------------------------------------
// parseMarginMode — string to MarginMode enum
// ---------------------------------------------------------------------------
PulseError parseMarginMode(const std::string &str, MarginMode &out)
{
    if ("cross" == str)
    {
        out = MarginMode::Cross;
        return {};
    }
    if ("isolated" == str)
    {
        out = MarginMode::Isolated;
        return {};
    }

    return PulseError{
        ErrorCode::ConfigInvalidValue,
        "margin_mode must be \"cross\" or \"isolated\", got \"" + str + "\""};
}

// ---------------------------------------------------------------------------
// parseOrderType — string to OrderType enum
// ---------------------------------------------------------------------------
PulseError parseOrderType(const std::string &str, OrderType &out)
{
    if ("market" == str)
    {
        out = OrderType::Market;
        return {};
    }
    if ("post_only" == str)
    {
        out = OrderType::PostOnly;
        return {};
    }
    if ("maker_first" == str)
    {
        out = OrderType::MakerFirst;
        return {};
    }

    return PulseError{
        ErrorCode::ConfigInvalidValue,
        "order_type must be \"market\", \"post_only\" or \"maker_first\", got \""
            + str + "\""};
}

// ---------------------------------------------------------------------------
// Section parsers — each reads one TOML [section] into a config struct
// ---------------------------------------------------------------------------

PulseError parseExchange(const toml::value &root, ExchangeConfig &out)
{
    if (!root.contains("exchange"))
    {
        return {};
    }

    const auto &sec = root.at("exchange");

    // Step 1: Read testnet flag FIRST — it determines URL defaults.
    out.testnet = toml::find_or(sec, "testnet", out.testnet);

    // Step 2: Set URL defaults based on network mode.
    // When testnet=true, all URLs switch to testnet endpoints.
    // Explicit TOML values in Step 3 will override these defaults.
    if (out.testnet)
    {
        out.restBaseUrl = url::kTestnetRest;
        out.wsUrl = url::kTestnetSpotWs;
        out.futuresWsUrl = url::kTestnetFuturesWs;
    }

    // Step 3: Load URL fields — explicit TOML values override the defaults above.
    out.restBaseUrl = toml::find_or(sec, "restBaseUrl", out.restBaseUrl);
    out.wsUrl = toml::find_or(sec, "wsUrl", out.wsUrl);
    out.futuresWsUrl = toml::find_or(sec, "futuresWsUrl", out.futuresWsUrl);

    // Step 4: Load remaining fields.
    out.apiKey = toml::find_or(sec, "apiKey", out.apiKey);
    out.apiSecret = toml::find_or(sec, "apiSecret", out.apiSecret);
    try
    {
        out.proxyUrl = toml::find<std::string>(sec, "proxyUrl");
        out.proxyUrlExplicit = true;  // Explicitly set (even if empty)
    }
    catch (const std::out_of_range&)
    {
        // Key not present — will fall back to env vars in detectProxyUrl()
    }
    out.restTimeoutMs =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "restTimeoutMs",
                          static_cast<int>(out.restTimeoutMs)));
    out.maxRetries =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "maxRetries",
                          static_cast<int>(out.maxRetries)));
    out.wsReconnectBaseMs =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "wsReconnectBaseMs",
                          static_cast<int>(out.wsReconnectBaseMs)));
    out.wsReconnectMaxMs =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "wsReconnectMaxMs",
                          static_cast<int>(out.wsReconnectMaxMs)));

    return {};
}

PulseError parseLog(const toml::value &root, LogConfig &out)
{
    if (!root.contains("log"))
    {
        return {};
    }

    const auto &sec = root.at("log");

    out.level = toml::find_or(sec, "level", out.level);
    out.logDir = toml::find_or(sec, "logDir", out.logDir);
    out.toConsole = toml::find_or(sec, "toConsole", out.toConsole);
    out.toFile = toml::find_or(sec, "toFile", out.toFile);

    return {};
}

/// Parse a top-level array of symbol strings. Used for both `symbols` (the
/// trading/fallback list) and `watch_symbols` (active-market watchlist).
PulseError parseSymbolArray(const toml::value &root, const char *key,
                            std::vector<std::string> &out)
{
    if (!root.contains(key))
    {
        return {};
    }

    const auto &arr = root.at(key);

    if (!arr.is_array())
    {
        return PulseError{ErrorCode::ConfigInvalidValue,
                          std::string{ key } + " must be an array of strings"};
    }

    out.clear();

    for (const auto &elem : arr.as_array())
    {
        if (!elem.is_string())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              std::string{ key }
                                  + " array elements must be strings"};
        }
        out.push_back(elem.as_string());
    }

    return {};
}

PulseError parseAi(const toml::value &root, AiConfig &out)
{
    if (!root.contains("ai"))
    {
        return {};
    }

    const auto &sec = root.at("ai");

    out.backend = toml::find_or(sec, "backend", out.backend);
    out.model = toml::find_or(sec, "model", out.model);
    out.apiKey = toml::find_or(sec, "apiKey", out.apiKey);
    out.baseUrl = toml::find_or(sec, "baseUrl", out.baseUrl);
    out.heartbeatIntervalSec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "heartbeatIntervalSec",
                          static_cast<int>(out.heartbeatIntervalSec)));
    out.stats_lookback_hours = toml::find_or(
        sec, "stats_lookback_hours", out.stats_lookback_hours);
    out.requestTimeoutMs =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "requestTimeoutMs",
                          static_cast<int>(out.requestTimeoutMs)));
    out.maxRetries =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "maxRetries",
                          static_cast<int>(out.maxRetries)));

    return {};
}

PulseError parseTwitter(const toml::value &root, TwitterConfig &out)
{
    if (!root.contains("twitter"))
    {
        return {};
    }

    const auto &sec = root.at("twitter");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.bearerToken = toml::find_or(sec, "bearerToken", out.bearerToken);
    out.baseUrl = toml::find_or(sec, "baseUrl", out.baseUrl);
    out.maxTweets =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "maxTweets",
                          static_cast<int>(out.maxTweets)));
    out.pollIntervalSec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "pollIntervalSec",
                          static_cast<int>(out.pollIntervalSec)));

    if (sec.contains("keywords"))
    {
        const auto &arr = sec.at("keywords");

        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "twitter.keywords must be an array of strings"};
        }

        out.keywords.clear();

        for (const auto &elem : arr.as_array())
        {
            if (!elem.is_string())
            {
                return PulseError{
                    ErrorCode::ConfigInvalidValue,
                    "twitter.keywords elements must be strings"};
            }
            out.keywords.push_back(elem.as_string());
        }
    }

    return {};
}

PulseError parseNews(const toml::value &root, NewsConfig &out)
{
    if (!root.contains("news"))
    {
        return {};
    }

    const auto &sec = root.at("news");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.apiKey = toml::find_or(sec, "apiKey", out.apiKey);
    out.provider = toml::find_or(sec, "provider", out.provider);
    out.baseUrl = toml::find_or(sec, "baseUrl", out.baseUrl);
    out.maxArticles =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "maxArticles",
                          static_cast<int>(out.maxArticles)));
    out.pollIntervalSec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "pollIntervalSec",
                          static_cast<int>(out.pollIntervalSec)));

    if (sec.contains("keywords"))
    {
        const auto &arr = sec.at("keywords");

        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "news.keywords must be an array of strings"};
        }

        out.keywords.clear();

        for (const auto &elem : arr.as_array())
        {
            if (!elem.is_string())
            {
                return PulseError{
                    ErrorCode::ConfigInvalidValue,
                    "news.keywords elements must be strings"};
            }
            out.keywords.push_back(elem.as_string());
        }
    }

    return {};
}

PulseError parseStopLoss(const toml::value &sec, StopLossConfig &out)
{
    if (!sec.contains("stop_loss"))
    {
        return {};
    }

    const auto &sub = sec.at("stop_loss");

    if (sub.contains("mode"))
    {
        std::string mode_str = toml::find<std::string>(sub, "mode");
        auto err = parseStopMode(mode_str, out.mode);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    out.fixed_pct = findDouble(sub, "fixed_pct", out.fixed_pct);
    out.trailing_pct = findDouble(sub, "trailing_pct", out.trailing_pct);
    out.max_hold_seconds =
        static_cast<std::uint32_t>(
            toml::find_or(sub, "max_hold_seconds",
                          static_cast<int>(out.max_hold_seconds)));

    return {};
}

PulseError parseTakeProfit(const toml::value &sec, TakeProfitConfig &out)
{
    if (!sec.contains("take_profit"))
    {
        return {};
    }

    const auto &sub = sec.at("take_profit");

    out.enabled = toml::find_or(sub, "enabled", out.enabled);

    if (sub.contains("targets_pct"))
    {
        const auto &arr = sub.at("targets_pct");

        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "risk.take_profit.targets_pct must be an array"};
        }

        out.targets_pct.clear();

        for (const auto &elem : arr.as_array())
        {
            out.targets_pct.push_back(toml::get<double>(elem));
        }
    }

    if (sub.contains("fractions"))
    {
        const auto &arr = sub.at("fractions");

        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "risk.take_profit.fractions must be an array"};
        }

        out.fractions.clear();

        for (const auto &elem : arr.as_array())
        {
            out.fractions.push_back(toml::get<double>(elem));
        }
    }

    return {};
}

PulseError parseRisk(const toml::value &root, RiskConfig &out)
{
    if (!root.contains("risk"))
    {
        return {};
    }

    const auto &sec = root.at("risk");

    out.maxPositionNotional =
        findDouble(sec, "maxPositionNotional", out.maxPositionNotional);
    out.maxOpenPositions =
        toml::find_or(sec, "maxOpenPositions", out.maxOpenPositions);
    out.maxDailyDrawdown =
        findDouble(sec, "maxDailyDrawdown", out.maxDailyDrawdown);
    out.maxDrawdown =
        findDouble(sec, "maxDrawdown", out.maxDrawdown);
    // Transfer -> baseline policy. The default keeps the historical "shift
    // both baselines by the full flow" behaviour; "profit_first" makes a
    // withdrawal consume the day's profit before principal.
    const auto drawdown_flow_policy =
        toml::find_or(sec, "drawdown_flow_policy", std::string{ "shift" });
    if ("shift" == drawdown_flow_policy)
    {
        out.drawdownFlowPolicy = DrawdownFlowPolicy::Shift;
    }
    else if ("profit_first" == drawdown_flow_policy)
    {
        out.drawdownFlowPolicy = DrawdownFlowPolicy::ProfitFirst;
    }
    else
    {
        return PulseError{ ErrorCode::ConfigParseError,
                           "risk.drawdown_flow_policy must be 'shift' or "
                           "'profit_first'" };
    }
    // Master switch for the engine-side protective exits (see RiskConfig).
    // Absent key keeps the historical behaviour: the supervisor runs.
    out.protectiveExitEnabled =
        toml::find_or(sec, "protective_exit_enabled", out.protectiveExitEnabled);
    out.maxOrdersPerSec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "maxOrdersPerSec",
                          static_cast<int>(out.maxOrdersPerSec)));
    out.maxSymbolNotional =
        findDouble(sec, "maxSymbolNotional", out.maxSymbolNotional);
    out.maxPositionNotionalFutures =
        findOptionalDouble(sec, "maxPositionNotionalFutures");
    out.maxPositionNotionalCfd =
        findOptionalDouble(sec, "maxPositionNotionalCfd");
    out.maxPositionNotionalSpot =
        findOptionalDouble(sec, "maxPositionNotionalSpot");
    out.minAvailableAfterStopUsd =
        findOptionalDouble(sec, "minAvailableAfterStopUsd");
    out.maxAggregateStopRiskFraction =
        findDouble(sec, "maxAggregateStopRiskFraction",
                   out.maxAggregateStopRiskFraction);
    out.maxSameDirectionPositions =
        toml::find_or(sec, "maxSameDirectionPositions",
                      out.maxSameDirectionPositions);
    out.max_leverage =
        findDouble(sec, "max_leverage", out.max_leverage);
    out.max_margin_used =
        findDouble(sec, "max_margin_used", out.max_margin_used);

    // Exchange-side protective stop for futures entries (audit B1).
    out.exchange_stop.enabled =
        toml::find_or(sec, "exchange_stop_enabled", out.exchange_stop.enabled);
    out.exchange_stop.pct =
        findDouble(sec, "exchange_stop_pct", out.exchange_stop.pct);

    // Nested sub-tables.
    auto err = parseStopLoss(sec, out.stop_loss);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseTakeProfit(sec, out.take_profit);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    return {};
}

// Strict inline-table number map, shared by the instance-level
// `custom_params` and `atomic_params` channels. Unlike the top-level
// "unknown keys are silently ignored" policy, a malformed map is a hard
// error: a typo'd key type silently changing strategy behavior is exactly
// the failure mode these channels exist to prevent.
static PulseError parseNumberMap(const toml::value &tbl, const char *key,
                                 std::map<std::string, double> &out)
{
    if (!tbl.contains(key))
    {
        return {};
    }

    const toml::value &cp = tbl.at(key); // Real element ref (no temporary).
    if (!cp.is_table())
    {
        return PulseError{ErrorCode::ConfigInvalidValue,
                          std::string("strategy instance \"") + key
                              + "\" must be an inline table (e.g. " + key
                              + " = { key = 0.05 })"};
    }

    const auto &table = cp.as_table(); // Named ref (GCC -Wdangling-reference).
    for (const auto &[map_key, value] : table)
    {
        double parsed = 0.0;
        if (value.is_floating())
        {
            parsed = value.as_floating();
        }
        else if (value.is_integer())
        {
            parsed = static_cast<double>(value.as_integer());
        }
        else
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              std::string("strategy instance ") + key
                                  + " key \"" + map_key
                                  + "\" must be a number (int or float)"};
        }
        out[map_key] = parsed;
    }
    return {};
}

PulseError parseStrategyInstance(const toml::value &tbl,
                                   StrategyInstanceConfig &out)
{
    out.name = toml::find_or(tbl, "name", out.name);
    out.symbol = toml::find_or(tbl, "symbol", out.symbol);
    out.family = toml::find_or(tbl, "family", out.family);
    out.order_quantity =
        findDouble(tbl, "order_quantity", out.order_quantity);
    out.min_confidence =
        findDouble(tbl, "min_confidence", out.min_confidence);
    out.enabled = toml::find_or(tbl, "enabled", out.enabled);
    out.poll_interval_ms =
        static_cast<std::uint32_t>(
            toml::find_or(tbl, "poll_interval_ms",
                          static_cast<int>(out.poll_interval_ms)));

    // Futures-specific fields.
    out.leverage = findDouble(tbl, "leverage", out.leverage);

    if (tbl.contains("market_type"))
    {
        std::string mt_str = toml::find<std::string>(tbl, "market_type");
        auto err = parseMarketType(mt_str, out.market_type);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    if (tbl.contains("margin_mode"))
    {
        std::string mm_str = toml::find<std::string>(tbl, "margin_mode");
        auto err = parseMarginMode(mm_str, out.margin_mode);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    if (tbl.contains("order_type"))
    {
        std::string ot_str = toml::find<std::string>(tbl, "order_type");
        auto err = parseOrderType(ot_str, out.order_type);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    out.maker_timeout_ms =
        static_cast<std::uint32_t>(
            toml::find_or(tbl, "maker_timeout_ms",
                          static_cast<int>(out.maker_timeout_ms)));

    // Coin-specific parameter channel: `custom_params = { key = value }`
    // inline table (the only sub-table form legal inside an array-of-tables
    // element). Parsed strictly — unlike the top-level "unknown keys are
    // silently ignored" policy, a malformed custom_params is a hard error so
    // a typo'd key type can't silently change strategy behavior.
    if (auto err = parseNumberMap(tbl, "custom_params", out.custom_params);
        ErrorCode::Ok != err.code)
    {
        return err;
    }

    // Hot-reloadable per-instance parameter seeds (ETH separation Phase 1).
    // Strict parse here; the strategy layer rejects unknown atomic keys when
    // the instance is constructed, so a typo fails the engine start instead
    // of being silently ignored.
    if (auto err = parseNumberMap(tbl, "atomic_params", out.atomic_params);
        ErrorCode::Ok != err.code)
    {
        return err;
    }

    // Major-news event gate windows: `news_windows = [{ time = "...", ... }]`
    // array of inline tables (one per scheduled event). Parsed strictly like
    // custom_params — a typo'd event time silently disabling the gate would
    // be dangerous. PRESET-only, no hot reload. Empty/absent = gate off.
    if (tbl.contains("news_windows"))
    {
        const toml::value &nw = tbl.at("news_windows"); // Real element ref (no temporary).

        if (!nw.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "strategy instance \"news_windows\" must be an "
                              "array of tables (e.g. news_windows = [ { time = "
                              "\"2026-09-16T18:00:00Z\" } ])"};
        }

        const auto &nw_array = nw.as_array(); // Keep a named reference (GCC -Wdangling-reference).
        for (std::size_t i = 0; i < nw_array.size(); ++i)
        {
            const auto &elem = nw_array[i];
            if (!elem.is_table())
            {
                return PulseError{ErrorCode::ConfigInvalidValue,
                                  "strategy instance news_windows[" + std::to_string(i)
                                      + "] must be a table"};
            }
            const auto &win_table = elem.as_table();

            NewsWindow win;
            // time (required): ISO UTC string or bare epoch (seconds if
            // < 1e12, else ms) — same convention as the backtest CLI.
            if (!win_table.contains("time"))
            {
                return PulseError{ErrorCode::ConfigInvalidValue,
                                  "strategy instance news_windows[" + std::to_string(i)
                                      + "] missing required key \"time\""};
            }
            const toml::value &tv = win_table.at("time");
            std::int64_t parsed_ms = 0;
            if (tv.is_string())
            {
                if (!parseEpochMsText(tv.as_string(), parsed_ms))
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] \"time\" is not a valid ISO UTC "
                                            "instant or epoch"};
                }
            }
            else if (tv.is_integer())
            {
                // Route through the same digits convention (seconds/ms).
                const std::string digits = std::to_string(tv.as_integer());
                if (!parseEpochMsText(digits, parsed_ms))
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] \"time\" epoch out of range"};
                }
            }
            else
            {
                return PulseError{ErrorCode::ConfigInvalidValue,
                                  "strategy instance news_windows[" + std::to_string(i)
                                      + "] \"time\" must be an ISO UTC string or "
                                        "integer epoch"};
            }
            win.event_open_ms = parsed_ms;

            // close_before_min / resume_after_min: optional, >= 0.0.
            if (win_table.contains("close_before_min"))
            {
                const toml::value &cv = win_table.at("close_before_min");
                if (!cv.is_floating() && !cv.is_integer())
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] close_before_min must be a number"};
                }
                win.close_before_min = cv.is_floating()
                    ? cv.as_floating()
                    : static_cast<double>(cv.as_integer());
                if (win.close_before_min < 0.0)
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] close_before_min must be >= 0"};
                }
            }
            if (win_table.contains("resume_after_min"))
            {
                const toml::value &rv = win_table.at("resume_after_min");
                if (!rv.is_floating() && !rv.is_integer())
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] resume_after_min must be a number"};
                }
                win.resume_after_min = rv.is_floating()
                    ? rv.as_floating()
                    : static_cast<double>(rv.as_integer());
                if (win.resume_after_min < 0.0)
                {
                    return PulseError{ErrorCode::ConfigInvalidValue,
                                      "strategy instance news_windows[" + std::to_string(i)
                                          + "] resume_after_min must be >= 0"};
                }
            }

            out.news_windows.push_back(std::move(win));
        }
    }

    return {};
}

PulseError parseStrategy(const toml::value &root, StrategyConfig &out)
{
    if (!root.contains("strategy"))
    {
        return {};
    }

    const auto &sec = root.at("strategy");

    out.signal_aggregator_threshold = findDouble(
        sec, "signal_aggregator_threshold",
        out.signal_aggregator_threshold);
    out.signal_cooldown_sec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "signal_cooldown_sec",
                          static_cast<int>(out.signal_cooldown_sec)));
    out.signal_aggregator_window_sec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "signal_aggregator_window_sec",
                          static_cast<int>(out.signal_aggregator_window_sec)));
    out.signal_only =
        toml::find_or(sec, "signal_only", out.signal_only);
    out.preloadKlines =
        toml::find_or(sec, "preload_klines", out.preloadKlines);

    if (sec.contains("instances"))
    {
        const auto &arr = sec.at("instances");

        if (!arr.is_array())
        {
            return PulseError{
                ErrorCode::ConfigInvalidValue,
                "strategy.instances must be an array of tables"};
        }

        out.strategies.clear();

        for (std::size_t i = 0; i < arr.as_array().size(); ++i)
        {
            const auto &elem = arr.as_array()[i];

            if (!elem.is_table())
            {
                return PulseError{
                    ErrorCode::ConfigInvalidValue,
                    "strategy.instances[" + std::to_string(i)
                        + "] must be a table"};
            }

            StrategyInstanceConfig inst;
            auto err = parseStrategyInstance(elem, inst);

            if (ErrorCode::Ok != err.code)
            {
                return err;
            }

            out.strategies.push_back(std::move(inst));
        }
    }

    return {};
}

PulseError parseControl(const toml::value &root, ControlConfig &out)
{
    if (!root.contains("control"))
    {
        return {};
    }

    const auto &sec = root.at("control");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.bindAddress = toml::find_or(sec, "bindAddress", out.bindAddress);
    out.port = static_cast<std::uint16_t>(
        toml::find_or(sec, "port", static_cast<int>(out.port)));
    out.displayTimezone = toml::find_or(
        sec, "display_timezone", out.displayTimezone);

    // Transport security (M-Q4). Defaults keep the socket plaintext and
    // unauthenticated, so an untouched trading.toml behaves exactly as before.
    out.tlsEnabled = toml::find_or(sec, "tls_enabled", out.tlsEnabled);
    out.tlsCertPath = toml::find_or(sec, "tls_cert_path", out.tlsCertPath);
    out.tlsKeyPath = toml::find_or(sec, "tls_key_path", out.tlsKeyPath);
    out.tlsCaPath = toml::find_or(sec, "tls_ca_path", out.tlsCaPath);
    out.tlsRequireClientCert = toml::find_or(
        sec, "tls_require_client_cert", out.tlsRequireClientCert);
    out.token = toml::find_or(sec, "token", out.token);

    // Independent external-order gate. Default false is deliberately the
    // restrictive side: a missing key means caller-authoritative opens are
    // rejected (reduce-only closes and engine-authority orders still work).
    out.externalOrdersEnabled = toml::find_or(
        sec, "external_orders_enabled", out.externalOrdersEnabled);

    return {};
}

PulseError parseExecution(const toml::value &root, ExecutionConfig &out)
{
    if (!root.contains("execution"))
    {
        return {};
    }

    const auto &sec = root.at("execution");

    out.markets = toml::find_or(sec, "markets", out.markets);
    out.symbols = toml::find_or(sec, "symbols", out.symbols);

    // Validate eagerly. A typo would otherwise silently wire nothing, and the
    // external client's first order would fail with "No executor for
    // market_type" — a failure that looks like a runtime bug, not a config one.
    for (const auto &market : out.markets)
    {
        if ("spot" != market && "futures" != market && "cfd" != market)
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[execution] markets: unknown market '" + market
                                   + "' (expected spot|futures|cfd)" };
        }
    }

    out.symbols_by_market.clear();
    if (sec.contains("symbols_by_market"))
    {
        const auto &by_market = sec.at("symbols_by_market");
        if (!by_market.is_table())
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[execution] symbols_by_market must be a table "
                               "of market = [symbols]" };
        }
        for (const auto &entry : by_market.as_table())
        {
            const std::string &market = entry.first;
            if ("spot" != market && "futures" != market && "cfd" != market)
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   "[execution] symbols_by_market: unknown "
                                   "market '" + market
                                       + "' (expected spot|futures|cfd)" };
            }
            if (!entry.second.is_array())
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   "[execution] symbols_by_market." + market
                                       + " must be an array of strings" };
            }
            std::vector<std::string> symbols;
            for (const auto &elem : entry.second.as_array())
            {
                if (!elem.is_string())
                {
                    return PulseError{ ErrorCode::ConfigInvalidValue,
                                       "[execution] symbols_by_market." + market
                                           + " array elements must be strings" };
                }
                symbols.push_back(elem.as_string());
            }
            out.symbols_by_market[market] = std::move(symbols);
        }
    }

    return {};
}

// ---------------------------------------------------------------------------
// parsePaper — [paper] section (2026-11-25)
//
// Deliberately STRICTER than every other section: unknown keys are a hard
// error. config_loader silently ignores unknown keys elsewhere for forward
// compatibility, but inside [paper] a typo such as `enable` would leave paper
// disabled and let the live path start from a file the operator believes is a
// paper profile — the exact fail-open this mode must not have.
// ---------------------------------------------------------------------------
PulseError parsePaper(const toml::value &root, PaperConfig &out)
{
    if (!root.contains("paper"))
    {
        return {};
    }

    const auto &sec = root.at("paper");

    static const std::set<std::string> kAllowed{
        "enabled",
        "account_id",
        "initial_balance_usdt",
        "funded_legs",
        "state_file",
        "lock_file",
        "maker_fee_rate",
        "taker_fee_rate",
        "spot_fee_rate",
        "cfd_commission_usdt_per_lot",
        "cfd_swap_usdt_per_lot_per_day",
        "futures_catastrophe_stop_pct",
        "slippage_bps",
        "fill_ratio",
        "max_mark_age_ms",
        "maintenance_rate",
        "cfd_stop_out_level",
        "stop_out_enabled",
        "snapshot_interval_ms",
        "contract_volume",
        "price_tick",
    };

    for (const auto &entry : sec.as_table())
    {
        if (0 == kAllowed.count(entry.first))
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[paper] unknown key '" + entry.first
                                   + "' (a typo here must not silently "
                                     "disable paper mode)" };
        }
    }

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.account_id = toml::find_or(sec, "account_id", out.account_id);
    out.initial_balance_usdt =
        toml::find_or(sec, "initial_balance_usdt", out.initial_balance_usdt);
    // Optional per-leg funding list. An absent key keeps the historical
    // all-three-wallets seed; the validator rejects unknown leg names.
    if (sec.contains("funded_legs"))
    {
        out.funded_legs.clear();
        for (const auto &leg : sec.at("funded_legs").as_array())
        {
            out.funded_legs.push_back(leg.as_string());
        }
    }
    out.state_file = toml::find_or(sec, "state_file", out.state_file);
    out.lock_file = toml::find_or(sec, "lock_file", out.lock_file);
    out.maker_fee_rate = toml::find_or(sec, "maker_fee_rate", out.maker_fee_rate);
    out.taker_fee_rate = toml::find_or(sec, "taker_fee_rate", out.taker_fee_rate);
    out.spot_fee_rate = toml::find_or(sec, "spot_fee_rate", out.spot_fee_rate);
    out.cfd_commission_usdt_per_lot = toml::find_or(
        sec, "cfd_commission_usdt_per_lot", out.cfd_commission_usdt_per_lot);
    out.cfd_swap_usdt_per_lot_per_day = toml::find_or(
        sec, "cfd_swap_usdt_per_lot_per_day",
        out.cfd_swap_usdt_per_lot_per_day);
    out.futures_catastrophe_stop_pct = toml::find_or(
        sec, "futures_catastrophe_stop_pct",
        out.futures_catastrophe_stop_pct);
    out.slippage_bps = toml::find_or(sec, "slippage_bps", out.slippage_bps);
    out.fill_ratio = toml::find_or(sec, "fill_ratio", out.fill_ratio);
    out.max_mark_age_ms =
        static_cast<int>(toml::find_or(sec, "max_mark_age_ms",
                                       out.max_mark_age_ms));
    out.maintenance_rate =
        toml::find_or(sec, "maintenance_rate", out.maintenance_rate);
    out.cfd_stop_out_level =
        toml::find_or(sec, "cfd_stop_out_level", out.cfd_stop_out_level);
    out.stop_out_enabled =
        toml::find_or(sec, "stop_out_enabled", out.stop_out_enabled);
    out.snapshot_interval_ms =
        static_cast<int>(toml::find_or(sec, "snapshot_interval_ms",
                                       out.snapshot_interval_ms));
    out.contract_volume =
        toml::find_or(sec, "contract_volume", out.contract_volume);
    out.price_tick = toml::find_or(sec, "price_tick", out.price_tick);

    return {};
}

// ---------------------------------------------------------------------------
// parseSimAccount — [sim_account] section (2026-12-07)
//
// Same fail-closed rule as [paper]: unknown keys are a hard error, because a
// typo that silently disables the simulated account would leave the operator
// believing a second account exists when it does not.
// ---------------------------------------------------------------------------
// Strict readers for [sim_account]: an ABSENT key keeps the default, while a
// PRESENT key of the wrong TOML type is a hard error. toml::find_or catches
// toml::type_error and silently returns the fallback, which would let
// `enabled = "yes"` leave the simulated account disabled without a word.
template <typename T>
PulseError readSimScalar(const toml::value &table, const char *key, T &out)
{
    if (!table.contains(key))
    {
        return {};
    }

    try
    {
        out = toml::get<T>(table.at(key));
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           std::string("[sim_account] ") + key
                               + " has the wrong TOML type" };
    }

    return {};
}

PulseError readSimNumber(const toml::value &table, const char *key, double &out)
{
    if (!table.contains(key))
    {
        return {};
    }

    const auto &value = table.at(key);

    try
    {
        out = toml::get<double>(value);
        return {};
    }
    catch (const toml::type_error &)
    {
    }

    try
    {
        out = static_cast<double>(toml::get<std::int64_t>(value));
        return {};
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           std::string("[sim_account] ") + key
                               + " must be a number" };
    }
}

PulseError readSimInteger(const toml::value &table, const char *key, int &out)
{
    if (!table.contains(key))
    {
        return {};
    }

    const auto &value = table.at(key);

    try
    {
        out = static_cast<int>(toml::get<std::int64_t>(value));
        return {};
    }
    catch (const toml::type_error &)
    {
    }

    try
    {
        out = static_cast<int>(toml::get<double>(value));
        return {};
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           std::string("[sim_account] ") + key
                               + " must be an integer" };
    }
}

PulseError parseSimAccount(const toml::value &root, SimAccountConfig &out)
{
    if (!root.contains("sim_account"))
    {
        return {};
    }

    const auto &sec = root.at("sim_account");

    if (!sec.is_table())
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           "[sim_account] must be a table" };
    }

    static const std::set<std::string> kAllowed{
        "enabled",
        "account_id",
        "db_path",
        "history_db",
        "seed_from_live",
        "symbols",
        "control",
        "initial_balance_usdt",
        "state_file",
        "lock_file",
        "maker_fee_rate",
        "taker_fee_rate",
        "spot_fee_rate",
        "cfd_commission_usdt_per_lot",
        "cfd_swap_usdt_per_lot_per_day",
        "slippage_bps",
        "fill_ratio",
        "max_mark_age_ms",
        "maintenance_rate",
        "cfd_stop_out_level",
        "stop_out_enabled",
        "snapshot_interval_ms",
        "contract_volume",
        "price_tick",
    };

    for (const auto &entry : sec.as_table())
    {
        if (0 == kAllowed.count(entry.first))
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[sim_account] unknown key '" + entry.first
                                   + "' (a typo here must not silently "
                                     "disable the simulated account)" };
        }
    }

    PulseError err;

    err = readSimScalar(sec, "enabled", out.enabled);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "account_id", out.account_id);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "db_path", out.db_path);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "history_db", out.history_db);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "seed_from_live", out.seed_from_live);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    if (sec.contains("symbols"))
    {
        const auto &arr = sec.at("symbols");

        if (!arr.is_array())
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[sim_account] symbols must be an array of "
                               "strings" };
        }

        out.symbols.clear();
        for (const auto &elem : arr.as_array())
        {
            if (!elem.is_string())
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   "[sim_account] symbols entries must be "
                                   "strings" };
            }
            out.symbols.push_back(elem.as_string());
        }
    }

    if (sec.contains("control"))
    {
        const auto &control = sec.at("control");

        if (!control.is_table())
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[sim_account.control] must be a table" };
        }

        static const std::set<std::string> kControlAllowed{ "bind_address",
                                                            "port" };

        for (const auto &entry : control.as_table())
        {
            if (0 == kControlAllowed.count(entry.first))
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   "[sim_account.control] unknown key '"
                                       + entry.first + "'" };
            }
        }

        err = readSimScalar(control, "bind_address", out.bind_address);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }

        err = readSimInteger(control, "port", out.control_port);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    // Venue economics reuse the [paper] keys. The paper struct's `enabled`
    // stays false: this is an account, never a process mode.
    PaperConfig &paper = out.paper;
    paper.enabled = false;
    paper.account_id = out.account_id;

    err = readSimNumber(sec, "initial_balance_usdt",
                        paper.initial_balance_usdt);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "state_file", paper.state_file);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "lock_file", paper.lock_file);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "maker_fee_rate", paper.maker_fee_rate);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "taker_fee_rate", paper.taker_fee_rate);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "spot_fee_rate", paper.spot_fee_rate);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "cfd_commission_usdt_per_lot",
                        paper.cfd_commission_usdt_per_lot);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "cfd_swap_usdt_per_lot_per_day",
                        paper.cfd_swap_usdt_per_lot_per_day);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "slippage_bps", paper.slippage_bps);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "fill_ratio", paper.fill_ratio);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimInteger(sec, "max_mark_age_ms", paper.max_mark_age_ms);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "maintenance_rate", paper.maintenance_rate);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimNumber(sec, "cfd_stop_out_level", paper.cfd_stop_out_level);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimScalar(sec, "stop_out_enabled", paper.stop_out_enabled);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSimInteger(sec, "snapshot_interval_ms",
                         paper.snapshot_interval_ms);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    // Symbol tables: every value must be a number; a wrong type must not fall
    // back to "no contract size" silently.
    const auto readSymbolTable =
        [](const toml::value &table, const char *key,
           std::map<std::string, double> &out) -> PulseError
    {
        if (!table.contains(key))
        {
            return {};
        }

        const auto &section = table.at(key);

        if (!section.is_table())
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               std::string("[sim_account] ") + key
                                   + " must be a table" };
        }

        std::map<std::string, double> values;

        for (const auto &entry : section.as_table())
        {
            const auto &value = entry.second;

            if (!value.is_floating() && !value.is_integer())
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   std::string("[sim_account] ") + key
                                       + " entries must be numbers" };
            }

            values[entry.first] =
                value.is_floating()
                    ? value.as_floating()
                    : static_cast<double>(value.as_integer());
        }

        out = std::move(values);
        return {};
    };

    err = readSymbolTable(sec, "contract_volume", paper.contract_volume);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = readSymbolTable(sec, "price_tick", paper.price_tick);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    return {};
}

// ---------------------------------------------------------------------------
// parseGt — [gt] embedded GT Python runtime (P4, 2026-12-09)
//
// Same fail-closed rule as [sim_account]: a typo must not silently disable
// the runtime the operator believes is trading. An ABSENT key keeps the
// default; a PRESENT key of the wrong TOML type is a hard error.
// ---------------------------------------------------------------------------
template <typename T>
PulseError readGtScalar(const toml::value &table, const char *key, T &out)
{
    if (!table.contains(key))
    {
        return {};
    }

    try
    {
        out = toml::get<T>(table.at(key));
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           std::string("[gt] ") + key
                               + " has the wrong TOML type" };
    }

    return {};
}

PulseError readGtNumber(const toml::value &table, const char *key, double &out)
{
    if (!table.contains(key))
    {
        return {};
    }

    const auto &value = table.at(key);

    try
    {
        out = toml::get<double>(value);
        return {};
    }
    catch (const toml::type_error &)
    {
    }

    try
    {
        out = static_cast<double>(toml::get<std::int64_t>(value));
        return {};
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           std::string("[gt] ") + key + " must be a number" };
    }
}

PulseError parseGt(const toml::value &root, GtConfig &out)
{
    if (!root.contains("gt"))
    {
        return {};
    }

    const auto &sec = root.at("gt");

    if (!sec.is_table())
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           "[gt] must be a table" };
    }

    // Unknown keys are refused: "team_enabeld = false" silently leaving the
    // team armed is exactly the failure mode this section must not allow.
    static const std::set<std::string> kAllowed{
        "enabled",
        "root",
        "python_home",
        "stack",
        "team_enabled",
        "team_config",
        "ledger_path",
        "risk_state_path",
        "team_fee_bp",
        "xau_pack_enabled",
        "xau_pack_config",
        "control_file",
        "state_file",
        "sim_data_dir",
        "log_dir",
    };

    for (const auto &entry : sec.as_table())
    {
        if (0 == kAllowed.count(entry.first))
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               "[gt] unknown key '" + entry.first
                                   + "' (a typo here must not silently "
                                     "disable the embedded runtime)" };
        }
    }

    PulseError err;

    err = readGtScalar(sec, "enabled", out.enabled);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "root", out.root);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "python_home", out.python_home);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "stack", out.stack);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "team_enabled", out.team_enabled);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "team_config", out.team_config);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "ledger_path", out.ledger_path);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "risk_state_path", out.risk_state_path);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtNumber(sec, "team_fee_bp", out.team_fee_bp);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "xau_pack_enabled", out.xau_pack_enabled);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "xau_pack_config", out.xau_pack_config);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "control_file", out.control_file);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "state_file", out.state_file);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "sim_data_dir", out.sim_data_dir);
    if (ErrorCode::Ok != err.code) { return err; }

    err = readGtScalar(sec, "log_dir", out.log_dir);
    if (ErrorCode::Ok != err.code) { return err; }

    return {};
}

// ---------------------------------------------------------------------------
// parseRealAccounts — [[real_accounts]] extra live follower stacks (2026-12-16)
//
// Same fail-closed rule as [sim_account] and [gt]: an unknown key or a wrong
// TOML type is a hard error, so a typo cannot silently drop a bound real
// account (its mirror orders would simply never be placed).
// ---------------------------------------------------------------------------
template <typename T>
PulseError readRealAccountScalar(const toml::value &table, const char *key,
                                 T &out, const std::string &where)
{
    if (!table.contains(key))
    {
        return {};
    }

    try
    {
        out = toml::get<T>(table.at(key));
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           where + " " + key + " has the wrong TOML type" };
    }

    return {};
}

PulseError readRealAccountInteger(const toml::value &table, const char *key,
                                  int &out, const std::string &where)
{
    if (!table.contains(key))
    {
        return {};
    }

    const auto &value = table.at(key);

    try
    {
        const auto raw = toml::get<std::int64_t>(value);

        if (raw < -2147483648LL || raw > 2147483647LL)
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               where + " " + key
                                   + " is outside the 32-bit integer range" };
        }
        out = static_cast<int>(raw);
        return {};
    }
    catch (const toml::type_error &)
    {
    }

    try
    {
        out = static_cast<int>(toml::get<double>(value));
        return {};
    }
    catch (const toml::type_error &)
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           where + " " + key + " must be an integer" };
    }
}

PulseError parseRealAccounts(const toml::value &root,
                             std::vector<RealAccountConfig> &out)
{
    if (!root.contains("real_accounts"))
    {
        return {};
    }

    const auto &sec = root.at("real_accounts");

    if (!sec.is_array())
    {
        return PulseError{ ErrorCode::ConfigInvalidValue,
                           "real_accounts must be an array of tables "
                           "([[real_accounts]])" };
    }

    static const std::set<std::string> kAllowed{
        "id",          "name",      "enabled",    "api_key",
        "api_secret",  "bind_address", "control_port", "db_path",
    };

    std::size_t index = 0;

    for (const auto &entry : sec.as_array())
    {
        const std::string where =
            "[[real_accounts]] entry " + std::to_string(index);

        if (!entry.is_table())
        {
            return PulseError{ ErrorCode::ConfigInvalidValue,
                               where + " must be a table" };
        }

        for (const auto &pair : entry.as_table())
        {
            if (0 == kAllowed.count(pair.first))
            {
                return PulseError{ ErrorCode::ConfigInvalidValue,
                                   where + " unknown key '" + pair.first + "'" };
            }
        }

        RealAccountConfig acct;
        PulseError err;

        err = readRealAccountScalar(entry, "id", acct.id, where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "name", acct.name, where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "enabled", acct.enabled, where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "api_key", acct.apiKey, where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "api_secret", acct.apiSecret, where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "bind_address", acct.bind_address,
                                    where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountInteger(entry, "control_port", acct.control_port,
                                     where);
        if (ErrorCode::Ok != err.code) { return err; }

        err = readRealAccountScalar(entry, "db_path", acct.db_path, where);
        if (ErrorCode::Ok != err.code) { return err; }

        if (acct.name.empty())
        {
            acct.name = acct.id;
        }

        out.push_back(std::move(acct));
        ++index;
    }

    return {};
}

PulseError parseSqlite(const toml::value &root, SqliteConfig &out)
{
    if (!root.contains("sqlite"))
    {
        return {};
    }

    const auto &sec = root.at("sqlite");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.dbPath = toml::find_or(sec, "dbPath", out.dbPath);
    out.tradeDbByAccount =
        toml::find_or(sec, "trade_db_by_account", out.tradeDbByAccount);
    out.recordMarketData = toml::find_or(sec, "record_market", out.recordMarketData);
    out.recordSignals = toml::find_or(sec, "record_signals", out.recordSignals);

    // M31: daily kline archival sync (opt-in, defaults false).
    out.dailyKlineSync = toml::find_or(sec, "daily_kline_sync", out.dailyKlineSync);
    out.dailySyncHour =
        static_cast<int>(toml::find_or(sec, "daily_sync_hour",
                                       static_cast<int>(out.dailySyncHour)));

    // M30: skip_kline_markets = ["futures"] — markets whose kline_bars
    // persistence is disabled (ticker_ticks unaffected).
    if (sec.contains("skip_kline_markets"))
    {
        const auto &arr = sec.at("skip_kline_markets");
        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "sqlite.skip_kline_markets must be an array of strings"};
        }

        out.skipKlineMarkets.clear();
        std::size_t idx = 0;
        for (const auto &elem : arr.as_array())
        {
            if (!elem.is_string())
            {
                return PulseError{ErrorCode::ConfigInvalidValue,
                                  "sqlite.skip_kline_markets[" + std::to_string(idx)
                                      + "] must be a string"};
            }
            MarketType mt{};
            auto err = parseMarketType(elem.as_string(), mt);
            if (ErrorCode::Ok != err.code)
            {
                return PulseError{err.code,
                                  "sqlite.skip_kline_markets[" + std::to_string(idx)
                                      + "]: " + err.message};
            }
            out.skipKlineMarkets.push_back(mt);
            ++idx;
        }
    }

    return {};
}

// [backtest] — kline-store / backtest tooling (M33). Optional section.
PulseError parseBacktest(const toml::value &root, BacktestConfig &out)
{
    if (!root.contains("backtest"))
    {
        return {};
    }

    const auto &sec = root.at("backtest");

    out.store_db = toml::find_or(sec, "store_db", out.store_db);
    out.contract_cache_path =
        toml::find_or(sec, "contract_cache_path", out.contract_cache_path);

    if (sec.contains("store_symbols"))
    {
        const auto &arr = sec.at("store_symbols");
        if (!arr.is_array())
        {
            return PulseError{ErrorCode::ConfigInvalidValue,
                              "backtest.store_symbols must be an array of strings"};
        }
        out.store_symbols.clear();
        std::size_t idx = 0;
        for (const auto &elem : arr.as_array())
        {
            if (!elem.is_string())
            {
                return PulseError{ErrorCode::ConfigInvalidValue,
                                  "backtest.store_symbols[" + std::to_string(idx)
                                      + "] must be a string"};
            }
            out.store_symbols.push_back(elem.as_string());
            ++idx;
        }
    }
    return {};
}

PulseError parseGrid(const toml::value &root, GridConfig &out)
{
    if (!root.contains("grid"))
    {
        return {};
    }

    const auto &sec = root.at("grid");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.symbol = toml::find_or(sec, "symbol", out.symbol);
    out.market_type = toml::find_or(sec, "market_type", out.market_type);
    out.trend_gate_source_id = toml::find_or(
        sec, "trend_gate_source_id", out.trend_gate_source_id);
    out.levels = toml::find_or(sec, "levels", out.levels);
    out.qty_per_level = toml::find_or(sec, "qty_per_level", out.qty_per_level);
    out.step_mode = toml::find_or(sec, "step_mode", out.step_mode);
    out.step_fixed = toml::find_or(sec, "step_fixed", out.step_fixed);
    out.step_atr_mult = toml::find_or(sec, "step_atr_mult", out.step_atr_mult);
    out.step_min = toml::find_or(sec, "step_min", out.step_min);
    out.step_max = toml::find_or(sec, "step_max", out.step_max);
    out.atr_period = toml::find_or(sec, "atr_period", out.atr_period);
    out.tp_distance_steps = toml::find_or(
        sec, "tp_distance_steps", out.tp_distance_steps);
    out.anchor_offset_steps = toml::find_or(
        sec, "anchor_offset_steps", out.anchor_offset_steps);
    out.lower_reanchor_steps = toml::find_or(
        sec, "lower_reanchor_steps", out.lower_reanchor_steps);
    // upper_reanchor_steps removed (M27 PR-6): no upward re-anchor exists in
    // the v2 spec — a breakout goes to protection line A instead. A leftover
    // key in a toml is silently ignored by find_or.
    out.protect_line_a_steps = toml::find_or(
        sec, "protect_line_a_steps", out.protect_line_a_steps);
    out.protect_line_b_usd = toml::find_or(
        sec, "protect_line_b_usd", out.protect_line_b_usd);
    out.daily_loss_limit_usd = toml::find_or(
        sec, "daily_loss_limit_usd", out.daily_loss_limit_usd);
    out.daily_reset_hour = toml::find_or(
        sec, "daily_reset_hour", out.daily_reset_hour);
    out.reanchor_cooldown_min = toml::find_or(
        sec, "reanchor_cooldown_min", out.reanchor_cooldown_min);
    out.spike_freeze_min = toml::find_or(
        sec, "spike_freeze_min", out.spike_freeze_min);
    out.spike_pct = toml::find_or(sec, "spike_pct", out.spike_pct);
    out.spike_atr_mult = toml::find_or(
        sec, "spike_atr_mult", out.spike_atr_mult);
    out.state_file = toml::find_or(sec, "state_file", out.state_file);
    out.force = toml::find_or(sec, "force", out.force);

    return {};
}

PulseError parseGoldTrader(const toml::value &root, GoldTraderConfig &out)
{
    if (!root.contains("gold_trader"))
    {
        return {};
    }

    const auto &sec = root.at("gold_trader");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.symbol = toml::find_or(sec, "symbol", out.symbol);
    out.hard_stop_usd =
        findDouble(sec, "hard_stop_usd", out.hard_stop_usd);
    out.breakeven_trigger_usd =
        findDouble(sec, "breakeven_trigger_usd", out.breakeven_trigger_usd);
    out.supertrend_buffer_usd =
        findDouble(sec, "supertrend_buffer_usd", out.supertrend_buffer_usd);
    out.peak_drawdown_usd =
        findDouble(sec, "peak_drawdown_usd", out.peak_drawdown_usd);
    out.peak_trail_arm_usd =
        findDouble(sec, "peak_trail_arm_usd", out.peak_trail_arm_usd);
    out.supertrend_period =
        findDouble(sec, "supertrend_period", out.supertrend_period);
    out.supertrend_multiplier =
        findDouble(sec, "supertrend_multiplier", out.supertrend_multiplier);
    out.contract_volume =
        findDouble(sec, "contract_volume", out.contract_volume);
    out.poll_interval_ms =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "poll_interval_ms",
                          static_cast<int>(out.poll_interval_ms)));
    out.retry_cooldown_sec =
        static_cast<std::uint32_t>(
            toml::find_or(sec, "retry_cooldown_sec",
                          static_cast<int>(out.retry_cooldown_sec)));
    out.exchange_stop =
        toml::find_or(sec, "exchange_stop", out.exchange_stop);

    if (sec.contains("market_type"))
    {
        const std::string mt_str = toml::find<std::string>(sec, "market_type");
        auto err = parseMarketType(mt_str, out.market_type);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    return {};
}

PulseError parseFundingWatch(const toml::value &root, FundingWatchConfig &out)
{
    if (!root.contains("funding_watch"))
    {
        return {};
    }

    const auto &sec = root.at("funding_watch");

    out.enabled = toml::find_or(sec, "enabled", out.enabled);
    out.threshold = toml::find_or(sec, "threshold", out.threshold);
    out.consec_events = toml::find_or(sec, "consec_events", out.consec_events);
    out.poll_sec = toml::find_or(sec, "poll_sec", out.poll_sec);
    if (sec.contains("symbols") && sec.at("symbols").is_array())
    {
        out.symbols.clear();
        for (const auto &sym : sec.at("symbols").as_array())
        {
            out.symbols.push_back(sym.as_string());
        }
    }

    return {};
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Result<PulseConfig> loadConfigFile(const std::filesystem::path &path)
{
    // Stage 1: Check file existence.
    if (!std::filesystem::exists(path))
    {
        return PulseError{ErrorCode::ConfigFileNotFound,
                          "config file not found: " + path.string()};
    }

    // Stage 2: Parse TOML syntax.
    toml::value root;

    try
    {
        root = toml::parse(path.string());
    }
    catch (const toml::syntax_error &e)
    {
        return PulseError{ErrorCode::ConfigParseError, e.what()};
    }
    catch (const toml::file_io_error &e)
    {
        return PulseError{ErrorCode::ConfigFileNotFound, e.what()};
    }

    // Stage 3: Resolve from_env: values.
    auto env_err = resolveEnvVars(root, "");

    if (ErrorCode::Ok != env_err.code)
    {
        return env_err;
    }

    // Stage 4: Map TOML sections to config structs.
    PulseConfig cfg; // All fields start with config.hpp defaults.

    // Each parser returns early if its section is absent.
    auto err = parseExchange(root, cfg.exchange);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseLog(root, cfg.log);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseSymbolArray(root, "symbols", cfg.symbols);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseSymbolArray(root, "watch_symbols", cfg.watch_symbols);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseAi(root, cfg.ai);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseTwitter(root, cfg.twitter);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseNews(root, cfg.news);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseRisk(root, cfg.risk);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseStrategy(root, cfg.strategy);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseControl(root, cfg.control);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseExecution(root, cfg.execution);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parsePaper(root, cfg.paper);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseSimAccount(root, cfg.sim_account);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseGt(root, cfg.gt);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseRealAccounts(root, cfg.real_accounts);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseSqlite(root, cfg.sqlite);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseGrid(root, cfg.grid);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseFundingWatch(root, cfg.funding_watch);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseGoldTrader(root, cfg.gold_trader);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    err = parseBacktest(root, cfg.backtest);

    if (ErrorCode::Ok != err.code)
    {
        return err;
    }

    // Top-level default_market_type.
    if (root.contains("default_market_type"))
    {
        std::string mt_str = toml::find<std::string>(root, "default_market_type");
        err = parseMarketType(mt_str, cfg.default_market_type);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    // Top-level active_market — the single trading direction active at startup.
    if (root.contains("active_market"))
    {
        std::string am_str = toml::find<std::string>(root, "active_market");
        err = parseMarketType(am_str, cfg.active_market);

        if (ErrorCode::Ok != err.code)
        {
            return err;
        }
    }

    return cfg;
}

} // namespace pulse
