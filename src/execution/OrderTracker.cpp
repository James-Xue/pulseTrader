// order_tracker.cpp — OrderTracker implementation (Layer 8 Order Execution)

#include "execution/OrderTracker.hpp"

#include "execution/CfdPositionHistory.hpp"
#include "exchange/EndpointRouter.hpp"
#include "logging/Logger.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>

namespace pulse::execution
{

namespace
{

/// Parse a JSON number-or-string field (Gate.io mixes both types across
/// spot/futures responses — futures uses numeric size/left, spot uses
/// string-typed filled_total/avg_deal_price).
double jsonNumOrStr(const nlohmann::json &update, const char *key, double fallback)
{
    if (!update.contains(key))
    {
        return fallback;
    }
    const auto &v = update[key];
    if (v.is_number())
    {
        return v.get<double>();
    }
    if (v.is_string())
    {
        try
        {
            return std::stod(v.get<std::string>());
        }
        catch (const std::exception &)
        {
            return fallback;
        }
    }
    return fallback;
}

/// Normalize an order id — futures ids are integers, spot ids are strings.
std::string orderIdToString(const nlohmann::json &id_value)
{
    if (id_value.is_number())
    {
        return std::to_string(id_value.get<std::int64_t>());
    }
    return id_value.get<std::string>();
}

/// Elapsed milliseconds since a steady-clock timestamp (latency measurement).
std::int64_t elapsedMs(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
}

/// Run a callback when leaving the enclosing scope, including early returns.
/// Used by the latency instrumentation to emit one summary line per poll
/// instead of threading logging calls through every return path.
class ScopeExitLog
{
public:
    explicit ScopeExitLog(std::function<void()> fn)
        : m_fn{ std::move(fn) }
    {
    }

    ~ScopeExitLog()
    {
        if (m_fn)
        {
            m_fn();
        }
    }

    ScopeExitLog(const ScopeExitLog &) = delete;
    ScopeExitLog &operator=(const ScopeExitLog &) = delete;

private:
    std::function<void()> m_fn;
};

} // anonymous namespace

using namespace pulse::logging;
using pulse::exchange::EndpointRouter;

OrderTracker::OrderTracker(exchange::GateWsClient *ws_client, exchange::GateRestClient &rest_client,
                           MarketType market_type, bool enable_ws)
    : m_wsClient{ ws_client }
    , m_restClient{ rest_client }
    , m_marketType{ market_type }
    , m_wsSubscribed{ false }
    , m_enableWs{ enable_ws }
{
}

void OrderTracker::trackOrder(const std::string &order_id,
    const Symbol &symbol,
    Side side,
    OrderType type,
    Quantity requested_qty,
    Price submit_mid_price,
    const std::string &client_order_id)
{
    PULSE_LOG_INFO("execution", "Tracking order: {} {} {} {}", order_id, symbol, requested_qty,
        side == Side::Buy ? "buy" : "sell");

    // Subscribe to WS private channel if not already done (skipped for
    // REST-poll-only markets like TradFi CFD — no private WS channel exists).
    if (!m_wsSubscribed && m_enableWs && nullptr != m_wsClient)
    {
        const std::string orders_channel = EndpointRouter::wsChannel(m_marketType, "orders");
        m_wsClient->subscribePrivate(orders_channel,
            {},
            [this](const nlohmann::json &result, const nlohmann::json & /*full_frame*/)
            { onOrderUpdate(result); });
        m_wsSubscribed = true;
    }

    // Store tracked order metadata
    TrackedOrder order;
    order.order_id = order_id;
    order.client_order_id = client_order_id;
    order.symbol = symbol;
    order.side = side;
    order.type = type;
    order.requested_qty = requested_qty;
    order.submit_mid_price = submit_mid_price;
    order.filled_qty = 0.0;
    order.avg_fill_price = 0.0;
    order.fees = 0.0;
    order.status = OrderStatus::Pending;
    order.submit_time = now();
    order.last_update_time = order.submit_time;

    {
        std::unique_lock<std::shared_mutex> write_lock(m_mutex);
        m_trackedOrders[order_id] = order;
    }
}

void OrderTracker::stopTracking(const std::string &order_id)
{
    PULSE_LOG_INFO("execution", "Stop tracking order: {}", order_id);

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    m_trackedOrders.erase(order_id);
}

std::optional<OrderStatus> OrderTracker::getStatus(const std::string &order_id) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    const auto it = m_trackedOrders.find(order_id);
    if (it == m_trackedOrders.end())
    {
        return std::nullopt;
    }
    return it->second.status;
}

std::optional<ExecutionReport> OrderTracker::getReport(const std::string &order_id) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    const auto it = m_completedReports.find(order_id);
    if (it == m_completedReports.end())
    {
        return std::nullopt;
    }
    return it->second;
}

void OrderTracker::setCompletionCallback(CompletionCallback callback)
{
    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    m_completionCallback = std::move(callback);
}

