// EngineServices.cpp — see EngineServices.hpp

#include "control/EngineServices.hpp"

#include "control/CfdTicketResolver.hpp"
#include "control/ManualHedgeRegistry.hpp"

#include "control/OrderFlowExecutor.hpp"
#include "control/OrderIdempotency.hpp"
#include "grid/GridManager.hpp"
#include "ai/ParamBounds.hpp"
#include "core/snapshot_types.hpp"
#include "core/types.hpp"
#include "execution/CfdPositionHistory.hpp"
#include "execution/ExecutionReport.hpp"
#include "execution/ExchangeStopPlan.hpp"
#include "execution/OrderExecutor.hpp"
#include "logging/Logger.hpp"
#include "risk/AggregateRisk.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/GoldTrader.hpp"

#include "trade_recorder/AttributionRules.hpp"

#ifdef PULSE_ENABLE_SQLITE
#include "trade_recorder/TradeAttribution.hpp"
#include "trade_recorder/TradeRecorder.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iomanip>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pulse::control
{

namespace
{

/// Exact decimal text for an id field (JSON string or integer).
///
/// Futures price_orders ids reach ~2.1e18, far above 2^53. A float-encoded
/// id has already lost its low bits in the JSON parser, so it is refused
/// rather than rounded into a neighbouring ticket.
static std::string idFieldToString(const nlohmann::json &value)
{
    if (value.is_string())
    {
        return value.get<std::string>();
    }
    if (value.is_number_integer())
    {
        return std::to_string(value.get<std::int64_t>());
    }
    if (value.is_number_unsigned())
    {
        return std::to_string(value.get<std::uint64_t>());
    }
    return {};
}

/// Add an exact `id_string` beside every numeric `id` in a Gate futures
/// reply, recursively. The raw `id` stays numeric for wire compatibility;
/// JS/QML/LLM consumers must read id_string (a JSON number above 2^53 is
/// lossy in QJsonDocument and JavaScript).
static void addStringIds(nlohmann::json &value)
{
    if (value.is_object())
    {
        const auto id = value.find("id");
        if (value.end() != id && !value.contains("id_string"))
        {
            const std::string text = idFieldToString(*id);
            if (!text.empty())
            {
                value["id_string"] = text;
            }
        }
        for (auto &entry : value.items())
        {
            addStringIds(entry.value());
        }
    }
    else if (value.is_array())
    {
        for (auto &entry : value)
        {
            addStringIds(entry);
        }
    }
}

/// Minimum spacing between two reconcile rounds on the three trackers.
/// A control-plane snapshot is polled by the Qt client at 2 Hz; each
/// reconcile round issues one REST status poll per tracked order on the
/// shared REST mutex, so without this floor the UI would compete with order
/// placement for the mutex. Three seconds is the design document's floor for
/// get_orders and still far faster than the ~10 s background position sync.
constexpr std::int64_t kReconcileIntervalMs = 3000;

// ---------------------------------------------------------------------------
// open_order idempotency helpers (see OrderIdempotency.hpp)
// ---------------------------------------------------------------------------

/// Render a price/quantity for the idempotency fingerprint at fixed precision.
///
/// Why fixed precision: a retry arrives as freshly parsed JSON, and default
/// ostream formatting already gives the shortest round-tripping form — but
/// nothing guarantees two different parsing paths produce byte-identical
/// text for values that compare equal. Eight fixed decimals removes the
/// question entirely: equal values always format identically, and 1e-8 covers
/// every unit this engine sends (spot sizes, futures contracts, CFD lots,
/// Gate prices are all coarser than 1e-8).
std::string fingerprintNumber(double value)
{
    // Normalise -0.0 to +0.0. The two compare equal but format differently,
    // so a retry carrying -0.0 must not look like a parameter change.
    if (0.0 == value)
    {
        value = 0.0;
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(8) << value;
    return out.str();
}

/// Stable fingerprint of everything that changes what the exchange receives.
///
/// Two open_order calls with the same fingerprint describe the SAME order, so
/// a repeated client_order_id is replayed; any difference means the caller
/// reused the key for a different order and must be refused. Fields:
/// symbol, side, quantity, type, price, market_type, leverage, reduce_only,
/// sl_price, tp_price. Derived values (quanto_multiplier) are excluded — they
/// follow from the symbol.
///
/// Enum ordinals are used rather than toString(): the fingerprint never leaves
/// this process, so only stability within one build matters.
std::string orderFingerprint(const execution::OrderRequest &req)
{
    std::ostringstream out;
    out << "symbol=" << req.symbol
        << ";side=" << static_cast<int>(req.side)
        << ";qty=" << fingerprintNumber(req.quantity)
        << ";type=" << static_cast<int>(req.type)
        << ";price=" << fingerprintNumber(req.price)
        << ";market_type=" << static_cast<int>(req.market_type)
        << ";leverage=" << fingerprintNumber(req.leverage)
        << ";reduce_only=" << (req.reduce_only ? 1 : 0)
        << ";sl="
        << (req.sl_price.has_value() ? fingerprintNumber(*req.sl_price)
                                     : std::string{ "none" })
        << ";tp="
        << (req.tp_price.has_value() ? fingerprintNumber(*req.tp_price)
                                     : std::string{ "none" });
    return out.str();
}

/// Terminal-outcome publisher for one idempotency entry.
///
/// Why RAII: after OrderIdempotency::begin() returns New, the entry MUST leave
/// the in-flight state exactly once. Several returns sit between begin() and
/// the order-flow call (the CFD free-margin gate is one), and each of them
/// fails BEFORE anything reached the exchange — so each must abort() rather
/// than cache a rejection. A guard keeps those paths from having to remember
/// it, and covers future early returns too. The destructor also runs if the
/// order flow ever throws, which keeps the key from being stuck in flight
/// until the TTL expires.
class InFlightGuard
{
  public:
    InFlightGuard(OrderIdempotency &cache, std::string key)
        : m_cache{ cache }
        , m_key{ std::move(key) }
    {
    }

    /// Exactly one guard owns the in-flight entry.
    InFlightGuard(const InFlightGuard &) = delete;
    InFlightGuard &operator=(const InFlightGuard &) = delete;

    ~InFlightGuard()
    {
        if (!m_completed)
        {
            m_cache.abort(m_key);
        }
    }

    /// Publish the terminal result (success or a definitive rejection) and
    /// stop owning the entry. Both outcomes are cached: a deterministic
    /// rejection must not be re-executed on a retry either.
    void complete(const Result<execution::OrderResponse> &outcome)
    {
        m_cache.complete(m_key, outcome);
        m_completed = true;
    }

    /// Release the key WITHOUT caching an outcome.
    ///
    /// Only for a request that failed before the order flow could send
    /// anything (rate limiter, drawdown halt, notional/position limits,
    /// missing executor). The key must stay retryable so the caller can
    /// resubmit once the transient condition clears — caching that failure
    /// would pin the key to a rejection that may no longer be true.
    void abort()
    {
        m_cache.abort(m_key);
        m_completed = true;
    }

  private:
    OrderIdempotency &m_cache;
    std::string m_key;
    bool m_completed{ false };
};

/// Whether a failure from the order flow may have left a live order at the
/// exchange.
///
/// Why this matters: an idempotency cache that stores such a failure as a
/// plain rejection replays "definitely not placed" for the whole TTL, so the
/// caller mints a new key and submits again — a second position while the
/// first one is live and unknown to everyone. These failures are therefore
/// cached as an explicit "outcome unknown — reconcile" result instead.
///
/// Classification is by the transport semantics of GateRestClient:
///   - a curl timeout / connection loss means the POST was on the wire and
///     Gate may have accepted it before the transport failed;
///   - HTTP failures are rendered as "HTTP <status>: ..." and both 4xx and
///     5xx map to HttpError, but only a 5xx can have created the order (a 4xx
///     is a definitive exchange rejection).
bool orderMayHaveReachedExchange(const PulseError &err)
{
    switch (err.code)
    {
    case ErrorCode::NetworkTimeout:
    case ErrorCode::NetworkDisconnected:
        return true;
    case ErrorCode::HttpError:
        return 0 == err.message.rfind("HTTP 5", 0);
    default:
        return false;
    }
}

/// Whether a failure is guaranteed to have happened before any order could be
/// sent, so the key must stay retryable rather than be pinned to it.
///
/// The list mirrors the pre-flight gates of the order flow: the risk manager
/// (rate limiter, drawdown halt, notional/position limits, leverage/margin
/// checks), the manual direction gate, and the executor lookup. OrderRejected
/// is included because both of its sources are safe to observe again: a risk
/// veto before the POST, and an exchange business rejection of a CFD order
/// (which provably created nothing).
bool isPreFlightRejection(ErrorCode code)
{
    switch (code)
    {
    case ErrorCode::RateLimitHit:
    case ErrorCode::DrawdownLimitHit:
    case ErrorCode::ManualHalt:
    case ErrorCode::PositionLimitHit:
    case ErrorCode::SymbolLimitHit:
    case ErrorCode::InactiveMarket:
    case ErrorCode::OrderRejected:
    case ErrorCode::InternalError:
    case ErrorCode::FuturesLeverageExceeded:
    case ErrorCode::FuturesMarginInsufficient:
    case ErrorCode::CfdLeverageExceeded:
    case ErrorCode::CfdMarginInsufficient:
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// StrategyParams field dispatch tables
// ---------------------------------------------------------------------------
using ParamGetter = std::function<double(const strategy::StrategyParams &)>;
using ParamSetter = std::function<void(strategy::StrategyParams &, double)>;

const std::unordered_map<std::string, ParamGetter> &paramGetters()
{
    static const std::unordered_map<std::string, ParamGetter> table = {
        { "order_quantity",      [](const auto &p) { return p.order_quantity.load(); } },
        { "min_confidence",      [](const auto &p) { return p.min_confidence.load(); } },
        { "ema_fast_period",     [](const auto &p) { return p.ema_fast_period.load(); } },
        { "ema_slow_period",     [](const auto &p) { return p.ema_slow_period.load(); } },
        { "bb_period",           [](const auto &p) { return p.bb_period.load(); } },
        { "bb_std_dev",          [](const auto &p) { return p.bb_std_dev.load(); } },
        { "ob_imbalance_threshold", [](const auto &p) { return p.ob_imbalance_threshold.load(); } },
        { "ob_depth",            [](const auto &p) { return p.ob_depth.load(); } },
        { "supertrend_period",   [](const auto &p) { return p.supertrend_period.load(); } },
        { "supertrend_multiplier", [](const auto &p) { return p.supertrend_multiplier.load(); } },
        { "cooldown_seconds",    [](const auto &p) { return p.cooldown_seconds.load(); } },
        { "stop_loss_pct",       [](const auto &p) { return p.stop_loss_pct.load(); } },
        { "take_profit_pct",     [](const auto &p) { return p.take_profit_pct.load(); } },
        { "auto_trade",          [](const auto &p) { return p.auto_trade.load(); } },
    };
    return table;
}

const std::unordered_map<std::string, ParamSetter> &paramSetters()
{
    static const std::unordered_map<std::string, ParamSetter> table = {
        { "order_quantity",      [](auto &p, double v) { p.order_quantity.store(v); } },
        { "min_confidence",      [](auto &p, double v) { p.min_confidence.store(v); } },
        { "ema_fast_period",     [](auto &p, double v) { p.ema_fast_period.store(v); } },
        { "ema_slow_period",     [](auto &p, double v) { p.ema_slow_period.store(v); } },
        { "bb_period",           [](auto &p, double v) { p.bb_period.store(v); } },
        { "bb_std_dev",          [](auto &p, double v) { p.bb_std_dev.store(v); } },
        { "ob_imbalance_threshold", [](auto &p, double v) { p.ob_imbalance_threshold.store(v); } },
        { "ob_depth",            [](auto &p, double v) { p.ob_depth.store(v); } },
        { "supertrend_period",   [](auto &p, double v) { p.supertrend_period.store(v); } },
        { "supertrend_multiplier", [](auto &p, double v) { p.supertrend_multiplier.store(v); } },
        { "cooldown_seconds",    [](auto &p, double v) { p.cooldown_seconds.store(v); } },
        { "stop_loss_pct",       [](auto &p, double v) { p.stop_loss_pct.store(v); } },
        { "take_profit_pct",     [](auto &p, double v) { p.take_profit_pct.store(v); } },
        { "auto_trade",          [](auto &p, double v) { p.auto_trade.store(v); } },
    };
    return table;
}

/// Extract "USDT" account from GET /spot/accounts array JSON.
nlohmann::json spotUsdtAccount(const nlohmann::json &accounts)
{
    nlohmann::json result = {
        { "available", 0.0 },
        { "total", 0.0 },
        { "currency", "USDT" },
    };
    if (!accounts.is_array())
    {
        return result;
    }
    for (const auto &acc : accounts)
    {
        const auto currency = acc.value("currency", "");
        if ("USDT" != currency)
        {
            continue;
        }
        const double available = safeParseDouble(acc.value("available", "0"))
                                     .value_or(0.0);
        const double locked = safeParseDouble(acc.value("locked", "0"))
                                  .value_or(0.0);
        result["available"] = available;
        result["total"] = available + locked;
        break;
    }
    return result;
}

/// Full non-zero spot holdings with a best-effort USDT valuation.
///
/// `priceLookup` returns the USDT price of a currency, or 0.0 when none is
/// available. A zero price keeps the holding in the list with
/// price_usdt/value_usdt = null, so the UI can show the amount and a dash
/// rather than inventing a value.
///
/// Entries are sorted by value descending; unpriced entries go last.
nlohmann::json spotBalances(
    const nlohmann::json &accounts,
    const std::function<double(const std::string &)> &priceLookup)
{
    nlohmann::json out = nlohmann::json::array();

    if (!accounts.is_array())
    {
        return out;
    }

    for (const auto &acc : accounts)
    {
        const std::string currency = acc.value("currency", "");
        const double available =
            safeParseDouble(acc.value("available", "0")).value_or(0.0);
        const double locked =
            safeParseDouble(acc.value("locked", "0")).value_or(0.0);
        const double total = available + locked;

        // Dust and zero balances would bury the meaningful rows.
        if (currency.empty() || total <= 0.0)
        {
            continue;
        }

        const double price = priceLookup(currency);
        const bool priced = price > 0.0;

        nlohmann::json item = {
            { "currency", currency },
            { "available", available },
            { "locked", locked },
            { "total", total },
            { "price_usdt", priced ? nlohmann::json(price)
                                   : nlohmann::json(nullptr) },
            { "value_usdt", priced ? nlohmann::json(total * price)
                                   : nlohmann::json(nullptr) },
        };
        out.push_back(std::move(item));
    }

    std::stable_sort(out.begin(), out.end(),
                     [](const nlohmann::json &lhs, const nlohmann::json &rhs)
    {
        const double left = lhs["value_usdt"].is_number()
                                ? lhs["value_usdt"].get<double>()
                                : -1.0;
        const double right = rhs["value_usdt"].is_number()
                                 ? rhs["value_usdt"].get<double>()
                                 : -1.0;
        return left > right;
    });

    return out;
}

/// Extract a CLOSED venue row from a positions/history reply.
///
/// `primary_id` is the ticket used for the request (or the stored exchange
/// id); `fallback_id` is the other id the row may carry (a position-record id
/// on older imports). Only closed rows with a positive close price are usable
/// as a fill — open/partial rows fall back to the caller's mark estimate.
std::optional<execution::CfdPositionHistoryRow> closedCfdRowFromHistory(
        const nlohmann::json &history, const std::string &primary_id,
        const std::string &fallback_id)
{
    auto row = execution::findCfdPositionHistoryRow(history, primary_id);
    if (!row.has_value() && !fallback_id.empty() && fallback_id != primary_id)
    {
        row = execution::findCfdPositionHistoryRow(history, fallback_id);
    }
    if (!row.has_value() || !row->closed || row->price_close <= 0.0)
    {
        return std::nullopt;
    }
    return row;
}

/// True when Gate's CFD close rejected the id because the position no longer
/// exists (the venue-native TP/SL fired first, or the operator closed it in
/// the app). Used only to enter the verified already-closed path, which still
/// confirms the position is absent from the open-positions book first.
bool isCfdCloseNotFound(const PulseError &err)
{
    const auto &message = err.message;
    return message.find("Record not found") != std::string::npos
        || message.find("position not found") != std::string::npos
        || message.find("Position not found") != std::string::npos
        || message.find("already closed") != std::string::npos;
}

/// Run a cleanup callback on scope exit (in-flight close mark, etc.).
class ScopeExit
{
  public:
    explicit ScopeExit(std::function<void()> fn)
        : m_fn{ std::move(fn) }
    {
    }
    ~ScopeExit()
    {
        if (m_fn)
        {
            m_fn();
        }
    }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;

  private:
    std::function<void()> m_fn;
};

/// Recorded attribution (class, key) for a position's owner (recon-27 §2.4).
/// A usable attribution / strategy_id names the owning strategy; otherwise the
/// recorded origin decides (manual/hedge -> manual, strategy/external ->
/// strategy without inventing a key). An empty pair means "infer from the
/// report/tags" (callers that know a source tag may still supply one).
std::pair<std::string, std::string>
stampForPositionOwner(const risk::Position &pos)
{
    namespace attr = trade_recorder::attribution;
    const std::string &owner =
        pos.attribution.empty() ? pos.strategy_id : pos.attribution;
    std::string key;
    if (attr::strategyStampFromTag(owner, key))
    {
        return { "strategy", key };
    }
    const std::string mapped = attr::classForOrigin(pos.origin);
    if ("manual" == mapped)
    {
        return { "manual", "manual" };
    }
    if ("strategy" == mapped)
    {
        return { "strategy", "unattributed" };
    }
    if (attr::isManualTrace(owner))
    {
        return { "manual", "manual" };
    }
    return {};
}

} // anonymous namespace

bool EngineServices::isPositionCloseInFlight(
    const std::string &position_id) const
{
    std::lock_guard lock(m_closingPositionsMutex);
    return m_closingPositions.contains(position_id);
}

void EngineServices::setPositionCloseInFlight(const std::string &position_id,
                                              bool in_flight)
{
    std::lock_guard lock(m_closingPositionsMutex);
    if (in_flight)
    {
        m_closingPositions.insert(position_id);
    }
    else
    {
        m_closingPositions.erase(position_id);
    }
}

bool EngineServices::hasBookedCfdEntry(const std::string &symbol,
                                       const std::string &ref,
                                       const std::string &ticket,
                                       const std::string &client_order_id) const
{
#ifdef PULSE_ENABLE_SQLITE
    if (nullptr == m_tradeRecorder)
    {
        return false;
    }
    const auto trades = m_tradeRecorder->getTrades(symbol);
    if (!ok(trades))
    {
        return false;
    }
    for (const auto &row : value(trades))
    {
        if ("filled" != row.final_status || "cfd" != row.market_type)
        {
            continue;
        }
        if (row.order_id.starts_with("close_")
            || row.order_id.starts_with("ext_close_")
            || row.order_id.starts_with("paper_exit_"))
        {
            continue;
        }
        if (!row.exchange_position_id.empty()
            && (row.exchange_position_id == ref
                || row.exchange_position_id == ticket))
        {
            return true;
        }
        if (!ticket.empty() && row.order_id == ticket)
        {
            return true;
        }
        if (!client_order_id.empty()
            && row.client_order_id == client_order_id)
        {
            return true;
        }
    }
#else
    (void)symbol;
    (void)ref;
    (void)ticket;
    (void)client_order_id;
#endif
    return false;
}

bool EngineServices::recordManualEntryLeg(const risk::Position &pos,
                                          const std::string &exit_order_id,
                                          std::int64_t venue_open_ms,
                                          double venue_open_price,
                                          double leverage,
                                          double quanto_multiplier)
{
#ifdef PULSE_ENABLE_SQLITE
    if (nullptr == m_tradeRecorder || MarketType::Cfd != pos.market_type
        || pos.quantity <= 0.0)
    {
        return false;
    }
    const std::string ref = pos.exchange_position_id.empty()
                                ? pos.position_id
                                : pos.exchange_position_id;
    if (ref.empty())
    {
        return false;
    }
    // Engine-opened positions already have their entry leg. Only a manual /
    // exchange-synced position needs the synthetic opening row.
    if (hasBookedCfdEntry(pos.symbol, ref, pos.exchange_position_id,
                          pos.strategy_id))
    {
        return false;
    }
    // 1. True opening time: the venue's history row first (authoritative,
    //    survives restarts and manual app opens), then the imported Position.
    const Timestamp open_time =
        venue_open_ms > 0 ? execution::cfdTimestampFromMs(venue_open_ms)
                          : pos.open_time;
    if (open_time.time_since_epoch().count() <= 0)
    {
        PULSE_LOG_WARN("app",
            "manual entry leg skipped for {}: no opening time available", ref);
        return false;
    }
    // 2. Opening price: venue price_open first, then the imported entry price.
    const double entry_price =
        venue_open_price > 0.0 ? venue_open_price : pos.entry_price;
    if (entry_price <= 0.0)
    {
        PULSE_LOG_WARN("app",
            "manual entry leg skipped for {}: no opening price available",
            ref);
        return false;
    }
    // 3. Build the entry leg. Its order_id is not a close prefix, so the
    //    history merge pairs it with ext_close_*/close_* by the shared
    //    exchange_position_id. The exit row keeps the realised PnL and (for
    //    manual positions) the venue commission.
    execution::ExecutionReport entry;
    entry.order_id            = "ext_open_" + ref;
    entry.client_order_id     = exit_order_id;
    entry.symbol              = pos.symbol;
    entry.side                = pos.side;
    entry.type                = OrderType::Market;
    entry.requested_qty       = pos.quantity;
    entry.filled_qty          = pos.quantity;
    entry.avg_fill_price      = entry_price;
    entry.submit_mid_price    = entry_price;
    entry.slippage_bps        = 0.0;
    entry.fees                = 0.0;
    entry.latency             = std::chrono::milliseconds{ 0 };
    entry.submit_time         = open_time;
    entry.fill_time           = open_time;
    entry.final_status        = OrderStatus::Filled;
    entry.exchange_position_id = ref;
    // Recorded provenance (schema v5): a synthetic ext_open_* leg is by
    // definition an operator/manual opening origin.
    const auto recorded = m_tradeRecorder->recordTrade(
        entry, 0.0, exit_order_id, MarketType::Cfd, leverage,
        quanto_multiplier, /*position_id=*/std::string{},
        /*attribution_class=*/"manual", /*attribution_key=*/"manual");
    if (!ok(recorded))
    {
        PULSE_LOG_WARN("app", "manual entry leg {} not recorded: {}",
                       entry.order_id, error(recorded).message);
        return false;
    }
    PULSE_LOG_INFO("app",
        "Recorded manual entry leg: id={} {} {} {:.6f} @ {:.2f} "
        "(exit {})",
        entry.order_id, entry.symbol,
        (Side::Buy == entry.side) ? "BUY" : "SELL",
        entry.filled_qty, entry.avg_fill_price, exit_order_id);
    return true;
#else
    (void)pos;
    (void)exit_order_id;
    (void)venue_open_ms;
    (void)venue_open_price;
    (void)leverage;
    (void)quanto_multiplier;
    return false;
#endif
}

double EngineServices::spotPriceUsdt(const std::string &currency)
{
    // 1. USDT is the quote currency, so its value is exactly 1.0.
    if ("USDT" == currency)
    {
        return 1.0;
    }

    const std::string symbol = currency + "_USDT";

    // 2. Live ticker caches: spot first, then futures (some coins are listed
    //    only as perpetuals).
    if (nullptr != m_spotFeed)
    {
        const auto ticker = m_spotFeed->tickerCache().get(symbol);

        if (ticker.has_value() && ticker->last > 0.0)
        {
            return ticker->last;
        }
    }

    if (nullptr != m_futuresFeed)
    {
        const auto ticker = m_futuresFeed->tickerCache().get(symbol);

        if (ticker.has_value() && ticker->last > 0.0)
        {
            return ticker->last;
        }
    }

    // 3. Cached REST result. A found price lives 60 s; a failed lookup 300 s,
    //    so a delisted or unpaired token does not cost a call on every poll.
    const auto now = std::chrono::steady_clock::now();
    const auto cached = m_spotPrices.find(symbol);

    if (cached != m_spotPrices.end())
    {
        const auto ttl = cached->second.price > 0.0
                             ? std::chrono::seconds(60)
                             : std::chrono::seconds(300);

        if (now - cached->second.fetched < ttl)
        {
            return cached->second.price;
        }
    }

    // 4. Bound the REST lookups per snapshot: a wallet with many unpriced
    //    altcoins must not turn one get_account into dozens of calls.
    constexpr std::size_t kMaxLookupsPerSnapshot = 8;

    if (m_spotPriceLookups >= kMaxLookupsPerSnapshot)
    {
        return 0.0;
    }

    ++m_spotPriceLookups;

    double price = 0.0;

    if (nullptr != m_spotRest)
    {
        auto result = m_spotRest->getTicker(symbol);

        if (ok(result))
        {
            const auto &body = value(result);

            if (body.is_array() && !body.empty())
            {
                price = safeParseDouble(body.front().value("last", "0"))
                            .value_or(0.0);
            }
        }
    }

    if (price < 0.0)
    {
        price = 0.0;
    }

    m_spotPrices[symbol] = SpotPrice{ price, now };
    return price;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------
EngineServices::EngineServices(
    std::string version,
    std::chrono::steady_clock::time_point engine_start,
    const PulseConfig &cfg,
    strategy::StrategyManager &strategy_mgr,
    risk::RiskManager &risk_mgr,
    risk::PositionManager &position_mgr,
    market::MarketFeed *spot_feed,
    market::MarketFeed *futures_feed,
    market::MarketFeed *cfd_feed,
    exchange::GateRestClient *spot_rest,
    exchange::GateRestClient *futures_rest,
    exchange::GateRestClient *cfd_rest,
    execution::IOrderTracker *spot_tracker,
    execution::IOrderTracker *futures_tracker,
    execution::IOrderTracker *cfd_tracker,
    OrderFlowExecutor &order_flow,
    strategy::SignalBoard &signal_board,
    std::mutex &rest_mutex,
    const std::shared_ptr<market::SymbolRegistry> &registry,
    grid::GridManager *grid,
    core::ParamChangeLog *param_change_log,
    trade_recorder::TradeRecorder *trade_recorder,
    execution::PaperVenue *paper_venue,
    ManualHedgeRegistry *manual_hedges)
    : m_version{ std::move(version) }
    , m_engineStart{ engine_start }
    , m_cfg{ cfg }
    , m_externalOrdersEnabled{ cfg.control.externalOrdersEnabled }
    , m_strategyMgr{ strategy_mgr }
    , m_riskMgr{ risk_mgr }
    , m_positionMgr{ position_mgr }
    , m_spotFeed{ spot_feed }
    , m_futuresFeed{ futures_feed }
    , m_cfdFeed{ cfd_feed }
    , m_spotRest{ spot_rest }
    , m_futuresRest{ futures_rest }
    , m_cfdRest{ cfd_rest }
    , m_spotTracker{ spot_tracker }
    , m_futuresTracker{ futures_tracker }
    , m_cfdTracker{ cfd_tracker }
    , m_orderFlow{ order_flow }
    , m_grid{ grid }
    , m_signalBoard{ signal_board }
    , m_restMutex{ rest_mutex }
    , m_paramChangeLog{ param_change_log }
    , m_tradeRecorder{ trade_recorder }
    , m_paperVenue{ paper_venue }
    , m_manualHedges{ manual_hedges }
    , m_displayTz{ parseDisplayTimezone(cfg.control.displayTimezone)
                       .value_or(DisplayTimezone::local()) }
    , m_registry{ registry }
{
    // Emit the `submitted` push event from INSIDE the order flow. Emitting it
    // after openOrder() returns would publish one event per order but in the
    // wrong order: a market order can fill synchronously in the tracker's
    // immediate poll, so `completed` would reach subscribers before
    // `submitted`. The sink is installed here (not by main) because only this
    // class knows how to serialize the event and reach the control socket.
    m_orderFlow.setOrderSubmitCallback(
        [this](const execution::OrderRequest &placed,
               const execution::OrderResponse &resp)
        { publishOrderSubmitted(placed, resp); });

    // Resolve which REST markets this stack is wired for. The generated live
    // profile requests only CFD yet main.cpp still creates balance-only
    // futures/spot clients; calling those endpoints on a CFD-only key returns
    // HTTP 403 (median ~0.41 s, p90 ~0.69 s) while holding m_restMutex on every
    // account/sync poll. Gate them on the same wiring main.cpp uses for its
    // heartbeat (enabled strategies + [execution].markets + gold trader). If
    // nothing is wired explicitly, keep the historical behaviour of querying
    // every client that exists.
    {
        bool wired_spot = false;
        bool wired_futures = false;
        bool wired_cfd = false;
        for (const auto &inst : cfg.strategy.strategies)
        {
            if (!inst.enabled)
            {
                continue;
            }
            switch (inst.market_type)
            {
            case MarketType::Futures:
                wired_futures = true;
                break;
            case MarketType::Cfd:
                wired_cfd = true;
                break;
            default:
                wired_spot = true;
                break;
            }
        }
        if (cfg.gold_trader.enabled)
        {
            wired_cfd = true;
        }
        for (const auto &market : cfg.execution.markets)
        {
            if ("spot" == market)
            {
                wired_spot = true;
            }
            else if ("futures" == market)
            {
                wired_futures = true;
            }
            else if ("cfd" == market)
            {
                wired_cfd = true;
            }
        }
        if (wired_spot || wired_futures || wired_cfd)
        {
            m_spotRestEnabled = wired_spot;
            m_futuresRestEnabled = wired_futures;
        }
    }
}

EngineServices::~EngineServices()
{
    stopReconcileWorker();
}

void EngineServices::stopReconcileWorker() noexcept
{
    // 1. Flag the stop under the state mutex and wake the worker. The worker
    //    checks the flag before starting a round and before every tracker, so
    //    an idle worker exits immediately and a round in flight finishes its
    //    current REST poll (bounded by the client timeout) before returning.
    {
        std::lock_guard<std::mutex> lock(m_reconcileMutex);
        m_reconcileStop = true;
        m_reconcileRequested = false;
    }
    m_reconcileCv.notify_all();

    // 2. Join outside the mutex: the worker takes m_reconcileMutex while
    //    exiting. Idempotent — a second call finds the thread already joined
    //    and the flag already set.
    if (m_reconcileThread.joinable())
    {
        m_reconcileThread.request_stop();
        m_reconcileThread.join();
    }
}

market::MarketFeed *EngineServices::feedFor(MarketType mt) const
{
    switch (mt)
    {
    case MarketType::Futures:
        return m_futuresFeed;
    case MarketType::Cfd:
        return m_cfdFeed;
    default:
        return m_spotFeed;
    }
}

double EngineServices::referencePriceFor(const Symbol &symbol,
                                         MarketType market_type) const
{
    // 1. Paper mode: the venue owns the marks; the live feeds may be absent.
    if (nullptr != m_paperVenue)
    {
        const auto mark = m_paperVenue->markFor(symbol, market_type);
        if (mark.has_value() && 0.0 < mark->price)
        {
            return mark->price;
        }
    }

    // 2. Live: the freshest ticker the market-data layer has. A stale quote
    //    is still better than 0, which would fail the order closed; the risk
    //    gate is a notional bound, not a price-precision check.
    if (auto *feed = feedFor(market_type))
    {
        const auto tick = feed->tickerCache().get(symbol);
        if (tick.has_value() && 0.0 < tick->last)
        {
            return tick->last;
        }
    }
    return 0.0;
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------
nlohmann::json EngineServices::status() const
{
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - m_engineStart).count();

    nlohmann::json j;
    j["version"] = m_version;
    j["uptime_sec"] = uptime;
    j["network"] = m_cfg.exchange.testnet ? "testnet" : "mainnet";
    // Report the watchlist as well, so a client dropdown offers every symbol
    // the engine actually streams in the active market.
    std::vector<std::string> reportedSymbols = m_cfg.symbols;

    for (const auto& symbol : m_cfg.watch_symbols)
    {
        if (std::find(reportedSymbols.begin(), reportedSymbols.end(), symbol)
            == reportedSymbols.end())
        {
            reportedSymbols.push_back(symbol);
        }
    }

    j["symbols"] = reportedSymbols;
    j["strategies_running"] = m_strategyMgr.runningCount();
    j["strategies_total"] = m_strategyMgr.strategyCount();
    j["open_positions"] = m_positionMgr.openPositionCount();
    j["trading_halted"] = m_riskMgr.isTradingHalted();
    j["active_market"] = toString(m_orderFlow.activeMarket());
    // Independent external-order gate state: a client should be able to tell
    // why a caller-authoritative open is being refused without reading TOML.
    j["external_orders_enabled"] =
        m_externalOrdersEnabled.load(std::memory_order_relaxed);

    // Paper mode is an ADDITIVE surface. `network` keeps its live meaning (the
    // market-data venue); mode/simulated tell a client that the account is a
    // simulation, so a desktop UI can badge it instead of showing paper equity
    // as if it were real.
    const bool paper_mode = (nullptr != m_paperVenue);
    j["mode"] = paper_mode
        ? "paper"
        : (m_cfg.exchange.testnet ? "testnet" : "live");
    j["simulated"] = paper_mode;
    if (!m_cfg.account_id.empty())
    {
        // Runtime identity of this stack: "live" for the primary account, the
        // [sim_account].account_id for the simulated book, the [[real_accounts]]
        // id for a follower stack. Optional so legacy configs stay unchanged.
        j["account_id"] = m_cfg.account_id;
    }
    if (paper_mode)
    {
        const auto snapshot = m_paperVenue->accountSnapshot();
        const double cash = snapshot.spot.cash_usdt
            + snapshot.futures.cash_usdt + snapshot.cfd.cash_usdt;
        const double locked = snapshot.spot.locked_margin_usdt
            + snapshot.futures.locked_margin_usdt
            + snapshot.cfd.locked_margin_usdt;
        const double fees = snapshot.spot.fees_paid_usdt
            + snapshot.futures.fees_paid_usdt + snapshot.cfd.fees_paid_usdt;
        j["paper"] = {
            { "equity_usdt", snapshot.equity_usdt },
            { "cash_usdt", cash },
            { "margin_used_usdt", locked },
            { "margin_free_usdt", cash },
            { "unrealized_pnl_usdt", snapshot.unrealized_pnl_usdt },
            { "fees_paid_usdt", fees },
            { "open_positions", m_paperVenue->openPositionCount() },
            { "account_id", snapshot.account_id },
        };
    }

    if (m_spotFeed)
    {
        j["feed_spot"] = m_spotFeed->stats();
    }
    if (m_futuresFeed)
    {
        j["feed_futures"] = m_futuresFeed->stats();
    }
    if (m_cfdFeed)
    {
        j["feed_cfd"] = m_cfdFeed->stats();
    }
    return j;
}

nlohmann::json EngineServices::account(bool include_spot_balances)
{
    nlohmann::json j;
    j["available"] = false;

    // Paper mode: the venue IS the account. An in-process snapshot must not
    // serialize on the shared REST mutex (and the REST path is blocked by the
    // paper guard anyway).
    if (nullptr != m_paperVenue)
    {
        const auto snapshot = m_paperVenue->accountSnapshot();
        j["available"] = true;
        j["total"] = snapshot.futures.cash_usdt
            + snapshot.futures.locked_margin_usdt
            + snapshot.futures.unrealized_pnl_usdt;
        j["available_balance"] = snapshot.futures.cash_usdt;
        j["unrealised_pnl"] = snapshot.futures.unrealized_pnl_usdt;
        j["position_margin"] = snapshot.futures.locked_margin_usdt;
        j["order_margin"] = 0.0;
        j["currency"] = "USDT";
        j["spot"] = {
            { "available", snapshot.spot.cash_usdt },
            { "total", snapshot.spot.cash_usdt
                           + snapshot.spot.locked_margin_usdt },
            { "currency", "USDT" },
        };
        j["cfd"] = {
            { "total", snapshot.cfd.cash_usdt + snapshot.cfd.locked_margin_usdt
                           + snapshot.cfd.unrealized_pnl_usdt },
            { "available", snapshot.cfd.cash_usdt },
            { "margin", snapshot.cfd.locked_margin_usdt },
            { "unrealised_pnl", snapshot.cfd.unrealized_pnl_usdt },
            { "currency", "USD" },
        };

        // P4 operator view: the account identity per leg and the capital-event
        // history. cash + locked == deposits + realized - fees; a non-zero
        // residual is surfaced instead of hidden (2026-11-27 audit P4).
        auto &ledger = m_paperVenue->account();
        const auto leg_json = [&ledger](const execution::PaperWalletSnapshot &w,
                                        execution::PaperLeg leg)
        {
            return nlohmann::json{
                { "cash_usdt", w.cash_usdt },
                { "locked_margin_usdt", w.locked_margin_usdt },
                { "realized_pnl_usdt", w.realized_pnl_usdt },
                { "fees_paid_usdt", w.fees_paid_usdt },
                { "deposits_usdt", ledger.netDeposits(leg) },
                { "identity_residual_usdt", ledger.identityResidual(leg) },
            };
        };
        nlohmann::json legs{
            { "spot", leg_json(snapshot.spot, execution::PaperLeg::Spot) },
            { "futures", leg_json(snapshot.futures,
                                  execution::PaperLeg::Futures) },
            { "cfd", leg_json(snapshot.cfd, execution::PaperLeg::Cfd) },
        };
        bool identity_ok = true;
        for (const auto leg : { execution::PaperLeg::Spot,
                                execution::PaperLeg::Futures,
                                execution::PaperLeg::Cfd })
        {
            if (0.005 < std::abs(ledger.identityResidual(leg)))
            {
                identity_ok = false;
            }
        }
        const auto events = ledger.capitalEvents();
        nlohmann::json event_tail = nlohmann::json::array();
        const std::size_t first =
            events.size() > 20 ? events.size() - 20 : 0;
        for (std::size_t index = first; index < events.size(); ++index)
        {
            const auto &event = events[index];
            event_tail.push_back(nlohmann::json{
                { "id", event.id },
                { "ts_ms", event.ts_ms },
                { "leg", event.leg },
                { "kind", event.kind },
                { "amount_usdt", event.amount_usdt },
                { "note", event.note },
            });
        }
        j["paper_ledger"] = {
            { "legs", legs },
            { "identity_ok", identity_ok },
            { "capital_events", event_tail },
        };
        j["simulated"] = true;
        j["mode"] = "paper";
        return j;
    }

    // Futures + spot legs share one REST critical section. Both are skipped on
    // a stack not wired for them (CFD-only live profiles): their 403 would
    // otherwise hold m_restMutex for ~0.4-0.7 s on every get_account poll.
    // The whole block is skipped when neither leg is enabled, so a CFD-only
    // account snapshot never touches m_restMutex unless its balance cache is
    // stale (see below).
    if ((m_futuresRest && m_futuresRestEnabled)
        || (m_spotRest && m_spotRestEnabled))
    {
        std::lock_guard lock(m_restMutex);

        // Futures account (primary for futures strategies).
        if (m_futuresRest && m_futuresRestEnabled)
        {
            auto fut = m_futuresRest->getFuturesAccountBalance();
            if (ok(fut))
            {
                const auto &bal = value(fut);
                j["available"] = true;
                j["total"] = bal.total;
                j["available_balance"] = bal.available;
                j["unrealised_pnl"] = bal.unrealised_pnl;
                j["position_margin"] = bal.position_margin;
                j["order_margin"] = bal.order_margin;
                j["currency"] = bal.currency;
            }
        }

        // Spot account (USDT portion).
        if (m_spotRest && m_spotRestEnabled)
        {
            auto spot = m_spotRest->getSpotAccounts();
            if (ok(spot))
            {
                // `spot` stays the aggregate USDT view for backward
                // compatibility. The per-currency breakdown is opt-in: pricing
                // an unpriced coin costs a REST call under the shared mutex,
                // which delays every other REST consumer for as long as the
                // calls take.
                j["spot"] = spotUsdtAccount(value(spot));

                if (include_spot_balances)
                {
                    // The lookup budget resets once per snapshot.
                    m_spotPriceLookups = 0;
                    j["spot_balances"] = spotBalances(
                        value(spot),
                        [this](const std::string &currency)
                        {
                            return spotPriceUsdt(currency);
                        });
                }
            }
        }
    }

    // TradFi CFD account (USD settlement, MT5 account). Shares the balance
    // cache with the open preflight, but the display path may reuse a
    // snapshot for up to 10 s: the UI's 5 s get_account poll then refetches
    // every other tick instead of every tick, while an open_order preflight
    // keeps its fresher 5 s window. A failed refresh still falls back to the
    // bounded 30 s stale snapshot and then fails closed (no "cfd" key).
    if (m_cfdRest)
    {
        if (const auto cfd = cfdBalanceSnapshot(kCfdBalanceAccountMaxAge);
            cfd.has_value())
        {
            j["cfd"] = {
                { "total",          cfd->equity },
                { "available",      cfd->margin_free },
                { "margin",         cfd->margin },
                { "unrealised_pnl", cfd->unrealised_pnl },
                { "currency",       "USD" },
            };
        }
    }

    return j;
}

void EngineServices::scheduleReconcile() const
{
    // 1. No tracker wired (many unit tests, balance-only stacks): nothing to
    //    poll and no reason to start a worker thread.
    if (nullptr == m_spotTracker && nullptr == m_futuresTracker
        && nullptr == m_cfdTracker)
    {
        return;
    }

    // 2. Single-flight + completion-stamped rate limit. All checks and the
    //    request flag share m_reconcileMutex so two control connections
    //    arriving together cannot both queue a round. The timestamp is set
    //    only by the worker after a REAL round, so a fast 2 Hz poll cannot
    //    keep pushing the throttle window forward (the early-return guard bug
    //    that used to make reconcile skip forever under continuous polling).
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(m_reconcileMutex);
        if (m_reconcileStop || m_reconcileRequested || m_reconcileBusy)
        {
            return;
        }
        if (m_lastReconcileCompleted != std::chrono::steady_clock::time_point{}
            && now - m_lastReconcileCompleted
                   < std::chrono::milliseconds(kReconcileIntervalMs))
        {
            return;
        }
        if (!m_reconcileThread.joinable())
        {
            try
            {
                m_reconcileThread = std::jthread(
                    [this](std::stop_token stoken)
                    { reconcileWorkerLoop(stoken); });
            }
            catch (const std::exception &e)
            {
                PULSE_LOG_WARN("execution",
                    "reconcile worker start failed: {}", e.what());
                return;
            }
        }
        m_reconcileRequested = true;
    }

    // 3. Wake the worker and return immediately: the caller is a control RPC
    //    thread (get_positions/get_orders) and must not wait for REST.
    m_reconcileCv.notify_one();
}

void EngineServices::reconcileRound() const
{
    // Each tracker is isolated: an exception from one must neither skip the
    // others nor escape onto the worker thread (an uncaught exception in a
    // std::jthread calls std::terminate). The tracker holds m_restMutex around
    // each individual status poll — lock order matches OrderFlowExecutor:
    // REST mutex first, executor state second (the completion callback takes
    // the executor mutex).
    const auto run = [this](execution::IOrderTracker *tracker,
                            const char *market) -> bool
    {
        if (nullptr == tracker)
        {
            return true;
        }
        {
            // A shutdown request between trackers skips the remaining ones so
            // stopReconcileWorker() joins after at most one in-flight poll.
            std::lock_guard<std::mutex> lock(m_reconcileMutex);
            if (m_reconcileStop)
            {
                return false;
            }
        }
        try
        {
            tracker->reconcileAll(m_restMutex);
        }
        catch (const std::exception &e)
        {
            PULSE_LOG_WARN("execution", "reconcile ({}) failed: {}",
                           market, e.what());
        }
        catch (...)
        {
            PULSE_LOG_WARN("execution",
                           "reconcile ({}) failed: unknown error", market);
        }
        return true;
    };
    if (run(m_spotTracker, "spot") && run(m_futuresTracker, "futures"))
    {
        (void)run(m_cfdTracker, "cfd");
    }
}

void EngineServices::reconcileWorkerLoop(std::stop_token stoken) const
{
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_reconcileMutex);
            m_reconcileCv.wait(lock, stoken, [this]()
                               { return m_reconcileRequested; });
            if (stoken.stop_requested() || m_reconcileStop)
            {
                m_reconcileRequested = false;
                return;
            }
            m_reconcileRequested = false;
            m_reconcileBusy = true;
        }

        // Run the REST round with the state mutex released: the worker must
        // never block scheduleReconcile() or stopReconcileWorker() while a
        // poll is in flight.
        reconcileRound();

        {
            std::lock_guard<std::mutex> lock(m_reconcileMutex);
            m_reconcileBusy = false;
            m_lastReconcileCompleted = std::chrono::steady_clock::now();
            if (m_reconcileStop || stoken.stop_requested())
            {
                return;
            }
        }
    }
}

nlohmann::json EngineServices::positions(bool reconcile) const
{
    // Schedule the reconcile safety net (fills that missed the WS private
    // channel) on the background worker; the snapshot below returns the
    // in-memory view immediately. Throttled and single-flight: see
    // scheduleReconcile().
    if (reconcile)
    {
        scheduleReconcile();
    }

    // Re-mark CFD positions from the shared quote BEFORE serializing. Each
    // engine's own mark loop runs on its own cadence, so two stacks reading
    // the same feed can still snapshot prices from different ticks. The sim
    // account installs the live feed's cache as its mark source, which makes
    // both get_positions replies carry the same current price — the dashboard
    // compares the two cards side by side.
    if (nullptr != m_markSource || nullptr != m_cfdFeed)
    {
        for (const auto &pos : m_positionMgr.getAllPositions())
        {
            if (MarketType::Cfd != pos.market_type)
            {
                continue;
            }
            std::optional<market::Ticker> ticker =
                m_markSource ? m_markSource(pos.symbol)
                             : m_cfdFeed->tickerCache().get(pos.symbol);
            if (ticker.has_value() && ticker->last > 0.0)
            {
                m_positionMgr.updatePrice(pos.position_id, ticker->last);
            }
        }
    }

    nlohmann::json j;
    j["positions"] = m_positionMgr.getAllPositions();
    j["portfolio"] = m_positionMgr.portfolioSummary();

    // Human-readable timestamps in the configured display timezone. The raw
    // epoch-ms fields stay untouched (machine-readable, TZ-independent); the
    // *_str companions make the times comparable with a phone app that shows
    // a different timezone (e.g. US time vs Beijing time).
    for (auto &p : j["positions"])
    {
        p["open_time_str"] = formatEpochMs(p.value("open_time", 0LL), m_displayTz);
        // Explicit flag beside the origin string: the Qt positions table and
        // the GT mirror both consume get_positions rows and must be able to
        // recognise the operator's hedge without another control call.
        p["manual_hedge"] = ("hedge" == p.value("origin", std::string{}));
    }
    return j;
}

nlohmann::json EngineServices::orders(bool reconcile) const
{
    // Same reconcile as positions(): present tracked orders' real state
    // instead of a stale Pending from before the WS subscription existed.
    // Asynchronous and throttled: see scheduleReconcile().
    if (reconcile)
    {
        scheduleReconcile();
    }
    nlohmann::json j;

    // The three trackers are merged here, so market identity is lost unless
    // it is stamped while the source is still known. The UI needs it to put
    // an order on the spot / CFD / futures tab; without it both lists are a
    // single indistinguishable pool (the reported dashboard problem).
    nlohmann::json active = nlohmann::json::array();
    nlohmann::json reports = nlohmann::json::array();
    const auto appendTracker = [&active, &reports](execution::IOrderTracker *tracker,
                                                   const char *market)
    {
        if (nullptr == tracker)
        {
            return;
        }

        // 1. Active orders: OrderSnapshot::to_json (ADL) plus market_type.
        for (const auto &order : tracker->activeOrders())
        {
            nlohmann::json entry;
            to_json(entry, order);
            entry["market_type"] = market;
            active.push_back(std::move(entry));
        }

        // 2. Recent fills: ExecutionReport::to_json (ADL) plus market_type.
        //    The report struct is per-tracker too, so the tag is exact.
        for (const auto &report : tracker->recentReports(20))
        {
            nlohmann::json entry;
            to_json(entry, report);
            entry["market_type"] = market;
            reports.push_back(std::move(entry));
        }
    };
    if (nullptr != m_paperVenue)
    {
        // The paper venue is BOTH the futures and CFD tracker (it simulates
        // both markets), so querying it through both lists duplicated every
        // order and stamped the same report as two different markets (found
        // in the 2026-12-12 ETH smoke test). Query it once, tagged with the
        // engine's active market — a paper profile wires exactly one market.
        const char *market =
            (MarketType::Futures == m_orderFlow.activeMarket()) ? "futures"
                                                                : "cfd";
        appendTracker(m_paperVenue, market);
    }
    else
    {
        appendTracker(m_spotTracker, "spot");
        appendTracker(m_futuresTracker, "futures");
        appendTracker(m_cfdTracker, "cfd");
    }

    j["activeOrders"] = std::move(active);
    j["recentReports"] = std::move(reports);

    // Human-readable timestamps in the configured display timezone (see
    // positions()). Note: OrderSnapshot timestamps are epoch MILLIseconds,
    // ExecutionReport timestamps are epoch NANOSECONDS — normalize both.
    for (auto &o : j["activeOrders"])
    {
        o["submit_time_str"] = formatEpochMs(o.value("submit_time", 0LL), m_displayTz);
        o["last_update_time_str"] = formatEpochMs(
            o.value("last_update_time", 0LL), m_displayTz);
    }
    for (auto &r : j["recentReports"])
    {
        r["submit_time_str"] = formatEpochMs(
            r.value("submit_time", 0LL) / 1000000LL, m_displayTz);
        r["fill_time_str"] = formatEpochMs(
            r.value("fill_time", 0LL) / 1000000LL, m_displayTz);
    }
    return j;
}

nlohmann::json EngineServices::strategies() const
{
    return m_strategyMgr.snapshot();
}

nlohmann::json EngineServices::signals() const
{
    auto snap = m_signalBoard.snapshot();

    // Decorate every entry with a display-timezone human-readable timestamp.
    const auto decorate = [this](nlohmann::json &entry)
    {
        if (entry.is_object() && entry.contains("ts_ms"))
        {
            entry["ts_str"] = formatEpochMs(
                entry["ts_ms"].get<std::int64_t>(), m_displayTz);
        }
    };
    for (auto &sig : snap["signals"])
    {
        decorate(sig);
    }
    if (snap.contains("aggregate") && !snap["aggregate"].is_null())
    {
        decorate(snap["aggregate"]);
    }
    return snap;
}

nlohmann::json EngineServices::getStrategyParams(const std::string &id) const
{
    auto *params = m_strategyMgr.paramsByName(id);
    if (nullptr == params)
    {
        return nullptr;
    }
    return strategyParamsJson(*params);
}

bool EngineServices::setStrategyParam(const std::string &id,
                                      const std::string &param,
                                      double value)
{
    auto *params = m_strategyMgr.paramsByName(id);
    if (nullptr == params)
    {
        return false;
    }
    const auto &setters = paramSetters();
    const auto it = setters.find(param);
    if (setters.end() == it)
    {
        return false;
    }

    // Clamp to the shared safety bounds (same table the AI pipeline uses) —
    // parameters without an entry (ob_depth/supertrend_*) pass through. The
    // ETH family sizes orders in contracts, so its order_quantity uses the
    // unit-aware bound instead of the base-currency 0.1 cap.
    const auto &bounds = ai::defaultParamBounds();
    const auto bit = bounds.find(param);
    double clamped = value;
    if (bounds.end() != bit)
    {
        const auto &b = ("order_quantity" == param
                            && "eth" == m_strategyMgr.familyByName(id))
            ? ai::ethOrderQuantityBound()
            : bit->second;
        clamped = std::clamp(value, b.hard_min, b.hard_max);
        if (std::abs(clamped - value) > 1e-12)
        {
            PULSE_LOG_WARN("control", "set_strategy_param {} {}: {:.6f} clamped "
                           "to [{:.6f}, {:.6f}] → {:.6f}", id, param, value,
                           b.hard_min, b.hard_max, clamped);
        }
    }

    // Audit before writing (read the old value first).
    const auto old_value = paramGetters().at(param)(*params);
    it->second(*params, clamped);
    if (m_paramChangeLog != nullptr)
    {
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        m_paramChangeLog->record({ now_ns, id, param, old_value, clamped,
                                   "manual" });
    }
    return true;
}

nlohmann::json EngineServices::paramHistory() const
{
    nlohmann::json arr = nlohmann::json::array();
    if (nullptr == m_paramChangeLog)
    {
        return arr;
    }
    for (const auto &entry : m_paramChangeLog->snapshot())
    {
        arr.push_back({ { "ts_ns", entry.ts_ns },
                        { "strategy_id", entry.strategy_id },
                        { "param_name", entry.param_name },
                        { "old_value", entry.old_value },
                        { "new_value", entry.new_value },
                        { "source", entry.source } });
    }
    return arr;
}

Result<nlohmann::json> EngineServices::tradeHistory(
    const nlohmann::json &params) const
{
#ifdef PULSE_ENABLE_SQLITE
    if (nullptr == m_tradeRecorder)
    {
        return PulseError{ ErrorCode::TradeRecorderNotOpen,
                           "get_trade_history: trade recorder not wired "
                           "(SQLite disabled?)" };
    }

    const std::string symbol = params.value("symbol", std::string{});
    const std::string market_type = params.value("market_type", std::string{});
    int limit = params.value("limit", 200);
    limit = std::max(1, std::min(limit, 1000));

    // Optional window (audit 2026-11-27 P3). The control plane speaks
    // milliseconds (like every other *_ms field); the recorder stores ns.
    std::int64_t from_ns = 0;
    std::int64_t to_ns = 0;
    if (params.contains("from_ms") && params["from_ms"].is_number())
    {
        from_ns = params["from_ms"].get<std::int64_t>() * 1'000'000LL;
    }
    if (params.contains("to_ms") && params["to_ms"].is_number())
    {
        to_ns = params["to_ms"].get<std::int64_t>() * 1'000'000LL;
    }

    // Fetch the full table for this symbol. The window below decides which
    // fills the page shows, but a round trip's two legs must be paired before
    // the window can attribute its PnL and fees to one day: a CFD entry row
    // carries pnl = 0 and the commission, while its exit row carries the PnL
    // and no commission. Filtering fills by timestamp would drop the entry
    // fee at every window edge and overstate that day's net (2026-12-16).
    const auto trades = m_tradeRecorder->getTrades(symbol, 0, 0);
    if (!ok(trades))
    {
        return error(trades);
    }
    // Optional market_type filter (in-memory; no schema/SQL change) plus a
    // copy the attribution module can own (per-account DBs are small).
    std::vector<trade_recorder::TradeRecord> scoped;
    {
        const auto &all = value(trades);
        scoped.reserve(all.size());
        for (const auto &row : all)
        {
            if (!market_type.empty() && "all" != market_type
                && row.market_type != market_type)
            {
                continue;
            }
            scoped.push_back(row);
        }
    }

    trade_recorder::AttributionScope scope;
    scope.symbol = symbol;
    scope.market_type = market_type;
    scope.from_ns = from_ns;
    scope.to_ns = to_ns;

    // Canonical trade/account-level attribution (requirement #27): fold every
    // filled row into exactly one round trip, classify it once using recorded
    // provenance -> opening origin -> orphan rules -> default-with-ambiguous,
    // and reconcile the attributed sums against the raw rows. `trips` and
    // `attr` cover the full effective scope; `limit` truncates only the page.
    const std::vector<trade_recorder::AttributionTrip> trips =
        trade_recorder::buildTrips(scoped);
    const trade_recorder::AttributionSummary attr =
        trade_recorder::summarize(trips, scoped, scope);

    // Fills whose own timestamp falls in the window, newest-first as
    // getTrades() returns them; these are the rows the page counts.
    std::vector<const trade_recorder::TradeRecord *> window_rows;
    window_rows.reserve(scoped.size());
    for (const auto &trade : scoped)
    {
        if (scope.inWindow(trade.timestamp_ns))
        {
            window_rows.push_back(&trade);
        }
    }

    // Trips whose close-else-entry time falls in the window, so the headline
    // figures do not change with the page size and never separate an exit
    // from its entry fee.
    std::vector<const trade_recorder::AttributionTrip *> window_trips;
    window_trips.reserve(trips.size());
    for (const auto &trip : trips)
    {
        if (scope.inWindow(trip.when_ns))
        {
            window_trips.push_back(&trip);
        }
    }

    // Page rows. An unbounded request keeps the newest `limit` fills. A
    // bounded window returns the complete legs of its trips — including an
    // entry that opened before the window — so the client can pair them and
    // show the true net instead of an orphan close; trips are never split at
    // the page boundary.
    std::vector<const trade_recorder::TradeRecord *> page_rows;
    if (0 >= from_ns && 0 >= to_ns)
    {
        for (const auto *row : window_rows)
        {
            if (page_rows.size() >= static_cast<std::size_t>(limit))
            {
                break;
            }
            page_rows.push_back(row);
        }
    }
    else
    {
        std::sort(window_trips.begin(), window_trips.end(),
                  [](const trade_recorder::AttributionTrip *a,
                     const trade_recorder::AttributionTrip *b)
                  { return a->when_ns > b->when_ns; });
        for (const auto *trip : window_trips)
        {
            if (!page_rows.empty()
                && page_rows.size() + trip->legs.size()
                       > static_cast<std::size_t>(limit))
            {
                break;
            }
            page_rows.insert(page_rows.end(), trip->legs.begin(),
                             trip->legs.end());
        }
        std::sort(page_rows.begin(), page_rows.end(),
                  [](const auto *a, const auto *b)
                  { return a->timestamp_ns > b->timestamp_ns; });
    }

    // Row -> trip lookup so every leg carries its round trip's full-table
    // attribution (a page split can no longer misclassify a trip).
    std::unordered_map<const trade_recorder::TradeRecord *,
                       const trade_recorder::AttributionTrip *>
        trip_of;
    trip_of.reserve(scoped.size());
    for (const auto &trip : trips)
    {
        for (const auto *leg : trip.legs)
        {
            trip_of.emplace(leg, &trip);
        }
    }

    nlohmann::json rows = nlohmann::json::array();
    // page_rows is newest-first (getTrades order for unbounded pages, sorted
    // descending for a bounded window). Iterating from rbegin() here returned
    // the OLDEST page instead (audit §4.4).
    for (const auto *row : page_rows)
    {
        const auto &it = *row;
        const auto found = trip_of.find(row);
        const trade_recorder::AttributionTrip *trip =
            found == trip_of.end() ? nullptr : found->second;
        nlohmann::json entry{
            { "order_id", it.order_id },
            { "client_order_id", it.client_order_id },
            { "time_ms", it.timestamp_ns / 1'000'000LL },
            { "symbol", it.symbol },
            { "side", it.side },
            { "quantity", it.filled_qty },
            { "price", it.avg_fill_price },
            { "fees", it.fees },
            { "pnl", it.pnl },
            { "status", it.final_status },
            { "strategy", it.strategy_name },
            { "market_type", it.market_type },
            // Persisted since schema v1 (0 = legacy row with no leverage
            // captured); the history table shows it next to the quantity.
            { "leverage", it.leverage },
            // Contract size: the history view derives the base-currency
            // amount (10 contracts × 0.01 ETH = 0.1 ETH) so the price move
            // and the PnL reconcile.
            { "quanto_multiplier", it.quanto_multiplier },
            { "exchange_position_id", it.exchange_position_id },
            // Engine-local position id (schema v4): live futures fills have
            // no venue position id, and the history view pairs entry/exit
            // by this column.
            { "position_id", it.position_id },
            { "epoch", it.epoch },
            { "mfe_usd", it.mfe_usd ? nlohmann::json(*it.mfe_usd)
                                    : nlohmann::json(nullptr) },
            { "mae_usd", it.mae_usd ? nlohmann::json(*it.mae_usd)
                                    : nlohmann::json(nullptr) },
        };
        if (nullptr != trip)
        {
            // Requirement #27: full-table trip attribution repeated on every
            // leg of the trip.
            entry["attribution_class"] = trip->attribution_class;
            entry["attribution_key"] = trip->attribution_key;
            entry["attribution_family"] = trip->attribution_family;
            entry["attribution_source"] = trip->attribution_source;
            entry["attribution_ambiguous"] = trip->ambiguous;
            entry["trip_key"] = trip->key;
            entry["trip_status"] = trip->closed ? "closed" : "open";
            entry["trip_gross"] = trip->gross;
            entry["trip_fees"] = trip->fees;
            entry["trip_net"] = trip->net;
            entry["trip_legs"] = static_cast<std::int64_t>(trip->legs.size());
            entry["trip_orphan"] = trip->orphan;
            entry["trip_unpaired"] = trip->unpaired;
        }
        else
        {
            // Non-filled (cancelled) row: counted in reconciliation only.
            entry["attribution_class"] = "";
            entry["attribution_key"] = "";
            entry["attribution_family"] = "";
            entry["attribution_source"] = "";
            entry["attribution_ambiguous"] = false;
            entry["trip_key"] = "row:" + it.order_id;
            entry["trip_status"] = "non_filled";
            entry["trip_gross"] = it.pnl;
            entry["trip_fees"] = it.fees;
            entry["trip_net"] = it.pnl - it.fees;
            entry["trip_legs"] = 0;
            entry["trip_orphan"] = false;
            entry["trip_unpaired"] =
                it.exchange_position_id.empty() && it.position_id.empty();
        }
        rows.push_back(std::move(entry));
    }

    int filled = 0;
    for (const auto *row : window_rows)
    {
        if ("filled" == row->final_status)
        {
            ++filled;
        }
    }
    const trade_recorder::AttributionClassBucket *strategy_bucket = nullptr;
    const trade_recorder::AttributionClassBucket *manual_bucket = nullptr;
    for (const auto &bucket : attr.by_class)
    {
        if ("manual" == bucket.cls)
        {
            manual_bucket = &bucket;
        }
        else if ("strategy" == bucket.cls)
        {
            strategy_bucket = &bucket;
        }
    }
    const std::int64_t wins = (strategy_bucket ? strategy_bucket->wins : 0)
                              + (manual_bucket ? manual_bucket->wins : 0);
    const std::int64_t closed_trips = attr.totals.closed_trips;

    // Existing summary keys keep their meaning; gross_pnl now sums every leg
    // of the window trips so the partition identity holds exactly.
    const nlohmann::json summary{
        { "count", static_cast<std::int64_t>(window_rows.size()) },
        { "filled", filled },
        { "wins", wins },
        { "win_rate", (closed_trips > 0)
                          ? static_cast<double>(wins) / closed_trips
                          : 0.0 },
        { "gross_pnl", attr.totals.gross },
        { "net_pnl", attr.totals.net },
        { "fees", attr.totals.fees },
        // Requirement #27: strategy vs manual split of the closed net plus
        // open/ambiguous reconciliation figures (same scope as the summary).
        { "strategy_net", strategy_bucket ? strategy_bucket->net : 0.0 },
        { "manual_net", manual_bucket ? manual_bucket->net : 0.0 },
        { "strategy_trips", strategy_bucket ? strategy_bucket->trips : 0 },
        { "manual_trips", manual_bucket ? manual_bucket->trips : 0 },
        { "closed_net", attr.totals.closed_net },
        { "open_trips", attr.totals.open_trips },
        { "open_net", attr.totals.open_net },
        { "open_fees", attr.totals.open_fees },
        { "ambiguous_trips", attr.reconciliation.ambiguous_trips },
        { "ambiguous_net", attr.reconciliation.ambiguous_net },
        { "residual_usd", attr.reconciliation.residual_usd },
        { "reconciliation_ok", attr.reconciliation.ok },
    };

    const auto &tot = attr.totals;
    const auto &rec = attr.reconciliation;
    nlohmann::json by_class = nlohmann::json::array();
    for (const auto &bucket : attr.by_class)
    {
        by_class.push_back({
            { "class", bucket.cls },
            { "trips", bucket.trips },
            { "gross", bucket.gross },
            { "fees", bucket.fees },
            { "net", bucket.net },
            { "wins", bucket.wins },
        });
    }
    nlohmann::json by_strategy = nlohmann::json::array();
    for (const auto &bucket : attr.by_strategy)
    {
        by_strategy.push_back({
            { "class", bucket.cls },
            { "key", bucket.key },
            { "family", bucket.family },
            { "trips", bucket.trips },
            { "gross", bucket.gross },
            { "fees", bucket.fees },
            { "net", bucket.net },
            { "wins", bucket.wins },
            { "ambiguous", bucket.ambiguous },
        });
    }
    nlohmann::json by_manual_origin = nlohmann::json::array();
    for (const auto &bucket : attr.by_manual_origin)
    {
        by_manual_origin.push_back({
            { "source", bucket.source },
            { "trips", bucket.trips },
            { "gross", bucket.gross },
            { "fees", bucket.fees },
            { "net", bucket.net },
        });
    }
    nlohmann::json by_day = nlohmann::json::array();
    for (const auto &day : attr.by_day)
    {
        by_day.push_back({
            { "dateKey", day.date_key },
            { "trips", day.trips },
            { "open", day.open },
            { "wins", day.wins },
            { "open_trips", day.open_trips },
            { "strategyNet", day.strategy_net },
            { "manualNet", day.manual_net },
            { "net", day.net },
            { "fees", day.fees },
            { "openFees", day.open_fees },
            { "ambiguousNet", day.ambiguous_net },
        });
    }

    const nlohmann::json attribution{
        { "account_id", m_cfg.account_id },
        { "scope",
          { { "symbol", symbol },
            { "market_type", market_type },
            { "from_ms", from_ns / 1'000'000LL },
            { "to_ms", to_ns / 1'000'000LL },
            { "window_rule", "trip close-else-entry" } } },
        { "totals",
          { { "rows", tot.rows },
            { "filled_rows", tot.filled_rows },
            { "non_filled_rows", tot.non_filled_rows },
            { "trips", tot.trips },
            { "closed_trips", tot.closed_trips },
            { "open_trips", tot.open_trips },
            { "gross", tot.gross },
            { "fees", tot.fees },
            { "net", tot.net },
            { "closed_gross", tot.closed_gross },
            { "closed_fees", tot.closed_fees },
            { "closed_net", tot.closed_net },
            { "open_gross", tot.open_gross },
            { "open_fees", tot.open_fees },
            { "open_net", tot.open_net } } },
        { "by_class", by_class },
        { "by_strategy", by_strategy },
        { "by_manual_origin", by_manual_origin },
        { "by_day", by_day },
        { "reconciliation",
          { { "db",
              { { "rows", rec.db.rows },
                { "filled_rows", rec.db.filled_rows },
                { "non_filled_rows", rec.db.non_filled_rows },
                { "gross", rec.db.gross },
                { "fees", rec.db.fees },
                { "net", rec.db.net } } },
            { "attributed",
              { { "rows", rec.attributed_rows },
                { "gross", rec.attributed_gross },
                { "fees", rec.attributed_fees },
                { "net", rec.attributed_net },
                { "closed_net", rec.closed_net },
                { "open_net", rec.open_net } } },
            { "unmapped_filled_rows", rec.unmapped_filled_rows },
            { "duplicate_filled_rows", rec.duplicate_filled_rows },
            { "stray_legs", rec.stray_legs },
            { "misgrouped_legs", rec.misgrouped_legs },
            { "residual_usd", rec.residual_usd },
            { "tolerance_usd", rec.tolerance_usd },
            { "ok", rec.ok },
            { "ambiguous",
              { { "trips", rec.ambiguous_trips },
                { "net", rec.ambiguous_net } } },
            { "unpaired",
              { { "trips", rec.unpaired_trips },
                { "net", rec.unpaired_net } } },
            { "orphan_trips", rec.orphan_trips },
            { "multi_leg_trips", rec.multi_leg_trips },
            { "legacy_ambiguous",
              { { "trips", rec.legacy_ambiguous_trips },
                { "net", rec.legacy_ambiguous_net } } } } },
    };

    if (!rec.ok)
    {
        // Read-only: surface a reconciliation gap without ever blocking
        // trading. The reply still reports the attributed data.
        PULSE_LOG_WARN("control",
                       "attribution reconciliation: account={} residual={} "
                       "filled_rows={} attributed_rows={} unmapped={} "
                       "duplicate={} stray_legs={} misgrouped={}",
                       m_cfg.account_id, rec.residual_usd, rec.db.filled_rows,
                       rec.attributed_rows, rec.unmapped_filled_rows,
                       rec.duplicate_filled_rows, rec.stray_legs,
                       rec.misgrouped_legs);
    }

    return nlohmann::json{
        { "rows", rows },
        { "summary", summary },
        { "attribution", attribution },
        { "simulated", nullptr != m_paperVenue },
    };
#else
    (void)params;
    return PulseError{ ErrorCode::TradeRecorderNotOpen,
                       "get_trade_history: this build has no SQLite trade "
                       "recorder" };
#endif
}

Result<nlohmann::json> EngineServices::paperCapital(
    const nlohmann::json &params)
{
    if (nullptr == m_paperVenue)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: only available in paper mode" };
    }
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: params must be an object" };
    }

    // 1. Validate the leg, kind and amount before touching the ledger.
    const std::string leg_name = params.value("leg", std::string{ "cfd" });
    execution::PaperLeg leg{};
    if ("spot" == leg_name)
    {
        leg = execution::PaperLeg::Spot;
    }
    else if ("futures" == leg_name)
    {
        leg = execution::PaperLeg::Futures;
    }
    else if ("cfd" == leg_name)
    {
        leg = execution::PaperLeg::Cfd;
    }
    else
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: leg must be spot/futures/cfd" };
    }

    const std::string kind = params.value("kind", std::string{});
    if ("seed" != kind && "topup" != kind && "withdraw" != kind
        && "reset" != kind)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: kind must be "
                           "seed/topup/withdraw/reset" };
    }
    const double amount = params.value("amount", 0.0);
    if (!std::isfinite(amount) || 0.0 > amount)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: amount must be a non-negative "
                           "number" };
    }
    if (("topup" == kind || "withdraw" == kind) && 0.0 >= amount)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "paper_capital: topup/withdraw require amount > 0" };
    }

    // 2. A reset must not erase locked margin; require a flat book first.
    if ("reset" == kind
        && (0 < m_paperVenue->openPositionCount()
            || !m_positionMgr.getAllPositions().empty()))
    {
        return PulseError{ ErrorCode::OrderRejected,
                           "paper_capital: reset requires a flat book "
                           "(close every position first)" };
    }

    // 3. Apply + record. The account stamps the event and refuses a reset
    //    with locked margin as a second line of defence.
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto event = m_paperVenue->account().applyCapital(
        leg, kind, amount, params.value("note", std::string{}), now_ms);
    if (event.id.empty())
    {
        return PulseError{ ErrorCode::OrderRejected,
                           "paper_capital: refused (locked margin on the leg)" };
    }

    // The account shifted its persisted peak/daily-start baselines inside
    // applyCapital(); mirror the same flow in the live drawdown guard so the
    // next equity snapshot does not read a withdrawal as a trading drawdown
    // (a 200 USDT withdrawal against a 300 USDT baseline used to look like a
    // 67% drawdown).
    m_riskMgr.drawdownGuard().applyExternalFlow(event.amount_usdt);

    const nlohmann::json event_json{
        { "id", event.id },
        { "ts_ms", event.ts_ms },
        { "leg", event.leg },
        { "kind", event.kind },
        { "amount_usdt", event.amount_usdt },
        { "cash_after", event.cash_after },
        { "realized_after", event.realized_after },
        { "fees_after", event.fees_after },
        { "note", event.note },
    };

    // 4. Best-effort JSONL mirror: the state file stays the atomic record,
    //    the journal is a human-readable append-only history.
    const std::string journal = m_cfg.paper.state_file + ".capital.jsonl";
    std::ofstream out(journal, std::ios::app);
    if (out)
    {
        out << event_json.dump() << '\n';
        out.flush();
    }
    else
    {
        PULSE_LOG_WARN("control", "paper_capital: cannot append {}",
                       journal);
    }

    const auto snapshot = m_paperVenue->accountSnapshot();
    const nlohmann::json account_json{
        { "equity_usdt", snapshot.equity_usdt },
        { "peak_equity_usdt", snapshot.peak_equity_usdt },
        { "cash_usdt",
          (execution::PaperLeg::Cfd == leg)
              ? snapshot.cfd.cash_usdt
              : ((execution::PaperLeg::Futures == leg)
                     ? snapshot.futures.cash_usdt
                     : snapshot.spot.cash_usdt) },
    };
    return nlohmann::json{
        { "event", event_json },
        { "account", account_json },
        { "identity_residual_usdt",
          m_paperVenue->account().identityResidual(leg) },
    };
}

