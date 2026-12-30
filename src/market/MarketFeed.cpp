// market_feed.cpp — MarketFeed dispatcher implementation (Layer 3 Market Data)

#include "market/MarketFeed.hpp"

#include "exchange/EndpointRouter.hpp"
#include "logging/Logger.hpp"
#include "market/MarketDataSink.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <vector>

namespace pulse::market
{

using namespace pulse::logging;
using pulse::exchange::EndpointRouter;

namespace
{

/// Current wall-clock time in Unix milliseconds (pulse::now() returns ns).
std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// Kline ring size per symbol.
///
/// The CFD REST poll returns at most 500 bars per request. The live engine
/// additionally seeds older bars from the recorded kline DB at startup, and
/// the GT 15m member needs 60 x 15m = 900 x 1m for its warm-up. 1000 covers
/// both with margin; the buffer is a few hundred KB per symbol.
constexpr std::size_t kKlineBufferCapacity = 1000;

} // namespace

std::int64_t MarketFeed::cfdFailureBackoffMs(int consecutive_failures,
                                             std::int64_t cap_ms)
{
    if (consecutive_failures < 2 || cap_ms <= 0)
    {
        return 0;
    }
    // Clamp the exponent before shifting so an arbitrarily long outage can
    // never overflow the base: the result is capped at 10 s by default anyway.
    const int exponent = std::min(consecutive_failures - 2, 30);
    const std::int64_t raw = kCfdFailureBackoffBaseMs << exponent;
    return std::min(raw, cap_ms);
}

MarketFeed::MarketFeed(exchange::GateWsClient *ws_client, exchange::GateRestClient &rest_client,
                       MarketType market_type, std::mutex *rest_mutex,
                       bool load_symbol_metadata)
    : m_wsClient{ ws_client }
    , m_restClient{ rest_client }
    , m_marketType{ market_type }
    , m_restMutex{ rest_mutex }
    , m_loadSymbolMetadata{ load_symbol_metadata }
    , m_symbolRegistry{ rest_client, market_type }
{
}

MarketFeed::~MarketFeed()
{
    // The poll thread is declared before the feed's data members, so implicit
    // destruction would destroy those first and leave a running pollLoop()
    // touching freed members. Join it here, silently (Logger may be gone).
    if (m_pollThread.joinable())
    {
        m_pollThread.request_stop();
        m_pollThread.join();
    }
}

void MarketFeed::start(const std::vector<Symbol> &symbols)
{
    const std::string mt_label = toString(m_marketType);
    PULSE_LOG_INFO("market", "Starting {} MarketFeed for {} symbols", mt_label, symbols.size());

    // 1. Load symbol metadata from REST (CFD requires the symbol list for the
    //    authenticated /tradfi/symbols/detail query). The credential-less
    //    simulated stack opts out: it can never call the authenticated CFD
    //    detail endpoint, and its contract volumes come from the paper config.
    if (!m_loadSymbolMetadata)
    {
        PULSE_LOG_INFO("market",
                       "Symbol metadata load disabled — continuing without metadata");
    }
    else if (!m_symbolRegistry.loadFromRest(symbols))
    {
        // loadFromRest() already logs a credential-less CFD skip at INFO; do
        // not turn that expected skip into a WARN. A real fetch failure (an
        // authenticated CFD failure or a spot/futures REST error) still WARNs.
        if (MarketType::Cfd == m_marketType && !m_restClient.hasCredentials())
        {
            PULSE_LOG_DEBUG("market",
                            "CFD symbol metadata skipped without credentials — "
                            "continuing without metadata");
        }
        else
        {
            PULSE_LOG_WARN("market",
                           "Failed to load symbol registry — continuing without metadata");
        }
    }

    // 2. Create per-symbol K-line buffers.
    for (const auto &symbol : symbols)
    {
        m_klineBuffers.try_emplace(symbol, kKlineBufferCapacity);
    }

    m_subscribedSymbols = symbols;

    // 3a. TradFi CFD: no WebSocket channel — run the REST polling loop instead.
    if (MarketType::Cfd == m_marketType)
    {
        m_pollThread = std::jthread([this](std::stop_token st) { pollLoop(std::move(st)); });
        PULSE_LOG_INFO("market", "cfd MarketFeed started — REST poll thread for {} symbols",
                       symbols.size());
        return;
    }

    // 3b. Subscribe to WebSocket channels (market-type-aware).
    if (nullptr == m_wsClient)
    {
        PULSE_LOG_ERROR("market", "{} MarketFeed: ws_client is null for a WS-based market",
                        mt_label);
        return;
    }

    const std::string tickers_ch = EndpointRouter::wsChannel(m_marketType, "tickers");
    const std::string candlesticks_ch = EndpointRouter::wsChannel(m_marketType, "candlesticks");

    // Tickers: real-time price updates.
    m_wsClient->subscribe(tickers_ch,
        symbols,
        [this](const nlohmann::json &result, const nlohmann::json &full_frame)
        { onTickerUpdate(result, full_frame); });

    // Order book: incremental updates, 100ms interval, 20 levels.
    // Gate.io requires per-symbol subscription with channel "order_book_update".
    // Supported levels: 20, 50, 100 (level 10 removed 2024-11-18).
    // Payload format: [contract, interval, limit] — e.g. ["BTC_USDT", "100ms", "20"]
    const std::string orderbook_update_ch = EndpointRouter::wsChannel(m_marketType, "order_book_update");
    for (const auto &symbol : symbols)
    {
        std::vector<std::string> ob_payload = { symbol, "100ms", "20" };
        m_wsClient->subscribe(orderbook_update_ch,
            ob_payload,
            [this](const nlohmann::json &result, const nlohmann::json &full_frame)
            { onOrderbookUpdate(result, full_frame); });
    }

    // K-lines: 1-minute interval.
    // Gate.io format: payload = ["1m", "<contract>"] — the server parses the
    // array positionally as [interval, timezone, contract], so batching more
    // than one symbol in a single payload puts the second symbol into the
    // timezone slot ("invalid timezone provided: <symbol>"). Subscribe per
    // symbol, exactly like the order-book channel below.
    for (const auto &symbol : symbols)
    {
        std::vector<std::string> kline_payload = { "1m", symbol };
        // Futures candlestick pushes carry NO contract in the frame (unlike
        // tickers) — capture the subscribed symbol here, or every futures
        // kline would fall back into the first subscribed symbol's buffer.
        m_wsClient->subscribe(candlesticks_ch,
            kline_payload,
            [this, symbol](const nlohmann::json &result, const nlohmann::json &full_frame)
            { onKlineUpdate(result, full_frame, symbol); });
    }

    PULSE_LOG_INFO("market", "{} MarketFeed started — subscribed to {} symbols",
                   mt_label, symbols.size());
}

void MarketFeed::stop()
{
    PULSE_LOG_INFO("market", "Stopping {} MarketFeed", toString(m_marketType));

    // TradFi CFD: stop and join the REST poll thread.
    if (MarketType::Cfd == m_marketType)
    {
        if (m_pollThread.joinable())
        {
            m_pollThread.request_stop();
            m_pollThread.join();
        }
        m_subscribedSymbols.clear();
        return;
    }

    if (nullptr != m_wsClient)
    {
        m_wsClient->unsubscribe(EndpointRouter::wsChannel(m_marketType, "tickers"));
        m_wsClient->unsubscribe(EndpointRouter::wsChannel(m_marketType, "order_book_update"));
        m_wsClient->unsubscribe(EndpointRouter::wsChannel(m_marketType, "candlesticks"));
    }
    m_subscribedSymbols.clear();
}

TickerCache &MarketFeed::tickerCache()
{
    return m_tickerCache;
}

void MarketFeed::setTickerPollingEnabled(bool enabled)
{
    m_tickerPollingEnabled.store(enabled, std::memory_order_relaxed);
}

SymbolRegistry &MarketFeed::symbolRegistry()
{
    return m_symbolRegistry;
}

KlineBuffer &MarketFeed::getKlineBuffer(const Symbol &symbol)
{
    // Create buffer if it doesn't exist (lazy initialization).
    auto it = m_klineBuffers.find(symbol);
    if (it == m_klineBuffers.end())
    {
        m_klineBuffers.try_emplace(symbol, kKlineBufferCapacity);
        it = m_klineBuffers.find(symbol);
    }
    return it->second;
}

OrderBookManager &MarketFeed::orderbookManager()
{
    return m_orderbookManager;
}

std::optional<std::int64_t> MarketFeed::lastKlineFetchMs(
    const Symbol &symbol) const
{
    std::shared_lock<std::shared_mutex> lock(m_klineFetchMutex);
    const auto it = m_lastKlineFetchMs.find(symbol);
    if (m_lastKlineFetchMs.end() == it)
    {
        return std::nullopt;
    }
    return it->second;
}

FeedStats MarketFeed::stats() const
{
    return FeedStats{
        .ticker_count    = m_tickerCount.load(std::memory_order_relaxed),
        .orderbook_count = m_orderbookCount.load(std::memory_order_relaxed),
        .kline_count     = m_klineCount.load(std::memory_order_relaxed),
    };
}

void MarketFeed::setMarketDataSink(MarketDataSink *sink)
{
    m_dataSink = sink;
}

void MarketFeed::setKlineListener(KlineListener listener)
{
    m_klineListener = std::move(listener);
}

void MarketFeed::onTickerUpdate(const nlohmann::json &result, const nlohmann::json &full_frame)
{
    // Gate.io ticker format:
    //
    // Spot — result is a JSON object:
    //   { "currency_pair": "BTC_USDT", "last": "50000", ... }
    //
    // Futures — result is a JSON ARRAY with one element:
    //   [{ "contract": "BTC_USDT", "last": "50000.5", ... }]
    //
    // Processing: unwrap array to iterate, then handle each ticker uniformly.

    const auto process_ticker = [this](const nlohmann::json &item)
    {
        if (!item.is_object())
        {
            return;
        }

        Ticker ticker;

        // Determine format by checking which identifier field is present.
        if (item.contains("contract"))
        {
            // Futures ticker format.
            ticker.symbol = item["contract"].get<std::string>();

            auto last_opt = safeParseDouble(item["last"].get<std::string>());
            if (!last_opt.has_value())
            {
                PULSE_LOG_WARN("market", "Malformed futures ticker 'last' for {}, skipping",
                               ticker.symbol);
                return;
            }
            ticker.last = last_opt.value();

            if (item.contains("mark_price") && !item["mark_price"].is_null())
            {
                ticker.mark_price = safeParseDouble(item["mark_price"].get<std::string>()).value_or(0.0);
            }

            if (item.contains("index_price") && !item["index_price"].is_null())
            {
                ticker.index_price = safeParseDouble(item["index_price"].get<std::string>()).value_or(0.0);
            }

            if (item.contains("funding_rate") && !item["funding_rate"].is_null())
            {
                ticker.funding_rate = safeParseDouble(item["funding_rate"].get<std::string>()).value_or(0.0);
            }

            if (item.contains("volume_24h") && !item["volume_24h"].is_null())
            {
                ticker.volume_24h = safeParseDouble(item["volume_24h"].get<std::string>()).value_or(0.0);
            }

            if (item.contains("change_percentage"))
            {
                ticker.change_pct = safeParseDouble(item["change_percentage"].get<std::string>()).value_or(0.0);
            }

            ticker.bid = 0.0;
            ticker.ask = 0.0;
        }
        else if (item.contains("currency_pair"))
        {
            // Spot ticker format.
            ticker.symbol = item["currency_pair"].get<std::string>();

            auto last_opt = safeParseDouble(item["last"].get<std::string>());
            if (!last_opt.has_value())
            {
                PULSE_LOG_WARN("market", "Malformed spot ticker 'last' for {}, skipping",
                               ticker.symbol);
                return;
            }
            ticker.last = last_opt.value();
            ticker.bid = safeParseDouble(item["highest_bid"].get<std::string>()).value_or(0.0);
            ticker.ask = safeParseDouble(item["lowest_ask"].get<std::string>()).value_or(0.0);
            ticker.volume_24h = safeParseDouble(item["base_volume"].get<std::string>()).value_or(0.0);
            ticker.change_pct = safeParseDouble(item["change_percentage"].get<std::string>()).value_or(0.0);
        }
        else
        {
            return; // Unknown format.
        }

        ticker.timestamp = nowMs(); // Stamp receive time (was hardcoded 0).
        m_tickerCache.update(ticker.symbol, ticker);
        m_tickerCount.fetch_add(1, std::memory_order_relaxed);
        if (m_dataSink)
        {
            m_dataSink->onTicker(ticker.symbol, m_marketType, ticker);
        }
    };

    if (result.is_array())
    {
        for (const auto &item : result)
        {
            process_ticker(item);
        }
    }
    else
    {
        process_ticker(result);
    }

    // Apply timestamp from outer frame to all updated tickers (batch).
    if (full_frame.contains("time"))
    {
        // Timestamp is informational — already stored per-ticker above as 0.
        // For precise timestamp tracking, a second pass would be needed.
        // This is acceptable for monitoring purposes.
    }
}

void MarketFeed::onOrderbookUpdate(const nlohmann::json &result, const nlohmann::json &full_frame)
{
    const std::string event = full_frame.value("event", "");

    // Gate.io futures.order_book_update format (compact):
    //   {"U": first_id, "u": last_id, "a": [{"p":"price","s":size},...],
    //    "b": [...], "l":"20", "s":"BTC_USDT", "t": timestamp_ms}
    //
    // Convert to OrderBookManager's expected format:
    //   {"lastUpdateId": N, "bids": [[price,qty],...], "asks": [[price,qty],...]}

    if (!result.is_object())
    {
        return;
    }

    // Extract symbol — try spot "s", legacy futures "c", then order_book_update "contract".
    // Note: order_book_update uses "s" for symbol (same as spot).
    std::string symbol;
    if (result.contains("s") && result["s"].is_string())
    {
        symbol = result["s"].get<std::string>();
    }
    else if (result.contains("c"))
    {
        symbol = result["c"].get<std::string>();
    }
    else if (result.contains("contract"))
    {
        symbol = result["contract"].get<std::string>();
    }

    if (symbol.empty())
    {
        return;
    }

    // Convert compact format to OrderBookManager format.
    nlohmann::json converted;

    // Update ID: "u" (lowercase) → "lastUpdateId"
    if (result.contains("u"))
    {
        converted["lastUpdateId"] = result["u"];
    }
    else if (result.contains("lastUpdateId"))
    {
        converted["lastUpdateId"] = result["lastUpdateId"];
    }

    // Convert bids: "b" array of {"p":..., "s":...} → [[price, qty], ...]
    auto convert_levels = [](const nlohmann::json &src) -> nlohmann::json
    {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto &level : src)
        {
            if (level.contains("p") && level.contains("s"))
            {
                arr.push_back({ level["p"], level["s"] });
            }
            else if (level.is_array() && level.size() >= 2)
            {
                arr.push_back(level);
            }
        }
        return arr;
    };