Result<OrderStatus> OrderTracker::pollOrderStatus(const std::string &order_id)
{
    PULSE_LOG_DEBUG("execution", "Polling order status: {}", order_id);

    // TradFi CFD: the single-order GET /tradfi/orders/{id} endpoint does not
    // exist (route-level 404) — status comes from the open-orders list with
    // a positions-based fill fallback instead.
    if (MarketType::Cfd == m_marketType)
    {
        return pollCfdOrderStatus(order_id);
    }

    const std::string path = EndpointRouter::orderPath(m_marketType, order_id);
    auto result = m_restClient.request("GET", path);

    if (!ok(result))
    {
        return error(result);
    }

    const auto &resp = value(result);

    // Prepare callback data under lock, invoke outside lock to avoid
    // lock-ordering coupling with downstream mutexes (PositionManager, etc.)
    std::optional<ExecutionReport> completed_report;
    CompletionCallback callback_copy;

    // Update tracked order
    OrderStatus new_status = OrderStatus::Pending;
    {
        std::unique_lock<std::shared_mutex> write_lock(m_mutex);
        auto it = m_trackedOrders.find(order_id);
        if (it != m_trackedOrders.end())
        {
            completed_report = applyUpdateAndMaybeComplete(order_id, resp);
            if (completed_report)
            {
                new_status = completed_report->final_status;
            }
            else
            {
                // Still tracked (non-terminal) — the entry survives.
                new_status = it->second.status;
            }
            callback_copy = m_completionCallback;
        }
        else
        {
            // Not tracked (e.g. reconciled after removal) — derive from
            // the response alone so callers still get a correct status.
            new_status = parseFuturesStatus(resp.value("status", ""),
                                            resp.value("finish_as", ""));
        }
    } // write_lock released

    // Invoke callback outside lock — no lock-ordering coupling
    if (completed_report && callback_copy)
    {
        callback_copy(*completed_report);
    }

    return new_status;
}