Result<nlohmann::json> EngineServices::strategyPerformance(int hours) const
{
#ifdef PULSE_ENABLE_SQLITE
    if (nullptr == m_tradeRecorder)
    {
        return PulseError{ ErrorCode::TradeRecorderNotOpen,
                           "trade recorder not wired (SQLite disabled?)" };
    }
    if (hours < 1)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "get_strategy_performance: hours must be ≥ 1" };
    }
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto summary = m_tradeRecorder->getStrategySummary(
        now_ns - static_cast<std::int64_t>(hours) * 3600LL * 1000'000'000LL,
        now_ns);
    if (!ok(summary))
    {
        return error(summary);
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &row : value(summary))
    {
        arr.push_back({ { "strategy_name", row.strategy_name },
                        { "market_type", row.market_type },
                        { "trade_count", row.trade_count },
                        { "total_pnl", row.total_pnl },
                        { "win_rate", row.win_rate },
                        { "total_fees", row.total_fees } });
    }
    return arr;
#else
    (void)hours;
    return PulseError{ ErrorCode::TradeRecorderNotOpen,
                       "built without PULSE_ENABLE_SQLITE" };
#endif
}

nlohmann::json EngineServices::risk() const
{
    return m_riskMgr.riskSnapshot();
}

void EngineServices::setGoldTrader(const risk::GoldTrader *trader,
                                   const GoldTraderConfig &config,
                                   std::string disabled_reason)
{
    m_goldTrader = trader;
    m_goldConfig = config;
    m_goldDisabledReason = std::move(disabled_reason);
}