    if (result.contains("b"))
    {
        converted["bids"] = convert_levels(result["b"]);
    }
    else if (result.contains("bids"))
    {
        converted["bids"] = result["bids"];
    }

    if (result.contains("a"))
    {
        converted["asks"] = convert_levels(result["a"]);
    }
    else if (result.contains("asks"))
    {
        converted["asks"] = result["asks"];
    }

    converted["time"] = full_frame.value("time", static_cast<std::int64_t>(0));

    // Gate.io: event "all" = full snapshot, event "update" = incremental delta.
    if ("all" == event || !m_orderbookManager.contains(symbol))
    {
        m_orderbookManager.applySnapshot(symbol, converted);
    }
    else
    {
        m_orderbookManager.applyDelta(symbol, converted);
    }

    m_orderbookCount.fetch_add(1, std::memory_order_relaxed);
}

void MarketFeed::onKlineUpdate(const nlohmann::json &result,
                               const nlohmann::json &full_frame,
                               const std::string &fallback_symbol)
{
    // Gate.io K-line format:
    //
    // Spot — result is a JSON object:
    //   result: { "t": 123, "o": "50000", "c": "50001", "h": "50100", "l": "49900",
    //             "v": "123.45", "n": "1m", "a": "6172800" }
    //   Symbol: full_frame["currency_pair"] = "BTC_USDT"
    //
    // Futures — result is a JSON ARRAY with one element (probed 08-21):
    //   result: [{ "t": 123, "o": "50000", "c": "50001", "h": "50100", "l": "49900",
    //              "v": 120, "n": "1m_ETH_USDT", "w": false }]
    //   Symbol: NO "contract" field — the contract rides in "n" as
    //   "<interval>_<contract>". parseKlineSymbol strips the prefix.
    //
    // Processing:
    //   1. Normalize result to an iterable list of candle objects
    //   2. Extract symbol per candle — spot carries it in the outer frame;
    //      futures pushes carry NO symbol at all (unlike tickers), so the
    //      per-subscription captured symbol is the authority.
    //   3. Parse OHLCV and push to the appropriate KlineBuffer

    // 1. Normalize: build a list of candle references to process uniformly.
    //    For spot (object), wrap in a single-element span.
    //    For futures (array), iterate directly.
    const auto process_candle = [this, &full_frame, fallback_symbol](
                                    const nlohmann::json &candle)
    {
        if (!candle.is_object() || !candle.contains("t"))
        {
            return;
        }

        // 2. Extract symbol — location differs by market type.
        std::string symbol;
        if (full_frame.contains("currency_pair"))
        {
            // Spot: symbol in outer frame.
            symbol = full_frame["currency_pair"].get<std::string>();
        }
        else if (candle.contains("contract"))
        {
            // Futures: symbol in each candle element (some endpoints do).
            symbol = candle["contract"].get<std::string>();
        }
        else if (candle.contains("n") && candle["n"].is_string())
        {
            // Futures candlestick pushes carry no "contract" — the contract
            // rides in "n" as "<interval>_<contract>" (e.g. "1m_ETH_USDT",
            // probed 08-21). Spot never reaches here (currency_pair wins).
            const std::string n = candle["n"].get<std::string>();
            const auto pos = n.find('_');
            symbol = pos == std::string::npos ? n : n.substr(pos + 1);
        }
        else
        {
            // Last resort: the per-subscription captured symbol (safe for
            // endpoints whose pushes carry no symbol at all).
            symbol = fallback_symbol;
            if (symbol.empty() && !m_subscribedSymbols.empty())
            {
                symbol = m_subscribedSymbols[0];
            }
        }

        if (symbol.empty())
        {
            return;
        }

        // 3. Parse OHLCV fields.
        Kline kline;
        kline.open_time = candle["t"].is_string()
            ? std::stoll(candle["t"].get<std::string>()) * 1000
            : candle["t"].get<std::int64_t>() * 1000; // Convert to ms.
        kline.close_time = kline.open_time + 60000; // 1 minute later.

        auto open  = safeParseDouble(candle["o"].get<std::string>());
        auto high  = safeParseDouble(candle["h"].get<std::string>());
        auto low   = safeParseDouble(candle["l"].get<std::string>());
        auto close = safeParseDouble(candle["c"].get<std::string>());

        // Volume: may be string (spot) or integer (futures).
        std::optional<double> vol;
        if (candle["v"].is_string())
        {
            vol = safeParseDouble(candle["v"].get<std::string>());
        }
        else if (candle["v"].is_number())
        {
            vol = candle["v"].get<double>();
        }

        if (!open || !high || !low || !close || !vol)
        {
            PULSE_LOG_WARN("market", "Malformed kline OHLCV for {}, skipping", symbol);
            return;
        }

        kline.open   = open.value();
        kline.high   = high.value();
        kline.low    = low.value();
        kline.close  = close.value();

        // Futures volume is in contracts — convert to base currency (e.g., BTC)
        // via quanto_multiplier (1 contract = quanto_multiplier BTC).
        // Spot volume is already in base currency (multiplier defaults to 1.0).
        auto info = m_symbolRegistry.get(symbol);
        kline.volume = vol.value() * (info ? info->quanto_multiplier : 1.0);

        // 4. Decide whether this bar is final.
        //    Futures pushes carry "w" (true = candle closed). Spot pushes have
        //    no flag, so the bar is final once its close_time has passed on the
        //    local clock. Never assume closed: the pre-2026-11-14 code marked
        //    every push closed=true, which let strategies act on a forming
        //    candle (the B6 risk in the 10-04 gap analysis).
        bool is_closed = false;
        if (candle.contains("w") && candle["w"].is_boolean())
        {
            is_closed = candle["w"].get<bool>();
        }
        else
        {
            is_closed = nowMs() >= kline.close_time;
        }
        kline.closed = is_closed;

        // 5. Upsert instead of append. Gate re-pushes the same 1-minute bar
        //    every couple of seconds while it forms; the old unconditional
        //    append filled the 500-slot ring with duplicates (measured
        //    2026-11-14: 500 slots covering only 17 distinct minutes).
        auto &buffer = getKlineBuffer(symbol);
        const bool appended = buffer.updateOrPush(kline);
        if (appended)
        {
            m_klineCount.fetch_add(1, std::memory_order_relaxed);
        }

        // 6. Emit exactly one event per bar, and only once it is final.
        //    A forming bar would otherwise be persisted with a half-formed
        //    OHLC and pushed to strategy runtimes as if it were tradeable.
        if (is_closed)
        {
            auto emitted = m_lastEmittedKline.find(symbol);
            if (emitted == m_lastEmittedKline.end()
                || emitted->second < kline.open_time)
            {
                m_lastEmittedKline[symbol] = kline.open_time;
                if (m_dataSink)
                {
                    m_dataSink->onKline(symbol, m_marketType, kline);
                }
                if (m_klineListener)
                {
                    m_klineListener(symbol, m_marketType, kline);
                }
            }
        }
    };

    if (result.is_array())
    {
        // Futures format: array of candle objects.
        for (const auto &candle : result)
        {
            process_candle(candle);
        }
    }
    else if (result.is_object())
    {
        // Spot format: single candle object.
        process_candle(result);
    }
}