Result<OrderStatus> OrderTracker::pollCfdOrderStatus(const std::string &order_id)
{
    // Latency instrumentation (2026-12-17): emit one summary line when the
    // poll returns, attributing wall time to each REST call so a slow mirror
    // open/close can be diagnosed from the engine log without attaching a
    // debugger. The scope-exit form also covers the early error returns.
    const auto timing_start = std::chrono::steady_clock::now();
    std::int64_t timing_orders_ms = 0;
    std::int64_t timing_positions_ms = 0;
    std::int64_t timing_history_ms = 0;
    int timing_orders_calls = 0;
    int timing_positions_calls = 0;
    int timing_history_calls = 0;
    bool timing_orders_ok = false;
    bool timing_positions_ok = false;
    bool timing_history_ok = false;
    ScopeExitLog timing_log(
        [&]()
        {
            PULSE_LOG_INFO("execution",
                "CFD poll timing: order={} orders_ms={} ok={} calls={} "
                "positions_ms={} calls={} ok={} history_ms={} calls={} "
                "ok={} total_ms={}",
                order_id, timing_orders_ms, timing_orders_ok,
                timing_orders_calls, timing_positions_ms,
                timing_positions_calls, timing_positions_ok, timing_history_ms,
                timing_history_calls, timing_history_ok,
                elapsedMs(timing_start));
        });

    // Snapshot the tracked order up front: a CFD market order fills
    // immediately and never rests in the open-orders list, so its immediate
    // poll probes the open-positions list by EXACT venue id first and skips
    // the guaranteed-miss GET /tradfi/orders (0.33-0.64 s per open, measured
    // 2026-12-17). The exact-id-only guard matters: a neighbouring position
    // already on the book must not complete an order that is still resting.
    // Every other case — resting order types, or a market order the probe
    // misses — falls through to the unchanged orders -> positions -> history
    // -> cancellation state machine.
    std::optional<TrackedOrder> early_tracked;
    {
        std::shared_lock<std::shared_mutex> read_lock(m_mutex);
        auto it = m_trackedOrders.find(order_id);
        if (it != m_trackedOrders.end())
        {
            early_tracked = it->second;
        }
    }

    // The early probe may fetch the open-positions list before the orders
    // lookup. Remember that single fetch so a miss reuses the same rows for
    // the key-based positions fallback (no second GET), and the cancellation
    // check still knows whether the position read succeeded.
    bool positions_attempted = false;
    bool positions_ok = false;
    std::optional<nlohmann::json> positions_list;
    const auto fetch_positions = [&]()
    {
        if (positions_attempted)
        {
            return;
        }
        positions_attempted = true;
        ++timing_positions_calls;
        const auto positions_start = std::chrono::steady_clock::now();
        auto pos_result = m_restClient.getCfdPositions(/*bounded_read=*/true);
        timing_positions_ms += elapsedMs(positions_start);
        positions_ok = ok(pos_result);
        if (positions_ok)
        {
            // Documented shape: {"data":{"list":[...]}} with list:null when
            // empty. A null body/data/list or a non-array list is a malformed
            // reply, NOT an empty book: mark the read failed so the
            // cancellation check below stays inconclusive (keeps the order
            // tracked) instead of throwing type_error out of the poll.
            const auto &body = value(pos_result);
            const nlohmann::json *data = nullptr;
            if (body.is_object())
            {
                const auto it = body.find("data");
                if (it != body.end() && it->is_object())
                {
                    data = &(*it);
                }
            }
            const nlohmann::json *list = nullptr;
            if (nullptr != data)
            {
                const auto it = data->find("list");
                if (it != data->end())
                {
                    list = &(*it);
                }
            }
            if (nullptr == list || (!list->is_array() && !list->is_null()))
            {
                positions_ok = false;
            }
            else if (list->is_array())
            {
                positions_list = *list;
            }
            // list:null is the documented empty open book (positions_list
            // stays empty).
        }
        timing_positions_ok = positions_ok;
    };

    // Market orders: try the exact-id position probe first.
    if (early_tracked && OrderType::Market == early_tracked->type)
    {
        fetch_positions();
        if (positions_ok && positions_list.has_value())
        {
            CompletionCallback early_cb;
            auto early_report = tryCfdPositionFill(
                order_id, *early_tracked, *positions_list,
                /*exact_id_only=*/true, early_cb);
            if (early_report)
            {
                if (early_cb)
                {
                    early_cb(*early_report);
                }
                return early_report->final_status;
            }
        }
    }

    ++timing_orders_calls;
    const auto orders_start = std::chrono::steady_clock::now();
    auto list_result = m_restClient.getCfdOrders(/*bounded_read=*/true);
    timing_orders_ms = elapsedMs(orders_start);
    timing_orders_ok = ok(list_result);
    if (!ok(list_result))
    {
        return error(list_result);
    }

    // Defensive shape handling: Gate can answer 200 with null or
    // {"data":null} under load, and .value() on a non-object throws
    // type_error.306 out of the synchronous immediate poll (which would
    // terminate the client, as in the 18:39 crash). An explicit list:null is
    // the documented empty book; any other malformed shape fails the poll so
    // the order stays tracked instead of being mistaken for absent.
    const auto &orders_body = value(list_result);
    const nlohmann::json *orders_data = nullptr;
    if (orders_body.is_object())
    {
        const auto it = orders_body.find("data");
        if (it != orders_body.end() && it->is_object())
        {
            orders_data = &(*it);
        }
    }
    const nlohmann::json *orders_list = nullptr;
    if (nullptr != orders_data)
    {
        const auto it = orders_data->find("list");
        if (it != orders_data->end())
        {
            orders_list = &(*it);
        }
    }
    if (nullptr == orders_list
        || (!orders_list->is_array() && !orders_list->is_null()))
    {
        return PulseError{ ErrorCode::ExchangeError,
                           "CFD orders response has unexpected shape" };
    }
    const nlohmann::json empty_orders = nlohmann::json::array();
    const auto &list = orders_list->is_array() ? *orders_list : empty_orders;
    auto found = findCfdOrderInList(list, order_id);

    // Prepare callback data under lock, invoke outside lock.
    std::optional<ExecutionReport> completed_report;
    CompletionCallback callback_copy;

    if (!found.is_null())
    {
        // Normal path: the order is still in the open-orders list.
        {
            std::unique_lock<std::shared_mutex> write_lock(m_mutex);
            completed_report = applyUpdateAndMaybeComplete(order_id, found);
            callback_copy = m_completionCallback;
        }
    }
    else
    {
        // The order left the list — either cancelled (deleted) or filled
        // (a filled market order disappears immediately). Snapshot the
        // tracked order's metadata, then check positions for a fresh fill.
        std::optional<TrackedOrder> tracked;
        {
            std::shared_lock<std::shared_mutex> read_lock(m_mutex);
            auto it = m_trackedOrders.find(order_id);
            if (it != m_trackedOrders.end())
            {
                tracked = it->second;
            }
        }
        if (!tracked)
        {
            return OrderStatus::Pending; // Not tracked — nothing to update.
        }

        // Key-match fallback: the list may carry the EXCHANGE order id while
        // we track the POST's data.id (the list read lagged the POST, or the
        // id-resolution retries were exhausted — verified 2026-08-17: a
        // trigger order tracked as data.id 47777 was never found by id and
        // mis-cancelled while the real 17654490 was still open). Match by
        // symbol/side/volume/price/time instead, then re-anchor the tracking
        // key to the real id before applying the update.
        const std::int64_t submit_sec =
            std::chrono::duration_cast<std::chrono::seconds>(
                tracked->submit_time.time_since_epoch())
                .count();
        found = findCfdOrderByKey(list, tracked->symbol, tracked->side,
                                  tracked->requested_qty, tracked->type,
                                  tracked->submit_mid_price, submit_sec);
        if (!found.is_null())
        {
            const std::string real_id = orderIdToString(found["order_id"]);
            if (real_id != order_id)
            {
                PULSE_LOG_WARN("execution",
                    "CFD order {} re-anchored to exchange id {}", order_id,
                    real_id);
                // Re-anchor under the write lock, then treat the poll as if
                // it had been for the real id. Keep the data.id → real-id
                // alias so callers (cancel_order) can resolve the tracked key.
                std::unique_lock<std::shared_mutex> write_lock(m_mutex);
                m_idAliases[order_id] = real_id;
                auto node = m_trackedOrders.extract(order_id);
                if (!node.empty())
                {
                    node.key() = real_id;
                    m_trackedOrders.insert(std::move(node));
                    completed_report =
                        applyUpdateAndMaybeComplete(real_id, found);
                    callback_copy = m_completionCallback;
                }
            }
            else
            {
                std::unique_lock<std::shared_mutex> write_lock(m_mutex);
                completed_report = applyUpdateAndMaybeComplete(order_id, found);
                callback_copy = m_completionCallback;
            }
            if (completed_report)
            {
                if (callback_copy)
                {
                    callback_copy(*completed_report);
                }
                return completed_report->final_status;
            }
            return getStatus(order_id).value_or(OrderStatus::Pending);
        }

        PULSE_LOG_WARN("execution",
            "CFD order {} not in the open-orders list — checking positions "
            "for a fill before declaring it cancelled",
            order_id);

        // The open-orders lookup may return an error above; reaching this
        // point means it succeeded and the order is genuinely absent. Use the
        // open-positions rows fetched by the early probe when there was one
        // (no second GET); limit orders fetch them here for the first time.
        bool matched_fill = false;
        fetch_positions();
        if (positions_ok && positions_list.has_value())
        {
            CompletionCallback fill_cb;
            auto fill_report = tryCfdPositionFill(
                order_id, *tracked, *positions_list,
                /*exact_id_only=*/false, fill_cb);
            if (fill_report)
            {
                completed_report = fill_report;
                callback_copy = fill_cb;
                matched_fill = true;
            }
        }
        bool history_ok = false;
        if (!matched_fill)
        {
            // A market order can fill and be closed by its SL/TP before the
            // next poll: it is then absent from BOTH the open-orders list and
            // the open-positions list. Before declaring it cancelled, check
            // the venue's position history for the fill (2026-12-11: a
            // 1-second SL fill was recorded as cancelled at 0 lots).
            const auto history_start = std::chrono::steady_clock::now();
            const auto history =
                m_restClient.getCfdPositionHistory(tracked->symbol, 1, 50,
                                                   /*bounded_read=*/true);
            timing_history_ms += elapsedMs(history_start);
            ++timing_history_calls;
            history_ok = ok(history);
            timing_history_ok = history_ok;
            if (history_ok)
            {
                auto row = findCfdPositionHistoryRow(value(history), order_id);
                if (!row.has_value())
                {
                    // Snapshot the position ids already owned by another
                    // order so the key fallback cannot claim a neighbour's
                    // history row.
                    const auto claimed = claimedCfdPositionIds();
                    const auto submit_ms = std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                        tracked->submit_time.time_since_epoch()).count();
                    row = findCfdPositionHistoryByKey(
                        value(history), tracked->symbol, tracked->side,
                        tracked->requested_qty, submit_ms, 5, 120, &claimed);
                }
                if (row.has_value())
                {
                    const auto fill =
                        cfdPositionHistoryFillUpdate(*row, order_id);
                    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
                    completed_report =
                        applyUpdateAndMaybeComplete(order_id, fill);
                    callback_copy = m_completionCallback;
                    matched_fill = true;
                }
            }
        }
        if (!matched_fill)
        {
            // Cancellation is terminal and erases the order — only decide it
            // when every lookup succeeded, the order is past the short
            // history-lag grace window, and position history truly has no row
            // for it. An inconclusive lookup leaves the order tracked so the
            // next poll can still discover a quick fill.
            constexpr auto kHistoryGrace = std::chrono::seconds{ 5 };
            const auto age = now() - tracked->submit_time;
            const bool inconclusive = !positions_ok || !history_ok
                                      || age < kHistoryGrace;
            if (inconclusive)
            {
                PULSE_LOG_WARN("execution",
                    "CFD order {} absent from open orders/positions but "
                    "cancellation is unconfirmed (history_ok={} positions_ok={} "
                    "age_ms={}); keeping it tracked",
                    order_id, history_ok, positions_ok,
                    std::chrono::duration_cast<std::chrono::milliseconds>(age)
                        .count());
            }
            else
            {
                // No fresh position and a confirmed-empty history — treat as
                // cancelled. filled_qty stays 0 so onOrderComplete cannot
                // open a phantom position.
                nlohmann::json cancelled;
                cancelled["order_id"] = order_id;
                cancelled["state"] = 1; // Deleted.
                cancelled["finished"] = 1;
                std::unique_lock<std::shared_mutex> write_lock(m_mutex);
                completed_report =
                    applyUpdateAndMaybeComplete(order_id, cancelled);
                callback_copy = m_completionCallback;
            }
        }
    }

    // Invoke callback outside lock — no lock-ordering coupling.
    if (completed_report)
    {
        if (callback_copy)
        {
            callback_copy(*completed_report);
        }
        return completed_report->final_status;
    }
    return getStatus(order_id).value_or(OrderStatus::Pending);
}