void EngineServices::setGtStatusProvider(std::function<nlohmann::json()> provider)
{
    std::lock_guard lock(m_gtStatusMutex);
    m_gtStatusProvider = std::move(provider);
}

void EngineServices::setOrderEventSink(OrderEventSink sink)
{
    m_orderEventSink = std::move(sink);
}

void EngineServices::setMarkSource(
    std::function<std::optional<market::Ticker>(const Symbol &)> source)
{
    m_markSource = std::move(source);
}

void EngineServices::publishOrderSubmitted(
    const execution::OrderRequest &req,
    const execution::OrderResponse &resp)
{
    // Only a successful placement reaches this point: OrderFlowExecutor calls
    // the sink after placer->place() returned an OrderResponse, and an
    // idempotent replay returns before the order flow is entered — so one
    // exchange order produces exactly one `submitted` event.
    if (!m_orderEventSink)
    {
        return;
    }

    // The sink runs inside the order flow, which runs inside a control-session
    // handler. A throwing sink must never turn a placed order into an error
    // reply to the caller.
    try
    {
        nlohmann::json event;
        event["event"] = "submitted";
        event["order_id"] = resp.order_id;
        event["client_order_id"] = req.client_order_id;
        event["symbol"] = req.symbol;
        event["market_type"] = toString(req.market_type);
        event["side"] = (Side::Buy == req.side) ? "buy" : "sell";
        event["type"] = toString(req.type);
        event["price"] = req.price;
        // The request passed to the sink is the one the order flow actually
        // sent: placeOrder() rewrites `quantity` when risk approves a smaller
        // size, so this is the post-adjustment size — matching what the
        // `completed` event reports as requested_quantity.
        event["quantity"] = req.quantity;
        // The submit event never carries a terminal status. A market order's
        // POST reply can already be Filled (futures IOC / spot closed), but
        // nothing may be reported as a completed fill here: the terminal
        // report follows as `completed`, and a client treating this event as
        // terminal would record a zero-size fill and re-arm the entry.
        const auto status =
            (OrderStatus::Filled == resp.status
             || OrderStatus::Cancelled == resp.status)
                ? OrderStatus::Open
                : resp.status;
        event["filled_quantity"] = 0.0;
        event["status"] = execution::orderStatusToString(status);
        event["ts"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                          now().time_since_epoch())
                          .count();
        m_orderEventSink(event);
    }
    catch (const std::exception &e)
    {
        PULSE_LOG_WARN("control",
                       "open_order: order event sink threw: {}", e.what());
    }
    catch (...)
    {
        PULSE_LOG_WARN("control",
                       "open_order: order event sink threw a non-std exception");
    }
}

nlohmann::json EngineServices::goldTraderStatus() const
{
    if (nullptr != m_goldTrader)
    {
        return m_goldTrader->status();
    }

    // Disabled / failed-to-arm path: still report the configured thresholds
    // so the card can explain what WOULD run and why it does not.
    nlohmann::json status;
    status["armed"] = false;
    status["enabled"] = m_goldConfig.enabled;
    status["symbol"] = m_goldConfig.symbol;
    status["market_type"] = toString(m_goldConfig.market_type);
    status["reason"] = m_goldDisabledReason;
    status["config"] = risk::GoldTrader::configJson(m_goldConfig);
    status["tracked_positions"] = nlohmann::json::array();
    return status;
}

nlohmann::json EngineServices::gtStatus() const
{
    // Copy the provider under the lock, invoke it outside: the provider takes
    // GtRuntime's state mutex, and shutdown may clear the provider meanwhile.
    std::function<nlohmann::json()> provider;
    {
        std::lock_guard lock(m_gtStatusMutex);
        provider = m_gtStatusProvider;
    }

    if (!provider)
    {
        // A build/profile without the embedded runtime still answers, so the
        // UI can explain WHY there is no GT status instead of guessing from a
        // method-not-found error.
        nlohmann::json status;
        status["schema"] = "gt.status/1";
        status["available"] = false;
        status["enabled"] = m_cfg.gt.enabled;
        status["stack"] = m_cfg.gt.stack;
        status["reason"] = "embedded GT runtime is not attached";
        return status;
    }

    try
    {
        return provider();
    }
    catch (const std::exception &exception)
    {
        nlohmann::json status;
        status["schema"] = "gt.status/1";
        status["available"] = false;
        status["last_error"] = exception.what();
        return status;
    }
    catch (...)
    {
        nlohmann::json status;
        status["schema"] = "gt.status/1";
        status["available"] = false;
        status["last_error"] = "GT status provider threw an unknown error";
        return status;
    }
}

nlohmann::json EngineServices::market(const std::string &symbol,
                                      int book_levels,
                                      int klines,
                                      const std::string &market_type) const
{
    nlohmann::json j;
    j["symbol"] = symbol;

    // Pick feed: explicit market_type wins; else the active direction;
    // else futures by default for futures strategies, else spot.
    market::MarketFeed *feed = nullptr;
    if (!market_type.empty())
    {
        const auto mt = parseMarketType(market_type);
        if (!mt.has_value())
        {
            j["error"] = "market_type must be spot/futures/cfd";
            return j;
        }
        feed = feedFor(*mt);
    }
    else
    {
        feed = feedFor(m_orderFlow.activeMarket());
        if (nullptr == feed)
        {
            feed = m_futuresFeed ? m_futuresFeed : m_spotFeed;
        }
    }
    if (nullptr == feed)
    {
        j["error"] = "no market feed available";
        return j;
    }

    // Ticker.
    auto ticker = feed->tickerCache().get(symbol);
    if (ticker.has_value())
    {
        j["ticker"] = *ticker;
    }

    // Order book.
    nlohmann::json book;
    book["bids"] = feed->orderbookManager().topBids(symbol, book_levels);
    book["asks"] = feed->orderbookManager().topAsks(symbol, book_levels);
    j["order_book"] = book;

    // Klines.
    if (klines > 0)
    {
        j["klines"] = feed->getKlineBuffer(symbol).snapshot(klines);
    }

    return j;
}

void EngineServices::logCfdBalancePreflight(
    std::chrono::milliseconds lock_wait_ms, std::chrono::milliseconds fetch_ms,
    bool fetch_ok)
{
    // WARN keeps failed or slow preflights visible at the production info
    // level; healthy fast calls drop to DEBUG so the 5 s account poll no
    // longer floods the log with ~80% preflight lines (2026-12-29 audit).
    const bool slow = lock_wait_ms >= kCfdBalanceSlowWarn
                      || fetch_ms >= kCfdBalanceSlowWarn;
    if (!fetch_ok || slow)
    {
        PULSE_LOG_WARN("control",
            "CFD balance preflight: lock_wait_ms={} fetch_ms={} ok={}",
            lock_wait_ms.count(), fetch_ms.count(), fetch_ok);
    }
    else
    {
        PULSE_LOG_DEBUG("control",
            "CFD balance preflight: lock_wait_ms={} fetch_ms={} ok={}",
            lock_wait_ms.count(), fetch_ms.count(), fetch_ok);
    }
}