// ---------------------------------------------------------------------------
// TradFi CFD — REST polling mode
// ---------------------------------------------------------------------------

std::optional<Ticker> MarketFeed::parseCfdTicker(const nlohmann::json &obj,
                                                 const Symbol &symbol)
{
    if (!obj.is_object() || !obj.contains("last_price"))
    {
        return std::nullopt;
    }

    Ticker ticker;
    ticker.symbol = symbol;
    ticker.last   = safeParseDouble(obj["last_price"].get<std::string>()).value_or(0.0);
    if (ticker.last <= 0.0)
    {
        return std::nullopt;
    }

    if (obj.contains("bid_price") && obj["bid_price"].is_string())
    {
        ticker.bid = safeParseDouble(obj["bid_price"].get<std::string>()).value_or(0.0);
    }
    if (obj.contains("ask_price") && obj["ask_price"].is_string())
    {
        ticker.ask = safeParseDouble(obj["ask_price"].get<std::string>()).value_or(0.0);
    }
    if (obj.contains("price_change") && obj["price_change"].is_string())
    {
        ticker.change_pct = safeParseDouble(obj["price_change"].get<std::string>()).value_or(0.0);
    }
    // TradFi tickers carry no 24h volume — leave volume_24h at 0.
    ticker.timestamp = 0;
    return ticker;
}