std::unordered_set<std::string> OrderTracker::claimedCfdPositionIds() const
{
    // Snapshot the venue ids already owned by another order so a key-based
    // fallback (open positions or position history) can never claim a
    // neighbour's fill. A tracked order that already learned its venue id
    // counts as claimed too.
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    std::unordered_set<std::string> claimed = m_claimedPositionIds;
    for (const auto &[id, tracked] : m_trackedOrders)
    {
        if (!tracked.exchange_position_id.empty())
        {
            claimed.insert(tracked.exchange_position_id);
        }
    }
    return claimed;
}

std::optional<ExecutionReport> OrderTracker::tryCfdPositionFill(
    const std::string &order_id, const TrackedOrder &tracked,
    const nlohmann::json &position_list, bool exact_id_only,
    CompletionCallback &callback_out)
{
    if (!position_list.is_array())
    {
        return std::nullopt;
    }

    const auto claimed = claimedCfdPositionIds();
    const std::int64_t submit_sec =
        std::chrono::duration_cast<std::chrono::seconds>(
            tracked.submit_time.time_since_epoch()).count();
    const auto string_field = [](const nlohmann::json &row,
                                 const char *key) -> std::string
    {
        const auto it = row.find(key);
        return (it != row.end() && it->is_string())
                   ? it->get<std::string>()
                   : std::string{};
    };

    // Pick the best matching row: an exact position_id match wins; among
    // same-class candidates the closest time_create wins (mirrors
    // findCfdPositionHistoryByKey). The early market-order probe sets
    // exact_id_only so a still-resting order can never claim a pre-existing
    // neighbour position.
    const nlohmann::json *best = nullptr;
    bool best_exact = false;
    std::int64_t best_distance = std::numeric_limits<std::int64_t>::max();
    for (const auto &p : position_list)
    {
        if (!p.is_object())
        {
            continue;
        }
        const auto id_it = p.find("position_id");
        const std::string venue_id =
            (id_it == p.end()) ? std::string{} : cfdIdText(*id_it);
        if (venue_id.empty() || claimed.contains(venue_id))
        {
            continue;
        }
        const bool exact = (venue_id == order_id);
        if (exact_id_only && !exact)
        {
            continue;
        }
        if (string_field(p, "symbol") != tracked.symbol)
        {
            continue;
        }
        const std::string dir = string_field(p, "position_dir");
        const bool is_long = ("Long" == dir);
        const bool is_short = ("Short" == dir);
        if ((!is_long && !is_short)
            || (is_long != (Side::Buy == tracked.side)))
        {
            continue;
        }
        if (std::abs(jsonNumOrStr(p, "volume", 0.0)
                     - tracked.requested_qty) > 1e-9)
        {
            continue;
        }
        // Filled within [submit-5s, submit+120s] — MT5 fill registration can
        // lag the POST by tens of seconds. Parsed number-or-string so a
        // null/string shape cannot throw type_error out of the poll.
        const std::int64_t opened = static_cast<std::int64_t>(
            jsonNumOrStr(p, "time_create", 0.0));
        if (opened < submit_sec - 5 || opened > submit_sec + 120)
        {
            continue;
        }
        const std::int64_t distance = std::abs(opened - submit_sec);
        if (nullptr == best || (exact && !best_exact)
            || (exact == best_exact && distance < best_distance))
        {
            best = &p;
            best_exact = exact;
            best_distance = distance;
        }
    }
    if (nullptr == best)
    {
        return std::nullopt;
    }

    // Synthesize a filled update object from the position. Keep the lossless
    // venue id text: CFD ids exceed 2^53 and the close endpoint keys on it.
    const auto value_guard = [&best](const char *key) -> nlohmann::json
    {
        const auto it = best->find(key);
        return (it == best->end()) ? nlohmann::json(0.0) : *it;
    };
    nlohmann::json fill;
    fill["order_id"] = order_id;
    fill["state"] = 2; // Terminal (filled).
    fill["finished"] = 1;
    fill["filled_volume"] = value_guard("volume");
    fill["fill_price"] = value_guard("price_open");
    fill["fee"] = value_guard("commission");
    fill["exchange_position_id"] = cfdIdText(best->at("position_id"));

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    auto report = applyUpdateAndMaybeComplete(order_id, fill);
    callback_out = m_completionCallback;
    return report;
}