std::optional<EngineServices::CfdBalanceSnapshot>
EngineServices::cfdBalanceSnapshot(std::chrono::milliseconds max_age) const
{
    // 1. A cache younger than the caller's max_age is used as-is: 5 s for
    //    open preflight (opens are sparse; absorbs a mirror burst/back-to-back
    //    orders) and 10 s for the account() display path so the UI's 5 s poll
    //    does not refetch on every tick. get_account and an open preflight
    //    still share one asset fetch.
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(m_cfdBalanceMutex);
        if (m_cfdBalance.valid && now - m_cfdBalance.at <= max_age)
        {
            return m_cfdBalance;
        }
    }

    if (nullptr == m_cfdRest)
    {
        return std::nullopt;
    }

    // 2. Refresh outside the cache lock: the REST client serialises through
    //    the shared rest_mutex, so the cache mutex is never held across it.
    //    Instrumentation (2026-12-17): a cold cache is on the open_order
    //    critical path, so split mutex wait from the REST fetch.
    CfdBalanceSnapshot fresh;
    {
        const auto lock_start = std::chrono::steady_clock::now();
        std::lock_guard rest_lock(m_restMutex);
        const auto locked_at = std::chrono::steady_clock::now();
        const auto fetch_start = std::chrono::steady_clock::now();
        auto cfd = m_cfdRest->getCfdAssets(/*bounded_read=*/true);
        const auto fetched_at = std::chrono::steady_clock::now();
        const bool fetch_ok = ok(cfd);
        logCfdBalancePreflight(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                locked_at - lock_start),
            std::chrono::duration_cast<std::chrono::milliseconds>(
                fetched_at - fetch_start),
            fetch_ok);
        if (fetch_ok)
        {
            // Defensive shape + scalar handling: Gate occasionally answers
            // 200 with JSON null, {"data": null}, or null/numeric scalar
            // fields; .value(key, "") throws type_error on a null value and
            // would terminate the client from an account poll or preflight
            // (2026-12-17 crash class).
            const auto &resp = value(cfd);
            const nlohmann::json *data = nullptr;
            if (resp.is_object())
            {
                const auto it = resp.find("data");
                if (it != resp.end() && it->is_object())
                {
                    data = &(*it);
                }
            }
            if (nullptr != data)
            {
                const auto number = [&data](const char *key)
                    -> std::optional<double>
                {
                    const auto it = data->find(key);
                    if (it == data->end())
                    {
                        return std::nullopt;
                    }
                    if (it->is_number())
                    {
                        return it->get<double>();
                    }
                    if (it->is_string())
                    {
                        return safeParseDouble(it->get<std::string>());
                    }
                    return std::nullopt;
                };
                // safeParseDouble uses from_chars, which accepts "nan"/"inf";
                // a malformed 200 payload must not turn the free-margin and
                // aggregate stop-risk gates into fail-open NaN comparisons,
                // nor cache non-finite display fields (margin, unrealised
                // pnl) that would serialise as JSON null. Validate all four
                // parsed fields at the parse boundary: equity/margin_free
                // required, finite and >= 0; margin optional, finite and >= 0;
                // unrealized_pnl optional and finite (negative is legitimate).
                const auto parsed_equity = number("equity");
                const auto parsed_free = number("margin_free");
                const auto parsed_margin = number("margin");
                const auto parsed_unrealised = number("unrealized_pnl");
                const bool margin_ok =
                    !parsed_margin.has_value()
                    || (std::isfinite(*parsed_margin) && *parsed_margin >= 0.0);
                const bool unrealised_ok =
                    !parsed_unrealised.has_value()
                    || std::isfinite(*parsed_unrealised);
                if (parsed_equity.has_value() && parsed_free.has_value()
                    && std::isfinite(*parsed_equity)
                    && std::isfinite(*parsed_free)
                    && *parsed_equity >= 0.0 && *parsed_free >= 0.0
                    && margin_ok && unrealised_ok)
                {
                    fresh.equity = *parsed_equity;
                    fresh.margin_free = *parsed_free;
                    fresh.margin = parsed_margin.value_or(0.0);
                    fresh.unrealised_pnl =
                        parsed_unrealised.value_or(0.0);
                    fresh.at = std::chrono::steady_clock::now();
                    fresh.valid = true;
                }
                else
                {
                    PULSE_LOG_WARN("control",
                        "CFD balance preflight: missing, negative or non-finite "
                        "balance field — treating the refresh as failed");
                }
            }
        }
    }

    std::lock_guard lock(m_cfdBalanceMutex);
    if (fresh.valid)
    {
        m_cfdBalance = fresh;
        return fresh;
    }

    // 3. A failed refresh may reuse a bounded stale value; older than that
    //    the caller must fail closed (the aggregate gate rejects the open).
    if (m_cfdBalance.valid
        && std::chrono::steady_clock::now() - m_cfdBalance.at
               <= kCfdBalanceMaxStale)
    {
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - m_cfdBalance.at).count();
        PULSE_LOG_WARN("control",
            "CFD balance refresh failed — reusing a {}s-old snapshot", age);
        return m_cfdBalance;
    }
    return std::nullopt;
}

std::optional<std::pair<double, double>>
EngineServices::cfdBalanceForPreflight() const
{
    const auto snapshot = cfdBalanceSnapshot();
    if (!snapshot.has_value())
    {
        return std::nullopt;
    }
    if (!std::isfinite(snapshot->equity)
        || !std::isfinite(snapshot->margin_free)
        || snapshot->equity < 0.0 || snapshot->margin_free < 0.0)
    {
        PULSE_LOG_WARN("control",
            "CFD balance preflight: cached equity/margin_free is missing, "
            "negative or non-finite — failing closed");
        return std::nullopt;
    }
    return std::make_pair(snapshot->equity, snapshot->margin_free);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
Result<execution::OrderResponse>
EngineServices::openOrder(const nlohmann::json &params)
{
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "open_order: params must be an object" };
    }

    execution::OrderRequest req;

    // Required: symbol.
    const auto symbol = params.value("symbol", "");
    if (symbol.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "open_order: symbol is required" };
    }
    req.symbol = symbol;

    // Required: side ("buy" / "sell").
    const auto side = parseSide(params.value("side", ""));
    if (!side.has_value())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "open_order: side must be \"buy\" or \"sell\"" };
    }
    req.side = *side;

    // Required: quantity (number).
    if (!params.contains("quantity") || !params["quantity"].is_number())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "open_order: quantity (number) is required" };
    }
    req.quantity = params["quantity"].get<double>();

    // Optional: type / price / market_type / leverage / reduce_only / client_order_id.
    if (params.contains("type"))
    {
        const auto type = parseOrderType(params["type"].get<std::string>());
        if (!type.has_value())
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "open_order: type must be market/limit/post_only" };
        }
        req.type = *type;
    }
    if (params.contains("price"))
    {
        req.price = params["price"].get<double>();
    }
    if (params.contains("market_type"))
    {
        const auto mt = parseMarketType(params["market_type"].get<std::string>());
        if (!mt.has_value())
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "open_order: market_type must be spot/futures/cfd" };
        }
        req.market_type = *mt;
    }
    else
    {
        // Omitted market_type defaults to the active trading direction —
        // otherwise the default (Spot) is rejected by the direction gate.
        req.market_type = m_orderFlow.activeMarket();
    }
    if (params.contains("leverage"))
    {
        req.leverage = params["leverage"].get<double>();
    }
    if (params.contains("reduce_only"))
    {
        req.reduce_only = params["reduce_only"].get<bool>();
    }
    // reduce_only is only meaningful where the exchange enforces it: the
    // FUTURES order body carries the flag, the spot and CFD bodies do not
    // (OrderExecutor::buildOrderBody). Accepting it on those markets would
    // silently turn a claimed "close" into new exposure AND exempt the order
    // from the risk layer's drawdown halt and position-count checks (both key
    // off the same flag), while the exchange never sees it. Reject loudly —
    // close_position is the close path for spot and CFD.
    if (req.reduce_only && MarketType::Futures != req.market_type)
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "open_order: reduce_only is futures-only; use close_position for "
            "spot and CFD positions." };
    }
    if (params.contains("client_order_id"))
    {
        req.client_order_id = params["client_order_id"].get<std::string>();
    }
    // Optional: display attribution (2026-12-10). The client order id stays
    // the correlation key — it is what Position::strategy_id carries for
    // idempotency and mirror reconciliation. When an order re-issues another
    // strategy's position (the sim→live account mirror), the source strategy
    // cannot be recovered from that key, so the caller names it here and
    // get_positions / the dashboard can show it. Empty = the client order id
    // is the attribution (historical behaviour).
    if (params.contains("attribution"))
    {
        if (!params["attribution"].is_string())
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "open_order: attribution must be a string" };
        }
        req.attribution = params["attribution"].get<std::string>();
    }
    // Optional: size authority. "caller" marks `quantity` authoritative — the
    // risk layer may reject the order but must never shrink it. An external
    // strategy runtime (GT) derives its own position size from its own risk
    // rules, and a silently reduced fill would invalidate its stop distance
    // and R-multiple. "engine" (default) preserves the historical
    // reduce-to-fit behaviour used by signal-driven and manual orders.
    if (params.contains("size_authority"))
    {
        if (!params["size_authority"].is_string())
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "open_order: size_authority must be \"caller\" or \"engine\"" };
        }
        const auto authority = params["size_authority"].get<std::string>();
        if ("caller" == authority)
        {
            req.size_authoritative = true;
        }
        else if ("engine" != authority)
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "open_order: size_authority must be \"caller\" or \"engine\"" };
        }
    }

    // Optional: attached stop-loss / take-profit (CFD only — TradFi orders
    // accept per-order price_sl / price_tp; futures/spot have no equivalent
    // on this path, so reject loudly rather than silently dropping).
    if (params.contains("sl_price"))
    {
        req.sl_price = params["sl_price"].get<double>();
    }
    if (params.contains("tp_price"))
    {
        req.tp_price = params["tp_price"].get<double>();
    }
    if ((req.sl_price.has_value() || req.tp_price.has_value())
        && MarketType::Cfd != req.market_type)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "open_order: sl_price/tp_price are CFD-only" };
    }

    // Independent external-order gate ([control] external_orders_enabled).
    // It sits here because every request field is parsed (caller authority
    // and reduce_only are known) and nothing has touched the risk gate, REST
    // or the idempotency cache yet. Why:
    //   1. Only caller-authoritative opens are gated — that is the path an
    //      external strategy runtime (GT) uses because it sizes its own
    //      positions. Engine-authority orders (REPL / MCP / UI one-shots)
    //      stay live, so the manual path never depends on this flag.
    //   2. reduce_only is exempt only where the EXCHANGE enforces it. The
    //      futures order body carries `reduce_only`; the CFD and spot bodies
    //      do not (OrderExecutor::buildOrderBody), and open_order now rejects
    //      the flag for those markets outright — so the exemption below can
    //      only ever apply to a futures close, which the exchange itself
    //      bounds by the open position.
    //   3. Failing BEFORE the idempotency cache matters: a refusal does not
    //      consume the client_order_id, so after `set_external_orders true`
    //      the caller can retry the same request and actually place it
    //      instead of replaying a cached rejection.
    const bool enforced_reduce_only =
        req.reduce_only && MarketType::Futures == req.market_type;
    if (req.size_authoritative && !enforced_reduce_only
        && !m_externalOrdersEnabled.load(std::memory_order_relaxed))
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "open_order: external orders are disabled ([control] "
            "external_orders_enabled = false); caller-authoritative opens "
            "are rejected, futures reduce_only closes and engine-sized "
            "orders still work." };
    }

    // Exchange-native protection floor for external opens. PT's software exits
    // leave an "external" position alone only while this floor exists (the L7
    // GoldTrader never touches one; ProtectiveExitManager falls back to
    // managing it when the floor is missing), so the exchange is the primary
    // exit custodian — and it keeps working when the caller's process dies. An
    // external open that cannot carry an exchange-native stop is therefore
    // refused: accepting it would create a position that NOTHING manages.
    //   1. CFD — the TradFi order body carries per-order price_sl/price_tp,
    //      so require sl_price. A price of 0 is the documented "clear the
    //      stop" value rather than a level, so it does not count as a floor.
    //   2. Futures — open_order rejects sl_price/tp_price for them; the floor
    //      is the whole-position reduce-only trigger that
    //      ensureFuturesStops() attaches, and that method is gated on
    //      [risk] exchange_stop_enabled. With the feature disabled the
    //      caller would hold a naked futures position.
    //   3. Spot — there is no exchange-native stop path at all.
    // Futures reduce_only closes reuse the gate's predicate: the exchange
    // enforces the flag, which bounds the order by the open position, and a
    // close must stay possible even when the stop feature is disabled.
    // This block sits BEFORE the idempotency cache for the same reason as the
    // gate above: a refused open must not consume its client_order_id.
    if (req.size_authoritative && !enforced_reduce_only)
    {
        if (MarketType::Cfd == req.market_type
            && (!req.sl_price.has_value() || req.sl_price.value() <= 0.0))
        {
            return PulseError{
                ErrorCode::ControlInvalidRequest,
                "open_order: external CFD orders must attach sl_price (the "
                "exchange-native stop is the protection floor)." };
        }
        if (MarketType::Futures == req.market_type
            && !m_cfg.risk.exchange_stop.enabled)
        {
            return PulseError{
                ErrorCode::ControlInvalidRequest,
                "open_order: external futures orders require [risk] "
                "exchange_stop_enabled = true so ensureFuturesStops() can "
                "attach a catastrophe stop." };
        }
        if (MarketType::Spot == req.market_type)
        {
            return PulseError{
                ErrorCode::ControlInvalidRequest,
                "open_order: external spot orders are not supported (no "
                "exchange-native stop path)." };
        }
    }

    // Idempotency gate — the full contract is documented on the declaration in
    // EngineServices.hpp. It sits here because all fingerprint fields are now
    // parsed and the cheap validation is done, while nothing has touched REST
    // or the risk gate yet: a duplicate must be refused before either.
    //
    // 1. A caller-authoritative size without a key cannot be de-duplicated:
    //    a retry after a timeout would place a second order of exactly the
    //    size the caller insisted on. Only a FUTURES reduce_only close is
    //    exempt — there the exchange enforces the flag, so the order is
    //    bounded by the open position even without a key. spot/CFD
    //    reduce_only requests were already rejected above.
    if (req.size_authoritative && !enforced_reduce_only
        && req.client_order_id.empty())
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "open_order: client_order_id is required when size_authority is "
            "\"caller\"." };
    }

    // 2. With a key, consult the cache. Keyless requests keep the historical
    //    fire-and-forget behaviour (REPL / MCP / UI one-shots that have no
    //    retry story of their own).
    std::optional<InFlightGuard> guard;
    if (!req.client_order_id.empty())
    {
        switch (m_orderIdempotency.begin(req.client_order_id,
                                        orderFingerprint(req)))
        {
            case OrderIdempotency::Decision::InFlight:
                return PulseError{
                    ErrorCode::ControlInvalidRequest,
                    "open_order: duplicate client_order_id is already in "
                    "flight." };
            case OrderIdempotency::Decision::Conflict:
                return PulseError{
                    ErrorCode::ControlInvalidRequest,
                    "open_order: client_order_id reused with different order "
                    "parameters." };
            case OrderIdempotency::Decision::Replay:
            {
                // The first attempt reached a terminal outcome. Return it
                // verbatim — the same order_id for a success, the same
                // PulseError for a rejection — and send nothing.
                auto cached =
                    m_orderIdempotency.cachedOutcome(req.client_order_id);
                if (cached.has_value())
                {
                    return *cached;
                }
                // Unreachable: begin() reports Replay only for a completed
                // entry. Fail loudly instead of placing a possibly duplicate
                // order if that invariant ever breaks.
                return PulseError{
                    ErrorCode::InternalError,
                    "open_order: idempotency replay lost its cached outcome" };
            }
            case OrderIdempotency::Decision::New:
                guard.emplace(m_orderIdempotency, req.client_order_id);
                break;
            case OrderIdempotency::Decision::Capacity:
                // Fail closed: the cache holds 1024 live keys (guards and
                // replayable outcomes) and dropping one would trade a
                // guaranteed-safe refusal for a possible duplicate order.
                // ControlBusy marks the refusal as retryable.
                return PulseError{
                    ErrorCode::ControlBusy,
                    "open_order: idempotency cache is full; retry shortly." };
        }
    }

    // Futures qty is in contracts — the risk gate needs the contract
    // multiplier to compute true notional value.
    req.quanto_multiplier = m_orderFlow.quantoMultiplierFor(req.symbol);

    // Market orders carry no exchange price, so the notional gate would see
    // qty * 0 * quanto = 0 and approve any size (audit 2026-11-27 finding
    // #11). Resolve the freshest reference price here; if none is available
    // it stays 0 and reserveNotional rejects the order.
    if (0.0 >= req.price && OrderType::Market == req.type)
    {
        req.reference_price = referencePriceFor(req.symbol, req.market_type);
    }

    // CFD preflight shares ONE balance read between two rules:
    //   M22  minimum free margin left after the order's stop-loss;
    //   P0   aggregate stop-risk budget + same-direction cap (LIVE only).
    // The aggregate gate is deliberately skipped on the simulated account:
    // the research book must not inherit the live account's geometry.
    const bool live_cfd = MarketType::Cfd == req.market_type
        && nullptr == m_paperVenue && nullptr != m_cfdRest;
    const bool m22_enabled =
        req.sl_price.has_value()
        && m_cfg.risk.minAvailableAfterStopUsd.has_value()
        && m_cfg.risk.minAvailableAfterStopUsd.value() > 0.0;
    // A non-finite configured fraction (e.g. TOML `nan`) is treated as
    // enabled so the gate runs and evaluateAggregateOpenRisk() rejects it
    // fail-closed; `nan > 0.0` is false and would otherwise silently disable
    // the stop-risk budget.
    const double aggregate_fraction =
        m_cfg.risk.maxAggregateStopRiskFraction;
    const bool aggregate_fraction_active =
        !std::isfinite(aggregate_fraction) || aggregate_fraction > 0.0;
    const bool aggregate_enabled =
        aggregate_fraction_active
        || m_cfg.risk.maxSameDirectionPositions > 0;
    if (MarketType::Cfd == req.market_type
        && (nullptr != m_cfdRest || nullptr != m_paperVenue)
        && (m22_enabled || (live_cfd && aggregate_enabled && !req.reduce_only)))
    {
        // Reference entry: limit price, then the resolved market reference,
        // then the freshest mark (paper venue or live ticker).
        double ref_price = req.price;
        if (ref_price <= 0.0)
        {
            ref_price = req.reference_price;
        }
        if (ref_price <= 0.0)
        {
            ref_price = referencePriceFor(req.symbol, MarketType::Cfd);
        }

        double cfd_available = 0.0;
        double cfd_equity = 0.0;
        bool balance_ok = false;
        if (nullptr != m_paperVenue)
        {
            cfd_available =
                m_paperVenue->freeMargin(execution::PaperLeg::Cfd);
            balance_ok = true;
        }
        else
        {
            // Cached balance (5 s preflight TTL): the open path no longer
            // pays a Gate REST round trip before every order. A failed
            // refresh reuses a bounded stale value; with none, the rules
            // below fail closed.
            if (const auto balance = cfdBalanceForPreflight();
                balance.has_value())
            {
                cfd_equity = balance->first;
                cfd_available = balance->second;
                balance_ok = true;
            }
        }

        // M22: a failed balance read leaves cfd_available at zero and the
        // floor check rejects — the historical fail-safe behaviour.
        if (m22_enabled && ref_price > 0.0)
        {
            const double notional = ref_price * req.quantity
                                    * req.quanto_multiplier;
            // CFD manual orders don't carry a leverage field — fall back to
            // the configured instance leverage for this symbol. Assuming 1:1
            // (full notional) would block every 0.01-lot order (2026-08-18
            // round 152: XAUUSD 0.01 rejected with 4400 margin instead of
            // the exchange's ~8.8 at 500x).
            double leverage = req.leverage;
            if (leverage <= 0.0)
            {
                for (const auto &inst : m_cfg.strategy.strategies)
                {
                    if (inst.enabled && MarketType::Cfd == inst.market_type
                        && inst.symbol == req.symbol)
                    {
                        leverage = inst.leverage;
                        break;
                    }
                }
            }
            if (leverage <= 0.0)
            {
                leverage = 1.0;
            }
            const double margin = notional / leverage;
            const double stop_loss_usd =
                std::abs(ref_price - req.sl_price.value())
                * req.quantity * req.quanto_multiplier;
            const double free_after =
                cfd_available - margin - stop_loss_usd;
            const double floor = m_cfg.risk.minAvailableAfterStopUsd.value();
            if (free_after < floor)
            {
                return PulseError{
                    ErrorCode::InsufficientFreeMargin,
                    "open_order: CFD free margin after stop-loss ("
                        + std::to_string(free_after)
                        + " USD) would fall below "
                          "risk.minAvailableAfterStopUsd ("
                        + std::to_string(floor)
                        + "); available " + std::to_string(cfd_available)
                        + ", margin " + std::to_string(margin)
                        + ", stop-loss " + std::to_string(stop_loss_usd) };
            }
        }

        // P0 aggregate gate (LIVE CFD only; reduce-only closes are exempt).
        if (live_cfd && aggregate_enabled && !req.reduce_only)
        {
            if (!balance_ok)
            {
                return PulseError{
                    ErrorCode::InsufficientFreeMargin,
                    "open_order: aggregate stop-risk gate cannot read the "
                    "CFD equity (balance fetch failed)" };
            }
            // Registered manual hedges are excluded from the same-direction
            // count and the aggregate stop-risk budget: a 0.02-lot hedge
            // would otherwise consume the entire budget by itself.
            auto gate_positions = m_positionMgr.getAllPositions();
            std::erase_if(gate_positions,
                          [](const auto &position)
                          { return "hedge" == position.origin; });
            const auto decision = risk::evaluateAggregateOpenRisk(
                gate_positions, MarketType::Cfd, req.symbol,
                req.side, req.quantity, ref_price,
                req.sl_price.value_or(0.0), req.quanto_multiplier, cfd_equity,
                m_cfg.risk.maxAggregateStopRiskFraction,
                m_cfg.risk.maxSameDirectionPositions);
            if (!decision.approved)
            {
                return PulseError{ ErrorCode::PositionLimitHit,
                                   "open_order: " + decision.reason };
            }
        }
    }

    // Manual path: futures/CFD are executable in any active direction (M22).
    // The "submitted" push event is emitted inside this call (see
    // publishOrderSubmitted): it must precede the tracker's immediate fill
    // poll, because an order that fills on submission completes synchronously
    // there and would otherwise publish `completed` before `submitted`.
    auto result = m_orderFlow.placeManualOrder(req);

    // Publish the outcome under the client key so a retry replays it instead
    // of re-sending the order. Three classes are distinguished:
    //   1. Success, or a definitive exchange rejection — cache verbatim.
    //   2. Transport failure that may have reached the exchange — cache an
    //      explicit "outcome unknown" marker. Replaying the raw timeout as a
    //      rejection would tell the caller "not placed", inviting a second
    //      order while the first one is live.
    //   3. Pre-flight failure (rate limit, halt, notional/position limits,
    //      missing executor) — abort, leaving the key retryable. Caching it
    //      would pin the key to a transient condition for the whole TTL.
    // Every earlier return between begin() and here happened before any order
    // could be sent and is covered by the guard's destructor.
    if (guard.has_value())
    {
        if (!ok(result) && orderMayHaveReachedExchange(error(result)))
        {
            PULSE_LOG_WARN("control",
                           "open_order: transport failure may have left order "
                           "{} live: {}",
                           req.client_order_id,
                           error(result).message);
            guard->complete(PulseError{
                ErrorCode::ControlOrderOutcomeUnknown,
                "open_order: the order may have reached the exchange before "
                "the request failed (" + error(result).message
                    + "); reconcile open orders by client_order_id before "
                      "resubmitting." });
        }
        else if (!ok(result) && isPreFlightRejection(error(result).code))
        {
            guard->abort();
        }
        else
        {
            guard->complete(result);
        }
    }

    return result;
}