std::optional<Kline> MarketFeed::parseCfdKline(const nlohmann::json &obj)
{
    if (!obj.is_object() || !obj.contains("t")
        || !obj.contains("o") || !obj.contains("h")
        || !obj.contains("l") || !obj.contains("c"))
    {
        return std::nullopt;
    }

    Kline kline;
    kline.open_time = obj["t"].is_string()
        ? std::stoll(obj["t"].get<std::string>()) * 1000
        : obj["t"].get<std::int64_t>() * 1000; // Unix seconds → ms.
    kline.close_time = kline.open_time + 60000; // 1m interval.

    auto open  = safeParseDouble(obj["o"].get<std::string>());
    auto high  = safeParseDouble(obj["h"].get<std::string>());
    auto low   = safeParseDouble(obj["l"].get<std::string>());
    auto close = safeParseDouble(obj["c"].get<std::string>());
    if (!open || !high || !low || !close)
    {
        return std::nullopt;
    }

    kline.open  = open.value();
    kline.high  = high.value();
    kline.low   = low.value();
    kline.close = close.value();
    kline.volume = 0.0; // TradFi klines carry no volume field.
    // TradFi's REST list includes the still-forming candle. Marking it closed
    // here pushed a half-formed OHLC to the sink/listener as if it were final
    // (2026-11-27 audit: the CFD REST path never notified closed-bar
    // consumers, and this flag was the other half of the problem).
    kline.closed = nowMs() >= kline.close_time;
    return kline;
}

