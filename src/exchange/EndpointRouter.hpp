#pragma once
// endpoint_router.hpp — Market-type-aware routing for Gate.io REST/WS endpoints (Layer 1 Exchange)
//
// Pure-function utility class that maps MarketType to the correct:
//   1. REST API path prefix (spot vs futures)
//   2. WebSocket channel prefix (spot.* vs futures.*)
//   3. Ping/pong channel names
//   4. WebSocket URL selection
//   5. REST endpoint builders for common queries
//
// All methods are static and stateless — no instance required.
// This enables the exchange layer to support both spot and futures markets
// through a single code path parameterised by MarketType.

#include "core/config.hpp"
#include "core/types.hpp"

#include <string>
#include <string_view>

namespace pulse::exchange
{

// ---------------------------------------------------------------------------
// EndpointRouter — static routing functions for Gate.io spot, futures and TradFi APIs
//
// Gate.io API structure:
//   Spot REST:    https://api.gateio.ws/api/v4/spot/...
//   Futures REST: https://api.gateio.ws/api/v4/futures/usdt/...
//   TradFi REST:  https://api.gateio.ws/api/v4/tradfi/... (CFD: no WebSocket)
//   Spot WS:      wss://api.gateio.ws/ws/v4/     (channels: spot.tickers, spot.ping, ...)
//   Futures WS:   wss://fx-ws.gateio.ws/v4/ws/usdt (channels: futures.tickers, futures.ping, ...)
// ---------------------------------------------------------------------------
class EndpointRouter
{
  public:
    /// REST API path prefix for the given market type.
    ///
    /// Spot:    "/api/v4/spot"
    /// Futures: "/api/v4/futures/usdt"
    /// Cfd:     "/api/v4/tradfi"
    [[nodiscard]] static std::string restPrefix(MarketType mt);

    /// WebSocket channel name prefix for the given market type.
    ///
    /// Spot:    "spot"
    /// Futures: "futures"
    /// Cfd:     "cfd" (no WS channels exist — defensive only)
    [[nodiscard]] static std::string wsPrefix(MarketType mt);

    /// Build a full WebSocket channel name: wsPrefix(mt) + "." + suffix.
    ///
    /// Examples:
    ///   wsChannel(Spot, "tickers")    → "spot.tickers"
    ///   wsChannel(Futures, "tickers") → "futures.tickers"
    [[nodiscard]] static std::string wsChannel(MarketType mt, std::string_view suffix);

    /// Server-initiated ping channel name.
    ///
    /// Spot:    "spot.ping"
    /// Futures: "futures.ping"
    [[nodiscard]] static std::string pingChannel(MarketType mt);

    /// Client reply pong channel name.
    ///
    /// Spot:    "spot.pong"
    /// Futures: "futures.pong"
    [[nodiscard]] static std::string pongChannel(MarketType mt);

    /// Select the appropriate WebSocket URL from ExchangeConfig.
    ///
    /// Spot:    config.wsUrl    (wss://api.gateio.ws/ws/v4/)
    /// Futures: config.futuresWsUrl (wss://fx-ws.gateio.ws/v4/ws/usdt)
    [[nodiscard]] static std::string selectWsUrl(const ExchangeConfig &cfg, MarketType mt);

    /// Whether the given market type uses JSON application-layer ping/pong.
    ///
    /// Spot uses JSON ping/pong (spot.ping → spot.pong).
    /// Futures uses RFC 6455 protocol-layer ping/pong (handled by websocketpp automatically),
    /// but also accepts JSON ping/pong — so the handler should still respond if one arrives.
    [[nodiscard]] static bool needsJsonPing(MarketType mt);

    // -----------------------------------------------------------------------
    // REST endpoint builders — common public/authenticated paths
    // -----------------------------------------------------------------------

    /// Path to list all trading instruments.
    ///
    /// Spot:    "/api/v4/spot/currency_pairs"
    /// Futures: "/api/v4/futures/usdt/contracts"
    [[nodiscard]] static std::string contractsPath(MarketType mt);

    /// Path to fetch ticker(s).
    ///
    /// Spot:    "/api/v4/spot/tickers"
    /// Futures: "/api/v4/futures/usdt/tickers"
    [[nodiscard]] static std::string tickersPath(MarketType mt);

    /// Path to historical candlesticks.
    ///
    /// Spot:    "/api/v4/spot/candlesticks"     (query: currency_pair, interval,
    ///                                            from, to, limit)
    /// Futures: "/api/v4/futures/usdt/candlesticks" (query: contract, interval,
    ///                                            from, to, limit)
    /// Cfd:     returns empty string (CFD klines live on the TradFi path —
    ///            see cfdKlinesPath(), which has no time-range support).
    ///
    /// Used by the backtest engine (M29) to fetch historical candles that
    /// were not captured locally in kline_bars.
    [[nodiscard]] static std::string klinesPath(MarketType mt);