Result<execution::OrderResponse>
EngineServices::closePosition(const nlohmann::json &params)
{
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "close_position: params must be an object" };
    }

    const auto position_id = params.value("position_id", "");
    if (position_id.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "close_position: position_id is required" };
    }

    const auto pos_opt = m_positionMgr.getPosition(position_id);
    if (!pos_opt.has_value())
    {
        return PulseError{ ErrorCode::PositionLimitHit,
                           "close_position: position not found: " + position_id };
    }
    const auto &pos = *pos_opt;

    // An operator-recorded manual hedge is never closed by the engine: every
    // automatic exit owner (GoldTrader, ProtectiveExitManager, the strategy
    // Flat loop) reaches this function without the override flag. The flag
    // exists for a deliberate operator action (REPL/MCP), not for defaults.
    if ("hedge" == pos.origin
        && !params.value("allow_hedge_close", false))
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "close_position: " + position_id
                + " is a registered manual hedge; refusing to close it "
                  "(pass allow_hedge_close=true to override)" };
    }

    // TradFi CFD positions close via the dedicated close endpoint, not an
    // order: POST /tradfi/positions/{id}/close (close_type 2 = full,
    // 1 = partial with close_volume). The close does not emit an order fill,
    // so PositionManager is updated locally and the realized PnL feeds the
    // drawdown guard directly. To keep recentReports / trades.db /
    // execution.log complete, a terminal ExecutionReport is synthesized below
    // and routed through OrderFlowExecutor::recordCfdClose (2026-08-17
    // overnight finding: the close side previously left zero trace).
    if (MarketType::Cfd == pos.market_type)
    {
        if (nullptr == m_cfdRest)
        {
            return PulseError{ ErrorCode::InternalError,
                               "close_position: CFD infrastructure not configured" };
        }
        // The close endpoint needs the EXCHANGE position id (e.g. "17653462").
        // The internal position_id ("XAUUSD_Buy_1") is engine-local — the
        // exchange rejects it (400 "Data is being updated" is the generic
        // unknown-id response, verified 2026-08-17).
        const std::string exchange_pid = pos.exchange_position_id;
        if (exchange_pid.empty())
        {
            return PulseError{
                ErrorCode::InternalError,
                "close_position: position " + position_id
                    + " has no exchange position id (was it opened by this "
                      "engine? sync-imported CFD positions cannot be closed "
                      "by id)" };
        }
        const double close_qty = params.value("quantity", pos.quantity);
        // Latency instrumentation (2026-12-17): one summary line per CFD close
        // (success or early failure). open_hist = opening-ticket lookup,
        // post = close endpoint, conf = post-close positions/history polls
        // (including their mutex waits, excluding the 150 ms retry sleeps).
        const auto close_timing_start = std::chrono::steady_clock::now();
        std::int64_t close_lock_wait_ms = 0;
        std::int64_t close_open_hist_ms = 0;
        std::int64_t close_post_ms = 0;
        std::int64_t close_conf_ms = 0;
        int close_conf_calls = 0;
        ScopeExit log_close_timing(
            [&]()
            {
                PULSE_LOG_INFO("app",
                    "Close timing: pos={} ticket={} lock_wait_ms={} "
                    "open_hist_ms={} post_ms={} conf_ms={} conf_calls={} "
                    "total_ms={}",
                    position_id, exchange_pid, close_lock_wait_ms,
                    close_open_hist_ms, close_post_ms, close_conf_ms,
                    close_conf_calls,
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - close_timing_start)
                        .count());
            });
        // A concurrent ~10 s sync must not ghost-prune this position while
        // the close POST and its positions/history fill lookup are in flight
        // (the venue position disappears from the open list immediately after
        // the close; pruning + close_position would both record an exit and
        // double-book the PnL). Cleared on every exit path via ScopeExit.
        setPositionCloseInFlight(position_id, true);
        ScopeExit clear_close_in_flight(
            [this, position_id]()
            { setPositionCloseInFlight(position_id, false); });
        // Paper mode: the venue is the exchange. It performs the ledger close
        // and returns the fill price; no REST call and no business-error body.
        double venue_exit_price = 0.0;
        double venue_realized = 0.0;
        double venue_fee = 0.0;
        std::optional<execution::CfdPositionHistoryRow> venue_fill;
        if (nullptr != m_paperVenue)
        {
            const auto venue_close = m_paperVenue->closeCfdPosition(
                exchange_pid, close_qty, pos.quantity);
            if (!ok(venue_close))
            {
                return PulseError{ error(venue_close).code,
                                   "paper CFD close failed for " + position_id
                                       + ": " + error(venue_close).message };
            }
            venue_exit_price = value(venue_close).exit_price;
            // Venue truth: the commission is charged on the closing BUY leg and
            // was previously dropped on the floor (audit §4.3).
            venue_realized = value(venue_close).realized_pnl;
            venue_fee = value(venue_close).fee;
        }
        else
        {
            const int close_type = (close_qty >= pos.quantity - 1e-9) ? 2 : 1;
            // Gate's close endpoint keys on the OPENING ORDER ticket, while
            // the positions list reports a position-record id (probed
            // 2026-12-10: an open position rejected the record id with HTTP
            // 400 "Record not found" and was later closed by its exchange
            // SL/TP). Engine-opened positions carry that ticket on the
            // Position; synced/manual imports resolve it from recent order
            // history and fall back to the record id when no match is found.
            std::string close_id = exchange_pid;
            const bool ticket_from_hint = !pos.opening_ticket.empty();
            if (ticket_from_hint)
            {
                close_id = pos.opening_ticket;
            }

            // Resolve the opening ticket from recent order history. The
            // caller must hold m_restMutex.
            const auto resolve_opening_ticket_locked = [&]() -> std::string
            {
                const auto history = m_cfdRest->getCfdOrderHistory(
                    pos.symbol, 1, 20, /*bounded_read=*/true);
                if (!ok(history))
                {
                    return {};
                }
                const auto open_ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    pos.open_time.time_since_epoch()).count();
                return resolveCfdOpeningTicket(
                    value(history), pos.symbol,
                    (Side::Buy == pos.side) ? "buy" : "sell",
                    pos.quantity, open_ms);
            };

            std::string resolved_ticket;
            Result<nlohmann::json> res;
            {
                const auto lock_start = std::chrono::steady_clock::now();
                std::lock_guard lock(m_restMutex);
                close_lock_wait_ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - lock_start).count();
                if (!ticket_from_hint)
                {
                    const auto hist_start = std::chrono::steady_clock::now();
                    const auto ticket = resolve_opening_ticket_locked();
                    close_open_hist_ms = std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - hist_start).count();
                    if (!ticket.empty())
                    {
                        close_id = ticket;
                        resolved_ticket = ticket;
                    }
                }
                const auto post_start = std::chrono::steady_clock::now();
                res = m_cfdRest->postCfdPositionClose(close_id, close_type,
                                                      close_qty);
                close_post_ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - post_start).count();
            }
            if (!resolved_ticket.empty())
            {
                // Cache the confirmed ticket for retries and partial closes.
                m_positionMgr.setOpeningTicket(position_id, resolved_ticket);
            }

            if (!ok(res))
            {
                const auto original = error(res);
                if (isCfdCloseNotFound(original))
                {
                    // A "Record not found" close can mean two very different
                    // things: (a) the position is already gone (venue TP/SL
                    // or an app close) while our local book still has it, or
                    // (b) the id was a position-record id and the position is
                    // still open. Confirm against the venue's open book first.
                    bool presence_known = false;
                    bool venue_has_position = false;
                    {
                        std::lock_guard lock(m_restMutex);
                        const auto live =
                            m_cfdRest->getCfdPositions(/*bounded_read=*/true);
                        if (ok(live) && value(live).is_object())
                        {
                            const auto body = value(live);
                            // Complete-book check: a null data object, a
                            // missing list, or a total larger than the rows
                            // returned means presence is UNKNOWN — never
                            // conclude "venue flat" (and trace an external
                            // close) from an incomplete snapshot.
                            const auto data_it = body.find("data");
                            if (data_it != body.end()
                                && data_it->is_object())
                            {
                                const auto list_it = data_it->find("list");
                                const bool list_ok = list_it != data_it->end()
                                    && (list_it->is_array()
                                        || list_it->is_null());
                                double total = 0.0;
                                if (const auto total_it =
                                        data_it->find("total");
                                    total_it != data_it->end())
                                {
                                    if (total_it->is_number())
                                    {
                                        total = total_it->get<double>();
                                    }
                                    else if (total_it->is_string())
                                    {
                                        total = safeParseDouble(
                                                    total_it->get<std::string>())
                                                    .value_or(0.0);
                                    }
                                }
                                const std::size_t returned =
                                    (list_ok && list_it->is_array())
                                        ? list_it->size()
                                        : 0u;
                                const bool complete =
                                    list_ok
                                    && (total <= 0.0
                                        || static_cast<double>(returned)
                                               >= total);
                                if (complete)
                                {
                                    presence_known = true;
                                    if (list_it->is_array())
                                    {
                                        for (const auto &row : *list_it)
                                        {
                                            if (!row.is_object())
                                            {
                                                continue;
                                            }
                                            const auto id = cfdIdString(
                                                row.value(
                                                    "position_id",
                                                    nlohmann::json{}));
                                            const bool matches_ticket =
                                                !pos.opening_ticket.empty()
                                                && id == pos.opening_ticket;
                                            if (id == exchange_pid
                                                || id == close_id
                                                || matches_ticket)
                                            {
                                                venue_has_position = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (presence_known && !venue_has_position)
                    {
                        // Already flat on the venue. Trace the external close
                        // through the shared record pipeline (venue history
                        // fill, PnL, fees, entry leg) and report success so
                        // the mirror drops the record immediately instead of
                        // retrying the rejected POST or waiting for the next
                        // ghost-prune pass.
                        PULSE_LOG_WARN("app",
                            "close_position: {} close id {} rejected ({}); "
                            "venue position is already gone — tracing "
                            "external close",
                            position_id, close_id, original.message);
                        (void)traceExternalGhostClose(pos);
                        execution::OrderResponse closed;
                        closed.order_id = position_id;
                        closed.status = OrderStatus::Filled;
                        closed.submit_time = now();
                        return closed;
                    }
                    if (presence_known && venue_has_position
                        && ticket_from_hint)
                    {
                        // The cached ticket was stale while the position is
                        // still open: fall back to the order-history resolver
                        // and retry the POST once.
                        std::string fallback_ticket;
                        {
                            std::lock_guard lock(m_restMutex);
                            const auto hist_start =
                                std::chrono::steady_clock::now();
                            fallback_ticket = resolve_opening_ticket_locked();
                            close_open_hist_ms += std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - hist_start)
                                    .count();
                        }
                        if (!fallback_ticket.empty()
                            && fallback_ticket != close_id)
                        {
                            close_id = fallback_ticket;
                            m_positionMgr.setOpeningTicket(position_id,
                                                           close_id);
                            const auto retry_start =
                                std::chrono::steady_clock::now();
                            {
                                std::lock_guard lock(m_restMutex);
                                res = m_cfdRest->postCfdPositionClose(
                                    close_id, close_type, close_qty);
                            }
                            close_post_ms += std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - retry_start)
                                    .count();
                            if (!ok(res))
                            {
                                return PulseError{
                                    error(res).code,
                                    "CFD close failed for " + position_id
                                        + ": " + error(res).message };
                            }
                        }
                        else
                        {
                            return PulseError{
                                original.code,
                                "CFD close failed for " + position_id + ": "
                                    + original.message };
                        }
                    }
                    else
                    {
                        return PulseError{
                            original.code,
                            "CFD close failed for " + position_id + ": "
                                + original.message };
                    }
                }
                else
                {
                    return PulseError{ original.code,
                                       "CFD close failed for " + position_id
                                           + ": " + original.message };
                }
            }

            // A 2xx TradFi body can still be a business rejection
            // ({"label","message"}). Treating it as a fill would erase the local
            // position while the exchange still holds it — the gold trader's
            // stop would then silently disappear.
            if (auto business_error =
                    execution::OrderExecutor::cfdBusinessError(value(res)))
            {
                return PulseError{ business_error->code,
                                   "CFD close rejected for " + position_id + ": "
                                       + business_error->message };
            }

            // The close POST does not echo a fill price. Read the venue's
            // actual close fill from positions/history; otherwise the last
            // known mark was persisted as an estimate (2026-12-15: 64/69
            // matched live closes differed from Gate's close_price). Retry a
            // few times because the history endpoint can lag the close call.
            // Partial closes keep the mark fallback: the history row stays
            // open until the position is fully closed.
            if (2 == close_type)
            {
                for (int attempt = 0; attempt < 3 && !venue_fill.has_value();
                     ++attempt)
                {
                    if (attempt > 0)
                    {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds{ 150 });
                    }
                    const auto conf_start = std::chrono::steady_clock::now();
                    std::lock_guard lock(m_restMutex);
                    const auto history =
                        m_cfdRest->getCfdPositionHistory(pos.symbol, 1, 50,
                                                         /*bounded_read=*/true);
                    close_conf_ms += std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - conf_start).count();
                    ++close_conf_calls;
                    if (!ok(history))
                    {
                        PULSE_LOG_WARN("app",
                            "close_position: CFD position history query failed "
                            "({}/3): {}", attempt + 1,
                            error(history).message);
                        continue;
                    }
                    venue_fill = closedCfdRowFromHistory(
                        value(history), close_id, exchange_pid);
                }
                if (venue_fill.has_value())
                {
                    venue_exit_price = venue_fill->price_close;
                    // Engine-opened fills already booked the one-time
                    // commission on their entry row. A position without an
                    // entry row (synced / manual app open) must carry the
                    // venue's fee on the exit row or its net PnL overstates.
                    if (!hasBookedCfdEntry(pos.symbol, exchange_pid, close_id,
                                           pos.strategy_id))
                    {
                        venue_fee = venue_fill->fee;
                    }
                }
            }
        }
        // Local bookkeeping. Paper uses the venue's fill; live uses the
        // positions/history fill when available, falling back to the latest
        // known mark only when the venue history cannot be read.
        const double exit_price = (venue_exit_price > 0.0)
            ? venue_exit_price
            : (pos.current_price > 0.0 ? pos.current_price : pos.entry_price);
        if (nullptr == m_paperVenue && venue_exit_price <= 0.0)
        {
            PULSE_LOG_WARN("app",
                "close_position: no venue close fill for {} (ticket {}); "
                "recording mark estimate {:.2f}",
                pos.position_id, exchange_pid, exit_price);
        }
        double mfe_usd = 0.0;
        double mae_usd = 0.0;
        const auto pnl = m_positionMgr.closePosition(
            position_id, close_qty, exit_price, &mfe_usd, &mae_usd);
        if (!pnl.has_value())
        {
            // The local position disappeared before bookkeeping (e.g. a
            // concurrent close/ghost path already recorded the exit). Never
            // synthesize a second exit row for the same fill.
            PULSE_LOG_WARN("app",
                "close_position: {} vanished from the local book before close "
                "bookkeeping; skipping duplicate exit record",
                position_id);
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "close_position: position " + position_id
                                   + " is no longer open" };
        }
        // Paper: the venue's realized number wins; the mirrored book may have
        // drifted (imported entry price, netting). Live keeps the PM number
        // computed from the venue exit price (handles partial closes without
        // re-booking the position lifetime's aggregate venue PnL).
        double realized = (nullptr != m_paperVenue)
            ? venue_realized
            : pnl.value();
        if (nullptr == m_paperVenue && venue_fill.has_value()
            && close_qty >= pos.quantity - 1e-9
            && std::abs(venue_fill->closed_pnl - realized) > 1e-4)
        {
            PULSE_LOG_WARN("app",
                "close_position: venue PnL {:.4f} != engine PnL {:.4f} for "
                "{}; recording engine value",
                venue_fill->closed_pnl, realized, pos.position_id);
        }
        const Timestamp fill_time =
            (venue_fill.has_value() && venue_fill->time_close_ms > 0)
                ? execution::cfdTimestampFromMs(venue_fill->time_close_ms)
                : now();

        // Synthesize a terminal fill report for the close side and route it
        // through the shared record pipeline (completed reports, drawdown
        // guard, trades.db, execution.log). Without this, a CFD close leaves
        // zero trace anywhere.
        execution::ExecutionReport report;
        // Use the EXCHANGE position id, not the engine-local one: the local
        // id ("XAUUSD_Buy_1") restarts every engine run, so close rows from a
        // previous session collided on the trades UNIQUE(order_id) key and
        // were silently dropped (found during the 2026-11-27 restart check).
        // The venue id (pp-N) persists across restarts, and GT links fills by
        // it too. A replayed close still maps to the same id -> idempotent.
        report.order_id            = "close_" + exchange_pid;
        report.client_order_id     = report.order_id;
        report.symbol              = pos.symbol;
        report.side                = opposite(pos.side);
        report.type                = OrderType::Market;
        report.requested_qty       = close_qty;
        report.filled_qty          = close_qty;
        report.avg_fill_price      = exit_price;
        report.submit_mid_price    = exit_price;
        report.slippage_bps        = 0.0;
        report.fees                = venue_fee; // 0 on the live path (venue_fee stays 0)
        report.latency             = std::chrono::milliseconds{ 0 };
        report.submit_time         = fill_time;
        report.fill_time           = fill_time;
        report.final_status        = OrderStatus::Filled;
        report.exchange_position_id = exchange_pid;
        report.mfe_usd = mfe_usd;
        report.mae_usd = mae_usd;
        // Synced/manual position closed through the engine: write its missing
        // opening leg first (after the fee decision above) so the history
        // merge pairs entry and exit instead of reusing the close row.
        const bool wrote_manual_entry = recordManualEntryLeg(
            pos, report.order_id,
            venue_fill.has_value() ? venue_fill->time_create_ms : 0,
            venue_fill.has_value() ? venue_fill->price_open : 0.0,
            pos.leverage, pos.quanto_multiplier);
        // The close inherits the position's recorded origin (requirement #27):
        // a manual/synced position stays manual; an engine strategy position
        // closed through this endpoint stays strategy.
        auto stamp = stampForPositionOwner(pos);
        if (wrote_manual_entry)
        {
            stamp = { "manual", "manual" };
        }
        else if (stamp.first.empty())
        {
            stamp = { "strategy", "unattributed" };
        }
        m_orderFlow.recordCfdClose(report, realized, pos.leverage,
                                   pos.quanto_multiplier, stamp.first,
                                   stamp.second);

        execution::OrderResponse resp;
        resp.order_id = position_id;
        resp.status = OrderStatus::Filled;
        resp.submit_time = now();
        return resp;
    }

    // Build a reduce/sell order through the full risk gate.
    execution::OrderRequest req;
    req.symbol        = pos.symbol;
    req.side          = opposite(pos.side);
    req.type          = OrderType::Market;
    req.market_type   = pos.market_type;
    req.quantity      = params.value("quantity", pos.quantity);
    req.leverage      = pos.leverage;
    req.reduce_only   = (MarketType::Futures == pos.market_type);
    req.client_order_id = "close_" + position_id;
    if (params.contains("price"))
    {
        req.type  = OrderType::Limit;
        req.price = params["price"].get<double>();
    }
    if (0.0 >= req.price)
    {
        // Market close: bind the notional gate to the position's last mark.
        // (Futures closes are reduce_only and exempt, but a spot close is
        // not; leaving this 0 would fail the order closed.)
        req.reference_price =
            (0.0 < pos.current_price) ? pos.current_price : pos.entry_price;
    }

    return m_orderFlow.placeOrder(req);
}

nlohmann::json EngineServices::switchDirection(const std::string &direction)
{
    const auto mt = parseMarketType(direction);
    nlohmann::json j;
    if (!mt.has_value())
    {
        j["error"] = "switch_direction: direction must be spot/futures/cfd";
        return j;
    }
    const MarketType target = *mt;

    // Infrastructure check — a direction that is not wired cannot activate.
    switch (target)
    {
    case MarketType::Cfd:
        if (nullptr == m_cfdRest || nullptr == m_cfdFeed || nullptr == m_cfdTracker)
        {
            j["error"] = "switch_direction: CFD not configured (add a "
                         "market_type=\"cfd\" strategy instance)";
            return j;
        }
        break;
    case MarketType::Futures:
        if (nullptr == m_futuresRest || nullptr == m_futuresTracker)
        {
            j["error"] = "switch_direction: futures not configured";
            return j;
        }
        break;
    default:
        if (nullptr == m_spotRest)
        {
            j["error"] = "switch_direction: spot not configured";
            return j;
        }
        break;
    }

    const MarketType old = m_orderFlow.activeMarket();
    if (old == target)
    {
        auto s = status();
        s["switched_from"] = toString(old);
        s["switched_to"] = toString(target);
        s["cancelled_orders"] = 0;
        return s;
    }

    // Serialize with all REST traffic: the gate closes first so no order for
    // the old direction can slip in during the pause/cancel sequence.
    std::lock_guard lock(m_restMutex);

    // 1. Close the gate for the new direction (atomic — rejects everything else).
    m_orderFlow.setActiveMarket(target);
    // 2. Strategies: pause the old direction ("strategies stopped"), resume the new one.
    const int paused = m_strategyMgr.setPausedByMarket(old, true);
    const int resumed = m_strategyMgr.setPausedByMarket(target, false);
    // 3. Cancel the old direction's open orders ("all resting orders cancelled").
    const int cancelled = m_orderFlow.cancelAllOpenOrders(old);

    auto s = status();
    s["switched_from"] = toString(old);
    s["switched_to"] = toString(target);
    s["strategies_paused"] = paused;
    s["strategies_resumed"] = resumed;
    s["cancelled_orders"] = cancelled;

    // M27: the switch may have swept the grid's futures orders — let the
    // grid mark them as externally cancelled (not fills) and re-hang per
    // the trend gate on its next reconcile.
    if (nullptr != m_grid)
    {
        m_grid->onDirectionSwitched();
    }
    return s;
}

// ---------------------------------------------------------------------------
// Futures trigger orders (price_orders) — M23
// ---------------------------------------------------------------------------
Result<nlohmann::json> EngineServices::placeTriggerOrder(const nlohmann::json &params)
{
    const auto contract = params.value("contract", "");
    if (contract.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "place_trigger_order: contract is required" };
    }
    const double trigger_price = params.value("trigger_price", 0.0);
    if (trigger_price <= 0.0)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "place_trigger_order: trigger_price must be > 0" };
    }
    if (nullptr == m_futuresRest)
    {
        return PulseError{ ErrorCode::HttpError,
                           "place_trigger_order: futures REST client not wired" };
    }

    // rule: 1 = price ≥ trigger (SL direction for shorts / TP for longs),
    //       2 = price ≤ trigger (TP direction for shorts / SL for longs).
    // default 2 matches the grid-TP use case (short fills → TP below entry).
    const int rule = params.value("rule", 2);
    const int size = params.value("size", 0);
    const auto order_type =
        params.value("order_type", std::string("close-short-position"));
    const auto tif = params.value("tif", std::string("ioc"));
    const auto auto_size = params.value("auto_size", std::string("close"));

    // Gate price_orders closes the WHOLE position only (2026-08-18 live
    // probes): for close-*-position order types the exchange requires
    // auto_size non-empty (1017) and rejects non-zero size alongside it
    // (1014), and unknown auto_size enums are rejected (1021). Partial
    // closes (grid per-level TP) must use open_order with reduce_only.
    if (size > 0)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "place_trigger_order: Gate price_orders supports "
                           "whole-position closes only (size must be 0); for "
                           "partial closes use open_order with reduce_only" };
    }

    nlohmann::json body{
        { "initial", nlohmann::json{
              { "contract", contract },
              { "size", 0 },
              { "price", "0" },
              { "tif", tif },
              { "is_reduce_only", true },
              { "auto_size", auto_size },
          } },
        { "trigger", nlohmann::json{
              { "price", std::to_string(trigger_price) },
              { "rule", rule },
              { "price_type", params.value("price_type", 0) },
              { "expiration", 0 },
          } },
        { "order_type", order_type },
    };

    auto result = [&]()
    {
        std::lock_guard lock(m_restMutex);
        return m_futuresRest->postFuturesPriceOrder(body);
    }();
    if (!ok(result))
    {
        return error(result);
    }
    nlohmann::json normalized = value(result);
    addStringIds(normalized);
    return normalized;
}

Result<nlohmann::json> EngineServices::listFuturesOrders(const nlohmann::json &params)
{
    const auto contract = params.value("contract", "");
    if (contract.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "list_futures_orders: contract is required" };
    }
    if (nullptr == m_futuresRest)
    {
        return PulseError{ ErrorCode::HttpError,
                           "list_futures_orders: futures REST client not wired" };
    }
    std::lock_guard lock(m_restMutex);
    return m_futuresRest->getFuturesOrders(contract);
}

double EngineServices::futuresPriceTick(const std::string &contract)
{
    // 1. Cached? (main-thread only — no lock on the map by contract)
    const auto cached = m_priceTicks.find(contract);
    if (m_priceTicks.end() != cached)
    {
        return cached->second;
    }

    if (nullptr == m_futuresRest)
    {
        return 0.0;
    }

    // 2. Fetch the contract list under the shared REST mutex and pick the
    //    contract's order_price_round. Gate rejects trigger prices that are
    //    not an integer multiple of this unit (1009, testnet 2026-11-13).
    Result<nlohmann::json> contracts;
    {
        std::lock_guard lock(m_restMutex);
        contracts = m_futuresRest->getFuturesContracts();
    }
    if (!ok(contracts))
    {
        PULSE_LOG_WARN("control", "futuresPriceTick: contract list failed: {}",
                       error(contracts).message);
        return 0.0;
    }

    for (const auto &c : value(contracts))
    {
        if (contract != c.value("name", ""))
        {
            continue;
        }
        const double tick =
            safeParseDouble(c.value("order_price_round", "0")).value_or(0.0);
        m_priceTicks[contract] = tick;
        return tick;
    }

    return 0.0;
}

int EngineServices::ensureFuturesStops()
{
    // 1. Feature gate: opt-in, a futures REST client, and NOT paper mode
    //    (the venue holds no exchange-side triggers; calling REST here would
    //    hit the paper guard on every loop iteration).
    if (!m_cfg.risk.exchange_stop.enabled || nullptr == m_futuresRest
        || nullptr != m_paperVenue)
    {
        return 0;
    }

    const auto positions = m_positionMgr.getAllPositions();
    const auto now_tp = std::chrono::steady_clock::now();
    std::unordered_set<std::string> live;
    // One trigger listing per contract per call, shared by every position on
    // it. A failed listing is remembered too, so the failure costs one REST
    // call per contract instead of one per position.
    std::unordered_map<std::string, nlohmann::json> triggers_by_contract;
    std::unordered_set<std::string> trigger_list_failed;
    int placed = 0;

    for (const auto &pos : positions)
    {
        if (MarketType::Futures != pos.market_type)
        {
            continue; // Spot and CFD have their own protection paths.
        }
        live.insert(pos.position_id);

        // 2. Verified recently? Skip without REST. Re-verification is what
        //    catches a trigger cancelled out-of-band (cancel_trigger_order,
        //    the Gate app), which would otherwise leave the cache claiming a
        //    protection that no longer exists.
        const auto cached = m_exchangeStops.find(pos.position_id);
        if (m_exchangeStops.end() != cached
            && now_tp < cached->second.next_reverify)
        {
            continue;
        }

        // Price unit for the contract (cached after the first call). Needed
        // twice: to judge whether an existing trigger sits at the configured
        // distance, and to build the new trigger price.
        const double tick = futuresPriceTick(pos.symbol);

        // 3. List the contract's open triggers. Gate's close-position trigger
        //    is whole-position, so one matching order per contract is enough.
        auto listed = triggers_by_contract.find(pos.symbol);
        if (triggers_by_contract.end() == listed)
        {
            if (0 != trigger_list_failed.count(pos.symbol))
            {
                continue; // Retried on the next call.
            }
            auto response =
                listTriggerOrders(nlohmann::json{ { "contract", pos.symbol } });
            if (!ok(response))
            {
                trigger_list_failed.insert(pos.symbol);
                PULSE_LOG_WARN(
                    "control",
                    "ensureFuturesStops: list triggers for {} failed: {}",
                    pos.symbol, error(response).message);
                // A previously verified stop stays trusted; only its next
                // re-listing is pushed out, so a REST outage does not turn the
                // per-tick loop into a 5 Hz retry storm on the shared mutex.
                if (m_exchangeStops.end() != cached)
                {
                    cached->second.next_reverify =
                        now_tp + kExchangeStopReverifyInterval;
                }
                continue;
            }
            listed = triggers_by_contract.emplace(pos.symbol, value(response))
                         .first;
        }

        // 3a. Adopt an existing trigger only when it is a protective stop for
        //     THIS position: a take-profit (profit-side rule), a trigger for
        //     the other side, or a leftover stop priced off an earlier entry
        //     (too far from this entry) must not suppress the catastrophe
        //     stop.
        bool covered = false;
        std::string found_id;
        for (const auto &trigger : listed->second)
        {
            if (!execution::isProtectiveStopTrigger(
                    trigger, pos.side, pos.entry_price,
                    m_cfg.risk.exchange_stop.pct, tick))
            {
                continue;
            }
            // Gate supplies id_string for JS-safe consumers; fall back to a
            // lossless conversion of the numeric id.
            const auto string_id = trigger.find("id_string");
            if (trigger.end() != string_id && string_id->is_string())
            {
                found_id = string_id->get<std::string>();
            }
            else if (const auto raw_id = trigger.find("id");
                     trigger.end() != raw_id)
            {
                found_id = idFieldToString(*raw_id);
            }
            covered = true;
            break;
        }
        if (covered)
        {
            m_exchangeStops[pos.position_id] = ExchangeStopRecord{
                std::move(found_id), now_tp + kExchangeStopReverifyInterval };
            continue;
        }

        // 3b. A previously verified stop is no longer on the exchange: it was
        //     cancelled (or consumed by a fill). The position is unprotected
        //     from now on, so drop the record and re-plan at once.
        if (m_exchangeStops.end() != cached)
        {
            PULSE_LOG_ERROR(
                "control",
                "ensureFuturesStops: recorded exchange stop {} for {} is no "
                "longer open — re-planning the catastrophe stop",
                cached->second.trigger_order_id, pos.position_id);
            m_exchangeStops.erase(cached);
        }

        // 4. Plan the stop: round to the contract tick and refuse a stop the
        //    market has already gapped through.
        double last = 0.0;
        if (nullptr != m_futuresFeed)
        {
            const auto quote = m_futuresFeed->tickerCache().get(pos.symbol);
            if (quote.has_value())
            {
                last = quote->last;
            }
        }

        const auto plan = execution::planExchangeStop(
            pos.side, pos.entry_price, m_cfg.risk.exchange_stop.pct, tick, last);
        if (!plan.has_value())
        {
            // An emergency, not a skipped tick: no exchange-native floor
            // exists for a live leveraged position. The position stays OUT of
            // the verified set, so the generic exit manager keeps custody
            // (hasExchangeStop() is false); placement is retried every call.
            PULSE_LOG_ERROR(
                "control",
                "ensureFuturesStops: cannot express an exchange stop for {} "
                "(entry={:.2f} tick={:.4f} last={:.2f}) — the position is "
                "unprotected on the exchange; the software exit manager "
                "remains in charge",
                pos.position_id, pos.entry_price, tick, last);
            continue;
        }

        // 5. Place the whole-position reduce-only trigger.
        nlohmann::json params{
            { "contract", pos.symbol },
            { "trigger_price", plan->trigger_price },
            { "rule", plan->rule },
            { "order_type", plan->order_type },
            { "size", 0 },
            { "auto_size", "close" },
        };

        auto result = placeTriggerOrder(params);
        if (!ok(result))
        {
            PULSE_LOG_ERROR("control",
                            "ensureFuturesStops: placement failed for {}: {}",
                            pos.position_id, error(result).message);
            continue; // Retried on the next call.
        }

        // The reply carries the created trigger object; its id is what a
        // later revalidation reports when the stop disappears. A reply
        // without an id still means the trigger exists — the classifier finds
        // it on the next listing.
        std::string trigger_id;
        if (const auto string_id = value(result).find("id_string");
            value(result).end() != string_id && string_id->is_string())
        {
            trigger_id = string_id->get<std::string>();
        }
        else if (const auto raw_id = value(result).find("id");
                 value(result).end() != raw_id)
        {
            trigger_id = idFieldToString(*raw_id);
        }
        m_exchangeStops[pos.position_id] = ExchangeStopRecord{
            std::move(trigger_id), now_tp + kExchangeStopReverifyInterval };
        ++placed;
        PULSE_LOG_INFO("control",
                       "Exchange stop placed for {} at {:.2f} (entry {:.2f})",
                       pos.position_id, plan->trigger_price, pos.entry_price);
    }

    // 6. Forget positions that are no longer open.
    for (auto it = m_exchangeStops.begin(); it != m_exchangeStops.end();)
    {
        if (0 == live.count(it->first))
        {
            it = m_exchangeStops.erase(it);
        }
        else
        {
            ++it;
        }
    }

    return placed;
}

bool EngineServices::hasExchangeStop(const std::string &position_id) const
{
    // A position is covered only while a trigger this engine has seen on the
    // exchange is recorded for it. Absence is the fail-safe answer: callers
    // then keep their own exit in charge instead of assuming protection.
    return 0 != m_exchangeStops.count(position_id);
}