void MarketFeed::pollLoop(std::stop_token stoken)
{
    PULSE_LOG_INFO("market", "CFD poll loop started");

    // Poll klines once per WALL-CLOCK minute, on the first loop iteration
    // after the boundary. The alignment matters: the upsert refreshes the
    // just-closed bar, so its final OHLC lands within ~1-2 s of the close
    // instead of waiting for an arbitrary 60 s timer phase. The first
    // iteration also backfills up to 500 candles (KlineBuffer capacity).
    std::int64_t last_kline_minute = -1;

    // Both fetch lambdas return false only when the REST request itself failed
    // (transport/HTTP error), so pollLoop can count consecutive failures per
    // endpoint. A 2xx with a missing/malformed payload is not a transport
    // failure and keeps the historical silent-return behaviour.
    const auto fetch_ticker = [this, &stoken](const Symbol &symbol) -> bool
    {
        Result<nlohmann::json> res;
        // Bounded read: a transport stall must not hold the feed thread for
        // the legacy 4 x 10 s retry tail (the feed has its own client and no
        // shared mutex, so a stall only delays market data, but stale ticks
        // still matter).
        if (m_restMutex)
        {
            std::lock_guard lock(*m_restMutex);
            res = m_restClient.getCfdTicker(symbol, /*bounded_read=*/true);
        }
        else
        {
            res = m_restClient.getCfdTicker(symbol, /*bounded_read=*/true);
        }
        if (stoken.stop_requested())
        {
            return true; // Loop is exiting; never counts as an endpoint failure.
        }
        if (!ok(res))
        {
            PULSE_LOG_WARN("market", "CFD ticker poll failed for {}: {}",
                           symbol, error(res).message);
            return false;
        }
        const auto &j = value(res);
        if (!j.contains("data") || !j["data"].is_object())
        {
            return true;
        }
        auto ticker_opt = parseCfdTicker(j["data"], symbol);
        if (ticker_opt)
        {
            ticker_opt->timestamp = nowMs(); // Stamp poll receive time (parser stays pure).
            m_tickerCache.update(ticker_opt->symbol, *ticker_opt);
            m_tickerCount.fetch_add(1, std::memory_order_relaxed);
            if (m_dataSink)
            {
                m_dataSink->onTicker(ticker_opt->symbol, m_marketType, *ticker_opt);
            }
        }
        return true;
    };

    const auto fetch_klines = [this, &stoken](const Symbol &symbol) -> bool
    {
        // Anchor chosen BEFORE the request: the response reflects server
        // state at or after this instant, so any bar whose close_time is
        // <= this value is guaranteed to be returned in its final form.
        const std::int64_t fetch_start_ms = nowMs();

        Result<nlohmann::json> res;
        if (m_restMutex)
        {
            std::lock_guard lock(*m_restMutex);
            res = m_restClient.getCfdKlines(symbol, 500, /*bounded_read=*/true);
        }
        else
        {
            res = m_restClient.getCfdKlines(symbol, 500, /*bounded_read=*/true);
        }
        if (stoken.stop_requested())
        {
            return true; // Loop is exiting; never counts as an endpoint failure.
        }
        if (!ok(res))
        {
            PULSE_LOG_WARN("market", "CFD kline poll failed for {}: {}",
                           symbol, error(res).message);
            return false;
        }
        const auto &j = value(res);
        if (!j.contains("data") || !j["data"].is_object()
            || !j["data"].contains("list") || !j["data"]["list"].is_array())
        {
            return true;
        }
        // Parse the whole batch first, then upsert in chronological order.
        //
        // Why not "push only candles newer than the newest known": the CFD
        // REST list includes the still-forming candle, and the old code
        // stored that partial OHLC at first sight and never refreshed it.
        // Every 1-minute bar was therefore frozen at a random offset inside
        // its minute, which poisons ATR/SuperTrend and any close-based
        // indicator. updateOrPush() refreshes the newest slot in place, so
        // each bar converges to its final OHLC on the poll after it closes.
        std::vector<Kline> parsed;
        parsed.reserve(j["data"]["list"].size());

        for (const auto &candle : j["data"]["list"])
        {
            auto kline_opt = parseCfdKline(candle);
            if (kline_opt)
            {
                parsed.push_back(*kline_opt);
            }
        }

        // The response order is not part of the API contract; sorting makes
        // the upsert safe even if Gate switches to newest-first.
        std::sort(parsed.begin(), parsed.end(),
                  [](const Kline &lhs, const Kline &rhs)
                  { return lhs.open_time < rhs.open_time; });

        auto &buffer = getKlineBuffer(symbol);
        for (const auto &kline : parsed)
        {
            if (buffer.updateOrPush(kline))
            {
                m_klineCount.fetch_add(1, std::memory_order_relaxed);
            }

            // Emit exactly one event per bar, once it is final — the same
            // contract as the WebSocket path. The forming candle is stored in
            // the buffer (its OHLC converges on later polls) but must not be
            // pushed to strategy runtimes or persisted as a closed bar.
            // Emission cannot be keyed on updateOrPush(): the bar is usually
            // first stored while forming, and the poll after its close only
            // refreshes it (updateOrPush returns false).
            if (!kline.closed)
            {
                continue;
            }
            auto emitted = m_lastEmittedKline.find(symbol);
            if (emitted != m_lastEmittedKline.end()
                && emitted->second >= kline.open_time)
            {
                continue;
            }
            m_lastEmittedKline[symbol] = kline.open_time;
            if (m_dataSink)
            {
                m_dataSink->onKline(symbol, m_marketType, kline);
            }
            if (m_klineListener)
            {
                m_klineListener(symbol, m_marketType, kline);
            }
        }

        // Record the anchor only when the response actually re-read the
        // newest buffered bar. A 2xx with an empty or truncated batch (an
        // exchange hiccup) must not advance the proof that a bar's OHLC is
        // final — the SuperTrend leg relies on this anchor and would
        // otherwise accept a partially formed bar.
        bool batch_covers_newest = false;
        if (!parsed.empty())
        {
            const auto newest = buffer.latest();
            batch_covers_newest =
                !newest.has_value() || parsed.back().open_time >= newest->open_time;
        }

        if (batch_covers_newest)
        {
            std::unique_lock<std::shared_mutex> lock(m_klineFetchMutex);
            m_lastKlineFetchMs[symbol] = fetch_start_ms;
        }
        return true;
    };

    // Gate's TradFi ticker endpoint allows 5 qps per IP; 200 ms is the
    // corresponding floor. The request itself is normally slower, so the
    // loop runs request-latency-bound and then yields this short window.
    // An optional env override lets a co-located lab paper engine poll much
    // more slowly without changing the live client's default behaviour (the
    // live client never sets this variable).
    std::chrono::milliseconds kTickerYieldInterval{200};
    if (const char *env = std::getenv("PULSE_CFD_TICKER_MIN_INTERVAL_MS"))
    {
        char *end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && *end == '\0' && parsed >= 200 && parsed <= 60000)
        {
            kTickerYieldInterval = std::chrono::milliseconds(parsed);
        }
    }
    if (kTickerYieldInterval != std::chrono::milliseconds(200))
    {
        PULSE_LOG_INFO("market", "CFD ticker poll min interval overridden to {} ms",
                       kTickerYieldInterval.count());
    }

    // Timeout-storm damping: one failure gate per CFD REST endpoint (ticker
    // and kline). A poll round that fails on any symbol increments that
    // endpoint's consecutive-failure count; a fully successful round resets
    // it. From the second consecutive failure on, the loop sleeps
    // cfdFailureBackoffMs() (1 s, 2 s, 4 s, 8 s, then the 10 s cap) before
    // touching the gated endpoint again. During an exchange timeout storm a
    // bounded read already costs 2 attempts x 4 s, so the unthrottled 200 ms
    // loop re-entered the client roughly every 7 s; the backoff cuts request
    // and log volume while the cap keeps quote-recovery latency bounded.
    // The gates are independent: a failing kline endpoint never stalls a
    // healthy ticker, and the wall-clock-minute kline check below keeps its
    // alignment (the backoff sleep wakes early when a new minute starts).
    CfdFailureGate ticker_gate;
    CfdFailureGate kline_gate;
    auto ticker_retry_at = std::chrono::steady_clock::now();
    auto kline_retry_at = std::chrono::steady_clock::now();

    while (!stoken.stop_requested())
    {
        // Ticker: request-latency-bound. The next request is sent as soon as
        // the previous one returns; the only floor is the 200 ms pacing below,
        // which keeps one symbol inside the TradFi ticker endpoint's 5 qps
        // budget even when a response is unusually fast. A feed that mirrors
        // another stack's cache (the co-hosted simulated account) disables
        // this, so the two accounts mark against one shared quote. K-lines
        // still poll below at one request per wall-clock minute.
        if (m_tickerPollingEnabled.load(std::memory_order_relaxed)
            && std::chrono::steady_clock::now() >= ticker_retry_at)
        {
            bool round_ok = true;
            for (const auto &symbol : m_subscribedSymbols)
            {
                if (!fetch_ticker(symbol))
                {
                    round_ok = false;
                }
                if (stoken.stop_requested())
                {
                    break;
                }
            }
            if (!stoken.stop_requested())
            {
                if (round_ok)
                {
                    ticker_gate.recordSuccess();
                    ticker_retry_at = std::chrono::steady_clock::now();
                }
                else
                {
                    ticker_gate.recordFailure();
                    ticker_retry_at = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(ticker_gate.backoffMs());
                }
            }
        }

        // Klines: once per wall-clock minute (see the alignment note above).
        const auto wall_minute = std::chrono::duration_cast<std::chrono::minutes>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (wall_minute != last_kline_minute
            && std::chrono::steady_clock::now() >= kline_retry_at)
        {
            bool round_ok = true;
            for (const auto &symbol : m_subscribedSymbols)
            {
                if (!fetch_klines(symbol))
                {
                    round_ok = false;
                }
                if (stoken.stop_requested())
                {
                    break;
                }
            }
            if (!stoken.stop_requested())
            {
                last_kline_minute = wall_minute;
                if (round_ok)
                {
                    kline_gate.recordSuccess();
                    kline_retry_at = std::chrono::steady_clock::now();
                }
                else
                {
                    kline_gate.recordFailure();
                    kline_retry_at = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(kline_gate.backoffMs());
                }
            }
        }

        // Yield the shared REST mutex for a short window after every cycle,
        // even when the request itself took longer than 200 ms. A tight retry
        // loop starved the engine's order/position REST calls on the same
        // mutex: the first mirrored open after the latency-bound change
        // waited ~8.5 s between its risk reservation and the venue submit
        // (2026-12-11). The ticker still runs at about 1/(request + 200 ms),
        // far above the old fixed 500 ms sleep and inside the 5 qps budget.
        // Sleep in short chunks so stop() stays responsive; the mutex is held
        // only per-request above, never during this wait.
        //
        // While an endpoint is in failure backoff the same chunked,
        // stop-token-aware sleep covers the backoff window: the next poll of
        // that endpoint happens only after its retry instant (at most the
        // 10 s cap). The loop still wakes early when a new wall-clock minute
        // starts so the minute-boundary kline refresh keeps its alignment.
        const auto cycle_start = std::chrono::steady_clock::now();
        auto next_wake = cycle_start + kTickerYieldInterval;
        if (m_tickerPollingEnabled.load(std::memory_order_relaxed)
            && ticker_retry_at > next_wake)
        {
            next_wake = ticker_retry_at;
        }
        if (wall_minute != last_kline_minute && kline_retry_at > cycle_start
            && kline_retry_at < next_wake)
        {
            next_wake = kline_retry_at;
        }
        for (auto slept_until = cycle_start;
             slept_until < next_wake && !stoken.stop_requested();
             slept_until = std::chrono::steady_clock::now())
        {
            const auto minute_now = std::chrono::duration_cast<std::chrono::minutes>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (minute_now != wall_minute)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    PULSE_LOG_INFO("market", "CFD poll loop stopped");
}

} // namespace pulse::market