    /// Path to fetch USDT-M funding-rate history (public; 180-day retention).
    ///
    /// Futures: "/api/v4/futures/usdt/funding_rate" (query: contract, limit)
    /// Used by the FundingWatch service to detect harvest windows.
    [[nodiscard]] static std::string fundingRatePath();

    /// Path to fetch account balances.
    ///
    /// Spot:    "/api/v4/spot/accounts"
    /// Futures: "/api/v4/futures/usdt/accounts"
    /// Cfd:     "/api/v4/tradfi/users/assets"
    [[nodiscard]] static std::string accountsPath(MarketType mt);

    /// Path to place or list orders.
    ///
    /// Spot:    "/api/v4/spot/orders"
    /// Futures: "/api/v4/futures/usdt/orders"
    /// Cfd:     "/api/v4/tradfi/orders"
    [[nodiscard]] static std::string ordersPath(MarketType mt);

    /// Path to get or cancel a specific order by ID.
    ///
    /// Spot:    "/api/v4/spot/orders/{order_id}"
    /// Futures: "/api/v4/futures/usdt/orders/{order_id}"
    /// Cfd:     "/api/v4/tradfi/orders/{order_id}"
    [[nodiscard]] static std::string orderPath(MarketType mt, const std::string &order_id);

    /// Path to set position leverage (futures only).
    ///
    /// Futures: "/api/v4/futures/usdt/positions/{contract}/leverage"
    /// Spot:    returns empty string (not applicable).
    /// Cfd:     returns empty string (leverage is account-level).
    [[nodiscard]] static std::string leveragePath(MarketType mt, const std::string &contract = "");

    /// Path to list open positions.
    ///
    /// Futures: "/api/v4/futures/usdt/positions" (all contracts; entries
    /// with size == 0 have no open position).
    /// Spot/Cfd: returns empty string (spot has no position endpoint; CFD
    /// uses getCfdPositions()).
    [[nodiscard]] static std::string positionsPath(MarketType mt);

    /// Path to futures trigger orders (price_orders) — the TP/SL attached to
    /// a futures position live here, NOT in the position's close_order field
    /// (2026-08-16 memo). Futures only; spot/CFD return empty string.
    [[nodiscard]] static std::string priceOrdersPath(MarketType mt);

    /// Path to a specific futures trigger order by ID.
    [[nodiscard]] static std::string priceOrderPath(MarketType mt,
                                                    const std::string &order_id);

    // -----------------------------------------------------------------------
    // TradFi (CFD) specific endpoint builders — no WebSocket, distinct paths
    // -----------------------------------------------------------------------

    /// "/api/v4/tradfi/symbols" — public symbol list.
    [[nodiscard]] static std::string cfdSymbolsPath();

    /// "/api/v4/tradfi/symbols/detail" — contract specs (requires auth; query "symbols=XAUUSD").
    [[nodiscard]] static std::string cfdSymbolsDetailPath();

    /// "/api/v4/tradfi/symbols/{symbol}/tickers" — per-symbol ticker.
    [[nodiscard]] static std::string cfdTickerPath(const std::string &symbol);

    /// "/api/v4/tradfi/symbols/{symbol}/klines" — per-symbol klines.
    [[nodiscard]] static std::string cfdKlinesPath(const std::string &symbol);

    /// "/api/v4/tradfi/users/assets" — CFD account balance (USD).
    [[nodiscard]] static std::string cfdAssetsPath();

    /// "/api/v4/tradfi/transactions" — deposit/withdraw history between the
    /// main account and the MT5 CFD account. Used by the drawdown breaker to
    /// keep external cash flows out of the PnL ratio.
    [[nodiscard]] static std::string cfdTransactionsPath();

    /// "/api/v4/tradfi/positions" — active CFD positions.
    [[nodiscard]] static std::string cfdPositionsPath();

    /// "/api/v4/tradfi/positions/history" — closed CFD position history
    /// (authoritative close_price / closed_pnl / fee / time_close).
    [[nodiscard]] static std::string cfdPositionsHistoryPath();

    /// "/api/v4/tradfi/positions/{position_id}/close" — close a CFD position.
    [[nodiscard]] static std::string cfdPositionClosePath(const std::string &position_id);

    /// PUT /api/v4/tradfi/positions/{position_id} — modify an open CFD
    /// position (dynamic price_sl / price_tp adjustment).
    [[nodiscard]] static std::string cfdPositionModifyPath(const std::string &position_id);
};

} // namespace pulse::exchange