Result<nlohmann::json> EngineServices::listTriggerOrders(const nlohmann::json &params)
{
    const auto contract = params.value("contract", "");
    if (contract.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "list_trigger_orders: contract is required" };
    }
    if (nullptr == m_futuresRest)
    {
        return PulseError{ ErrorCode::HttpError,
                           "list_trigger_orders: futures REST client not wired" };
    }
    auto result = [&]()
    {
        std::lock_guard lock(m_restMutex);
        return m_futuresRest->getFuturesPriceOrders(contract);
    }();
    if (!ok(result))
    {
        return error(result);
    }
    nlohmann::json normalized = value(result);
    addStringIds(normalized);
    return normalized;
}

Result<nlohmann::json> EngineServices::cancelTriggerOrder(const nlohmann::json &params)
{
    // Accept the numeric `id` a caller may have echoed from
    // list_trigger_orders as well as the exact string form.
    const std::string order_id =
        params.contains("order_id")
            ? idFieldToString(params["order_id"])
            : std::string{};
    if (order_id.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "cancel_trigger_order: order_id is required" };
    }
    if (nullptr == m_futuresRest)
    {
        return PulseError{ ErrorCode::HttpError,
                           "cancel_trigger_order: futures REST client not wired" };
    }
    std::lock_guard lock(m_restMutex);
    return m_futuresRest->cancelFuturesPriceOrder(order_id);
}

bool EngineServices::cancelOrder(const std::string &order_id)
{
    if (order_id.empty())
    {
        return false;
    }

    std::lock_guard lock(m_restMutex);
    return m_orderFlow.cancelOrder(order_id);
}

Result<nlohmann::json> EngineServices::gridStart(
    const nlohmann::json &params)
{
    if (nullptr == m_grid)
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           "grid service not configured in this build" };
    }
    const auto result = m_grid->start(params);
    if (!ok(result))
    {
        return error(result); // 9201 already-running / 9101 validation, as-is
    }
    return pulse::grid::gridSnapshotToJson(value(result));
}

nlohmann::json EngineServices::gridStatus() const
{
    if (nullptr == m_grid)
    {
        return nlohmann::json{ { "phase", 0 },
                               { "phase_name", "disabled" },
                               { "error", "grid service not configured" } };
    }
    return pulse::grid::gridSnapshotToJson(m_grid->status());
}

Result<nlohmann::json> EngineServices::gridPause()
{
    if (nullptr == m_grid)
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           "grid service not configured in this build" };
    }
    const auto result = m_grid->pause();
    if (!ok(result))
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           error(result).message };
    }
    return pulse::grid::gridSnapshotToJson(value(result));
}

Result<nlohmann::json> EngineServices::gridStop()
{
    if (nullptr == m_grid)
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           "grid service not configured in this build" };
    }
    const auto result = m_grid->stop();
    if (!ok(result))
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           error(result).message };
    }
    return pulse::grid::gridSnapshotToJson(value(result));
}

Result<nlohmann::json> EngineServices::gridResume()
{
    if (nullptr == m_grid)
    {
        return PulseError{ ErrorCode::GridNotStarted,
                           "grid service not configured in this build" };
    }
    const auto result = m_grid->resume();
    if (!ok(result))
    {
        return PulseError{ ErrorCode::GridNotPaused, error(result).message };
    }
    return pulse::grid::gridSnapshotToJson(value(result));
}

void EngineServices::setDrawdownStatePersistHook(std::function<void()> hook)
{
    m_drawdownPersistHook = std::move(hook);
}

void EngineServices::haltTrading()
{
    m_riskMgr.drawdownGuard().manualHalt();

    // Persist the latch before returning (req #29): a crash/restart right
    // after this RPC must not lose the manual halt. A persistence failure is
    // logged and swallowed — the in-memory guard stays halted (fail-closed).
    if (m_drawdownPersistHook)
    {
        try
        {
            m_drawdownPersistHook();
        }
        catch (const std::exception &ex)
        {
            PULSE_LOG_WARN("control",
                           "Drawdown state persist hook failed after halt: {}",
                           ex.what());
        }
        catch (...)
        {
            PULSE_LOG_WARN("control",
                           "Drawdown state persist hook failed after halt "
                           "(unknown error)");
        }
    }
}

void EngineServices::resumeTrading()
{
    m_riskMgr.drawdownGuard().clearHalt();

    // Persist the cleared latch before returning (req #29). If the save
    // fails the old (halted) file remains and the next heartbeat retries;
    // the in-memory resume still takes effect for this process.
    if (m_drawdownPersistHook)
    {
        try
        {
            m_drawdownPersistHook();
        }
        catch (const std::exception &ex)
        {
            PULSE_LOG_WARN("control",
                           "Drawdown state persist hook failed after resume: {}",
                           ex.what());
        }
        catch (...)
        {
            PULSE_LOG_WARN("control",
                           "Drawdown state persist hook failed after resume "
                           "(unknown error)");
        }
    }
}

bool EngineServices::pauseStrategy(const std::string &id)
{
    return m_strategyMgr.setPaused(id, true);
}

bool EngineServices::resumeStrategy(const std::string &id)
{
    return m_strategyMgr.setPaused(id, false);
}

bool EngineServices::externalOrdersEnabled() const
{
    return m_externalOrdersEnabled.load(std::memory_order_relaxed);
}

void EngineServices::setExternalOrdersEnabled(bool enabled)
{
    m_externalOrdersEnabled.store(enabled, std::memory_order_relaxed);
    // Audit trail: arming or killing the external runtime is an operationally
    // significant event, so leave a line in the engine log even though the
    // JSON reply already reports the new state.
    PULSE_LOG_INFO("control", "external order gate {}",
                   enabled ? "ENABLED" : "DISABLED");
}

nlohmann::json EngineServices::testAccount(const std::string &apiKey,
                                           const std::string &apiSecret,
                                           const std::string &market)
{
    auto trimCopy = [](const std::string &value)
    {
        const auto first = value.find_first_not_of(" \t\r\n");

        if (std::string::npos == first)
        {
            return std::string{};
        }

        const auto last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1);
    };

    nlohmann::json out;
    out["ok"] = false;

    // 1. Basic shape checks. The credentials are copied into a throwaway
    //    ExchangeConfig and never logged; the helper only reports the venue's
    //    verdict + a balance summary.
    const std::string key = trimCopy(apiKey);
    const std::string secret = trimCopy(apiSecret);

    if (key.empty() || secret.empty())
    {
        out["error"] = "API key and secret are required";
        return out;
    }

    const std::string target = market.empty() ? std::string{ "cfd" } : market;

    if ("cfd" != target && "futures" != target && "spot" != target)
    {
        out["error"] = "unsupported market: " + target;
        return out;
    }

    ExchangeConfig cfg = m_cfg.exchange;
    cfg.apiKey = key;
    cfg.apiSecret = secret;
    out["network"] = cfg.testnet ? "testnet" : "mainnet";
    out["market"] = target;

    // 2. Query the read-only account endpoint for the chosen market. A 401/403
    //    from Gate is the useful answer here: it names the missing permission
    //    without revealing anything about the key itself.
    if ("cfd" == target)
    {
        exchange::GateRestClient client(cfg, MarketType::Cfd);
        const auto reply = client.getCfdAssets();

        if (!ok(reply))
        {
            out["error"] = error(reply).message;
            return out;
        }

        // Defensive shape handling: a 200 with null / {"data":null} or null
        // scalar fields must not throw type_error out of the probe.
        const auto &reply_body = value(reply);
        const nlohmann::json *data = nullptr;
        if (reply_body.is_object())
        {
            const auto it = reply_body.find("data");
            if (it != reply_body.end() && it->is_object())
            {
                data = &(*it);
            }
        }
        if (nullptr == data)
        {
            out["error"] = "unexpected CFD assets response shape";
            return out;
        }
        const auto number = [&data](const char *key) -> double
        {
            const auto it = data->find(key);
            if (it == data->end())
            {
                return 0.0;
            }
            if (it->is_number())
            {
                return it->get<double>();
            }
            if (it->is_string())
            {
                return safeParseDouble(it->get<std::string>()).value_or(0.0);
            }
            return 0.0;
        };
        out["equity"] = number("equity");
        out["balance"] = number("balance");
        out["available"] = number("margin_free");
        out["currency"] = "USD";
        out["ok"] = true;
        return out;
    }

    if ("futures" == target)
    {
        exchange::GateRestClient client(cfg, MarketType::Futures);
        const auto reply = client.getFuturesAccountBalance();

        if (!ok(reply))
        {
            out["error"] = error(reply).message;
            return out;
        }

        const auto &bal = value(reply);
        out["equity"] = bal.total;
        out["available"] = bal.available;
        out["currency"] =
            bal.currency.empty() ? std::string{ "USDT" } : bal.currency;
        out["ok"] = true;
        return out;
    }

    // Spot: sum USDT across the wallet entries (the follower feature is CFD,
    // but the account page can still test a spot profile key).
    exchange::GateRestClient client(cfg, MarketType::Spot);
    const auto reply = client.getSpotAccounts();

    if (!ok(reply))
    {
        out["error"] = error(reply).message;
        return out;
    }

    double usdt = 0.0;
    if (value(reply).is_array())
    {
        for (const auto &row : value(reply))
        {
            if ("USDT" == row.value("currency", ""))
            {
                usdt += safeParseDouble(row.value("available", "0")).value_or(0.0)
                    + safeParseDouble(row.value("locked", "0")).value_or(0.0);
                break;
            }
        }
    }
    out["equity"] = usdt;
    out["available"] = usdt;
    out["currency"] = "USDT";
    out["ok"] = true;
    return out;
}

bool EngineServices::setStrategyTrading(const std::string &id, bool enabled)
{
    // The execution gate is a StrategyParams field, so the regular param
    // path gives us bounds clamping + audit logging for free. Unknown
    // strategy → false (setStrategyParam already returns false).
    return setStrategyParam(id, "auto_trade", enabled ? 1.0 : 0.0);
}

std::mutex &EngineServices::restMutex()
{
    return m_restMutex;
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------
nlohmann::json EngineServices::strategyParamsJson(
    const strategy::StrategyParams &p) const
{
    nlohmann::json j;
    for (const auto &[name, getter] : paramGetters())
    {
        j[name] = getter(p);
    }
    return j;
}

// ---------------------------------------------------------------------------
// Position sync — startup, ~10s background tick, manual `sync_positions`.
// Consolidated from the old main.cpp free functions so all three paths share
// one implementation (and one pruning rule for manual app-side closes).
// ---------------------------------------------------------------------------

/// Read a numeric field that may arrive as a JSON string or number.
static double syncJsonNumber(const nlohmann::json &j, const char *key)
{
    const auto it = j.find(key);
    if (j.end() == it)
    {
        return 0.0;
    }
    if (it->is_string())
    {
        return safeParseDouble(it->get<std::string>()).value_or(0.0);
    }
    if (it->is_number())
    {
        return it->get<double>();
    }
    return 0.0;
}

int EngineServices::syncFuturesPositionsFromExchange()
{
    if (nullptr == m_futuresRest)
    {
        return 0;
    }

    nlohmann::json positions;
    {
        std::lock_guard<std::mutex> rest_lock(m_restMutex);
        auto result = m_futuresRest->getFuturesPositions();
        if (!ok(result))
        {
            PULSE_LOG_WARN("app", "Position sync (futures) skipped: {}",
                           error(result).message);
            return 0;
        }
        positions = value(result);
    }

    int synced = 0;
    std::set<std::string> live_contracts; // contracts the exchange still holds
    for (const auto &p : positions)
    {
        const std::string contract = p.value("contract", "");
        if (contract.empty())
        {
            continue;
        }
        const int size = p.value("size", 0);
        if (0 == size)
        {
            continue;
        }
        live_contracts.insert(contract);

        const double entry = syncJsonNumber(p, "entry_price");
        const double mark = syncJsonNumber(p, "mark_price");

        // Gate reports leverage = 0 (as a STRING) for cross margin; fall
        // back to the account's cross leverage limit for margin/PnL math.
        double leverage = syncJsonNumber(p, "leverage");
        if (leverage <= 0.0)
        {
            leverage = syncJsonNumber(p, "cross_leverage_limit");
        }
        if (leverage <= 0.0)
        {
            leverage = 10.0;
        }

        double quanto_multiplier = 1.0;
        if (m_registry)
        {
            if (const auto info = m_registry->get(contract))
            {
                quanto_multiplier = info->quanto_multiplier;
            }
        }

        // Exchange open_time is a unix SECONDS string; Position stores ns.
        const double open_secs = syncJsonNumber(p, "open_time");
        Timestamp open_time{};
        if (open_secs > 0.0)
        {
            open_time = std::chrono::time_point_cast<Duration>(
                std::chrono::system_clock::time_point{
                    std::chrono::seconds{static_cast<std::int64_t>(open_secs)}});
        }

        const bool is_long = size > 0;
        m_positionMgr.syncPositionFromExchange(
            contract, is_long ? Side::Buy : Side::Sell,
            static_cast<double>(std::abs(size)), entry, mark,
            MarketType::Futures, leverage, MarginMode::Cross,
            quanto_multiplier, syncJsonNumber(p, "maintenance_rate"),
            syncJsonNumber(p, "liq_price"), open_time);
        ++synced;
    }
    PULSE_LOG_INFO("app",
        "Position sync (futures): {} position(s) imported from exchange",
        synced);
    // Prune fill-tracked ghosts on contracts the exchange no longer holds
    // (external app close / liquidation) — the count is logged inside.
    (void)pruneGhostFuturesByContract(live_contracts);
    return synced;
}

int EngineServices::syncCfdPositionsFromExchange(int *pruned_out)
{
    if (nullptr == m_cfdRest)
    {
        if (pruned_out)
        {
            *pruned_out = 0;
        }
        return 0;
    }

    nlohmann::json data;
    {
        std::lock_guard<std::mutex> rest_lock(m_restMutex);
        auto result = m_cfdRest->getCfdPositions(/*bounded_read=*/true);
        if (!ok(result))
        {
            PULSE_LOG_WARN("app", "Position sync (CFD) skipped: {}",
                           error(result).message);
            if (pruned_out)
            {
                *pruned_out = 0;
            }
            return 0;
        }
        const auto &resp = value(result);
        // Gate can transiently answer 200 with `null` or `{"data": null}`;
        // .value() on a null json throws type_error.306 and terminates the
        // client, so treat a non-object payload as a failed sync pass.
        if (!resp.is_object())
        {
            PULSE_LOG_WARN("app",
                "Position sync (CFD) skipped: unexpected non-object response");
            if (pruned_out)
            {
                *pruned_out = 0;
            }
            return 0;
        }
        data = resp.value("data", nlohmann::json::object());
        if (!data.is_object())
        {
            PULSE_LOG_WARN("app",
                "Position sync (CFD) skipped: response data is not an object");
            if (pruned_out)
            {
                *pruned_out = 0;
            }
            return 0;
        }
        // The open book must be an explicit, complete snapshot before this
        // pass may import rows or prune local positions: the documented empty
        // shape is list:null with total 0. A missing/non-array list or a
        // total larger than the returned rows (pagination/truncation) is a
        // malformed or partial reply — treating it as "the venue holds
        // nothing" would ghost-close every local position older than 60 s.
        const auto list_it = data.find("list");
        if (list_it == data.end()
            || (!list_it->is_array() && !list_it->is_null()))
        {
            PULSE_LOG_WARN("app",
                "Position sync (CFD) skipped: response has no valid list");
            if (pruned_out)
            {
                *pruned_out = 0;
            }
            return 0;
        }
        const double total = syncJsonNumber(data, "total");
        const std::size_t returned =
            list_it->is_array() ? list_it->size() : 0u;
        if (total > 0.0 && static_cast<double>(returned) < total)
        {
            PULSE_LOG_WARN("app",
                "Position sync (CFD) skipped: partial list ({} of {} rows)",
                returned, static_cast<long long>(total));
            if (pruned_out)
            {
                *pruned_out = 0;
            }
            return 0;
        }
    }

    const nlohmann::json empty_list = nlohmann::json::array();
    const auto list_it = data.find("list");
    const auto &list = (list_it != data.end() && list_it->is_array())
                           ? *list_it
                           : empty_list;

    // Parse the venue rows once. Parsing before writing the book lets the
    // registry bind a pending hedge entry to a row in THIS pass, so the
    // imported position is born with the do-not-touch tag instead of being
    // visible as PT-managed for one interval.
    struct CfdSyncRow
    {
        std::string symbol;
        bool is_long{ true };
        double volume{ 0.0 };
        std::string exchange_id;
        double entry{ 0.0 };
        double mark{ 0.0 };
        double leverage{ 1.0 };
        Timestamp open_time{};
        double sl{ 0.0 };
        double tp{ 0.0 };
        double liq{ 0.0 };
    };

    std::vector<CfdSyncRow> rows;
    std::vector<std::string> live_exchange_ids;
    int synced = 0;

    if (list.is_array())
    {
        for (const auto &p : list)
        {
            const std::string symbol = p.value("symbol", "");
            if (symbol.empty())
            {
                continue;
            }
            const bool is_long = ("Long" == p.value("position_dir", ""));
            const double volume = syncJsonNumber(p, "volume");
            if (volume <= 0.0)
            {
                continue;
            }

            // The close/modify endpoints need the EXCHANGE position id.
            // Parse it losslessly: ids are ~7.2e16 (above 2^53) and two
            // adjacent ids collapse to the same double, which made a long and
            // a short position overwrite each other in the book.
            const std::string exchange_id =
                cfdIdString(p.value("position_id", nlohmann::json{}));
            if (exchange_id.empty())
            {
                continue;
            }
            live_exchange_ids.push_back(exchange_id);

            CfdSyncRow row;
            row.symbol = symbol;
            row.is_long = is_long;
            row.volume = volume;
            row.exchange_id = exchange_id;
            row.entry = syncJsonNumber(p, "price_open");
            row.mark = syncJsonNumber(p, "counterparty_price");
            row.leverage = syncJsonNumber(p, "leverage");
            if (row.leverage <= 0.0)
            {
                row.leverage = 1.0;
            }

            // Exchange time_create is unix SECONDS; Position stores ns.
            const double create_secs = syncJsonNumber(p, "time_create");
            if (create_secs > 0.0)
            {
                row.open_time = std::chrono::time_point_cast<Duration>(
                    std::chrono::system_clock::time_point{
                        std::chrono::seconds{
                            static_cast<std::int64_t>(create_secs)}});
            }
            row.sl = syncJsonNumber(p, "price_sl");
            row.tp = syncJsonNumber(p, "price_tp");
            row.liq = syncJsonNumber(p, "liq_price");
            rows.push_back(std::move(row));
        }
    }

    // Bind unresolved hedge entries before importing: a position-kind entry
    // matches by venue record id; a ticket-only entry (order-kind, or a
    // position-kind entry whose exchange id is an opening ticket) is matched
    // through the order history (the inverse of resolveCfdOpeningTicket).
    if (m_manualHedges)
    {
        const auto venue_row_present = [&](const std::string &exchange_id)
        {
            return !exchange_id.empty()
                && std::ranges::any_of(
                    rows,
                    [&](const CfdSyncRow &row)
                    { return sameHedgeId(row.exchange_id, exchange_id); });
        };

        bool has_pending = false;
        std::set<std::string> history_symbols;
        for (const auto &entry : m_manualHedges->snapshot())
        {
            // Unresolved entries still need the binder:
            //  * any pending or orphaned entry (row match and/or history —
            //    orphaned ticket-keyed entries keep retrying so a transient
            //    history outage cannot strand them permanently);
            //  * a bound order-kind entry with no venue record id yet
            //    (ticket-only, e.g. bound to a fill twin before adoption);
            //  * a bound position-kind entry with no order_id whose exchange
            //    id is absent from this snapshot — it may be a fill twin
            //    still carrying the OPENING TICKET, resolvable through order
            //    history. A real venue record id simply matches no order and
            //    is a harmless no-op.
            bool unresolved = false;
            if ("pending" == entry.status || "orphaned" == entry.status)
            {
                unresolved = true;
            }
            else if ("bound" == entry.status)
            {
                if ("order" == entry.kind)
                {
                    unresolved = entry.exchange_position_id.empty();
                }
                else if (entry.order_id.empty())
                {
                    unresolved = !venue_row_present(entry.exchange_position_id);
                }
            }
            if (!unresolved)
            {
                continue;
            }
            has_pending = true;
            const bool history_ticket =
                ("order" == entry.kind && !entry.order_id.empty())
                || ("position" == entry.kind && entry.order_id.empty()
                    && !entry.exchange_position_id.empty());
            if (history_ticket)
            {
                history_symbols.insert(entry.symbol.empty() ? "XAUUSD"
                                                            : entry.symbol);
            }
        }

        if (has_pending)
        {
            std::vector<VenuePositionRow> venue_rows;
            venue_rows.reserve(rows.size());
            for (const auto &row : rows)
            {
                venue_rows.push_back(VenuePositionRow{
                    row.exchange_id, row.symbol,
                    row.is_long ? "buy" : "sell", row.volume,
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        row.open_time.time_since_epoch())
                        .count() });
            }

            // Exact position-id bindings need no REST call.
            {
                std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);
                (void)m_manualHedges->bindPending(
                    venue_rows, nlohmann::json::object());
            }

            for (const auto &symbol : history_symbols)
            {
                nlohmann::json history = nlohmann::json::object();
                {
                    std::lock_guard<std::mutex> rest_lock(m_restMutex);
                    if (const auto result =
                            m_cfdRest->getCfdOrderHistory(
                                symbol, 1, 50, /*bounded_read=*/true);
                        ok(result))
                    {
                        history = value(result);
                    }
                }
                // Registry mutation is serialized with add/remove/relabel so
                // a remove cannot un-tag from a pre-merge snapshot.
                std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);
                (void)m_manualHedges->bindPending(venue_rows, history);
            }
        }
    }

    for (const auto &row : rows)
    {
        // Hold the hedge lock across the hedge decision, adoption, registry
        // retarget and import so a concurrent remove_hedge_order cannot slip
        // between deciding this row is a hedge and writing origin="hedge".
        std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);

        const std::string &symbol = row.symbol;
        const bool is_long = row.is_long;
        const double volume = row.volume;
        const std::string &exchange_id = row.exchange_id;
        const double entry = row.entry;
        const double mark = row.mark;
        const double leverage = row.leverage;
        const Timestamp open_time = row.open_time;

        const bool is_hedge = m_manualHedges
            && m_manualHedges->isHedgeExchangeId(exchange_id);
        const Side fill_side = is_long ? Side::Buy : Side::Sell;
        const auto book = m_positionMgr.getAllPositions();

        const auto open_time_ms = std::chrono::duration_cast<
            std::chrono::milliseconds>(open_time.time_since_epoch())
                                      .count();

        // An unresolved ticket-only hedge declaration may be about to claim
        // THIS row. Without a mapping we only know its local fill twin (or,
        // after a restart, its explicit side/volume). Block generic adoption
        // only when the row really matches that twin's identity and open
        // time; wildcard symbol/side/volume matching would otherwise block
        // unrelated strategy fills and strand them.
        const bool unresolved_ticket_hedge = !is_hedge && m_manualHedges
            && [&]()
            {
                for (const auto &entry : m_manualHedges->snapshot())
                {
                    const bool order_ticket =
                        "bound" == entry.status && "order" == entry.kind
                        && entry.exchange_position_id.empty()
                        && !entry.order_id.empty();
                    const bool position_ticket =
                        ("bound" == entry.status
                         || "pending" == entry.status
                         || "orphaned" == entry.status)
                        && "position" == entry.kind
                        && entry.order_id.empty()
                        && !entry.exchange_position_id.empty();
                    if (!order_ticket && !position_ticket)
                    {
                        continue;
                    }
                    if (position_ticket
                        && std::ranges::any_of(
                            rows,
                            [&](const CfdSyncRow &venue)
                            {
                                return sameHedgeId(
                                    venue.exchange_id,
                                    entry.exchange_position_id);
                            }))
                    {
                        // The exchange id names a venue row in this snapshot:
                        // the entry is resolved by venue identity, not a
                        // ticket pending resolution.
                        continue;
                    }
                    const auto twin = std::ranges::find_if(
                        book,
                        [&](const auto &pos)
                        {
                            if (MarketType::Cfd != pos.market_type)
                            {
                                return false;
                            }
                            if (order_ticket)
                            {
                                return !entry.engine_position_id.empty()
                                    && pos.position_id
                                           == entry.engine_position_id;
                            }
                            return sameHedgeId(pos.exchange_position_id,
                                               entry.exchange_position_id);
                        });
                    if (twin != book.end())
                    {
                        if (twin->symbol != symbol
                            || twin->side != fill_side
                            || std::abs(twin->quantity - volume) > 1e-9)
                        {
                            continue;
                        }
                        const auto twin_ms = std::chrono::duration_cast<
                            std::chrono::milliseconds>(
                                twin->open_time.time_since_epoch())
                            .count();
                        // The venue row and its local fill twin describe one
                        // position; fill timestamps are poll time (a few
                        // seconds off venue time_create), so keep this tight.
                        if (std::llabs(open_time_ms - twin_ms) > 30'000)
                        {
                            continue;
                        }
                        return true;
                    }
                    // No local twin (e.g. after a restart): only a
                    // declaration naming both side and volume can be tied to
                    // a particular row. Wildcards must not block adoption of
                    // unrelated strategy fills.
                    if (entry.side.empty() || entry.volume <= 0.0)
                    {
                        continue;
                    }
                    if (!entry.symbol.empty() && entry.symbol != symbol)
                    {
                        continue;
                    }
                    if (entry.side != (is_long ? "buy" : "sell"))
                    {
                        continue;
                    }
                    if (std::abs(entry.volume - volume) > 1e-9)
                    {
                        continue;
                    }
                    return true;
                }
                return false;
            }();

        // A pending order-ticket declaration that has not resolved yet may be
        // this very row. The symbol/side/volume adoption heuristic must not
        // fuse it into an existing engine position while the ticket is still
        // unresolved; the bind retries on every sync.
        const bool pending_hedge = !is_hedge && m_manualHedges
            && (m_manualHedges->matchesPendingOrder(VenuePositionRow{
                    exchange_id, symbol, is_long ? "buy" : "sell", volume,
                    open_time_ms })
                || unresolved_ticket_hedge);

        const auto hedge_entry =
            (is_hedge && m_manualHedges)
                ? m_manualHedges->findByExchangeId(exchange_id)
                : std::nullopt;

        // A CFD fill records the OPENING ORDER TICKET as its exchange
        // id, while this venue list uses a different position-record id.
        // Without adoption the fill-created position and the imported
        // venue position coexist until the 60 s ghost prune: the book
        // shows two real positions for one trade, then the survivor (the
        // imported one) has no strategy tag, and an external mirror that
        // tracked the pruned id loses the position. Adopt the unlinked
        // local position into the venue id instead of importing a copy.
        //
        // A hedge row is adopted ONLY to reclaim its own fill-created twin,
        // identified exactly by the registry's engine id or opening ticket.
        // The symbol/side/volume heuristic alone must never touch a hedge: it
        // could otherwise fuse a strategy position with the operator's leg.
        const bool already_linked = std::ranges::any_of(
            book,
            [&](const auto &pos)
            {
                return MarketType::Cfd == pos.market_type
                    && sameHedgeId(exchange_id, pos.exchange_position_id);
            });
        const bool allow_adoption = !already_linked
            && ((!is_hedge && !pending_hedge)
                || (is_hedge && hedge_entry.has_value()
                    && (!hedge_entry->engine_position_id.empty()
                        || !hedge_entry->order_id.empty())));
        if (allow_adoption)
        {
            std::string candidate;
            std::string candidate_old_exchange_id;
            bool candidate_exact = false;
            auto best_gap = std::chrono::seconds::max();
            for (const auto &pos : book)
            {
                if (MarketType::Cfd != pos.market_type
                    || pos.symbol != symbol
                    || pos.side != fill_side
                    || std::abs(pos.quantity - volume) > 1e-9)
                {
                    continue;
                }
                if (is_hedge)
                {
                    const bool exact =
                        (!hedge_entry->engine_position_id.empty()
                         && pos.position_id
                                == hedge_entry->engine_position_id)
                        || (!hedge_entry->order_id.empty()
                            && sameHedgeId(pos.exchange_position_id,
                                           hedge_entry->order_id));
                    if (!exact)
                    {
                        continue;
                    }
                }
                else if (m_manualHedges)
                {
                    // The symbol/side/volume heuristic must never adopt a
                    // hedge-owned local position. A venue row is recognised
                    // as a hedge only after bindPending above resolves the
                    // registry's venue id; until then the row is either
                    // unrecognised or blocked by matchesPendingOrder().
                    const bool hedge_candidate =
                        "hedge" == pos.origin
                        || m_manualHedges->isHedgeExchangeId(
                            pos.exchange_position_id)
                        || m_manualHedges->isHedgeEnginePositionId(
                            pos.position_id, pos.exchange_position_id);
                    if (hedge_candidate)
                    {
                        continue;
                    }
                }
                // Already tied to another live venue position.
                if (!pos.exchange_position_id.empty()
                    && std::ranges::any_of(
                        live_exchange_ids,
                        [&](const std::string &live_id)
                        {
                            return sameHedgeId(live_id,
                                               pos.exchange_position_id);
                        }))
                {
                    continue;
                }
                const auto gap = std::chrono::duration_cast<
                    std::chrono::seconds>(
                        pos.open_time > open_time
                            ? pos.open_time - open_time
                            : open_time - pos.open_time);
                if (is_hedge || gap < best_gap)
                {
                    best_gap = gap;
                    candidate = pos.position_id;
                    candidate_old_exchange_id = pos.exchange_position_id;
                    candidate_exact = is_hedge;
                }
            }
            if (!candidate.empty()
                && (candidate_exact
                    || best_gap <= std::chrono::seconds{ 120 }))
            {
                m_positionMgr.setExchangePositionId(candidate,
                                                    exchange_id);
                // The adopted twin may have carried the hedge's opening
                // ticket; rekey the registry entry to the venue record id
                // now so a restart still recognises the position. Only a
                // recognised hedge row may retarget a registration.
                if (is_hedge && m_manualHedges
                    && !candidate_old_exchange_id.empty()
                    && m_manualHedges->isHedgeExchangeId(
                        candidate_old_exchange_id))
                {
                    (void)m_manualHedges->retargetExchangePosition(
                        candidate_old_exchange_id, exchange_id);
                }
                PULSE_LOG_INFO(
                    "app",
                    "Position sync (CFD): adopted engine position {} "
                    "into exchange position id {}",
                    candidate, exchange_id);
            }
        }

        // CFD symbols carry their own contract-size multiplier in the
        // symbol registry (quanto=100 for XAUUSD = 1 lot of 100 oz).
        // Use the same multiplier as the fill path so notional/PnL
        // conventions agree between engine-opened and synced positions.
        const double quanto = m_orderFlow.quantoMultiplierFor(symbol);
        m_positionMgr.syncPositionFromExchange(
            symbol, is_long ? Side::Buy : Side::Sell, volume, entry, mark,
            MarketType::Cfd, leverage, MarginMode::Cross, quanto, 0.0,
            row.liq, open_time, row.sl, row.tp, exchange_id, std::string{},
            is_hedge ? std::string{ "hedge" } : std::string{});

        PULSE_LOG_INFO("app",
            "Position sync (CFD): {} {} {} lots @ {} (mark {}, sl {}, tp {})",
            symbol, (is_long ? "long" : "short"), volume, entry, mark,
            row.sl, row.tp);
        ++synced;
    }

    // Re-apply the tag to hedges that are already in the book (restart, or
    // registration after the position was imported) and persist the engine
    // id so the registry and the book stay cross-referenced.
    relabelHedgePositions();

    // Prune local ghosts: the user frequently closes CFD positions manually
    // in the app; the engine only learns about it from the exchange list.
    const int pruned = pruneGhostPositions(MarketType::Cfd, live_exchange_ids);
    if (pruned_out)
    {
        *pruned_out = pruned;
    }
    return synced;
}