std::optional<ExecutionReport> OrderTracker::applyUpdateAndMaybeComplete(
    const std::string &order_id, const nlohmann::json &update)
{
    // Caller holds the write lock (m_mutex) — this is the single lock-held
    // state machine shared by the WS path, the REST poll path and the CFD
    // list-poll path.
    auto it = m_trackedOrders.find(order_id);
    if (it == m_trackedOrders.end())
    {
        return std::nullopt; // Not tracking this order.
    }

    applyOrderUpdate(update, it->second);

    // Terminal state — generate the report, stash it, erase the order.
    if (isTerminalStatus(it->second.status))
    {
        auto report = generateReport(it->second, now());
        m_completedReports[order_id] = report;
        if (!it->second.exchange_position_id.empty())
        {
            // Remember the venue position id so a later order's key-based
            // history fallback cannot claim this fill as its own.
            m_claimedPositionIds.insert(it->second.exchange_position_id);
        }

        PULSE_LOG_INFO("execution",
            "Order completed: {} status={} filled_qty={} avg_price={} slippage={}bps",
            order_id, update.value("status", ""), report.filled_qty,
            report.avg_fill_price, report.slippage_bps);

        m_trackedOrders.erase(it);
        return report;
    }
    return std::nullopt;
}

void OrderTracker::recordCompletedReport(const ExecutionReport &report)
{
    std::lock_guard<std::shared_mutex> lock(m_mutex);
    m_completedReports[report.order_id] = report;

    PULSE_LOG_INFO("execution",
        "Order completed (recorded close): {} status=filled filled_qty={} avg_price={}",
        report.order_id, report.filled_qty, report.avg_fill_price);
}

