#pragma once
// order_executor.hpp — REST order placement with retry (Layer 8 Order Execution)
//
// Submits orders via GateRestClient and handles transient failures with
// exponential backoff retry logic.

#include "core/PulseError.hpp"
#include "core/types.hpp"
#include "exchange/GateRestClient.hpp"

#include <nlohmann/json.hpp>

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace pulse::execution
{

// ---------------------------------------------------------------------------
// OrderRequest — parameters for placing an order
// ---------------------------------------------------------------------------
struct OrderRequest
{
    Symbol symbol;              ///< Trading pair (e.g. "BTC_USDT").
    Side side;                  ///< Buy or Sell.
    OrderType type;             ///< Market, Limit, or PostOnly.
    Quantity quantity;          ///< Order quantity in base currency.
    Price price;                ///< Limit price (required for Limit/PostOnly, ignored for Market).
    std::string client_order_id; ///< Optional client-assigned ID for tracking.

    /// Optional display attribution: the strategy that CAUSED this order when
    /// that is not the client order id. The sim→live account mirror re-issues
    /// a simulated strategy's position under its own correlation id
    /// (`sim_mirror:<position_id>`), which is what Position::strategy_id keeps
    /// for idempotency and mirror reconciliation; this field carries the
    /// source strategy (`xau_team:<member>:<seq>`) so get_positions and the
    /// dashboard can name it. Empty = the client order id is the attribution,
    /// i.e. the historical behaviour. Never sent to the exchange.
    std::string attribution;

    // Futures-specific fields (defaults make spot orders work unchanged).
    MarketType market_type;     ///< Spot or Futures (default Spot).
    double leverage;            ///< Leverage multiplier (futures only, default 1.0).
    bool reduce_only;           ///< Reduce-only flag (futures only, default false).
    int contract_size;          ///< Order size in contracts (futures only, 0 = use quantity).
    double quanto_multiplier;   ///< Contract multiplier (e.g. 0.0001 = 1 contract = 0.0001 BTC).

    /// When true, `quantity` is authoritative: the risk layer may reject the
    /// order but must never shrink it. Set by an external strategy runtime
    /// that computes its own size (its stop distance and R-multiple assume
    /// exactly that quantity). Default false preserves the historical
    /// reduce-to-fit behaviour for signal-driven and manual orders.
    bool size_authoritative;

    /// Attached stop-loss / take-profit prices (CFD only — TradFi orders
    /// accept per-order price_sl / price_tp, the exchange-native protection).
    /// nullopt = no attached protection. Rejected on non-CFD paths.
    std::optional<Price> sl_price;
    std::optional<Price> tp_price;

    /// Risk-only reference price for market orders (audit 2026-11-27 §4.6).
    /// A market order has no exchange price, so `price` stays 0 and the
    /// notional gate would otherwise approve it at zero notional. The control
    /// plane fills this with the freshest mark before risk evaluation.
    ///
    /// It is never sent to the exchange and is deliberately excluded from the
    /// open_order idempotency fingerprint (which keeps hashing `price`), so a
    /// changing mark cannot turn a retry into a Conflict.
    Price reference_price{ 0.0 };

    /// Default constructor.
    OrderRequest()
        : symbol{}
        , side{ Side::Buy }
        , type{ OrderType::Limit }
        , quantity{ 0.0 }
        , price{ 0.0 }
        , client_order_id{}
        , attribution{}
        , market_type{ MarketType::Spot }
        , leverage{ 0.0 }   ///< 0 = do not manage leverage (no API call)
        , reduce_only{ false }
        , contract_size{ 0 }
        , quanto_multiplier{ 1.0 }
        , size_authoritative{ false }
    {
    }
};

// ---------------------------------------------------------------------------
// OrderResponse — result of order placement
// ---------------------------------------------------------------------------
struct OrderResponse
{
    std::string order_id;       ///< Exchange-assigned order ID.
    OrderStatus status;         ///< Initial status (typically Open or Pending).
    Timestamp submit_time;      ///< When the order was submitted.

    /// Default constructor.
    OrderResponse()
        : order_id{}
        , status{ OrderStatus::Pending }
        , submit_time{}
    {
    }
};

// ---------------------------------------------------------------------------
// Gate order-text sanitizing
// ---------------------------------------------------------------------------

/// Rewrite a client order id into a value Gate accepts in the order `text`
/// field.
///
/// Gate's rules for `text`: optional, prefixed with "t-", at most 28 bytes
/// after that prefix, and only `[0-9A-Za-z_-]`. Two of our id families break
/// it: the control plane mints "<strategy>:<seq>" (colon) and the grid mints
/// "eth-grid-sell-<price>" (dot). Every illegal byte becomes '-', and the
/// result is truncated to 28 bytes.
///
/// The engine keeps the original ``client_order_id`` internally for
/// idempotency and attribution; only the exchange-side tag is rewritten, so
/// two ids that differ solely in illegal characters collapse to the same
/// exchange text (accepted: the local id remains authoritative).
///
/// Parameters:
///   1. client_order_id — the engine-side id (may be empty)
///
/// Returns the sanitized tag, without the "t-" prefix.
[[nodiscard]] std::string sanitizeGateOrderText(const std::string &client_order_id);

// ---------------------------------------------------------------------------
// OrderExecutor — places orders via REST with retry logic
// ---------------------------------------------------------------------------
class OrderExecutor
{
  public:
    /// Construct an OrderExecutor with a reference to the REST client.
    ///
    /// market_type selects spot or futures order endpoints and body format.
    explicit OrderExecutor(exchange::GateRestClient &rest_client,
                           MarketType market_type = MarketType::Spot);

    /// Place an order on Gate.io.
    ///
    /// Spot:    POST /api/v4/spot/orders
    /// Futures: POST /api/v4/futures/usdt/orders
    /// Retries up to 3 times on transient failures (5xx, timeout).
    ///
    /// Returns OrderResponse with order_id on success, or PulseError on failure.
    [[nodiscard]] Result<OrderResponse> placeOrder(const OrderRequest &req);

    /// Cancel an order by order_id.
    ///
    /// Spot:    DELETE /api/v4/spot/orders/{order_id}
    /// Futures: DELETE /api/v4/futures/usdt/orders/{order_id}
    /// Returns true on success, false on failure (check logs for details).
    [[nodiscard]] bool cancelOrder(const std::string &order_id);

    /// Set futures leverage for a contract before placing orders.
    ///
    /// Gate.io applies leverage at the position level, not per order — this
    /// must be called explicitly or the account's current setting (which may
    /// be 200x) silently applies. Cached per (contract, leverage) so repeated
    /// orders only hit the API once.
    ///
    /// Parameters:
    ///   1. contract — futures contract (e.g. "BTC_USDT")
    ///   2. leverage — leverage multiple (e.g. 10 for 10x cross margin)
    [[nodiscard]] Result<nlohmann::json> setLeverage(const std::string &contract,
                                                     double leverage);

  public:
    /// Build Gate.io order JSON body from OrderRequest (static, unit-testable).
    ///
    /// Spot format:
    /// {
    ///   "currency_pair": "BTC_USDT",
    ///   "type": "limit",
    ///   "side": "buy",
    ///   "amount": "0.001",
    ///   "price": "50000",
    ///   "time_in_force": "gtc"
    /// }
    ///
    /// Futures format:
    /// {
    ///   "contract": "BTC_USDT",
    ///   "size": 100,
    ///   "price": "50000",
    ///   "tif": "gtc",
    ///   "reduce_only": false
    /// }
    ///
    /// TradFi CFD format (MT5 style, volume in lots, side 2=buy / 1=sell):
    /// {
    ///   "symbol": "XAUUSD",
    ///   "side": 2,
    ///   "volume": "0.01",
    ///   "price_type": "market" | "trigger",
    ///   "price": "3000",           (trigger only)
    ///   "leverage": 1000           (only when req.leverage > 0; one of the
    ///                               symbol's leverages[] rungs; XAUUSD offers
    ///                               5/10/20/50/100/200/500/1000)
    /// }
    [[nodiscard]] static nlohmann::json buildOrderBody(MarketType mt,
                                                       const OrderRequest &req);

    /// Resolve the exchange order id from the TradFi open-orders list
    /// (`data.list` of GET /tradfi/orders). POST /tradfi/orders does NOT echo
    /// the order id — its `data.id` is an internal submission number — so the
    /// caller must match the placed order back against the list.
    ///
    /// The list is newest-first; the FIRST entry matching symbol + side +
    /// volume (+ price for trigger orders) wins. placed_at_unix anchors a
    /// 5-second match window: candidates whose time_setup predates the POST
    /// are stale leftovers and must never be matched (a filled market order
    /// leaves the list immediately, so a same-key legacy trigger — the
    /// 2026-08-17 incident — is exactly the failure this window prevents).
    /// Returns "" when nothing matches. Pure function (no network) — unit-tested.
    [[nodiscard]] static std::string matchCfdOrderId(const nlohmann::json &list,
                                                     const OrderRequest &req,
                                                     std::int64_t placed_at_unix);

    /// Detect a 2xx business error in a TradFi response body.
    ///
    /// Gate.io TradFi wraps success in {"data": ...} but reports business
    /// errors (NOT_IN_TRADE, INVALID_ARGUMENT, ...) as {"label","message"}
    /// with a 2xx HTTP status — the REST client's HTTP-status check alone
    /// cannot see them. Returns nullopt for success-shaped bodies.
    /// Pure function — unit-tested.
    [[nodiscard]] static std::optional<PulseError>
    cfdBusinessError(const nlohmann::json &resp);

  private:
    exchange::GateRestClient &m_restClient;
    MarketType m_marketType;

    /// Cache of the last successfully applied leverage per contract.
    std::mutex m_leverageMutex;
    std::unordered_map<std::string, double> m_leverageCache;

    /// Parse Gate.io order response JSON into OrderResponse.
    ///
    /// Spot:    "id" (string), "status" (open/closed/cancelled)
    /// Futures: "id" (integer), "status" (open/finished), "finish_as" (filled/cancelled)
    /// Cfd:     "id" (number or string), "status" (open/finished/cancelled)
    [[nodiscard]] OrderResponse parseOrderResponse(const nlohmann::json &resp) const;
};

} // namespace pulse::execution