int EngineServices::pruneGhostPositions(
    MarketType mt, const std::vector<std::string> &live_exchange_ids)
{
    // Grace window: a freshly-opened engine position may not have appeared
    // in the exchange list yet (fill latency, list pagination). Only prune
    // positions older than the grace period so we never drop a real one.
    constexpr auto kGrace = std::chrono::seconds{ 60 };
    const auto cutoff = now() - kGrace;

    int pruned = 0;
    for (const auto &pos : m_positionMgr.getAllPositions())
    {
        if (mt != pos.market_type)
        {
            continue;
        }
        if (isPositionCloseInFlight(pos.position_id))
        {
            // close_position is mid-flight (close POST or venue-fill lookup);
            // it owns the exit bookkeeping for this position.
            continue;
        }
        if (pos.exchange_position_id.empty())
        {
            // No exchange id to compare — leave it to the restart sync.
            continue;
        }
        const bool still_live = std::find(live_exchange_ids.begin(),
                                          live_exchange_ids.end(),
                                          pos.exchange_position_id)
            != live_exchange_ids.end();
        if (still_live)
        {
            continue;
        }
        if (pos.open_time > cutoff)
        {
            if (!pos.exchange_confirmed)
            {
                // Never listed on the exchange yet — likely a local fill
                // still propagating into the venue list. Hold it through the
                // grace window, but freeze its MFE/MAE: if the venue really
                // closed it, later live marks are post-close noise.
                m_positionMgr.markVenueAbsent(pos.position_id);
                continue;
            }
            if (!pos.venue_absent)
            {
                // A venue-confirmed position is absent for the first time
                // while still fresh. One more snapshot confirms it (guards
                // against a transient omission) and the freeze stops
                // post-close marks from inflating MFE/MAE in the meantime
                // (2026-12-18: a 12 s YSB manual short recorded 19.55 USD
                // MFE from marks 48 s after its real close).
                m_positionMgr.markVenueAbsent(pos.position_id);
                continue;
            }
            // Second consecutive omission of a confirmed fresh position:
            // fall through and prune it.
        }
        // A registered manual hedge that vanished was closed by the operator
        // in the Gate app. Remove it silently: no synthetic external close,
        // no trade row, no drawdown contribution (operator decision
        // 2026-12-13). The registry entry is retired too — a later hedge is
        // a new order with a new id.
        if ("hedge" == pos.origin)
        {
            std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);
            // Re-read under the hedge lock: a concurrent remove_hedge_order
            // may have returned this row to manual custody after the snapshot.
            const auto fresh = m_positionMgr.getPosition(pos.position_id);
            if (!fresh.has_value() || "hedge" != fresh->origin)
            {
                continue;
            }
            if (m_positionMgr.removePosition(pos.position_id))
            {
                // Keep the REGISTRATION: a single snapshot that omits the row
                // (pagination, a partial reply) must not permanently strip
                // the hedge's protection. Marking it orphaned keeps the id
                // match alive so a reappearing row is re-tagged, and the
                // operator can still remove it from the card.
                if (m_manualHedges)
                {
                    (void)m_manualHedges->markOrphaned(
                        pos.exchange_position_id);
                }
                PULSE_LOG_INFO("app",
                    "Position sync: manual hedge {} left the exchange; local "
                    "row removed without strategy accounting (registration "
                    "kept as orphaned)",
                    pos.position_id);
                ++pruned;
            }
            continue;
        }
        if (pos.quantity > 0.0)
        {
            pruned += traceExternalGhostClose(pos);
        }
        else if (m_positionMgr.removePosition(pos.position_id))
        {
            PULSE_LOG_INFO("app",
                "Position sync: pruned ghost {} (absent from exchange)",
                pos.position_id);
            ++pruned;
        }
    }
    if (pruned > 0)
    {
        PULSE_LOG_INFO("app", "Position sync: pruned {} ghost position(s)", pruned);
    }
    return pruned;
}

int EngineServices::traceExternalGhostClose(const risk::Position &pos)
{
    // A concurrent close (mirror close_position, another PT exit, or a sync
    // prune) may have already removed and booked this position between the
    // caller's snapshot and this trace. Recording a second ext_close_ row
    // with a zero engine PnL would double-book the exit.
    if (!m_positionMgr.getPosition(pos.position_id).has_value())
    {
        PULSE_LOG_WARN("app",
            "external close trace skipped for {}: position already closed",
            pos.position_id);
        return 0;
    }
    // The position vanished from the exchange with no local close record —
    // the user closed it manually in the app, or an exchange-side stop /
    // liquidation fired without the engine ever seeing the order. Trace the
    // close side through the shared record pipeline (recentReports /
    // trades.db / drawdown guard / execution.log) so the audit trail is
    // complete. The live venue's positions/history row supplies the actual
    // close_price / closed_pnl / time_close; the last known mark is only a
    // fallback when the history cannot be read.
    std::optional<execution::CfdPositionHistoryRow> venue_fill;
    if (MarketType::Cfd == pos.market_type && nullptr == m_paperVenue
        && nullptr != m_cfdRest)
    {
        std::lock_guard lock(m_restMutex);
        if (const auto history = m_cfdRest->getCfdPositionHistory(
                pos.symbol, 1, 50, /*bounded_read=*/true);
            ok(history))
        {
            venue_fill = closedCfdRowFromHistory(
                value(history), pos.exchange_position_id, {});
            if (!venue_fill.has_value() && !pos.opening_ticket.empty())
            {
                // Engine-opened positions already know their opening ticket;
                // skip the extra order-history round trip when it matches.
                venue_fill = closedCfdRowFromHistory(
                    value(history), pos.opening_ticket, {});
            }
            if (!venue_fill.has_value())
            {
                // Older rows stored the position-record id instead of the
                // opening ticket; resolve it from the recent order history
                // the same way close_position does.
                if (const auto orders =
                        m_cfdRest->getCfdOrderHistory(pos.symbol, 1, 20,
                                                      /*bounded_read=*/true);
                    ok(orders))
                {
                    const auto open_ms = std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                        pos.open_time.time_since_epoch()).count();
                    const auto ticket = resolveCfdOpeningTicket(
                        value(orders), pos.symbol,
                        (Side::Buy == pos.side) ? "buy" : "sell",
                        pos.quantity, open_ms);
                    if (!ticket.empty())
                    {
                        venue_fill = closedCfdRowFromHistory(
                            value(history), ticket, {});
                    }
                }
            }
        }
        else
        {
            PULSE_LOG_WARN("app",
                "Position sync: CFD position history query failed for {}: {}",
                pos.position_id, error(history).message);
        }
    }
    const bool exit_estimated = !venue_fill.has_value();
    const double exit_price =
        (venue_fill.has_value() && venue_fill->price_close > 0.0)
            ? venue_fill->price_close
            : (pos.current_price > 0.0 ? pos.current_price : pos.entry_price);
    double mfe_usd = 0.0;
    double mae_usd = 0.0;
    const auto pnl = m_positionMgr.closePosition(
        pos.position_id, pos.quantity, exit_price, &mfe_usd, &mae_usd);
    if (!pnl.has_value())
    {
        // Lost a race to another close/prune after the entry check; that
        // path already recorded the exit, so do not double-book it.
        PULSE_LOG_WARN("app",
            "external close trace skipped for {}: position already closed",
            pos.position_id);
        return 0;
    }
    // Use the engine's per-position PnL at the venue exit price: it already
    // reflects any prior partial closes, whereas the venue row's closed_pnl
    // may cover the position's whole lifetime.
    double realized = pnl.value();
    if (venue_fill.has_value()
        && std::abs(venue_fill->closed_pnl - realized) > 1e-4)
    {
        PULSE_LOG_WARN("app",
            "Position sync: venue PnL {:.4f} != engine PnL {:.4f} for {}; "
            "recording engine value",
            venue_fill->closed_pnl, realized, pos.position_id);
    }
    const Timestamp fill_time =
        (venue_fill.has_value() && venue_fill->time_close_ms > 0)
            ? execution::cfdTimestampFromMs(venue_fill->time_close_ms)
            : now();

    execution::ExecutionReport report;
    const std::string ref = pos.exchange_position_id.empty()
                                ? pos.position_id
                                : pos.exchange_position_id;
    report.order_id          = "ext_close_" + ref;
    report.client_order_id   = report.order_id;
    report.symbol            = pos.symbol;
    report.side              = opposite(pos.side);
    report.type              = OrderType::Market;
    report.requested_qty     = pos.quantity;
    report.filled_qty        = pos.quantity;
    report.avg_fill_price    = exit_price;
    report.submit_mid_price  = exit_price;
    report.slippage_bps      = 0.0;
    report.mfe_usd           = mfe_usd;
    report.mae_usd           = mae_usd;
    // Exit fee is booked on the entry row for engine-opened positions; a
    // synced/manual position has no entry row, so the exit row carries the
    // venue's one-time commission or its net PnL would overstate.
    report.fees              = 0.0;
    if (venue_fill.has_value()
        && !hasBookedCfdEntry(pos.symbol, pos.exchange_position_id,
                              venue_fill->position_id, pos.strategy_id))
    {
        report.fees = venue_fill->fee;
    }
    report.latency           = std::chrono::milliseconds{ 0 };
    report.submit_time       = fill_time;
    report.fill_time         = fill_time;
    report.final_status      = OrderStatus::Filled;
    report.exchange_position_id = pos.exchange_position_id;
    // A position opened in the Gate app has no entry row: write one now from
    // the venue history row (or the imported Position) so the history table
    // shows the true open time/price/side instead of duplicating the close.
    const bool wrote_manual_entry = recordManualEntryLeg(
        pos, report.order_id,
        venue_fill.has_value() ? venue_fill->time_create_ms : 0,
        venue_fill.has_value() ? venue_fill->price_open : 0.0,
        pos.leverage, pos.quanto_multiplier);
    // Stamp the exit from the position's owner, never from the ext_close_
    // pattern: an app/SL close of a strategy position stays strategy.
    auto stamp = stampForPositionOwner(pos);
    if (wrote_manual_entry)
    {
        stamp = { "manual", "manual" };
    }
    else if (stamp.first.empty())
    {
        stamp = { "strategy", "unattributed" };
    }
    m_orderFlow.recordExternalClose(report, realized, pos.market_type,
                                    pos.leverage, pos.quanto_multiplier,
                                    exit_estimated, stamp.first,
                                    stamp.second);

    PULSE_LOG_INFO("app",
        "Position sync: pruned ghost {} (absent from exchange; "
        "external close traced, exit {}{:.2f}, pnl {:.4f})",
        pos.position_id, exit_estimated ? "~estimate " : "venue ",
        exit_price, realized);
    return 1;
}

bool EngineServices::reconcileOfflineCfdCloses()
{
#ifdef PULSE_ENABLE_SQLITE
    if (nullptr == m_tradeRecorder || nullptr == m_cfdRest
        || nullptr != m_paperVenue)
    {
        return true;
    }
    const auto all_trades = m_tradeRecorder->getTrades();
    if (!ok(all_trades))
    {
        PULSE_LOG_WARN("app",
            "Offline CFD reconcile: trade query failed: {}",
            error(all_trades).message);
        return false;
    }

    const auto is_exit_order = [](const std::string &order_id)
    {
        return order_id.starts_with("close_")
               || order_id.starts_with("ext_close_")
               || order_id.starts_with("paper_exit_");
    };
    const auto exit_ref = [](const trade_recorder::TradeRecord &row)
    {
        if (!row.exchange_position_id.empty())
        {
            return row.exchange_position_id;
        }
        if (row.order_id.starts_with("ext_close_"))
        {
            return row.order_id.substr(std::string("ext_close_").size());
        }
        if (row.order_id.starts_with("close_"))
        {
            return row.order_id.substr(std::string("close_").size());
        }
        return std::string{};
    };

    struct ExitInfo
    {
        double qty{ 0.0 };
        double pnl{ 0.0 };
    };
    std::map<std::string, ExitInfo> exited_by_id;
    std::vector<trade_recorder::TradeRecord> exit_rows;
    std::set<std::string> exit_order_ids;
    for (const auto &row : value(all_trades))
    {
        if ("filled" != row.final_status || !is_exit_order(row.order_id))
        {
            continue;
        }
        exit_rows.push_back(row);
        exit_order_ids.insert(row.order_id);
        const std::string ref = exit_ref(row);
        if (!ref.empty())
        {
            auto &info = exited_by_id[ref];
            info.qty += row.filled_qty;
            info.pnl += row.pnl;
        }
    }

    std::set<std::string> live_tickets;
    std::set<std::string> live_client_ids;
    for (const auto &pos : m_positionMgr.getAllPositions())
    {
        if (!pos.exchange_position_id.empty())
        {
            live_tickets.insert(pos.exchange_position_id);
        }
        if (!pos.strategy_id.empty())
        {
            live_client_ids.insert(pos.strategy_id);
        }
    }

    struct PendingEntry
    {
        trade_recorder::TradeRecord entry;
        double remaining_qty{ 0.0 };
    };
    std::map<std::string, std::vector<PendingEntry>> pending;
    for (const auto &row : value(all_trades))
    {
        if ("filled" != row.final_status || "cfd" != row.market_type)
        {
            continue;
        }
        if (is_exit_order(row.order_id) || 0.0 != row.pnl
            || row.filled_qty <= 0.0 || row.exchange_position_id.empty())
        {
            continue;
        }
        double exited = 0.0;
        for (const std::string &id :
             { row.exchange_position_id, row.order_id })
        {
            const auto it = exited_by_id.find(id);
            if (it != exited_by_id.end())
            {
                exited = std::max(exited, it->second.qty);
            }
        }
        if (exited >= row.filled_qty - 1e-9)
        {
            continue; // already fully exited
        }
        if (live_tickets.contains(row.exchange_position_id)
            || live_tickets.contains(row.order_id)
            || (!row.client_order_id.empty()
                && live_client_ids.contains(row.client_order_id)))
        {
            continue; // still held (the sync just restored it)
        }
        pending[row.symbol].push_back(
            PendingEntry{ row, row.filled_qty - exited });
    }
    if (pending.empty())
    {
        return true;
    }

    const auto list_size = [](const nlohmann::json &reply) -> std::size_t
    {
        const auto data = reply.find("data");
        if (data == reply.end() || !data->is_object())
        {
            return 0;
        }
        const auto list = data->find("list");
        return (list != data->end() && list->is_array())
                   ? list->size()
                   : 0;
    };

    // True when an existing exit row already records this venue fill under a
    // different id scheme (e.g. the entry kept the opening ticket while the
    // close row keyed on the venue position-record id).
    const auto exit_already_covers =
        [&](const trade_recorder::TradeRecord &entry,
            const execution::CfdPositionHistoryRow &fill)
    {
        const std::string close_side = ("buy" == entry.side) ? "sell" : "buy";
        for (const auto &row : exit_rows)
        {
            if (row.symbol != entry.symbol || row.side != close_side)
            {
                continue;
            }
            const std::string id = exit_ref(row);
            if (!id.empty()
                && (id == entry.exchange_position_id || id == entry.order_id
                    || id == fill.position_id))
            {
                return true;
            }
            const bool price_match =
                std::abs(row.avg_fill_price - fill.price_close) <= 0.005;
            const bool pnl_match =
                std::abs(row.pnl - fill.closed_pnl) <= 0.005;
            const bool time_match =
                std::abs(row.timestamp_ns / 1'000'000LL
                         - fill.time_close_ms) <= 5000;
            if (price_match && pnl_match && time_match)
            {
                return true;
            }
        }
        return false;
    };

    bool complete = true;
    std::unordered_set<std::string> used_history_ids;
    std::set<std::string> processed_refs;
    for (const auto &[symbol, entries] : pending)
    {
        // Newest 5 pages (50 rows) of closed positions cover the downtime
        // window; the page size is 10 regardless of `limit`.
        std::vector<nlohmann::json> pages;
        for (int page = 1; page <= 5; ++page)
        {
            std::lock_guard lock(m_restMutex);
            const auto history =
                m_cfdRest->getCfdPositionHistory(symbol, page, 50,
                                                 /*bounded_read=*/true);
            if (!ok(history))
            {
                PULSE_LOG_WARN("app",
                    "Offline CFD reconcile: position history query failed "
                    "for {} (page {}): {}",
                    symbol, page, error(history).message);
                complete = false;
                break;
            }
            pages.push_back(value(history));
            if (list_size(pages.back()) < 10)
            {
                break;
            }
        }
        if (pages.empty())
        {
            continue;
        }

        for (const auto &pending_entry : entries)
        {
            const auto &entry = pending_entry.entry;
            const double remaining = pending_entry.remaining_qty;
            const std::string ref = entry.exchange_position_id;
            if (!processed_refs.insert(ref).second)
            {
                continue;
            }

            std::optional<execution::CfdPositionHistoryRow> fill;
            for (const auto &page : pages)
            {
                fill = execution::findCfdPositionHistoryRow(page, ref);
                if (!fill.has_value() && entry.order_id != ref)
                {
                    fill = execution::findCfdPositionHistoryRow(
                        page, entry.order_id);
                }
                if (fill.has_value())
                {
                    break;
                }
            }
            if (!fill.has_value())
            {
                // Older entry rows stored a position-record id instead of the
                // opening ticket (or the tracked id was internal). Match on
                // symbol/side/volume; the 120 s lookback covers the venue's
                // accepted fill-registration lag. Each history row can be
                // consumed at most once per pass.
                const auto anchor_ms = entry.timestamp_ns / 1'000'000LL;
                const Side entry_side =
                    ("buy" == entry.side) ? Side::Buy : Side::Sell;
                for (const auto &page : pages)
                {
                    fill = execution::findCfdPositionHistoryByKey(
                        page, symbol, entry_side, entry.filled_qty, anchor_ms,
                        /*before_slack_s=*/120, /*after_slack_s=*/120,
                        &used_history_ids);
                    if (fill.has_value())
                    {
                        break;
                    }
                }
            }
            if (!fill.has_value())
            {
                continue;
            }
            if (!used_history_ids.insert(fill->position_id).second)
            {
                continue; // another entry already consumed this venue fill
            }
            if (!fill->closed || fill->price_close <= 0.0
                || fill->time_close_ms <= 0)
            {
                continue;
            }
            const bool full_remaining = remaining >= entry.filled_qty - 1e-9;
            if (full_remaining && exit_already_covers(entry, *fill))
            {
                continue;
            }

            // Full close: the venue's closed_pnl is exact. Partial remainder
            // (an earlier partial exit is already booked): derive this leg's
            // PnL from the venue exit price and remaining quantity instead of
            // trusting a position-lifetime aggregate.
            double pnl = fill->closed_pnl;
            if (!full_remaining)
            {
                const double sign = ("buy" == entry.side) ? 1.0 : -1.0;
                const double quanto =
                    entry.quanto_multiplier > 0.0
                        ? entry.quanto_multiplier
                        : 1.0;
                pnl = (fill->price_close - entry.avg_fill_price) * sign
                      * remaining * quanto;
            }

            std::string exit_oid = "ext_close_" + ref;
            for (int suffix = 1; exit_order_ids.contains(exit_oid); ++suffix)
            {
                exit_oid = "ext_close_" + ref + "_" + std::to_string(suffix);
            }
            exit_order_ids.insert(exit_oid);

            // Synthesize the close row from the venue's actual fill. Keep the
            // entry's exchange_position_id as both the row id and venue link
            // so the history view pairs the two legs (older rows carry a
            // record id rather than the opening ticket).
            execution::ExecutionReport report;
            report.order_id = exit_oid;
            report.client_order_id = exit_oid;
            report.symbol = entry.symbol;
            report.side = ("buy" == entry.side) ? Side::Sell : Side::Buy;
            report.type = OrderType::Market;
            report.requested_qty = remaining;
            report.filled_qty = remaining;
            report.avg_fill_price = fill->price_close;
            report.submit_mid_price = fill->price_close;
            report.slippage_bps = 0.0;
            report.fees = 0.0;
            report.latency = std::chrono::milliseconds{ 0 };
            const Timestamp fill_time =
                execution::cfdTimestampFromMs(fill->time_close_ms);
            report.submit_time = fill_time;
            report.fill_time = fill_time;
            report.final_status = OrderStatus::Filled;
            report.exchange_position_id = ref;
            // The reconciled exit inherits the entry row's recorded origin
            // (requirement #27): a manual one-shot entry stays manual, a
            // strategy signal entry stays strategy — never inferred from the
            // synthetic ext_close_ prefix.
            namespace attr = trade_recorder::attribution;
            std::string attr_class = attr::normalizeClass(entry.attribution_class);
            std::string attr_key = entry.attribution_key;
            if (attr_class.empty())
            {
                if (entry.order_id.starts_with("ext_open_")
                    || attr::isManualTrace(entry.strategy_name)
                    || attr::isManualTrace(entry.client_order_id))
                {
                    attr_class = "manual";
                    attr_key = "manual";
                }
                else
                {
                    attr_class = "strategy";
                    attr_key = attr::strategyKeyFor(
                        "", entry.strategy_name, entry.client_order_id);
                }
            }
            else if ("manual" == attr_class)
            {
                attr_key = "manual";
            }
            else if (!attr::isUsableStrategyTag(attr_key))
            {
                attr_key = attr::strategyKeyFor("", entry.strategy_name,
                                                entry.client_order_id);
            }
            m_orderFlow.recordExternalClose(
                report, pnl, MarketType::Cfd,
                entry.leverage > 0.0 ? entry.leverage : 1.0,
                entry.quanto_multiplier,
                /*price_estimated=*/false, attr_class, attr_key);
            PULSE_LOG_INFO("app",
                "Offline CFD reconcile: recorded venue close for {} "
                "(entry {}, qty {:.2f}) @ {:.2f} pnl {:.4f}",
                ref, entry.order_id, remaining, fill->price_close, pnl);
        }
    }
    return complete;
#else
    return true;
#endif
}

int EngineServices::pruneGhostFuturesByContract(
    const std::set<std::string> &live_contracts)
{
    // Grace window: a freshly-opened engine fill may not have appeared in
    // the exchange positions list yet — only prune fills older than the
    // grace period so we never drop a real position.
    constexpr auto kGrace = std::chrono::seconds{ 60 };
    const auto cutoff = now() - kGrace;

    int pruned = 0;
    for (const auto &pos : m_positionMgr.getAllPositions())
    {
        if (MarketType::Futures != pos.market_type)
        {
            continue;
        }
        if (pos.quantity <= 0.0)
        {
            continue;
        }
        if (live_contracts.contains(pos.symbol))
        {
            continue; // contract still held on the exchange
        }
        if (pos.open_time > cutoff)
        {
            if (!pos.exchange_confirmed)
            {
                // Never listed yet — wait out the grace window, but freeze
                // MFE/MAE against post-close marks (same rule as CFD).
                m_positionMgr.markVenueAbsent(pos.position_id);
                continue;
            }
            if (!pos.venue_absent)
            {
                // First omission of a confirmed fresh fill: one more snapshot
                // confirms it, with excursions frozen meanwhile.
                m_positionMgr.markVenueAbsent(pos.position_id);
                continue;
            }
            // Second consecutive omission — prune below.
        }
        pruned += traceExternalGhostClose(pos);
    }
    if (pruned > 0)
    {
        PULSE_LOG_INFO("app",
            "Position sync: pruned {} ghost futures position(s)", pruned);
    }
    return pruned;
}