std::vector<std::string> OrderTracker::trackedOrderIds() const
{
    // Snapshot under the shared lock: pollOrderStatus takes the write lock
    // itself and may erase terminal orders mid-iteration.
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    std::vector<std::string> order_ids;
    order_ids.reserve(m_trackedOrders.size());
    for (const auto &[id, order] : m_trackedOrders)
    {
        order_ids.push_back(id);
    }
    return order_ids;
}

void OrderTracker::reconcileAll()
{
    for (const auto &order_id : trackedOrderIds())
    {
        auto result = pollOrderStatus(order_id);
        if (!ok(result))
        {
            PULSE_LOG_DEBUG("execution", "reconcile order {} failed: {}",
                order_id, error(result).message);
        }
    }
}

void OrderTracker::reconcileAll(std::mutex &rest_mutex)
{
    for (const auto &order_id : trackedOrderIds())
    {
        // One REST round-trip at a time: the shared client is not thread-safe,
        // but a single poll is the shortest critical section this path can
        // offer. The completion callback (PositionManager, trades.db) runs
        // inside this section, consistently with the immediate poll that
        // order placement performs after a market fill.
        const auto wait_start = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(rest_mutex);
        const auto locked_at = std::chrono::steady_clock::now();
        auto result = pollOrderStatus(order_id);
        // Instrumentation: get_positions/get_orders trigger this path, so a
        // long lock wait here is how a paused control RPC shows up in the log
        // (2026-12-17: one 10.5 s get_positions sample).
        PULSE_LOG_INFO("execution",
            "reconcile poll: order={} lock_wait_ms={} poll_ms={}",
            order_id,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                locked_at - wait_start).count(),
            elapsedMs(locked_at));
        if (!ok(result))
        {
            PULSE_LOG_DEBUG("execution", "reconcile order {} failed: {}",
                order_id, error(result).message);
        }
    }
}

void OrderTracker::onOrderUpdate(const nlohmann::json &event)
{
    // Gate.io spot.orders event format:
    // {
    //   "event": "update",
    //   "result": {
    //     "id": "12345",
    //     "status": "filled",
    //     "currency_pair": "BTC_USDT",
    //     "amount": "0.001",
    //     "filled_total": "0.001",
    //     "avg_deal_price": "50001",
    //     "fee": "0.05",
    //     ...
    //   }
    // }

    if (!event.contains("result"))
    {
        return;
    }

    processOrderUpdate(event["result"]);
}

void OrderTracker::processOrderUpdate(const nlohmann::json &update)
{
    if (!update.contains("id"))
    {
        return;
    }

    // Futures ids arrive as integers — normalize before lookup.
    const std::string order_id = orderIdToString(update["id"]);

    PULSE_LOG_DEBUG("execution", "Order update: {} status={} finish_as={}",
        order_id, update.value("status", ""), update.value("finish_as", ""));

    // Prepare callback data under lock, invoke outside lock to avoid
    // lock-ordering coupling with downstream mutexes (PositionManager, etc.)
    std::optional<ExecutionReport> completed_report;
    CompletionCallback callback_copy;

    {
        std::unique_lock<std::shared_mutex> write_lock(m_mutex);
        completed_report = applyUpdateAndMaybeComplete(order_id, update);
        callback_copy = m_completionCallback;
    } // write_lock released

    // Invoke callback outside lock — no lock-ordering coupling
    if (completed_report && callback_copy)
    {
        callback_copy(*completed_report);
    }
}

void OrderTracker::applyOrderUpdate(const nlohmann::json &update, TrackedOrder &order)
{
    // TradFi CFD order objects use state/finished (ints) instead of the
    // status string; fills carry filled_volume/fill_price/fee (the fill
    // fields are synthesized by pollCfdOrderStatus from the position object).
    if (MarketType::Cfd == m_marketType)
    {
        order.status = parseCfdOrderStatus(update);
        if (update.contains("filled_volume"))
        {
            order.filled_qty = jsonNumOrStr(update, "filled_volume", order.filled_qty);
        }
        else if (OrderStatus::Filled == order.status)
        {
            order.filled_qty = order.requested_qty;
        }
        if (update.contains("fill_price"))
        {
            order.avg_fill_price = jsonNumOrStr(update, "fill_price", order.avg_fill_price);
        }
        if (update.contains("fee"))
        {
            // Gate TradFi reports commission as a negative amount (e.g.
            // "-0.06"). ExecutionReport::fees is the fee PAID (positive cost),
            // matching the paper venue and the net-PnL arithmetic
            // (gross - fees). Normalize the sign at the venue boundary so
            // trades.db never stores a negative cost (fixed 2026-12-16).
            order.fees =
                std::abs(jsonNumOrStr(update, "fee", order.fees));
        }
        if (update.contains("exchange_position_id"))
        {
            order.exchange_position_id =
                orderIdToString(update["exchange_position_id"]);
        }
        order.last_update_time = now();
        return;
    }

    const std::string status_str = update.value("status", "");
    const std::string finish_as  = update.value("finish_as", "");
    order.status = parseFuturesStatus(status_str, finish_as);
    order.last_update_time = now();

    // Futures: signed contract counts (size/left) + fill price.
    // size=1 left=0 -> fully filled 1 contract; size=-1 left=1 -> 0 filled.
    if (update.contains("size") && update.contains("left"))
    {
        const double filled = std::abs(jsonNumOrStr(update, "size", 0.0))
                            - std::abs(jsonNumOrStr(update, "left", 0.0));
        order.filled_qty = (filled > 0.0) ? filled : 0.0;

        const double fill_price = jsonNumOrStr(update, "fill_price", 0.0);
        if (fill_price > 0.0)
        {
            order.avg_fill_price = fill_price;
        }
    }

    // Spot: string-typed fill fields (absent on futures responses).
    if (update.contains("filled_total"))
    {
        order.filled_qty = jsonNumOrStr(update, "filled_total", order.filled_qty);
    }
    if (update.contains("avg_deal_price"))
    {
        order.avg_fill_price = jsonNumOrStr(update, "avg_deal_price", order.avg_fill_price);
    }

    order.fees = jsonNumOrStr(update, "fee", order.fees);
}

ExecutionReport OrderTracker::generateReport(const TrackedOrder &order, Timestamp fill_time) const
{
    ExecutionReport report;
    report.order_id = order.order_id;
    report.client_order_id = order.client_order_id;
    report.symbol = order.symbol;
    report.side = order.side;
    report.type = order.type;
    report.requested_qty = order.requested_qty;
    report.filled_qty = order.filled_qty;
    report.avg_fill_price = order.avg_fill_price;
    report.submit_mid_price = order.submit_mid_price;
    report.slippage_bps = ExecutionReport::calculateSlippageBps(order.avg_fill_price, order.submit_mid_price, order.side);
    report.fees = order.fees;
    report.latency = std::chrono::duration_cast<std::chrono::milliseconds>(fill_time - order.submit_time);
    report.submit_time = order.submit_time;
    report.fill_time = fill_time;
    report.final_status = order.status;
    report.exchange_position_id = order.exchange_position_id;

    return report;
}

bool OrderTracker::isTerminalStatus(OrderStatus status)
{
    return OrderStatus::Filled == status || OrderStatus::Cancelled == status;
}

OrderStatus OrderTracker::parseStatus(const std::string &status_str)
{
    if ("open" == status_str)
    {
        return OrderStatus::Open;
    }
    if ("closed" == status_str || "finished" == status_str)
    {
        return OrderStatus::Filled;
    }
    if ("cancelled" == status_str)
    {
        return OrderStatus::Cancelled;
    }
    return OrderStatus::Pending;
}

OrderStatus OrderTracker::parseFuturesStatus(const std::string &status,
                                             const std::string &finish_as)
{
    if ("filled" == finish_as)
    {
        return OrderStatus::Filled;
    }
    if ("cancelled" == finish_as || "reduce_only" == finish_as
        || "position_closed" == finish_as)
    {
        return OrderStatus::Cancelled;
    }
    if ("open" == finish_as || "open" == status)
    {
        return OrderStatus::Open;
    }
    if ("finished" == status)
    {
        // Terminal but finish_as missing (defensive — Gate always sends it).
        return OrderStatus::Filled;
    }
    return parseStatus(status);
}

OrderStatus OrderTracker::parseCfdOrderStatus(const nlohmann::json &order_obj)
{
    // TradFi CFD order objects use ints: state + finished (probe-verified
    // 2026-08-17: open orders report state=1, finished=0). Terminal mapping:
    // state==1 with finished!=0 = deleted (cancelled); any other terminal
    // state = filled. A filled_qty field is authoritative when present.
    if (!order_obj.is_object())
    {
        return OrderStatus::Pending;
    }
    const int state = order_obj.value("state", 0);
    const int finished = order_obj.value("finished", 0);

    if (0 != finished)
    {
        return (1 == state) ? OrderStatus::Cancelled : OrderStatus::Filled;
    }
    return (state >= 1) ? OrderStatus::Open : OrderStatus::Pending;
}