nlohmann::json EngineServices::syncPositions()
{
    nlohmann::json summary{
        { "futures_synced", 0 },
        { "cfd_synced", 0 },
        { "pruned", 0 },
        { "error", nullptr },
    };

    if (nullptr != m_paperVenue)
    {
        // Paper mode: the venue is authoritative. Running the REST sync here
        // would see an empty exchange and feed pruneGhostPositions, which
        // liquidates every paper position after the 60 s grace.
        summary["simulated"] = true;
        return summary;
    }

    if (m_futuresRest && m_futuresRestEnabled)
    {
        summary["futures_synced"] = syncFuturesPositionsFromExchange();
    }
    if (m_cfdRest)
    {
        int pruned = 0;
        summary["cfd_synced"] = syncCfdPositionsFromExchange(&pruned);
        summary["pruned"] = pruned;
    }

#ifdef PULSE_ENABLE_SQLITE
    // CFD fills record the ORDER id where the history linker expects the
    // venue POSITION id (the order response does not echo the position id).
    // The sync above just learned the real id, so backfill the entry rows;
    // the history reader can then pair an entry with its exit instead of
    // showing them as two unrelated trades.
    if (nullptr != m_tradeRecorder)
    {
        for (const auto &pos : m_positionMgr.getAllPositions())
        {
            if (pos.strategy_id.empty() || pos.exchange_position_id.empty())
            {
                continue;
            }
            (void)m_tradeRecorder->setExchangePositionId(
                pos.strategy_id, pos.exchange_position_id);
        }

        // Startup pass: repair CFD entries whose position closed while the
        // engine was down (the venue no longer lists it, so prune cannot trace
        // it). A transient REST failure leaves the pass unclaimed so the next
        // ~10 s sync retries; once complete it is not repeated this process.
        if (nullptr == m_paperVenue && nullptr != m_cfdRest
            && !m_cfdOfflineReconcileDone.load()
            && !m_cfdOfflineReconcileBusy.exchange(true))
        {
            ScopeExit release_busy(
                [this]() { m_cfdOfflineReconcileBusy.store(false); });
            if (reconcileOfflineCfdCloses())
            {
                m_cfdOfflineReconcileDone.store(true);
            }
        }
    }
#endif

    return summary;
}

void EngineServices::tickPaperVenue(std::int64_t now_ms)
{
    if (nullptr == m_paperVenue)
    {
        return;
    }

    // 1. Advance the venue: resting-order matching, protective stops and the
    //    stop-out check all happen against fresh marks.
    m_paperVenue->tick(now_ms);

    // 2. Refresh the engine's marks. Without this a paper Position keeps
    //    current_price == entry forever: the gold-trader updater is disabled,
    //    protective exits are off and the exchange sync is short-circuited.
    for (const auto &pos : m_positionMgr.getAllPositions())
    {
        // Both simulated markets refresh from their own quote cache: a futures
        // position marked from the CFD cache (or not marked at all) would keep
        // current_price == entry and hide its PnL.
        if (MarketType::Cfd != pos.market_type
            && MarketType::Futures != pos.market_type)
        {
            continue;
        }
        const auto mark = m_paperVenue->markFor(pos.symbol, pos.market_type);
        if (mark.has_value() && mark->price > 0.0)
        {
            m_positionMgr.updatePrice(pos.position_id, mark->price);
        }

        // Mirror the venue's protective stops into the engine view. The
        // futures catastrophe stop lives only inside the venue (the paper
        // engine cannot place exchange trigger orders), so without this the
        // dashboard would show sl_price = 0 for a position that does have a
        // 5% floor.
        if (!pos.exchange_position_id.empty())
        {
            const auto stops =
                m_paperVenue->stopState(pos.exchange_position_id);
            if (stops.has_value())
            {
                m_positionMgr.updateExchangeStops(pos.position_id,
                                                  stops->sl_price,
                                                  stops->tp_price);
            }
        }
    }

    // 3. Apply venue-initiated exits. Order matters: close PositionManager
    //    FIRST, then recordExternalClose (which only audits). Reversing it
    //    would leave the position open and double-count the PnL.
    for (const auto &event : m_paperVenue->drainExitEvents())
    {
        // 1. Close the engine's mirror position when it still holds this venue
        //    id. Even then the venue's numbers are authoritative: it applied the
        //    ledger close before the event was queued (audit §4.1).
        const auto positions = m_positionMgr.getAllPositions();
        const auto it = std::find_if(
            positions.begin(), positions.end(),
            [&event](const risk::Position &pos)
            { return pos.exchange_position_id == event.exchange_position_id; });
        bool excursions_known = false;
        double mfe_usd = 0.0;
        double mae_usd = 0.0;
        if (it == positions.end())
        {
            // The engine never had (or already lost) this position. Dropping
            // the row here is what lost -2.49 PnL and -0.48 fees across the
            // 18 exits the audit found: the venue had already booked them.
            PULSE_LOG_WARN("control",
                           "paper exit for unknown venue position {} "
                           "(reason={}); recording the venue row only",
                           event.exchange_position_id,
                           static_cast<int>(event.reason));
        }
        else
        {
            const auto engine_pnl = m_positionMgr.closePosition(
                it->position_id, event.closed_qty, event.fill_price,
                &mfe_usd, &mae_usd);
            excursions_known = engine_pnl.has_value();
            if (!engine_pnl.has_value())
            {
                PULSE_LOG_WARN("control",
                               "paper exit closePosition failed for {} "
                               "(recording the venue row anyway)",
                               it->position_id);
            }
            else if (1e-6 < std::abs(engine_pnl.value() - event.realized_pnl))
            {
                // Never let a mirrored-book discrepancy change the ledger: the
                // venue owns the money. Surface it so the drift is visible.
                PULSE_LOG_WARN("control",
                               "paper exit {} engine pnl {:.4f} != venue pnl "
                               "{:.4f}; recording the venue number",
                               event.exchange_position_id, engine_pnl.value(),
                               event.realized_pnl);
            }
        }

        // 2. One economic close -> exactly one PnL-bearing trade row, for known
        //    and unknown engine positions alike.
        execution::ExecutionReport report;
        ++m_paperExitSeq;
        report.order_id = "paper_exit_" + event.exchange_position_id + "_"
            + std::to_string(m_paperExitSeq);
        // Keep the entry order's tag so per-member attribution survives; the
        // synthetic order id stays unique for the recorder's dedup key.
        report.client_order_id = event.client_order_id.empty()
            ? report.order_id
            : event.client_order_id;
        report.symbol = event.symbol;
        report.side = opposite(event.position_side);
        report.type = OrderType::Market;
        report.requested_qty = event.closed_qty;
        report.filled_qty = event.closed_qty;
        report.avg_fill_price = event.fill_price;
        report.submit_mid_price = event.fill_price;
        report.slippage_bps = 0.0;
        report.fees = event.fee;
        report.latency = std::chrono::milliseconds{ 0 };
        report.submit_time = event.fill_time;
        report.fill_time = event.fill_time;
        report.final_status = OrderStatus::Filled;
        report.exchange_position_id = event.exchange_position_id;
        if (excursions_known)
        {
            report.mfe_usd = mfe_usd;
            report.mae_usd = mae_usd;
        }

        // Exit provenance (requirement #27): inherit the mirrored position's
        // owner when the engine still holds it; for an unknown venue position
        // derive the key from the entry tag the venue echoes back (team /
        // sim_mirror / pack -> strategy; else default strategy).
        std::string attr_class;
        std::string attr_key;
        if (it != positions.end())
        {
            const auto stamp = stampForPositionOwner(*it);
            attr_class = stamp.first;
            attr_key = stamp.second;
        }
        if (attr_class.empty())
        {
            attr_class = "strategy";
            attr_key = trade_recorder::attribution::strategyKeyFor(
                "", "", event.client_order_id);
        }
        m_orderFlow.recordExternalClose(report, event.realized_pnl,
                                        event.market_type, event.leverage,
                                        event.quanto,
                                        /*price_estimated=*/false,
                                        attr_class, attr_key);

        PULSE_LOG_INFO("control",
                       "paper exit {} lots={:.2f} @ {:.2f} pnl={:.2f} "
                       "reason={}",
                       event.exchange_position_id, event.closed_qty,
                       event.fill_price, event.realized_pnl,
                       static_cast<int>(event.reason));
    }
}

void EngineServices::importPaperPositions()
{
    if (nullptr == m_paperVenue)
    {
        return;
    }

    // Both simulated markets are restored: the historical CFD book and the
    // weekend ETH futures book. A market left out here would keep its venue
    // positions across a restart but lose the engine mirror, so risk and the
    // close path would act on a book that no longer matches the venue.
    const MarketType markets[] = { MarketType::Cfd, MarketType::Futures };

    for (const MarketType market : markets)
    {
        for (const auto &row : m_paperVenue->openPositions(market))
        {
            // Prefer the persisted strategy attribution; legacy state files
            // have none and fall back to the client order id (the historical
            // behaviour, which showed "signalag-..." in the Strategy column).
            const auto strategy_id = row.attribution.empty()
                ? row.client_order_id : row.attribution;
            const auto opened = m_positionMgr.openPosition(
                row.symbol, row.side, row.lots, row.entry_price,
                strategy_id, market, row.leverage,
                MarginMode::Cross, row.quanto, m_cfg.paper.maintenance_rate,
                row.sl_price, row.tp_price);

            if (!ok(opened))
            {
                PULSE_LOG_ERROR("control",
                                "paper import failed for {}: {}",
                                row.exchange_position_id,
                                error(opened).message);
                continue;
            }

            m_positionMgr.setExchangePositionId(value(opened),
                                               row.exchange_position_id);
            if (row.mark_price > 0.0)
            {
                m_positionMgr.updatePrice(value(opened), row.mark_price);
            }
            PULSE_LOG_INFO("control",
                           "paper import venue {} -> engine {} ({:.2f} lots)",
                           row.exchange_position_id, value(opened),
                           row.lots);
        }
    }
}

Result<nlohmann::json> EngineServices::modifySlTp(const nlohmann::json &params)
{
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "modify_sl_tp: params must be an object" };
    }

    const auto position_id = params.value("position_id", "");
    if (position_id.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "modify_sl_tp: position_id is required" };
    }

    const bool has_sl = params.contains("sl_price")
        && params["sl_price"].is_number();
    const bool has_tp = params.contains("tp_price")
        && params["tp_price"].is_number();
    if (!has_sl && !has_tp)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "modify_sl_tp: at least one of sl_price/tp_price "
                           "is required" };
    }

    const auto pos_opt = m_positionMgr.getPosition(position_id);
    if (!pos_opt.has_value())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "modify_sl_tp: position not found: " + position_id };
    }
    const auto &pos = *pos_opt;
    if (MarketType::Cfd != pos.market_type)
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "modify_sl_tp: only CFD positions support "
                           "attached SL/TP" };
    }

    // Same custody rule as close_position: the operator owns the hedge's
    // stops. GoldTrader's exchange-stop push must never rewrite them.
    if ("hedge" == pos.origin
        && !params.value("allow_hedge_modify", false))
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "modify_sl_tp: " + position_id
                + " is a registered manual hedge; refusing to modify its "
                  "stops (pass allow_hedge_modify=true to override)" };
    }

    if (nullptr == m_cfdRest)
    {
        return PulseError{ ErrorCode::InternalError,
                           "modify_sl_tp: CFD infrastructure not configured" };
    }

    // An external (caller-authoritative) position's exchange-native stop is
    // the protection floor that replaces PT's software exits. The caller may
    // tighten it, but clearing it ("0" is the documented clear value) would
    // leave the position with no exit custodian at all — PT's managers skip
    // external positions while the floor exists, and the caller just removed
    // the floor. Flatten through close_position instead.
    if (has_sl && "external" == pos.origin
        && 0.0 >= params["sl_price"].get<double>())
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "modify_sl_tp: cannot clear the exchange stop of an external "
            "position — it is the protection floor replacing PT's software "
            "exits; close the position instead." };
    }

    // The modify endpoint addresses the EXCHANGE position id, exactly like
    // the close endpoint (close-id translation verified live on 2026-08-17).
    // Passing the engine-local id ("XAUUSD_Buy_1") targets an id Gate never
    // issued; this path previously did so. Every CFD position carries the
    // exchange id after a fill or a sync, so a missing one means there is
    // nothing the exchange could address.
    if (pos.exchange_position_id.empty())
    {
        return PulseError{ ErrorCode::InternalError,
                           "modify_sl_tp: position " + position_id
                               + " has no exchange position id" };
    }

    // Paper mode: the venue owns the protective prices. Resolve an omitted
    // field from the venue book (not the engine copy) because the update
    // rewrites both prices, then apply it and keep PositionManager in sync.
    if (nullptr != m_paperVenue)
    {
        double venue_sl = has_sl ? params["sl_price"].get<double>() : 0.0;
        double venue_tp = has_tp ? params["tp_price"].get<double>() : 0.0;
        if (!has_sl || !has_tp)
        {
            const auto stops =
                m_paperVenue->cfdStopState(pos.exchange_position_id);
            if (!stops.has_value())
            {
                return PulseError{ ErrorCode::PositionLimitHit,
                                   "modify_sl_tp: paper venue has no position "
                                       + position_id };
            }
            if (!has_sl)
            {
                venue_sl = stops->sl_price;
            }
            if (!has_tp)
            {
                venue_tp = stops->tp_price;
            }
        }
        const auto venue_result = m_paperVenue->modifyCfdStops(
            pos.exchange_position_id, venue_sl, venue_tp);
        if (!ok(venue_result))
        {
            return error(venue_result);
        }
        m_positionMgr.updateExchangeStops(position_id, venue_sl, venue_tp);
        return value(venue_result);
    }

    // Omitted fields keep the currently attached value ("0" = no stop). The
    // engine's copy can be up to one position-sync interval stale, and the
    // PUT rewrites BOTH prices, so read the live position whenever a field is
    // omitted. Otherwise a stop tightening could silently revert (or clear)
    // a take-profit the user just changed in the Gate app.
    double sl = has_sl ? params["sl_price"].get<double>() : pos.sl_price;
    double tp = has_tp ? params["tp_price"].get<double>() : pos.tp_price;

    std::lock_guard<std::mutex> rest_lock(m_restMutex);

    if (!has_sl || !has_tp)
    {
        auto live = m_cfdRest->getCfdPositions(/*bounded_read=*/true);
        if (!ok(live))
        {
            return PulseError{ error(live).code,
                               "modify_sl_tp: cannot read live protective "
                               "prices for "
                                   + position_id + ": " + error(live).message };
        }

        // Defensive shape handling: a transient 200 with null / {"data":null}
        // must not throw type_error out of modify_sl_tp.
        const auto &live_body = value(live);
        const nlohmann::json *data = nullptr;
        if (live_body.is_object())
        {
            const auto it = live_body.find("data");
            if (it != live_body.end() && it->is_object())
            {
                data = &(*it);
            }
        }
        const nlohmann::json *list = nullptr;
        if (nullptr != data)
        {
            const auto it = data->find("list");
            if (it != data->end() && it->is_array())
            {
                list = &(*it);
            }
        }
        bool found = false;

        if (nullptr != list)
        {
            for (const auto &entry : *list)
            {
                if (!entry.is_object())
                {
                    continue;
                }
                const std::string exchange_id = cfdIdString(
                    entry.value("position_id", nlohmann::json{}));
                if (exchange_id != pos.exchange_position_id)
                {
                    continue;
                }
                sl = has_sl ? sl : syncJsonNumber(entry, "price_sl");
                tp = has_tp ? tp : syncJsonNumber(entry, "price_tp");
                found = true;
                break;
            }
        }

        if (!found)
        {
            return PulseError{ ErrorCode::InternalError,
                               "modify_sl_tp: position " + position_id
                                   + " is no longer on the exchange" };
        }
    }

    auto result = m_cfdRest->putCfdPositionModify(
        pos.exchange_position_id, std::to_string(sl), std::to_string(tp));
    if (!ok(result))
    {
        return error(result);
    }

    // TradFi reports business errors as a 2xx body {"label","message"}; the
    // HTTP status alone would record a rejected stop as accepted.
    if (auto business_error =
            execution::OrderExecutor::cfdBusinessError(value(result)))
    {
        return *business_error;
    }

    // Refresh the local view immediately (the periodic sync would catch up
    // within ~10s anyway).
    m_positionMgr.updateExchangeStops(position_id, sl, tp);
    PULSE_LOG_INFO("app", "modify_sl_tp: {} -> sl {}, tp {}",
                   position_id, sl, tp);

    return value(result);
}

// ---------------------------------------------------------------------------
// Operator-recorded manual hedges
// ---------------------------------------------------------------------------

void EngineServices::relabelHedgePositions()
{
    if (nullptr == m_manualHedges)
    {
        return;
    }
    std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);

    for (const auto &pos : m_positionMgr.getAllPositions())
    {
        if (MarketType::Cfd != pos.market_type)
        {
            continue;
        }
        // Match by durable venue identity (venue record id or opening-order
        // ticket). Engine-local ids are not identity: a venue import is named
        // `<symbol>_<side>_sync` and that slot is reused, so an engine id is
        // accepted only when the registry entry is still BOUND and its venue
        // identity agrees with this position (isHedgeEnginePositionId checks
        // both). An orphaned registration such as `XAUUSD_Sell_sync` must
        // never re-tag a restored or external position as a hedge.
        const bool by_exchange =
            m_manualHedges->isHedgeExchangeId(pos.exchange_position_id);
        const bool by_engine = m_manualHedges->isHedgeEnginePositionId(
            pos.position_id, pos.exchange_position_id);
        if (!by_exchange && !by_engine)
        {
            continue;
        }

        if ("hedge" != pos.origin)
        {
            m_positionMgr.setOrigin(pos.position_id, "hedge");
        }
        // Record the process-local engine id on the matching entry. The
        // venue id stays the durable key; adoption from a fill-created
        // opening ticket to the venue position-record id is retargeted by
        // syncCfdPositionsFromExchange itself.
        (void)m_manualHedges->bindEnginePosition(
            pos.exchange_position_id, pos.position_id);
    }
}

Result<nlohmann::json> EngineServices::addHedgeOrder(
    const nlohmann::json &params)
{
    if (nullptr == m_manualHedges)
    {
        return PulseError{ ErrorCode::InternalError,
                           "add_hedge_order: no manual hedge registry is "
                           "wired into this engine" };
    }
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "add_hedge_order: params must be an object" };
    }

    // A bare `id` is ambiguous: it may be a venue position-record id (the
    // number shown by the client's position row) or an opening-order ticket
    // (the number shown by the Gate app's order history). Resolve it against
    // the live book first; anything unmatched stays an order ticket.
    //
    // engine_position_id is process-local and assigned below ONLY after the
    // id resolves to a live position. Never accept a caller-supplied value:
    // it would flow into the sync adoption exact-match and could fuse an
    // unrelated position into a hedge.
    nlohmann::json normalized = params;
    normalized.erase("engine_position_id");
    if (normalized.value("order_id", std::string{}).empty()
        && normalized.value("position_id", std::string{}).empty())
    {
        std::string id = normalized.value("id", std::string{});
        const auto first = id.find_first_not_of(" \t\r\n");
        const auto last = id.find_last_not_of(" \t\r\n");
        id = (std::string::npos == first)
                 ? std::string{}
                 : id.substr(first, last - first + 1);
        normalized["id"] = id;

        if (!id.empty())
        {
            bool matched = false;
            for (const auto &pos : m_positionMgr.getAllPositions())
            {
                if (MarketType::Cfd != pos.market_type)
                {
                    continue;
                }
                // The operator can copy either id from the client: the venue
                // record id (PositionDetailDialog "Exchange id") or the
                // engine-local position id ("Position id", also what
                // scripts/hedge_at_session_close.py prints). Both must bind;
                // the registry stores both so a restart can re-match.
                if (pos.exchange_position_id != id && pos.position_id != id)
                {
                    continue;
                }
                if (pos.exchange_position_id.empty())
                {
                    return PulseError{
                        ErrorCode::ControlInvalidRequest,
                        "add_hedge_order: position " + pos.position_id
                            + " has no exchange id yet; record its Gate order "
                              "id or retry after the next position sync" };
                }
                normalized.erase("id");
                normalized["position_id"] = pos.exchange_position_id;
                normalized["engine_position_id"] = pos.position_id;
                matched = true;
                break;
            }

            // An engine-local id that matches nothing yet can never resolve
            // as an order ticket (it is not numeric). Refuse it instead of
            // storing a permanently pending entry.
            if (!matched
                && std::any_of(id.begin(), id.end(),
                               [](unsigned char c)
                               { return 0 == std::isdigit(c); }))
            {
                return PulseError{
                    ErrorCode::ControlInvalidRequest,
                    "add_hedge_order: no open CFD position matches '" + id
                        + "'; wait for the position sync or use the Gate "
                          "order id" };
            }
        }
    }
    else if (!normalized.value("position_id", std::string{}).empty())
    {
        // Same engine-local id resolution for callers that name position_id
        // explicitly (MCP/REPL) instead of the bare id.
        std::string requested = normalized.value("position_id", std::string{});
        const auto first = requested.find_first_not_of(" \t\r\n");
        const auto last = requested.find_last_not_of(" \t\r\n");
        requested = (std::string::npos == first)
                        ? std::string{}
                        : requested.substr(first, last - first + 1);
        if (requested.empty())
        {
            return PulseError{ ErrorCode::ControlInvalidRequest,
                               "add_hedge_order: position_id is empty" };
        }
        normalized["position_id"] = requested;

        bool matched = false;
        for (const auto &pos : m_positionMgr.getAllPositions())
        {
            if (MarketType::Cfd == pos.market_type
                && pos.position_id == requested)
            {
                if (pos.exchange_position_id.empty())
                {
                    return PulseError{
                        ErrorCode::ControlInvalidRequest,
                        "add_hedge_order: position " + pos.position_id
                            + " has no exchange id yet; record its Gate order "
                              "id or retry after the next position sync" };
                }
                normalized["position_id"] = pos.exchange_position_id;
                normalized["engine_position_id"] = pos.position_id;
                matched = true;
                break;
            }
        }
        // An unmatched engine-local id can never resolve as a venue record
        // id; refuse it instead of persisting it as a permanently pending
        // exchange_position_id (same rule as the bare-id path).
        if (!matched
            && std::any_of(requested.begin(), requested.end(),
                           [](unsigned char c)
                           { return 0 == std::isdigit(c); }))
        {
            return PulseError{
                ErrorCode::ControlInvalidRequest,
                "add_hedge_order: no open CFD position matches '" + requested
                    + "'; wait for the position sync or use the venue/"
                      "opening-ticket id" };
        }
    }

    Result<nlohmann::json> added = [&]()
    {
        std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);
        return m_manualHedges->add(normalized);
    }();
    if (!ok(added))
    {
        return error(added);
    }

    // Tag every bound hedge in the book. This is also what makes the
    // registration effective immediately when the position was imported
    // before the operator recorded it.
    relabelHedgePositions();

    if (nullptr != m_cfdRest && nullptr == m_paperVenue)
    {
        // One venue snapshot resolves an already-filled order (binding it
        // through the order history) and imports the resulting position.
        // An unfilled order stays pending; the ~10 s sync retries later.
        (void)syncPositions();
        relabelHedgePositions();
    }
    else
    {
        // Paper/standalone: bind position-kind entries against the local
        // book; there is no order history to consult.
        std::vector<VenuePositionRow> rows;
        for (const auto &pos : m_positionMgr.getAllPositions())
        {
            if (MarketType::Cfd != pos.market_type)
            {
                continue;
            }
            rows.push_back(VenuePositionRow{
                pos.exchange_position_id, pos.symbol,
                (Side::Buy == pos.side) ? "buy" : "sell", pos.quantity,
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    pos.open_time.time_since_epoch())
                    .count() });
        }
        (void)m_manualHedges->bindPending(rows, nlohmann::json::object());
        relabelHedgePositions();
    }

    auto result = m_manualHedges->list();
    result["added"] = value(added);
    return result;
}

Result<nlohmann::json> EngineServices::removeHedgeOrder(
    const nlohmann::json &params)
{
    if (nullptr == m_manualHedges)
    {
        return PulseError{ ErrorCode::InternalError,
                           "remove_hedge_order: no manual hedge registry is "
                           "wired into this engine" };
    }
    if (!params.is_object())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "remove_hedge_order: params must be an object" };
    }

    std::string id = params.value("id", std::string{});
    if (id.empty())
    {
        id = params.value("order_id", std::string{});
    }
    if (id.empty())
    {
        id = params.value("position_id", std::string{});
    }
    if (id.empty())
    {
        return PulseError{ ErrorCode::ControlInvalidRequest,
                           "remove_hedge_order: an id is required" };
    }

    std::lock_guard<std::mutex> hedge_lock(m_hedgeMutex);
    const auto live_positions = m_positionMgr.getAllPositions();

    // A recycled engine-local id may still sit on a stale bound entry. When
    // the caller names an engine id that belongs to a live position, prefer
    // the entry bound to that position's current venue id over vector order.
    std::string remove_id = id;
    const auto live_pos = std::ranges::find_if(
        live_positions,
        [&](const auto &pos)
        {
            return MarketType::Cfd == pos.market_type
                && pos.position_id == id;
        });
    if (live_pos != live_positions.end())
    {
        for (const auto &entry : m_manualHedges->snapshot())
        {
            if (entry.engine_position_id != id)
            {
                continue;
            }
            if (sameHedgeId(entry.exchange_position_id,
                            live_pos->exchange_position_id)
                || sameHedgeId(entry.order_id,
                               live_pos->exchange_position_id))
            {
                remove_id = entry.id;
                break;
            }
        }
    }

    // take() erases and returns the entry atomically, so the un-tag step
    // below always describes the registration actually removed (never a
    // pre-merge snapshot).
    const auto target = m_manualHedges->take(remove_id);
    if (!target.has_value())
    {
        return PulseError{
            ErrorCode::ControlInvalidRequest,
            "remove_hedge_order: hedge not found or the registry could not "
            "be persisted: "
                + id };
    }

    // The position (if still open) returns to normal PT custody — but only
    // when no OTHER entry still refers to the same venue position (the
    // operator may have recorded the same hedge twice, by ticket and by
    // position id). Otherwise removing one would silently disarm a remaining
    // registration until the next sync re-tagged it.
    //
    // Identity is compared with the same numeric-aware rule as the registry
    // (leading zeros / whitespace tolerated). The engine-local id is only a
    // fallback for the ticket -> venue-record adoption window, and only when
    // no remaining registration protects the position's current venue id.
    const bool still_registered =
        (!target->exchange_position_id.empty()
         && m_manualHedges->isHedgeExchangeId(
             target->exchange_position_id))
        || (!target->order_id.empty()
            && m_manualHedges->isHedgeExchangeId(target->order_id));
    if (!still_registered)
    {
        for (const auto &pos : live_positions)
        {
            if (MarketType::Cfd != pos.market_type
                || "hedge" != pos.origin)
            {
                continue;
            }
            const bool same_venue =
                !pos.exchange_position_id.empty()
                && ((!target->exchange_position_id.empty()
                     && sameHedgeId(pos.exchange_position_id,
                                    target->exchange_position_id))
                    || (!target->order_id.empty()
                        && sameHedgeId(pos.exchange_position_id,
                                       target->order_id)));
            const bool same_engine =
                !target->engine_position_id.empty()
                && pos.position_id == target->engine_position_id
                && !m_manualHedges->isHedgeExchangeId(
                    pos.exchange_position_id);
            if (same_venue || same_engine)
            {
                m_positionMgr.setOrigin(pos.position_id, "manual");
            }
        }
    }

    return m_manualHedges->list();
}

nlohmann::json EngineServices::listHedgeOrders() const
{
    if (nullptr == m_manualHedges)
    {
        nlohmann::json empty;
        empty["schema"] = 1;
        empty["hedges"] = nlohmann::json::array();
        return empty;
    }
    return m_manualHedges->list();
}

} // namespace pulse::control