nlohmann::json OrderTracker::findCfdOrderInList(const nlohmann::json &list,
                                                const std::string &order_id)
{
    if (!list.is_array())
    {
        return nullptr;
    }
    for (const auto &o : list)
    {
        if (!o.is_object() || !o.contains("order_id"))
        {
            continue;
        }
        // The list encodes order_id as int (probe-verified) — normalize.
        if (orderIdToString(o["order_id"]) == order_id)
        {
            return o;
        }
    }
    return nullptr;
}

nlohmann::json OrderTracker::findCfdOrderByKey(
    const nlohmann::json &list, const Symbol &symbol, Side side,
    Quantity qty, OrderType type, Price price, std::int64_t submit_sec)
{
    if (!list.is_array())
    {
        return nullptr;
    }
    const int want_side = (Side::Buy == side) ? 2 : 1;
    constexpr std::int64_t kCfdMatchSlackSec = 5; // Covers clock skew.

    for (const auto &o : list)
    {
        if (!o.is_object())
        {
            continue;
        }
        if (o.value("symbol", "") != symbol || o.value("side", 0) != want_side)
        {
            continue;
        }
        const double volume = jsonNumOrStr(o, "volume", -1.0);
        if (volume < 0.0 || std::abs(volume - qty) > 1e-9)
        {
            continue;
        }
        // Only orders placed AFTER our POST can be ours (time_setup=0/missing
        // is outside the window). Market orders match on the key fields only;
        // trigger orders must also agree on price.
        const std::int64_t time_setup = o.value("time_setup", 0LL);
        if (time_setup < submit_sec - kCfdMatchSlackSec)
        {
            continue;
        }
        if (OrderType::Market != type)
        {
            const double list_price = jsonNumOrStr(o, "price", -1.0);
            if (list_price < 0.0 || std::abs(list_price - price) > 1e-6)
            {
                continue;
            }
        }
        return o;
    }
    return nullptr;
}

void OrderTracker::testSimulateCfdPoll(const nlohmann::json &order_obj)
{
    if (!order_obj.is_object() || !order_obj.contains("order_id"))
    {
        return;
    }
    const std::string order_id = orderIdToString(order_obj["order_id"]);

    // Same lock-held state machine as pollCfdOrderStatus — network-free.
    std::optional<ExecutionReport> completed_report;
    CompletionCallback callback_copy;
    {
        std::unique_lock<std::shared_mutex> write_lock(m_mutex);
        completed_report = applyUpdateAndMaybeComplete(order_id, order_obj);
        callback_copy = m_completionCallback;
    }
    if (completed_report && callback_copy)
    {
        callback_copy(*completed_report);
    }
}

std::string OrderTracker::resolveExchangeId(const std::string &order_id) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    auto it = m_idAliases.find(order_id);
    return (m_idAliases.end() == it) ? order_id : it->second;
}

std::vector<OrderSnapshot> OrderTracker::activeOrders() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    std::vector<OrderSnapshot> result;
    result.reserve(m_trackedOrders.size());
    for (const auto &[id, order] : m_trackedOrders)
    {
        if (!isTerminalStatus(order.status))
        {
            OrderSnapshot snap;
            snap.order_id = order.order_id;
            snap.client_order_id = order.client_order_id;
            snap.symbol = order.symbol;
            snap.side = order.side;
            snap.type = order.type;
            snap.requested_qty = order.requested_qty;
            snap.filled_qty = order.filled_qty;
            snap.status = order.status;
            snap.submit_time = order.submit_time;
            snap.last_update_time = order.last_update_time;
            result.push_back(std::move(snap));
        }
    }
    return result;
}

std::vector<OrderSnapshot> OrderTracker::findByClientIdPrefix(
    const std::string &prefix) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    std::vector<OrderSnapshot> result;
    result.reserve(m_trackedOrders.size());
    for (const auto &[id, order] : m_trackedOrders)
    {
        if (isTerminalStatus(order.status))
        {
            continue;
        }
        if (order.client_order_id.rfind(prefix, 0) != 0)
        {
            continue;
        }
        OrderSnapshot snap;
        snap.order_id = order.order_id;
        snap.client_order_id = order.client_order_id;
        snap.symbol = order.symbol;
        snap.side = order.side;
        snap.type = order.type;
        snap.requested_qty = order.requested_qty;
        snap.filled_qty = order.filled_qty;
        snap.status = order.status;
        snap.submit_time = order.submit_time;
        snap.last_update_time = order.last_update_time;
        result.push_back(std::move(snap));
    }
    return result;
}

std::vector<ExecutionReport> OrderTracker::recentReports(std::size_t n) const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    std::vector<ExecutionReport> result;
    result.reserve(m_completedReports.size());
    for (const auto &[id, report] : m_completedReports)
    {
        result.push_back(report);
    }

    // Sort by fill_time descending (most recent first).
    std::sort(result.begin(), result.end(),
        [](const ExecutionReport &a, const ExecutionReport &b)
        {
            return a.fill_time > b.fill_time;
        });

    if (result.size() > n)
    {
        result.resize(n);
    }
    return result;
}

} // namespace pulse::execution
