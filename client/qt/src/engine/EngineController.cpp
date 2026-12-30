#include "engine/EngineController.hpp"

#include <QRegularExpression>

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QSet>
#include <QSettings>
#include <QTimeZone>
#include <QVariantMap>

#include <algorithm>
#include <utility>

#include "models/AccountModel.hpp"
#include "models/OrdersModel.hpp"
#include "models/PositionsModel.hpp"
#include "models/ReportsModel.hpp"
#include "models/SignalsModel.hpp"
#include "rpc/RpcMethods.hpp"

namespace pulse::client
{

namespace
{
// Poll cadence. The market views (positions, orders) drive the dashboard's
// per-market tabs, which the user asked to refresh at 2 Hz. Balances stay at
// 0.2 Hz: get_account holds the engine's shared REST mutex across up to three
// signed exchange calls (plus optional ticker lookups), and that is the same
// mutex order placement waits on. Frequency is the only lever here — the hold
// time per call does not shrink — so 5 s keeps the dashboard current without
// turning every fill into a REST round-trip. Cheap in-memory methods keep
// their own cadence; signals are slower because nothing on screen needs them
// faster.
constexpr int kStatusIntervalMs = 2000;
constexpr int kPositionsIntervalMs = 500;
constexpr int kOrdersIntervalMs = 500;
constexpr int kSignalsIntervalMs = 10000;
constexpr int kAccountIntervalMs = 5000;
// Gold Traders page: both methods are pure in-memory engine reads, so they
// never touch the shared REST mutex. The instance list changes only on a
// config reload; the risk snapshot changes on trades and halts.
constexpr int kStrategiesIntervalMs = 5000;
constexpr int kRiskIntervalMs = 2000;
constexpr int kGoldTraderIntervalMs = 2000;
// Embedded GT runtime status: a pure in-memory C++ cache on the engine side,
// with the Python liveness snapshot published at ~1 Hz. Polling at the same
// cadence as the gold card is enough and never enters the interpreter.
constexpr int kGtStatusIntervalMs = 2000;

// Opt-in low-rate poll profile (lowRatePolling). The defaults above drive
// the operator's live dashboard; an unattended read-only mirror such as the
// MS Lab :8182 labEngine card never needs 2 Hz, yet the rest socket's
// get_positions + get_orders pair at 4 req/s was ~212 MB in 3.9 h. With the
// profile enabled each timer slows to the interval below. Signals have no
// low-rate tier: their default is already 10 s. With the flag off every
// timer keeps the exact default interval above.
constexpr int kLowRateStatusIntervalMs = 5000;
constexpr int kLowRatePositionsIntervalMs = 2000;
constexpr int kLowRateOrdersIntervalMs = 2000;
constexpr int kLowRateAccountIntervalMs = 15000;
constexpr int kLowRateStrategiesIntervalMs = 10000;
constexpr int kLowRateRiskIntervalMs = 5000;
constexpr int kLowRateGoldTraderIntervalMs = 5000;
constexpr int kLowRateGtStatusIntervalMs = 5000;

// Per-call budgets. The account budget is large because the engine performs up
// to three serialised REST calls behind a global mutex.
constexpr int kStatusTimeoutMs = 8000;
constexpr int kPositionsTimeoutMs = 15000;
constexpr int kOrdersTimeoutMs = 30000;
/// A CFD close is a synchronous exchange POST; 30 s matches the orders poll
/// and leaves room for the REST socket's queue behind a slow account call.
constexpr int kClosePositionTimeoutMs = 30000;
/// set_external_orders is a pure in-memory flag flip on the engine side, so a
/// short budget is enough; a timeout means the control socket is wedged.
constexpr int kSetExternalOrdersTimeoutMs = 5000;
/// add_hedge_order triggers one venue position snapshot on the engine side,
/// so it shares the close-position budget; list/remove are in-memory and fast
/// but ride the same socket.
constexpr int kHedgeTimeoutMs = 30000;
/// test_account performs one synchronous Gate account query (with the
/// engine's REST timeout/retries), so allow a generous budget.
constexpr int kTestAccountTimeoutMs = 45000;
constexpr int kSignalsTimeoutMs = 10000;
constexpr int kAccountTimeoutMs = 120000;
constexpr int kMarketTimeoutMs = 15000;
constexpr int kStrategiesTimeoutMs = 8000;
constexpr int kStrategyPerformanceTimeoutMs = 8000;
constexpr int kRiskTimeoutMs = 8000;
constexpr int kParamsTimeoutMs = 8000;

/// The operator's accounting day is Beijing time (UTC+8): the day rolls at
/// 00:00 CST, which keeps the History "Today", the day picker and the Daily
/// P&L aligned with the calendar the operator reads. (The exchange settles
/// on a UTC day, so Gate's app "today" can differ by the 00:00–08:00 window.)
QTimeZone beijingZone()
{
    return QTimeZone::fromSecondsAheadOfUtc(8 * 3600);
}

/// Beijing calendar-day key ("yyyy-MM-dd") for an epoch-millisecond stamp.
QString beijingDayKey(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms, beijingZone())
        .date()
        .toString(QStringLiteral("yyyy-MM-dd"));
}

/// Exit fills are the ones the engine tags with one of these prefixes; every
/// other fill opened a position (2026-11-27 audit P1).
bool isExitOrderId(const QString& orderId)
{
    return orderId.startsWith(QStringLiteral("paper_exit_"))
        || orderId.startsWith(QStringLiteral("close_"))
        || orderId.startsWith(QStringLiteral("ext_close_"));
}

/// Attribution tags that mark an operator manual order in the History view:
/// the synthetic ext_open_* entry leg, ext_close_* external closes and the
/// legacy *_sync synthetic closes.
bool looksLikeManualTrace(const QString& value)
{
    return value.startsWith(QStringLiteral("ext_close"))
        || value.startsWith(QStringLiteral("ext_open"))
        || value.endsWith(QStringLiteral("_sync"));
}

/// Values that are order identifiers, never strategy names (mirrors
/// AttributionRules::isOrderIdLike).
bool isOrderIdLikeTag(const QString& tag)
{
    if (tag.isEmpty())
    {
        return false;
    }
    if (tag.startsWith(QStringLiteral("close_"))
        || tag.startsWith(QStringLiteral("paper_exit_"))
        || tag.startsWith(QStringLiteral("ext_close_"))
        || tag.startsWith(QStringLiteral("ext_open_"))
        || tag.startsWith(QStringLiteral("paper-cfd-"))
        || tag.startsWith(QStringLiteral("paper-fut-"))
        || tag.startsWith(QStringLiteral("signalag-"))
        || tag.startsWith(QStringLiteral("gt-")))
    {
        return true;
    }
    for (const QChar c : tag)
    {
        if (!c.isDigit())
        {
            return false;
        }
    }
    return true;
}

/// Canonical key of a team / pack / sim-mirror tag, or empty when the value
/// is not one of those tags (mirrors AttributionRules::parseStrategyTag).
QString parsedAttributionTag(const QString& tag)
{
    const auto grouped = [&tag](const QString& prefix) -> QString
    {
        if (!tag.startsWith(prefix))
        {
            return QString();
        }
        const QString rest = tag.mid(prefix.size());
        const int colon = rest.indexOf(QLatin1Char(':'));
        const QString member = colon >= 0 ? rest.left(colon) : rest;
        return member.isEmpty() ? QString() : prefix + member;
    };
    if (tag.startsWith(QStringLiteral("xau_team:")))
    {
        return grouped(QStringLiteral("xau_team:"));
    }
    if (tag.startsWith(QStringLiteral("eth_team:")))
    {
        return grouped(QStringLiteral("eth_team:"));
    }
    if (tag.startsWith(QStringLiteral("xau_pack:")))
    {
        return grouped(QStringLiteral("xau_pack:"));
    }
    if (tag == QStringLiteral("sim_mirror")
        || tag.startsWith(QStringLiteral("sim_mirror:")))
    {
        return QStringLiteral("sim_mirror");
    }
    return QString();
}

bool isUsableStrategyTag(const QString& tag)
{
    return !tag.isEmpty() && !looksLikeManualTrace(tag) && !isOrderIdLikeTag(tag);
}

/// Leg that decides a trip's opening origin: the entry leg when present, else
/// the first (orphan) leg. Rows without legs are their own anchor.
QVariantMap attributionAnchorLeg(const QVariantMap& order)
{
    const QVariantList legs = order.value(QStringLiteral("legs")).toList();
    if (legs.isEmpty())
    {
        return order;
    }
    for (const QVariant& legValue : legs)
    {
        const QVariantMap leg = legValue.toMap();
        const QString orderId = leg.value(QStringLiteral("order_id")).toString();
        const bool isExit =
            leg.contains(QStringLiteral("is_exit"))
                ? leg.value(QStringLiteral("is_exit")).toBool()
                : isExitOrderId(orderId);
        if (!isExit)
        {
            return leg;
        }
    }
    return legs.first().toMap();
}

/// Classify one merged round trip as an operator manual order.
///
/// 1. An explicit `manual` flag (stamped by mergedTradeHistory) wins.
/// 2. Otherwise inspect `legs`: a non-exit leg carrying an ext_open_ order id
///    (or a manual attribution trace) is a manual entry; a round trip with
///    no entry leg is manual when an exit is an external-close trace.
/// 3. Rows without legs (hand-built callers/tests) fall back to the strategy
///    / client-order-id prefixes the History view folds into "Manual order".
///
/// Strategy entries that the operator closed manually in the app keep their
/// strategy attribution (the opening trade belongs to the strategy); only
/// the opening origin decides the bucket, so strategy + manual == overall.
bool isManualRoundTrip(const QVariantMap& order)
{
    if (order.contains(QStringLiteral("manual")))
    {
        return order.value(QStringLiteral("manual")).toBool();
    }
    // A server-classified attribution wins over local prefix re-derivation.
    const QString attributed =
        order.value(QStringLiteral("attribution_class")).toString();
    if (!attributed.isEmpty())
    {
        return QStringLiteral("manual") == attributed;
    }

    const QVariantList legs = order.value(QStringLiteral("legs")).toList();
    if (!legs.isEmpty())
    {
        bool hasEntry = false;
        for (const QVariant& legValue : legs)
        {
            const QVariantMap leg = legValue.toMap();
            const QString orderId =
                leg.value(QStringLiteral("order_id")).toString();
            const bool isExit =
                leg.contains(QStringLiteral("is_exit"))
                    ? leg.value(QStringLiteral("is_exit")).toBool()
                    : isExitOrderId(orderId);
            if (isExit)
            {
                continue;
            }
            hasEntry = true;
            if (orderId.startsWith(QStringLiteral("ext_open_"))
                || looksLikeManualTrace(
                    leg.value(QStringLiteral("strategy")).toString())
                || looksLikeManualTrace(
                    leg.value(QStringLiteral("client_order_id")).toString()))
            {
                return true;
            }
        }
        if (hasEntry)
        {
            return false;
        }
        // Orphan exit: the entry leg is outside the loaded page/window.
        // External-close traces are manual orders; a strategy close
        // (close_*) is not.
        for (const QVariant& legValue : legs)
        {
            const QVariantMap leg = legValue.toMap();
            const QString orderId =
                leg.value(QStringLiteral("order_id")).toString();
            if (orderId.startsWith(QStringLiteral("ext_close_"))
                || looksLikeManualTrace(
                    leg.value(QStringLiteral("strategy")).toString())
                || looksLikeManualTrace(
                    leg.value(QStringLiteral("client_order_id")).toString()))
            {
                return true;
            }
        }
        return false;
    }

    return looksLikeManualTrace(
               order.value(QStringLiteral("strategy")).toString())
        || looksLikeManualTrace(
               order.value(QStringLiteral("client_order_id")).toString());
}

/// Canonical strategy key for a merged row when the engine did not supply
/// one (older engine / hand-built rows). Mirrors
/// AttributionRules::strategyKeyFor and the server classification:
/// team/pack tag > sim_mirror > plain strategy > plain client id >
/// unattributed.
QString attributionKeyFor(const QVariantMap& order)
{
    if (isManualRoundTrip(order))
    {
        return QStringLiteral("manual");
    }
    const QVariantMap anchor = attributionAnchorLeg(order);
    const QString probes[2] = {
        anchor.value(QStringLiteral("strategy")).toString(),
        anchor.value(QStringLiteral("client_order_id")).toString(),
    };
    for (const QString& probe : probes)
    {
        if (!isUsableStrategyTag(probe))
        {
            continue;
        }
        const QString key = parsedAttributionTag(probe);
        if (!key.isEmpty() && key != QStringLiteral("sim_mirror"))
        {
            return key;
        }
    }
    for (const QString& probe : probes)
    {
        if (isUsableStrategyTag(probe)
            && parsedAttributionTag(probe) == QStringLiteral("sim_mirror"))
        {
            return QStringLiteral("sim_mirror");
        }
    }
    for (const QString& probe : probes)
    {
        if (isUsableStrategyTag(probe))
        {
            return probe;
        }
    }
    return QStringLiteral("unattributed");
}

QString attributionFamilyFor(const QString& key)
{
    if (key.startsWith(QStringLiteral("xau_team:")))
    {
        return QStringLiteral("team");
    }
    if (key.startsWith(QStringLiteral("eth_team:")))
    {
        return QStringLiteral("eth_team");
    }
    if (key.startsWith(QStringLiteral("xau_pack:")))
    {
        return QStringLiteral("pack");
    }
    if (key == QStringLiteral("sim_mirror"))
    {
        return QStringLiteral("sim_mirror");
    }
    if (key == QStringLiteral("manual"))
    {
        return QStringLiteral("manual");
    }
    if (key == QStringLiteral("unattributed") || key.isEmpty())
    {
        return QStringLiteral("unattributed");
    }
    return QStringLiteral("engine");
}
} // namespace

EngineController::EngineController(QObject* parent)
    : QObject(parent)
    , m_fast(new RpcClient(QStringLiteral("fast"), this))
    , m_rest(new RpcClient(QStringLiteral("rest"), this))
    , m_slow(new RpcClient(QStringLiteral("slow"), this))
    , m_positionsModel(new PositionsModel(this))
    , m_ordersModel(new OrdersModel(this))
    , m_reportsModel(new ReportsModel(this))
    , m_signalsModel(new SignalsModel(this))
    , m_accountModel(new AccountModel(this))
    , m_marketStream(new MarketStream(this))
    , m_strategiesModel(new StrategiesModel(this))
    , m_goldStrategies(new SymbolFilterModel(this))
    , m_riskModel(new RiskModel(this))
    , m_strategyParamsModel(new StrategyParamsModel(this))
    , m_spotPositions(new MarketFilterModel(this))
    , m_cfdPositions(new MarketFilterModel(this))
    , m_futuresPositions(new MarketFilterModel(this))
    , m_spotOrders(new MarketFilterModel(this))
    , m_cfdOrders(new MarketFilterModel(this))
    , m_futuresOrders(new MarketFilterModel(this))
    , m_spotReports(new MarketFilterModel(this))
    , m_cfdReports(new MarketFilterModel(this))
    , m_futuresReports(new MarketFilterModel(this))
{
    // 1. Every socket feeds the same router; the request id decides which poll
    //    the reply belongs to. Each connection numbers from 1, so give them
    //    disjoint ranges or the replies land on the wrong poll. The ranges are
    //    wide (1e9) because the market polls run at 2 Hz: a 1e6 range — the
    //    original spacing — would be exhausted in about three days, after
    //    which the rest socket's ids would collide with the slow socket's.
    m_fast->setIdBase(1);
    m_rest->setIdBase(1'000'000'000);
    m_slow->setIdBase(2'000'000'000);

    // 1a. Per-market views. One source model per kind is polled once; each
    //     proxy narrows that snapshot to a single market_type. Every proxy
    //     gets an explicit market string — an empty filter would show every
    //     row on every tab.
    const auto bindMarket = [](MarketFilterModel* filter, QAbstractItemModel* source,
                               const QString& market)
    {
        filter->setSourceModel(source);
        filter->setMarketType(market);
    };
    bindMarket(m_spotPositions, m_positionsModel, QStringLiteral("spot"));
    bindMarket(m_cfdPositions, m_positionsModel, QStringLiteral("cfd"));
    bindMarket(m_futuresPositions, m_positionsModel, QStringLiteral("futures"));
    bindMarket(m_spotOrders, m_ordersModel, QStringLiteral("spot"));
    bindMarket(m_cfdOrders, m_ordersModel, QStringLiteral("cfd"));
    bindMarket(m_futuresOrders, m_ordersModel, QStringLiteral("futures"));
    bindMarket(m_spotReports, m_reportsModel, QStringLiteral("spot"));
    bindMarket(m_cfdReports, m_reportsModel, QStringLiteral("cfd"));
    bindMarket(m_futuresReports, m_reportsModel, QStringLiteral("futures"));

    // 1a-bis. Gold Traders view. XAUUSD is the Gate TradFi gold CFD. The
    //         filter compares the whole symbol, so XAGUSD / XAU_USDT /
    //         XAUT_USDT never leak in.
    m_goldStrategies->setSourceModel(m_strategiesModel);
    m_goldStrategies->setSymbol(QStringLiteral("XAUUSD"));

    for (RpcClient* client : { m_fast, m_rest, m_slow })
    {
        connect(client, &RpcClient::callSucceeded, this, &EngineController::handleSuccess);
        // list_strategies is the one read-only method whose result is a
        // top-level array. Without this connection its request id would stay
        // in flight forever and the poll would freeze after one request.
        connect(client, &RpcClient::callSucceededArray, this,
                &EngineController::handleArraySuccess);
        connect(client, &RpcClient::callFailed, this,
                [this](qint64 id, const RpcError& error)
        {
            // 1. A get_strategy_params failure belongs to the parameters
            //    panel, not the shared banner.
            const QString strategyId = m_paramsRequests.take(id);
            auto it = m_inFlight.find(id);
            const bool known = it != m_inFlight.end();
            const PollKind kind = known ? it.value() : PollKind::Status;
            if (known)
            {
                m_inFlight.erase(it);
            }
            if (!strategyId.isEmpty())
            {
                handleParamsFailure(strategyId, error);
                return;
            }

            // 2. Attribute the failure to its poll kind. The banner later
            //    clears it only when that same kind succeeds, so a dropped
            //    REST socket is not erased by the fast socket's next reply.
            handleFailure(kind, error);
        });
        connect(client, &RpcClient::stateChanged, this,
                &EngineController::onConnectionStateChanged);
        connect(client, &RpcClient::authenticationFailed, this,
                [this](const QString& message)
        {
            // Authentication is a status-socket concern; recording it per kind
            // keeps it visible until a status reply actually succeeds.
            const QString text = QStringLiteral("auth: ") + message;
            m_kindErrors[static_cast<int>(PollKind::Status)] = text;
            m_kindErrorMs[static_cast<int>(PollKind::Status)] =
                QDateTime::currentMSecsSinceEpoch();
            recomputeLastError();
            emit errorOccurred(text);
        });
    }

    // 1b. Each socket polls its own methods as soon as IT is ready. Calling
    //     refreshAll() when only the fast socket is up would fire requests at
    //     sockets that are still connecting, and those fail immediately.
    connect(m_fast, &RpcClient::stateChanged, this, [this](RpcClient::State state)
    {
        if (RpcClient::State::Ready == state && m_pollingEnabled)
        {
            pollStatus();
            pollSignals();
            pollStrategies();
            pollRisk();
            pollGoldTrader();
            pollGtStatus();
            // A selection made while disconnected (or whose request failed
            // with the transport) is retried as soon as the socket is back.
            if (!m_selectedStrategyId.isEmpty()
                && !m_strategyParamsModel->present())
            {
                selectStrategy(m_selectedStrategyId);
            }
        }
    });
    connect(m_rest, &RpcClient::stateChanged, this, [this](RpcClient::State state)
    {
        if (RpcClient::State::Ready == state && m_pollingEnabled)
        {
            pollPositions();
            pollOrders();
            // The Team page requests history on construction, typically
            // before this socket is Ready; honour that request now.
            if (m_tradeHistoryRequested)
            {
                fetchTradeHistory();
            }
        }
    });
    connect(m_slow, &RpcClient::stateChanged, this, [this](RpcClient::State state)
    {
        if (RpcClient::State::Ready == state && m_pollingEnabled)
        {
            pollAccount();
        }
    });

    // 2. One timer per method. A timer fires even while a request of the same
    //    kind is in flight; the poll functions refuse to stack. Intervals come
    //    from the active poll profile: with lowRatePolling off (the default)
    //    this is the original cadence constants.
    applyPollIntervals();

    connect(&m_statusTimer, &QTimer::timeout, this, &EngineController::pollStatus);
    connect(&m_positionsTimer, &QTimer::timeout, this, &EngineController::pollPositions);
    connect(&m_ordersTimer, &QTimer::timeout, this, &EngineController::pollOrders);
    connect(&m_signalsTimer, &QTimer::timeout, this, &EngineController::pollSignals);
    connect(&m_accountTimer, &QTimer::timeout, this, &EngineController::pollAccount);
    connect(&m_strategiesTimer, &QTimer::timeout, this, &EngineController::pollStrategies);
    connect(&m_riskTimer, &QTimer::timeout, this, &EngineController::pollRisk);
    connect(&m_goldTraderTimer, &QTimer::timeout, this, &EngineController::pollGoldTrader);
    connect(&m_gtStatusTimer, &QTimer::timeout, this, &EngineController::pollGtStatus);

    // 2b. Dashboard preference, persisted across sessions under
    //     [dashboard] spotHoldings. The dashboard no longer renders the
    //     spot-holdings table, so the extra per-coin REST pricing calls are
    //     off by default; the Settings switch can still opt in.
    QSettings settings;
    m_spotHoldingsEnabled = settings
                                .value(QStringLiteral("dashboard/spotHoldings"), false)
                                .toBool();
    m_redUp = settings.value(QStringLiteral("ui/redUp"), true).toBool();
    m_paperMode = settings.value(QStringLiteral("ui/paperMode"), false).toBool();
    m_paperProfile =
        settings.value(QStringLiteral("ui/paperProfile"),
                       QStringLiteral("gold")).toString();

    // Only the two shipped paper profiles are valid; an unknown persisted
    // value (older build, hand-edited settings) must not silently select a
    // profile the launcher cannot generate.
    if (QStringLiteral("eth") != m_paperProfile)
    {
        m_paperProfile = QStringLiteral("gold");
    }

    // 3. Optional headless auto-connect. PULSE_CLIENT_HOST turns the dialog off
    //    and connects at startup, which is what the smoke test uses.
    //    PULSE_CLIENT_PORT defaults to 8081, PULSE_CLIENT_TLS enables TLS and
    //    PULSE_CLIENT_TOKEN supplies the token.
    const QString autoHost = qEnvironmentVariable("PULSE_CLIENT_HOST");
    if (!autoHost.isEmpty())
    {
        m_autoConnect = true;
        const int autoPort = qEnvironmentVariableIntValue("PULSE_CLIENT_PORT");
        const bool autoTls = qEnvironmentVariableIsSet("PULSE_CLIENT_TLS");
        const QString autoToken = qEnvironmentVariable("PULSE_CLIENT_TOKEN");

        // Queued so the whole object graph exists before the first signal.
        QTimer::singleShot(0, this, [this, autoHost, autoPort, autoTls, autoToken]()
        {
            // A secondary controller sets autoConnectEnabled=false at creation
            // time so it does not race the primary for the env endpoint.
            if (!m_autoConnectEnabled)
            {
                return;
            }
            connectToEngine(autoHost, autoPort > 0 ? autoPort : 8081,
                            autoTls, autoToken);
        });
    }
}

void EngineController::connectToEngine(const QString& host, int port, bool tls,
                                       const QString& token)
{
    // 1. Drop the previous engine's rows before attaching to this one. A
    //    paper/mainnet switch must never leave one account's positions or
    //    fills visible under the other account's header.
    clearSessionData();

    const QString endpoint = QStringLiteral("%1:%2").arg(host).arg(port);
    if (endpoint != m_endpoint)
    {
        m_endpoint = endpoint;
        emit endpointChanged();
    }

    // 2. All three sockets share one endpoint and one token.
    for (RpcClient* client : { m_fast, m_rest, m_slow })
    {
        client->setEndpoint(host, static_cast<quint16>(port), tls);
        client->setToken(token);
    }

    // 1a. The market stream keeps the same endpoint but opens its socket
    //     lazily, only when the Market page starts streaming.
    m_marketStream->setEndpoint(host, static_cast<quint16>(port), tls, token);

    // 2. The fast socket drives the aggregate state; the other two follow.
    m_fast->connectToEngine();
    m_rest->connectToEngine();
    m_slow->connectToEngine();
}

void EngineController::disconnectFromEngine()
{
    stopPolling();
    m_marketStream->stop();
    for (RpcClient* client : { m_fast, m_rest, m_slow })
    {
        client->disconnectFromEngine();
    }
    // A close that was in flight never produces a callFailed here. Report it
    // explicitly, otherwise the dashboard's Close buttons would stay disabled
    // forever while the controller believes a request is still outstanding.
    const bool closing = isInFlight(PollKind::ClosePosition);
    const bool gateWrite = isInFlight(PollKind::SetExternalOrders);
    const bool testing = isInFlight(PollKind::TestAccount);
    m_inFlight.clear();
    m_paramsRequests.clear();
    if (closing)
    {
        emit closePositionFinished(
            false,
            QStringLiteral("Disconnected before the close was confirmed."));
        emit closePositionInFlightChanged();
    }
    if (gateWrite)
    {
        m_externalOrdersInFlight = false;
        emit externalOrdersInFlightChanged();
    }
    if (testing)
    {
        m_accountTestInFlight = false;
        emit accountTestInFlightChanged();
        emit accountTestFinished(
            false, QStringLiteral("Disconnected before the test finished."));
    }
}

void EngineController::setPollingEnabled(bool enabled)
{
    if (enabled == m_pollingEnabled)
    {
        return;
    }
    m_pollingEnabled = enabled;
    emit pollingEnabledChanged();

    if (enabled)
    {
        if (ConnectionState::Ready == m_connectionState)
        {
            startPolling();
        }
    }
    else
    {
        stopPolling();
        // The live chart is a poller too; leaving it running while the user
        // asked the client to stop polling would contradict the setting.
        m_marketStream->stop();
    }
}

void EngineController::setLowRatePolling(bool enabled)
{
    if (enabled == m_lowRatePolling)
    {
        return;
    }
    m_lowRatePolling = enabled;
    emit lowRatePollingChanged();

    // Re-arm the timers in place: active timers restart on the new interval,
    // stopped ones carry it into the next startPolling().
    applyPollIntervals();
}

void EngineController::setPaperMode(bool enabled)
{
    if (enabled == m_paperMode)
    {
        return;
    }
    m_paperMode = enabled;
    QSettings().setValue(QStringLiteral("ui/paperMode"), enabled);
    emit paperModeChanged();
}

void EngineController::setPaperProfile(const QString& profile)
{
    // Normalize instead of rejecting: the only way to reach this setter is
    // QML, and an unrecognized value must fail towards the gold profile
    // (which is a complete engine), never towards an unbuildable one.
    const QString normalized = (QStringLiteral("eth") == profile)
                                   ? QStringLiteral("eth")
                                   : QStringLiteral("gold");

    if (normalized == m_paperProfile)
    {
        return;
    }

    m_paperProfile = normalized;
    QSettings().setValue(QStringLiteral("ui/paperProfile"), normalized);
    emit paperProfileChanged();
}

void EngineController::setSocketTransport(bool enabled)
{
    for (RpcClient* client : { m_fast, m_rest, m_slow })
    {
        client->setForceSocketTransport(enabled);
    }
}

void EngineController::setRedUp(bool enabled)
{
    if (enabled == m_redUp)
    {
        return;
    }
    m_redUp = enabled;
    QSettings().setValue(QStringLiteral("ui/redUp"), enabled);
    emit redUpChanged();
}

void EngineController::setSpotHoldingsEnabled(bool enabled)
{
    if (enabled == m_spotHoldingsEnabled)
    {
        return;
    }
    m_spotHoldingsEnabled = enabled;
    QSettings().setValue(QStringLiteral("dashboard/spotHoldings"), enabled);
    emit spotHoldingsEnabledChanged();

    // Ask for a fresh snapshot right away so the table appears or clears
    // without waiting up to 30 s for the next account poll. pollAccount()
    // refuses to stack a second request while one is in flight.
    if (RpcClient::State::Ready == m_slow->state())
    {
        pollAccount();
    }
}

void EngineController::refreshAll()
{
    pollStatus();
    pollPositions();
    pollOrders();
    pollSignals();
    pollAccount();
    pollStrategies();
    pollRisk();
    pollGoldTrader();
    pollGtStatus();
    // Refresh the history too: Dashboard's Refresh and the ErrorBanner Retry
    // call only refreshAll(), and the trade-history headline is part of what
    // the operator expects "Refresh" to update on every controller (including
    // the paper controller, which no page polls for history).
    fetchTradeHistory();
}

void EngineController::applyPollIntervals()
{
    const auto apply = [this](QTimer& timer, int normalMs, int lowRateMs)
    {
        const int interval = m_lowRatePolling ? lowRateMs : normalMs;
        if (interval == timer.interval())
        {
            return;
        }
        const bool active = timer.isActive();
        timer.setInterval(interval);
        if (active)
        {
            // Explicit restart so a live timer lands on the new cadence
            // immediately instead of waiting out the old interval.
            timer.start();
        }
    };

    apply(m_statusTimer, kStatusIntervalMs, kLowRateStatusIntervalMs);
    apply(m_positionsTimer, kPositionsIntervalMs, kLowRatePositionsIntervalMs);
    apply(m_ordersTimer, kOrdersIntervalMs, kLowRateOrdersIntervalMs);
    // Signals stay at 10 s in both profiles; listed so a profile change is a
    // no-op for them instead of leaving their interval unset.
    apply(m_signalsTimer, kSignalsIntervalMs, kSignalsIntervalMs);
    apply(m_accountTimer, kAccountIntervalMs, kLowRateAccountIntervalMs);
    apply(m_strategiesTimer, kStrategiesIntervalMs, kLowRateStrategiesIntervalMs);
    apply(m_riskTimer, kRiskIntervalMs, kLowRateRiskIntervalMs);
    apply(m_goldTraderTimer, kGoldTraderIntervalMs, kLowRateGoldTraderIntervalMs);
    apply(m_gtStatusTimer, kGtStatusIntervalMs, kLowRateGtStatusIntervalMs);
}

int EngineController::pollIntervalMs(const QString& kind) const
{
    if (QStringLiteral("status") == kind)
    {
        return m_statusTimer.interval();
    }
    if (QStringLiteral("positions") == kind)
    {
        return m_positionsTimer.interval();
    }
    if (QStringLiteral("orders") == kind)
    {
        return m_ordersTimer.interval();
    }
    if (QStringLiteral("signals") == kind)
    {
        return m_signalsTimer.interval();
    }
    if (QStringLiteral("account") == kind)
    {
        return m_accountTimer.interval();
    }
    if (QStringLiteral("strategies") == kind)
    {
        return m_strategiesTimer.interval();
    }
    if (QStringLiteral("risk") == kind)
    {
        return m_riskTimer.interval();
    }
    if (QStringLiteral("goldTrader") == kind)
    {
        return m_goldTraderTimer.interval();
    }
    if (QStringLiteral("gtStatus") == kind)
    {
        return m_gtStatusTimer.interval();
    }
    return -1;
}

void EngineController::alignPolling()
{
    // Phase-lock the per-method timers. The live and simulated controllers
    // run the SAME cadence constants; restarting both in one event-loop turn
    // makes every later tick fire both controllers' same-kind polls together,
    // so the dashboard's two cards render snapshots taken at the same moment
    // instead of drifting apart by the difference in their start times.
    if (!m_pollingEnabled || ConnectionState::Ready != m_connectionState)
    {
        return;
    }

    for (QTimer *timer : { &m_statusTimer, &m_positionsTimer, &m_ordersTimer,
                           &m_signalsTimer, &m_accountTimer,
                           &m_strategiesTimer, &m_riskTimer,
                           &m_goldTraderTimer, &m_gtStatusTimer })
    {
        if (timer->isActive())
        {
            // restart() resets the phase while keeping the interval.
            timer->start();
        }
    }
}

void EngineController::startPolling()
{
    m_statusTimer.start();
    m_positionsTimer.start();
    m_ordersTimer.start();
    m_signalsTimer.start();
    m_accountTimer.start();
    m_strategiesTimer.start();
    m_riskTimer.start();
    m_goldTraderTimer.start();
    m_gtStatusTimer.start();

    // First paint should not wait for the first tick.
    refreshAll();
}

void EngineController::stopPolling()
{
    m_statusTimer.stop();
    m_positionsTimer.stop();
    m_ordersTimer.stop();
    m_signalsTimer.stop();
    m_accountTimer.stop();
    m_strategiesTimer.stop();
    m_riskTimer.stop();
    m_goldTraderTimer.stop();
    m_gtStatusTimer.stop();
}

bool EngineController::isInFlight(PollKind kind) const
{
    for (PollKind value : m_inFlight)
    {
        if (value == kind)
        {
            return true;
        }
    }
    return false;
}

void EngineController::pollStatus()
{
    if (RpcClient::State::Ready != m_fast->state() || isInFlight(PollKind::Status))
    {
        return;
    }
    const qint64 id = m_fast->call(methods::kGetStatus, QJsonObject{}, kStatusTimeoutMs);
    m_inFlight.insert(id, PollKind::Status);
}

void EngineController::pollPositions()
{
    if (RpcClient::State::Ready != m_rest->state() || isInFlight(PollKind::Positions))
    {
        return;
    }
    const qint64 id = m_rest->call(methods::kGetPositions, QJsonObject{}, kPositionsTimeoutMs);
    m_inFlight.insert(id, PollKind::Positions);
}

void EngineController::pollOrders()
{
    if (RpcClient::State::Ready != m_rest->state() || isInFlight(PollKind::Orders))
    {
        return;
    }
    const qint64 id = m_rest->call(methods::kGetOrders, QJsonObject{}, kOrdersTimeoutMs);
    m_inFlight.insert(id, PollKind::Orders);
}

void EngineController::closePosition(const QString& positionId, double quantity)
{
    // 1. Validate before touching the transport. An empty id would make the
    //    engine reject the call anyway, but failing here keeps the dashboard's
    //    status line specific and avoids a needless request.
    const QString trimmed = positionId.trimmed();
    if (trimmed.isEmpty())
    {
        emit closePositionFinished(false,
                                   QStringLiteral("Close failed: empty position id."));
        return;
    }

    // 2. One close at a time. The QML buttons disable themselves while this is
    //    true; the guard here also covers programmatic callers.
    if (isInFlight(PollKind::ClosePosition))
    {
        return;
    }

    // 3. The REST socket carries the write, same as get_positions/get_orders:
    //    the engine serialises REST calls on that path, so routing the close
    //    there cannot overtake the position snapshot the operator is looking at.
    if (RpcClient::State::Ready != m_rest->state())
    {
        emit closePositionFinished(
            false, QStringLiteral("Close failed: the control socket is not connected."));
        return;
    }

    // 4. A missing quantity means "close the whole position" on the engine
    //    side. Sending 0.0 would request a zero-volume partial close, so only
    //    a positive quantity is forwarded.
    QJsonObject params;
    params[QStringLiteral("position_id")] = trimmed;
    if (quantity > 0.0)
    {
        params[QStringLiteral("quantity")] = quantity;
    }

    const qint64 id =
        m_rest->call(methods::kClosePosition, params, kClosePositionTimeoutMs);
    m_inFlight.insert(id, PollKind::ClosePosition);
    emit closePositionInFlightChanged();
}

void EngineController::setExternalOrdersEnabled(bool enabled)
{
    // 1. The gate lives on the engine; without a ready fast socket there is
    //    nothing to write to. The property keeps its last known value, so the
    //    dashboard switch falls back to what the engine last reported.
    if (RpcClient::State::Ready != m_fast->state())
    {
        emit errorOccurred(
            QStringLiteral("External orders: the control socket is not connected."));
        return;
    }

    // 2. One write at a time. The dashboard disables the switch while this is
    //    true, so a double click cannot race two opposite requests and leave
    //    the property chasing replies out of order.
    if (isInFlight(PollKind::SetExternalOrders))
    {
        return;
    }

    // 3. The reply carries the engine's authoritative post-write value; the
    //    property is updated from it (see handleSuccess), never optimistically.
    QJsonObject params;
    params[QStringLiteral("enabled")] = enabled;
    const qint64 id = m_fast->call(methods::kSetExternalOrders, params,
                                   kSetExternalOrdersTimeoutMs);
    m_inFlight.insert(id, PollKind::SetExternalOrders);
    m_externalOrdersInFlight = true;
    emit externalOrdersInFlightChanged();
}

void EngineController::setAccountId(const QString& id)
{
    if (id == m_accountId)
    {
        return;
    }

    m_accountId = id;
    emit accountMetaChanged();
}

void EngineController::setAccountName(const QString& name)
{
    if (name == m_accountName)
    {
        return;
    }

    m_accountName = name;
    emit accountMetaChanged();
}

void EngineController::setAccountPort(int port)
{
    if (port == m_accountPort)
    {
        return;
    }

    m_accountPort = port;
    emit accountMetaChanged();
}

void EngineController::testAccount(const QString& apiKey,
                                   const QString& apiSecret,
                                   const QString& market)
{
    const QString key = apiKey.trimmed();
    const QString secret = apiSecret.trimmed();
    const QString target = market.trimmed();

    // 1. Local validation: fail fast with a specific message instead of a
    //    round trip for empty fields.
    if (key.isEmpty() || secret.isEmpty())
    {
        emit accountTestFinished(
            false, tr("Enter the API key and secret first."));
        return;
    }

    if (RpcClient::State::Ready != m_rest->state())
    {
        emit accountTestFinished(
            false, tr("The control socket is not connected."));
        return;
    }

    if (isInFlight(PollKind::TestAccount))
    {
        return;
    }

    // 2. One read-only probe at a time; the reply is routed by request id.
    QJsonObject params;
    params[QStringLiteral("apiKey")] = key;
    params[QStringLiteral("apiSecret")] = secret;
    params[QStringLiteral("market")] =
        target.isEmpty() ? QStringLiteral("cfd") : target;
    const qint64 id =
        m_rest->call(methods::kTestAccount, params, kTestAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::TestAccount);
    m_accountTestInFlight = true;
    emit accountTestInFlightChanged();
}

void EngineController::addHedgeOrder(const QString& id, double volume,
                                     const QString& note)
{
    // 1. Local validation: the engine would reject an empty id anyway, but
    //    failing here keeps the card's error line specific.
    const QString trimmed = id.trimmed();
    if (trimmed.isEmpty())
    {
        emit errorOccurred(
            QStringLiteral("Hedge: enter an order id or position id."));
        return;
    }

    // 2. Writes ride the REST socket, like close_position, so they cannot
    //    overtake the position snapshot the operator is looking at.
    if (RpcClient::State::Ready != m_rest->state())
    {
        emit errorOccurred(QStringLiteral(
            "Hedge: the control socket is not connected."));
        return;
    }
    if (isInFlight(PollKind::AddHedgeOrder)
        || isInFlight(PollKind::RemoveHedgeOrder))
    {
        return;
    }

    QJsonObject params;
    params[QStringLiteral("id")] = trimmed;
    if (volume > 0.0)
    {
        params[QStringLiteral("volume")] = volume;
    }
    const QString trimmedNote = note.trimmed();
    if (!trimmedNote.isEmpty())
    {
        params[QStringLiteral("note")] = trimmedNote;
    }

    const qint64 request =
        m_rest->call(methods::kAddHedgeOrder, params, kHedgeTimeoutMs);
    m_inFlight.insert(request, PollKind::AddHedgeOrder);
}

void EngineController::removeHedgeOrder(const QString& id)
{
    const QString trimmed = id.trimmed();
    if (trimmed.isEmpty())
    {
        emit errorOccurred(
            QStringLiteral("Hedge: enter the id to remove."));
        return;
    }
    if (RpcClient::State::Ready != m_rest->state())
    {
        emit errorOccurred(QStringLiteral(
            "Hedge: the control socket is not connected."));
        return;
    }
    if (isInFlight(PollKind::AddHedgeOrder)
        || isInFlight(PollKind::RemoveHedgeOrder))
    {
        return;
    }

    QJsonObject params;
    params[QStringLiteral("id")] = trimmed;
    const qint64 request =
        m_rest->call(methods::kRemoveHedgeOrder, params, kHedgeTimeoutMs);
    m_inFlight.insert(request, PollKind::RemoveHedgeOrder);
}

void EngineController::fetchHedgeOrders()
{
    if (RpcClient::State::Ready != m_fast->state()
        || isInFlight(PollKind::ListHedgeOrders))
    {
        return;
    }
    const qint64 request =
        m_fast->call(methods::kListHedgeOrders, QJsonObject{}, kHedgeTimeoutMs);
    m_inFlight.insert(request, PollKind::ListHedgeOrders);
}

void EngineController::pollSignals()
{
    if (RpcClient::State::Ready != m_fast->state() || isInFlight(PollKind::Signals))
    {
        return;
    }
    const qint64 id = m_fast->call(methods::kGetSignals, QJsonObject{}, kSignalsTimeoutMs);
    m_inFlight.insert(id, PollKind::Signals);
}

void EngineController::pollAccount()
{
    if (RpcClient::State::Ready != m_slow->state() || isInFlight(PollKind::Account))
    {
        return;
    }
    // The engine only builds the per-currency breakdown when asked, because
    // that path can issue public REST ticker calls while holding the shared
    // REST mutex. The dashboard switch decides whether to pay for it.
    QJsonObject params;
    params[QStringLiteral("include_spot_balances")] = m_spotHoldingsEnabled;

    const qint64 id = m_slow->call(methods::kGetAccount, params, kAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::Account);
}

void EngineController::fetchTradeHistory()
{
    loadTeamRoster();
    rebuildTeam();
    m_tradeHistoryRequested = true;
    if (RpcClient::State::Ready != m_rest->state())
    {
        return;
    }
    if (isInFlight(PollKind::TradeHistory)
        || isInFlight(PollKind::HistoryOlder))
    {
        // Coalesce: a timer, Refresh or window change that lands mid-request
        // must not be dropped; ask again once the pending reply is applied.
        m_historyDirty = true;
        return;
    }
    m_historyDirty = false;
    m_historyRequestFromMs = m_historyFromMs;
    m_historyRequestToMs = m_historyToMs;
    QJsonObject params;
    // A bounded window is fetched with both ends so the engine can return
    // every row inside it; without a filter the newest page is enough. A
    // half-open window (only one end set) is legal and is forwarded as-is.
    const bool ranged = (0 < m_historyFromMs) || (0 < m_historyToMs);
    if (0 < m_historyFromMs)
    {
        params[QStringLiteral("from_ms")] =
            static_cast<double>(m_historyFromMs);
    }
    if (0 < m_historyToMs)
    {
        params[QStringLiteral("to_ms")] = static_cast<double>(m_historyToMs);
    }
    m_historyRequestedLimit = ranged ? 1000 : 500;
    params[QStringLiteral("limit")] = m_historyRequestedLimit;
    const qint64 id =
        m_rest->call(methods::kGetTradeHistory, params, kAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::TradeHistory);
}

void EngineController::fetchStrategyPerformance()
{
    // ETH-only: the gold view is roster-driven and does not use aggregates.
    if (QStringLiteral("eth") != m_paperProfile
        || RpcClient::State::Ready != m_rest->state()
        || isInFlight(PollKind::StrategyPerformance))
    {
        return;
    }
    QJsonObject params;
    params[QStringLiteral("hours")] = 168; // seven days
    const qint64 id = m_rest->call(methods::kGetStrategyPerformance, params,
                                   kStrategyPerformanceTimeoutMs);
    m_inFlight.insert(id, PollKind::StrategyPerformance);
}

void EngineController::setStrategyTrading(const QString& strategyId,
                                          bool enabled)
{
    if (strategyId.trimmed().isEmpty()
        || RpcClient::State::Ready != m_rest->state()
        || isInFlight(PollKind::StrategyControl))
    {
        return;
    }
    QJsonObject params;
    params[QStringLiteral("strategy_id")] = strategyId.trimmed();
    params[QStringLiteral("enabled")] = enabled;
    const qint64 id = m_rest->call(methods::kSetStrategyTrading, params,
                                   kAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::StrategyControl);
}

void EngineController::setStrategyPaused(const QString& strategyId,
                                         bool paused)
{
    if (strategyId.trimmed().isEmpty()
        || RpcClient::State::Ready != m_rest->state()
        || isInFlight(PollKind::StrategyControl))
    {
        return;
    }
    QJsonObject params;
    params[QStringLiteral("strategy_id")] = strategyId.trimmed();
    const qint64 id = m_rest->call(
        paused ? methods::kPauseStrategy : methods::kResumeStrategy, params,
        kAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::StrategyControl);
}

void EngineController::fetchOlderTradeHistory()
{
    if (m_tradeHistory.isEmpty()
        || RpcClient::State::Ready != m_rest->state()
        || isInFlight(PollKind::HistoryOlder)
        || isInFlight(PollKind::TradeHistory))
    {
        return;
    }
    // The oldest fill currently shown anchors the next page: ask for rows
    // strictly before it so pages cannot overlap.
    qint64 oldestMs = 0;
    for (const QVariant& item : m_tradeHistory)
    {
        const qint64 ms = item.toMap()
                              .value(QStringLiteral("time_ms"))
                              .toLongLong();
        if (0 < ms && (0 == oldestMs || ms < oldestMs))
        {
            oldestMs = ms;
        }
    }
    if (0 >= oldestMs)
    {
        return;
    }

    QJsonObject params;
    params[QStringLiteral("limit")] = 500;
    params[QStringLiteral("to_ms")] = static_cast<double>(oldestMs - 1);
    // Keep the lower end of the selected window, otherwise "load older" would
    // walk past it and mix rows the filter promised to exclude.
    if (0 < m_historyFromMs)
    {
        params[QStringLiteral("from_ms")] =
            static_cast<double>(m_historyFromMs);
    }
    m_historyRequestFromMs = m_historyFromMs;
    m_historyRequestToMs = m_historyToMs;
    const qint64 id =
        m_rest->call(methods::kGetTradeHistory, params, kAccountTimeoutMs);
    m_inFlight.insert(id, PollKind::HistoryOlder);
}

QVariantList EngineController::mergedTradeHistory() const
{
    // Exit fills are the ones the engine tags with one of these prefixes
    // (2026-11-27 audit P1); every other fill opened a position.
    const auto isExitFill = [](const QString& orderId)
    {
        return isExitOrderId(orderId);
    };

    // 1. Group by venue position id. Fills recorded before the v2 schema have
    //    no id and can only be shown on their own.
    QVector<QPair<QString, QVariantList>> groups;
    QHash<QString, int> groupIndex;
    for (const QVariant& item : m_tradeHistory)
    {
        const QVariantMap row = item.toMap();
        // Non-filled (cancelled/rejected) rows are not round-trip legs. The
        // engine includes them in unbounded trade-history pages only so the
        // reconciliation can count them (trip_status "non_filled" or a fill
        // status other than "filled"). Folding one into a trip would invent a
        // strategy/manual class and P&L the server excludes from attribution
        // totals/by_day; bounded windows omit them entirely, so skipping here
        // also keeps client output independent of whether a window is set.
        const QString tripStatus =
            row.value(QStringLiteral("trip_status")).toString();
        const QString fillStatus =
            row.value(QStringLiteral("status")).toString();
        if (QStringLiteral("non_filled") == tripStatus
            || (!fillStatus.isEmpty()
                && QStringLiteral("filled") != fillStatus))
        {
            continue;
        }
        const QString orderId = row.value(QStringLiteral("order_id")).toString();
        // Pairing key priority:
        //   1. exchange_position_id — the venue id groups CFD and paper
        //      futures rows, including entries recorded before schema v4.
        //   2. position_id (v4) — live futures fills carry no venue id, so
        //      the engine-local id is the only stable round-trip key.
        //   3. the order id, for id-less legacy rows.
        const QString positionId =
            row.value(QStringLiteral("position_id")).toString();
        const QString venueId =
            row.value(QStringLiteral("exchange_position_id")).toString();
        if (orderId.isEmpty() && venueId.isEmpty() && positionId.isEmpty())
        {
            continue;
        }
        const QString key =
            !venueId.isEmpty()
                ? venueId
                : (!positionId.isEmpty()
                       ? positionId
                       : QStringLiteral("row:") + orderId);
        int at = groupIndex.value(key, -1);
        if (at < 0)
        {
            groups.append({ key, QVariantList{} });
            at = groups.size() - 1;
            groupIndex.insert(key, at);
        }
        // Annotate the leg so the expanded row can label entry vs exit
        // without re-deriving the prefix rule in QML.
        QVariantMap leg = row;
        leg[QStringLiteral("is_exit")] = isExitFill(orderId);
        groups[at].second.append(leg);
    }

    // 2. Fold each group into one order, legs oldest first.
    QVariantList orders;
    for (const auto& group : groups)
    {
        QVariantList legs = group.second;
        std::sort(legs.begin(), legs.end(),
                  [](const QVariant& a, const QVariant& b)
                  {
                      return a.toMap()
                                 .value(QStringLiteral("time_ms"))
                                 .toLongLong()
                          < b.toMap()
                                .value(QStringLiteral("time_ms"))
                                .toLongLong();
                  });

        // Older paper-futures closes carry no exit prefix (the venue used to
        // stamp every fill "paper-fut-N"), so infer the close from the side
        // sequence inside the venue-position group: the first non-exit leg
        // sets the direction and a later opposite-side leg is an exit.
        // Same-side legs are scale-ins, not exits. New rows are tagged by the
        // venue (paper_exit_fut-*); this keeps pre-fix history readable.
        QString entrySide;
        for (const QVariant& legValue : legs)
        {
            const QVariantMap leg = legValue.toMap();
            if (!leg.value(QStringLiteral("is_exit")).toBool())
            {
                entrySide = leg.value(QStringLiteral("side")).toString();
                break;
            }
        }
        if (!entrySide.isEmpty())
        {
            for (int i = 0; i < legs.size(); ++i)
            {
                QVariantMap leg = legs[i].toMap();
                if (!leg.value(QStringLiteral("is_exit")).toBool()
                    && leg.value(QStringLiteral("side")).toString()
                           != entrySide)
                {
                    leg[QStringLiteral("is_exit")] = true;
                }
                legs[i] = leg;
            }
        }

        // A lone untagged leg with a realised result is an orphan close whose
        // entry fell outside the fetched window/page (the recorder stamps pnl
        // only on closing fills). Without this it renders as a phantom open
        // trade in the close's direction.
        if (1 == legs.size())
        {
            QVariantMap leg = legs.first().toMap();
            if (!leg.value(QStringLiteral("is_exit")).toBool()
                && 0.0 != leg.value(QStringLiteral("pnl")).toDouble())
            {
                leg[QStringLiteral("is_exit")] = true;
                legs[0] = leg;
            }
        }

        QVariantMap entry;
        QVariantList exits;
        for (const QVariant& legValue : legs)
        {
            const QVariantMap leg = legValue.toMap();
            if (leg.value(QStringLiteral("is_exit")).toBool())
            {
                exits.append(leg);
            }
            else if (entry.isEmpty())
            {
                entry = leg;
            }
        }
        const bool orphanEntry = entry.isEmpty();
        if (orphanEntry)
        {
            // An orphan exit: the earliest leg is the display anchor for the
            // symbol/strategy fields, but its time, price and side must NOT
            // be presented as the entry's (2026-12-17: manual app trades
            // rendered Open time = Close time and the exit side/price as the
            // entry because this row was reused wholesale).
            entry = legs.first().toMap();
        }

        double fees = 0.0;
        for (const QVariant& legValue : legs)
        {
            fees += legValue.toMap().value(QStringLiteral("fees")).toDouble();
        }
        double exitPrice = 0.0;
        double pnl = 0.0;
        qint64 exitMs = 0;
        // Peak/trough floating PnL is recorded on the exit row(s). The final
        // close carries the position's full-lived values; a partial close
        // carries the running ones.
        QVariant mfeUsd;
        QVariant maeUsd;
        for (const QVariant& legValue : exits)
        {
            const QVariantMap leg = legValue.toMap();
            pnl += leg.value(QStringLiteral("pnl")).toDouble();
            exitPrice = leg.value(QStringLiteral("price")).toDouble();
            exitMs = leg.value(QStringLiteral("time_ms")).toLongLong();
            const QVariant legMfe = leg.value(QStringLiteral("mfe_usd"));
            if (legMfe.isValid() && !legMfe.isNull())
            {
                mfeUsd = legMfe;
            }
            const QVariant legMae = leg.value(QStringLiteral("mae_usd"));
            if (legMae.isValid() && !legMae.isNull())
            {
                maeUsd = legMae;
            }
        }

        // Quantity accounting: a partial reduce-only close is still an OPEN
        // round trip. Flipping the status to closed on the first exit would
        // hide the remaining lots (e.g. 4 of 10 closed) and fabricate a close
        // time for exposure that is still live.
        double entryQty = 0.0;
        double exitQty = 0.0;
        for (const QVariant& legValue : legs)
        {
            const QVariantMap leg = legValue.toMap();
            const double qty =
                leg.value(QStringLiteral("quantity")).toDouble();
            if (leg.value(QStringLiteral("is_exit")).toBool())
            {
                exitQty += qty;
            }
            else
            {
                entryQty += qty;
            }
        }
        const bool fullyClosed =
            !exits.isEmpty() && exitQty + 1e-9 >= entryQty;

        // An open round trip (no exit yet, or only a partial close) still
        // needs the running excursions from the positions poll so the history
        // view can show them before the trade finishes.
        if (!fullyClosed)
        {
            for (const QVariant& posValue : m_positionsRaw)
            {
                const QVariantMap position = posValue.toMap();
                if (position.value(QStringLiteral("exchange_position_id"))
                        .toString() == group.first)
                {
                    const QVariant posMfe =
                        position.value(QStringLiteral("mfe_usd"));
                    const QVariant posMae =
                        position.value(QStringLiteral("mae_usd"));
                    if (posMfe.isValid() && !posMfe.isNull())
                    {
                        mfeUsd = posMfe;
                    }
                    if (posMae.isValid() && !posMae.isNull())
                    {
                        maeUsd = posMae;
                    }
                    break;
                }
            }
        }

        const qint64 entryMs =
            orphanEntry
                ? 0
                : entry.value(QStringLiteral("time_ms")).toLongLong();
        QVariantMap order;
        order[QStringLiteral("key")] = group.first;
        order[QStringLiteral("symbol")] =
            entry.value(QStringLiteral("symbol"));
        order[QStringLiteral("side")] =
            orphanEntry ? QString() : entry.value(QStringLiteral("side"));
        order[QStringLiteral("quantity")] =
            entry.value(QStringLiteral("quantity"));
        order[QStringLiteral("entry_price")] =
            orphanEntry ? 0.0 : entry.value(QStringLiteral("price"));
        order[QStringLiteral("entry_time_ms")] = entryMs;
        order[QStringLiteral("exit_price")] = exitPrice;
        order[QStringLiteral("exit_time_ms")] = exitMs;
        // True when the entry leg was never recorded (a manual app trade or a
        // pre-window fill): the UI renders the missing entry fields as "—"
        // instead of echoing the close row.
        order[QStringLiteral("orphan")] = orphanEntry;
        // pnl stays the realised price PnL (gross) for the expanded exit leg;
        // the collapsed "Net PnL" column uses net_pnl, which subtracts both
        // legs' fees so the row reconciles with the Fees column (2026-12-13).
        order[QStringLiteral("pnl")] = pnl;
        order[QStringLiteral("gross_pnl")] = pnl;
        order[QStringLiteral("net_pnl")] = pnl - fees;
        order[QStringLiteral("fees")] = fees;
        // Contract size from the entry leg, so the client can show the
        // base-currency amount behind a contract quantity.
        order[QStringLiteral("quanto_multiplier")] =
            entry.value(QStringLiteral("quanto_multiplier"));
        // Only present when the engine measured the position; legacy rows
        // stay absent so the table can render a dash instead of 0.00.
        if (mfeUsd.isValid() && !mfeUsd.isNull())
        {
            order[QStringLiteral("mfe_usd")] = mfeUsd;
        }
        if (maeUsd.isValid() && !maeUsd.isNull())
        {
            order[QStringLiteral("mae_usd")] = maeUsd;
        }
        order[QStringLiteral("status")] =
            fullyClosed ? QStringLiteral("closed") : QStringLiteral("open");
        order[QStringLiteral("strategy")] =
            entry.value(QStringLiteral("strategy"));
        // The entry leg carries the leverage the position was opened with;
        // legacy rows have none and the UI renders a dash instead of 0x.
        order[QStringLiteral("leverage")] =
            entry.value(QStringLiteral("leverage"));
        order[QStringLiteral("client_order_id")] =
            entry.value(QStringLiteral("client_order_id"));
        order[QStringLiteral("sort_ms")] = fullyClosed ? exitMs : entryMs;
        // A fill from before the v2 schema has no venue id, so it cannot be
        // paired with its counterpart; the UI labels it instead of pretending
        // it is a complete round trip.
        order[QStringLiteral("unpaired")] =
            group.first.startsWith(QStringLiteral("row:"));
        order[QStringLiteral("legs")] = legs;
        // Requirement #27: prefer the engine's full-table classification
        // (repeated on every leg of the trip) over local prefix re-derivation.
        // An orphan leg whose entry is off-page keeps the server class too.
        const QString serverClass =
            entry.value(QStringLiteral("attribution_class")).toString();
        if (!serverClass.isEmpty())
        {
            order[QStringLiteral("attribution_class")] = serverClass;
            order[QStringLiteral("attribution_key")] =
                entry.value(QStringLiteral("attribution_key")).toString();
            order[QStringLiteral("attribution_family")] =
                entry.value(QStringLiteral("attribution_family")).toString();
            order[QStringLiteral("attribution_source")] =
                entry.value(QStringLiteral("attribution_source")).toString();
            order[QStringLiteral("attribution_ambiguous")] =
                entry.value(QStringLiteral("attribution_ambiguous")).toBool();
            order[QStringLiteral("manual")] =
                QStringLiteral("manual") == serverClass;
            if (entry.contains(QStringLiteral("trip_unpaired")))
            {
                order[QStringLiteral("unpaired")] =
                    entry.value(QStringLiteral("trip_unpaired")).toBool();
            }
        }
        else
        {
            // Older engine / hand-built rows: keep the legacy classifier and
            // expose the same fields so views read one vocabulary.
            order[QStringLiteral("manual")] = isManualRoundTrip(order);
            order[QStringLiteral("attribution_class")] =
                order.value(QStringLiteral("manual")).toBool()
                    ? QStringLiteral("manual")
                    : QStringLiteral("strategy");
            order[QStringLiteral("attribution_key")] = attributionKeyFor(order);
            order[QStringLiteral("attribution_ambiguous")] = false;
        }
        orders.append(order);
    }

    // 3. Newest first by the leg that defines the row (exit, else entry).
    std::sort(orders.begin(), orders.end(),
              [](const QVariant& a, const QVariant& b)
              {
                  return a.toMap()
                             .value(QStringLiteral("sort_ms"))
                             .toLongLong()
                      > b.toMap()
                            .value(QStringLiteral("sort_ms"))
                            .toLongLong();
              });
    return orders;
}

QVariantList EngineController::dailyPnl(const QVariantList& orders) const
{
    // One bucket per Beijing (UTC+8) calendar day:
    // 1. A `dateKey` supplied by the page is authoritative — OrdersPage and
    //    TradeHistoryDialog derive it from the same exit-else-entry timestamp
    //    the row is sorted by.
    // 2. Without one, derive the Beijing calendar day from that timestamp.
    //    The day rolls at 00:00 CST, matching the operator's calendar.
    // 3. A row with neither is dropped rather than folded into "today": an
    //    unknown time must not invent a P&L day.
    struct Bucket
    {
        int trades = 0; ///< Closed round trips.
        int open = 0;   ///< Still-open round trips; no realised P&L.
        int wins = 0;   ///< Closed round trips with net PnL (after fees) > 0.
        double net = 0.0;          ///< Overall realised net (strategy + manual).
        double fees = 0.0;
        double strategyNet = 0.0;  ///< Closed strategy round trips.
        double manualNet = 0.0;    ///< Closed operator manual orders.
        double ambiguousNet = 0.0; ///< Closed net of ambiguous trips.
        double openFees = 0.0;     ///< Fees of still-open trips that day.
        int strategyTrades = 0;
        int manualTrades = 0;
    };

    QHash<QString, Bucket> byDay;
    for (const QVariant& item : orders)
    {
        const QVariantMap row = item.toMap();
        QString day = row.value(QStringLiteral("dateKey")).toString();
        if (day.isEmpty())
        {
            qint64 when =
                row.value(QStringLiteral("exit_time_ms")).toLongLong();
            if (when <= 0)
            {
                when = row.value(QStringLiteral("entry_time_ms")).toLongLong();
            }
            if (when <= 0)
            {
                continue;
            }
            day = beijingDayKey(when);
        }

        Bucket& bucket = byDay[day];
        // Fees are real on every round trip, including one still open: the
        // entry leg was already charged. Net stays realised-only below.
        bucket.fees += row.value(QStringLiteral("fees")).toDouble();
        if (QStringLiteral("closed")
            != row.value(QStringLiteral("status")).toString())
        {
            bucket.open += 1;
            bucket.openFees += row.value(QStringLiteral("fees")).toDouble();
            continue;
        }
        const double fees = row.value(QStringLiteral("fees")).toDouble();
        const double pnl = row.value(QStringLiteral("pnl")).toDouble();
        // Prefer the merged row's net (pnl - both legs' fees); fall back for
        // callers that build rows by hand (tests) to the same arithmetic.
        const double net = row.contains(QStringLiteral("net_pnl"))
                               ? row.value(QStringLiteral("net_pnl")).toDouble()
                               : pnl - fees;
        bucket.trades += 1;
        bucket.net += net;
        // Split realised net by opening origin: manual app trades vs engine
        // strategies. `net` is always their sum (overall daily P&L).
        if (isManualRoundTrip(row))
        {
            bucket.manualNet += net;
            bucket.manualTrades += 1;
        }
        else
        {
            bucket.strategyNet += net;
            bucket.strategyTrades += 1;
        }
        if (net > 0.0)
        {
            bucket.wins += 1;
        }
        if (row.value(QStringLiteral("attribution_ambiguous")).toBool())
        {
            bucket.ambiguousNet += net;
        }
    }

    // Newest day first, matching the history table's order.
    QStringList days = byDay.keys();
    days.sort();
    std::reverse(days.begin(), days.end());

    QVariantList out;
    for (const QString& day : days)
    {
        const Bucket& bucket = byDay[day];
        QVariantMap row;
        row[QStringLiteral("dateKey")] = day;
        row[QStringLiteral("trades")] = bucket.trades;
        row[QStringLiteral("open")] = bucket.open;
        row[QStringLiteral("wins")] = bucket.wins;
        row[QStringLiteral("winRate")] =
            bucket.trades > 0
                ? static_cast<double>(bucket.wins) / static_cast<double>(bucket.trades)
                : 0.0;
        row[QStringLiteral("net")] = bucket.net;
        row[QStringLiteral("strategyNet")] = bucket.strategyNet;
        row[QStringLiteral("manualNet")] = bucket.manualNet;
        row[QStringLiteral("strategyTrades")] = bucket.strategyTrades;
        row[QStringLiteral("manualTrades")] = bucket.manualTrades;
        row[QStringLiteral("fees")] = bucket.fees;
        row[QStringLiteral("openFees")] = bucket.openFees;
        row[QStringLiteral("ambiguousNet")] = bucket.ambiguousNet;
        out.append(row);
    }
    return out;
}

QVariantMap
EngineController::attributionBreakdown(const QVariantList& orders) const
{
    // Requirement #27: per-strategy / per-manual-origin roll-up over the
    // merged rows the caller is showing. Closed trips only for the money
    // split; strategyNet + manualNet == net by construction.
    struct StrategyAcc
    {
        QString key;
        QString family;
        int trips = 0;
        double gross = 0.0;
        double fees = 0.0;
        double net = 0.0;
        bool ambiguous = false;
    };
    struct ManualAcc
    {
        QString source;
        int trips = 0;
        double gross = 0.0;
        double fees = 0.0;
        double net = 0.0;
    };

    int total = 0;
    int closed = 0;
    int open = 0;
    int ambiguousTrips = 0;
    double ambiguousNet = 0.0;
    double gross = 0.0;
    double fees = 0.0;
    double net = 0.0;
    double strategyNet = 0.0;
    double manualNet = 0.0;
    QMap<QString, StrategyAcc> byStrategy;
    QMap<QString, ManualAcc> byOrigin;

    for (const QVariant& item : orders)
    {
        const QVariantMap row = item.toMap();
        const double rowFees = row.value(QStringLiteral("fees")).toDouble();
        const double rowPnl = row.value(QStringLiteral("pnl")).toDouble();
        const double rowNet =
            row.contains(QStringLiteral("net_pnl"))
                ? row.value(QStringLiteral("net_pnl")).toDouble()
                : rowPnl - rowFees;
        const bool ambiguous =
            row.value(QStringLiteral("attribution_ambiguous")).toBool();
        ++total;
        if (ambiguous)
        {
            ++ambiguousTrips;
            ambiguousNet += rowNet;
        }
        if (QStringLiteral("closed")
            != row.value(QStringLiteral("status")).toString())
        {
            ++open;
            continue;
        }
        ++closed;
        gross += rowPnl;
        fees += rowFees;
        net += rowNet;
        if (isManualRoundTrip(row))
        {
            manualNet += rowNet;
            QString source = row.value(QStringLiteral("attribution_source")).toString();
            if (source.isEmpty())
            {
                source = QStringLiteral("manual");
            }
            ManualAcc& acc = byOrigin[source];
            acc.source = source;
            ++acc.trips;
            acc.gross += rowPnl;
            acc.fees += rowFees;
            acc.net += rowNet;
        }
        else
        {
            strategyNet += rowNet;
            QString key = row.value(QStringLiteral("attribution_key")).toString();
            if (key.isEmpty())
            {
                key = attributionKeyFor(row);
            }
            QString family = row.value(QStringLiteral("attribution_family")).toString();
            if (family.isEmpty())
            {
                family = attributionFamilyFor(key);
            }
            StrategyAcc& acc = byStrategy[key];
            acc.key = key;
            acc.family = family;
            ++acc.trips;
            acc.gross += rowPnl;
            acc.fees += rowFees;
            acc.net += rowNet;
            acc.ambiguous = acc.ambiguous || ambiguous;
        }
    }

    QVariantList strategyRows;
    for (const StrategyAcc& acc : byStrategy)
    {
        QVariantMap m;
        m[QStringLiteral("class")] = QStringLiteral("strategy");
        m[QStringLiteral("key")] = acc.key;
        m[QStringLiteral("family")] = acc.family;
        m[QStringLiteral("trips")] = acc.trips;
        m[QStringLiteral("gross")] = acc.gross;
        m[QStringLiteral("fees")] = acc.fees;
        m[QStringLiteral("net")] = acc.net;
        m[QStringLiteral("ambiguous")] = acc.ambiguous;
        strategyRows.append(m);
    }
    QVariantList originRows;
    for (const ManualAcc& acc : byOrigin)
    {
        QVariantMap m;
        m[QStringLiteral("source")] = acc.source;
        m[QStringLiteral("trips")] = acc.trips;
        m[QStringLiteral("gross")] = acc.gross;
        m[QStringLiteral("fees")] = acc.fees;
        m[QStringLiteral("net")] = acc.net;
        originRows.append(m);
    }

    QVariantMap ambiguous;
    ambiguous[QStringLiteral("trips")] = ambiguousTrips;
    ambiguous[QStringLiteral("net")] = ambiguousNet;

    // Integer cents prove the split reconciles to the cent: residual is the
    // rounding drift between net and strategyNet + manualNet.
    const qint64 centsNet = qRound64(net * 100.0);
    const qint64 centsStrategy = qRound64(strategyNet * 100.0);
    const qint64 centsManual = qRound64(manualNet * 100.0);
    QVariantMap cents;
    cents[QStringLiteral("net")] = centsNet;
    cents[QStringLiteral("strategyNet")] = centsStrategy;
    cents[QStringLiteral("manualNet")] = centsManual;
    cents[QStringLiteral("residual")] =
        centsNet - centsStrategy - centsManual;

    QVariantMap out;
    out[QStringLiteral("trips")] = total;
    out[QStringLiteral("closed")] = closed;
    out[QStringLiteral("open")] = open;
    out[QStringLiteral("gross")] = gross;
    out[QStringLiteral("fees")] = fees;
    out[QStringLiteral("net")] = net;
    out[QStringLiteral("strategyNet")] = strategyNet;
    out[QStringLiteral("manualNet")] = manualNet;
    out[QStringLiteral("byStrategy")] = strategyRows;
    out[QStringLiteral("manualOrigins")] = originRows;
    out[QStringLiteral("ambiguous")] = ambiguous;
    out[QStringLiteral("cents")] = cents;
    return out;
}

QString EngineController::strategyLabel(const QString& attribution,
                                        const QString& strategyId) const
{
    const QString tag = attribution.trimmed().isEmpty()
                            ? strategyId.trimmed() : attribution.trimmed();
    if (tag.isEmpty())
    {
        return QStringLiteral("—");
    }

    // 1. GT team fills: "xau_team:<member>:<seq>" — the member IS the
    //    strategy. The team parser in rebuildTeam uses the same shape.
    static const QString teamPrefix = QStringLiteral("xau_team:");
    static const QString ethTeamPrefix = QStringLiteral("eth_team:");
    const QString selectedPrefix = tag.startsWith(teamPrefix)
        ? teamPrefix
        : (tag.startsWith(ethTeamPrefix) ? ethTeamPrefix : QString());
    if (!selectedPrefix.isEmpty())
    {
        const QString rest = tag.mid(selectedPrefix.size());
        const int colon = rest.indexOf(QLatin1Char(':'));
        return colon > 0 ? rest.left(colon) : rest;
    }

    // 2. XAU pack fills: "xau_pack:<strategy>:<seq>" on the simulated venue
    //    and "xau_pack:<strategy>:real:<seq>" on its real mirror.
    static const QString packPrefix = QStringLiteral("xau_pack:");
    if (tag.startsWith(packPrefix))
    {
        const QString rest = tag.mid(packPrefix.size());
        const int colon = rest.indexOf(QLatin1Char(':'));
        return colon > 0 ? rest.left(colon) : rest;
    }

    // 3. A mirror record written before the engine carried display
    //    attribution: the tag names the mirror, not the strategy, so say so
    //    instead of showing an opaque id.
    static const QString mirrorPrefix = QStringLiteral("sim_mirror:");
    if (tag.startsWith(mirrorPrefix))
    {
        return tr("SIM mirror");
    }

    // 4. Client order ids are not strategy names. A position restored from a
    //    legacy paper state file has no attribution and carries the entry
    //    order's id ("signalag-..." / "close_..." / "paper_exit_...").
    //    Showing it reads as gibberish; label it honestly instead.
    if (tag.startsWith(QStringLiteral("signalag-"))
        || tag.startsWith(QStringLiteral("close_"))
        || tag.startsWith(QStringLiteral("paper_exit_")))
    {
        return tr("Unattributed");
    }

    // 5. Engine strategies: strip the symbol suffix for display
    //    ("eth_momentum_scalper_ETH_USDT" -> "eth_momentum_scalper"). The
    //    symbol is uppercase, so a lowercase name suffix (e.g. "_v2") is
    //    never eaten.
    static const QRegularExpression symbolSuffix(
        QStringLiteral("_[A-Z0-9]+(?:_[A-Z0-9]+)?$"));
    QString label = tag;
    label.remove(symbolSuffix);
    return label.isEmpty() ? tag : label;
}

void EngineController::setHistoryDate(const QString& day)
{
    const QString normalized = day.trimmed();
    if (normalized.isEmpty())
    {
        setHistoryRange(0, 0);
        return;
    }
    const QDate parsed =
        QDate::fromString(normalized, QStringLiteral("yyyy-MM-dd"));
    if (!parsed.isValid())
    {
        // Malformed input is ignored: an invalid day must not silently show
        // every row while the picker claims a filter.
        return;
    }
    // 1. The day picker speaks in Beijing days: anchor at 00:00 CST, the
    //    calendar the operator reads.
    // 2. End at the last millisecond of the day so the window is inclusive.
    const QDateTime start(parsed, QTime(0, 0), beijingZone());
    setHistoryRange(static_cast<double>(start.toMSecsSinceEpoch()),
                    static_cast<double>(start.addDays(1).toMSecsSinceEpoch()
                                        - 1));
}

void EngineController::setHistoryRange(double fromMs, double toMs)
{
    qint64 from = static_cast<qint64>(fromMs);
    qint64 to = static_cast<qint64>(toMs);
    // Negative values are as meaningless as "before the epoch"; normalise
    // them to "unbounded" so a picker bug cannot filter everything away.
    if (0 >= from)
    {
        from = 0;
    }
    if (0 >= to)
    {
        to = 0;
    }
    // 1. A picker may emit the two ends in either order (the trader picks the
    //    end first often enough); swap instead of returning an empty window.
    if (0 < from && 0 < to && from > to)
    {
        std::swap(from, to);
    }
    if (from == m_historyFromMs && to == m_historyToMs)
    {
        return;
    }
    m_historyFromMs = from;
    m_historyToMs = to;

    // 2. Keep `historyDate` derived, never independent: the day picker and the
    //    "showing orders on <day>" summary only speak of whole Beijing days —
    //    the same boundary `setHistoryDate` requests.
    QString day;
    if (0 < from && 0 < to)
    {
        const QDateTime start =
            QDateTime::fromMSecsSinceEpoch(from, beijingZone());
        const QDateTime end =
            QDateTime::fromMSecsSinceEpoch(to, beijingZone());
        if (start.date() == end.date()
            && QTime(0, 0) == start.time()
            && QTime(23, 59, 59, 999) == end.time())
        {
            day = start.date().toString(QStringLiteral("yyyy-MM-dd"));
        }
    }
    if (day != m_historyDate)
    {
        m_historyDate = day;
        emit historyDateChanged();
    }

    m_historyDirty = true;
    emit historyRangeChanged();
    fetchTradeHistory();
}

void EngineController::setHistoryQuickRange(int days)
{
    if (days <= 0)
    {
        setHistoryRange(0, 0);
        return;
    }
    // One-click windows count Beijing (UTC+8) days ending today: "Today"
    // starts at 00:00 CST, the calendar the operator reads. The upper side
    // stays unbounded so the current moment is always included.
    const QDate today =
        QDateTime::currentDateTimeUtc().toTimeZone(beijingZone()).date();
    const QDateTime start(today.addDays(-(days - 1)), QTime(0, 0),
                          beijingZone());
    setHistoryRange(static_cast<double>(start.toMSecsSinceEpoch()), 0);
}

int EngineController::historyQuickRangeDays() const
{
    // 0 = no window ("All"), -1 = a custom window, otherwise the number of
    // Beijing (UTC+8) days the quick-range button covers.
    if (m_historyFromMs <= 0 && m_historyToMs <= 0)
    {
        return 0;
    }
    if (m_historyFromMs <= 0 || m_historyToMs > 0)
    {
        // Any bounded upper end or open lower end is a custom window, not a
        // quick button.
        return -1;
    }
    const QDate today =
        QDateTime::currentDateTimeUtc().toTimeZone(beijingZone()).date();
    constexpr int kWindows[] = { 1, 7, 30 };
    for (const int window : kWindows)
    {
        const QDateTime start(today.addDays(-(window - 1)), QTime(0, 0),
                              beijingZone());
        if (m_historyFromMs == start.toMSecsSinceEpoch())
        {
            return window;
        }
    }
    return -1;
}

void EngineController::fetchMarket(const QString& symbol)
{
    if (RpcClient::State::Ready != m_rest->state() || symbol.isEmpty())
    {
        return;
    }

    // The engine reads named parameters for this method only.
    QJsonObject params;
    params[QStringLiteral("symbol")] = symbol;
    params[QStringLiteral("book_levels")] = 5;

    const qint64 id = m_rest->call(methods::kGetMarket, params, kMarketTimeoutMs);
    m_inFlight.insert(id, PollKind::Market);
}

void EngineController::pollStrategies()
{
    if (RpcClient::State::Ready != m_fast->state()
        || isInFlight(PollKind::Strategies))
    {
        return;
    }
    // The result is a top-level array; it arrives through
    // RpcClient::callSucceededArray, not handleSuccess.
    const qint64 id = m_fast->call(methods::kListStrategies, QJsonObject{},
                                   kStrategiesTimeoutMs);
    m_inFlight.insert(id, PollKind::Strategies);
}

void EngineController::pollRisk()
{
    if (RpcClient::State::Ready != m_fast->state() || isInFlight(PollKind::Risk))
    {
        return;
    }
    const qint64 id = m_fast->call(methods::kGetRisk, QJsonObject{},
                                   kRiskTimeoutMs);
    m_inFlight.insert(id, PollKind::Risk);
}

void EngineController::pollGoldTrader()
{
    if (RpcClient::State::Ready != m_fast->state() || isInFlight(PollKind::GoldTrader))
    {
        return;
    }
    const qint64 id = m_fast->call(methods::kGetGoldTrader, QJsonObject{},
                                   kRiskTimeoutMs);
    m_inFlight.insert(id, PollKind::GoldTrader);
}

void EngineController::pollGtStatus()
{
    if (RpcClient::State::Ready != m_fast->state() || isInFlight(PollKind::GtStatus))
    {
        return;
    }
    const qint64 id = m_fast->call(methods::kGetGtStatus, QJsonObject{},
                                   kRiskTimeoutMs);
    m_inFlight.insert(id, PollKind::GtStatus);
}

void EngineController::issueStrategyParams(const QString& strategyId)
{
    if (RpcClient::State::Ready != m_fast->state() || strategyId.isEmpty())
    {
        return;
    }
    QJsonObject params;
    params[QStringLiteral("strategy_id")] = strategyId;

    const qint64 id = m_fast->call(methods::kGetStrategyParams, params,
                                   kParamsTimeoutMs);
    m_inFlight.insert(id, PollKind::StrategyParams);
    m_paramsRequests.insert(id, strategyId);
}

void EngineController::selectStrategy(const QString& strategyId)
{
    // 1. Selection is a string id, never a model index: a model reset caused
    //    by a config reload must not silently point at a different trader.
    m_selectedStrategyId = strategyId;
    emit selectedStrategyChanged();

    // 2. Clearing the selection also clears the parameter panel.
    if (strategyId.isEmpty())
    {
        m_strategyParamsModel->clear();
        return;
    }

    // 3. Mark the panel as loading. If a request for a previous id is still
    //    in flight this leaves it pending; maybeReissueParams() re-issues for
    //    the new selection when that reply lands.
    m_strategyParamsModel->setPending(strategyId);
    if (isInFlight(PollKind::StrategyParams))
    {
        return;
    }
    issueStrategyParams(strategyId);
}

QVariantMap EngineController::selectedStrategy() const
{
    if (m_selectedStrategyId.isEmpty())
    {
        return {};
    }
    for (const QJsonValue& value : m_strategiesRaw)
    {
        const QJsonObject row = value.toObject();
        if (row.value(QStringLiteral("id")).toString() == m_selectedStrategyId)
        {
            return row.toVariantMap();
        }
    }
    return {};
}

void EngineController::handleSuccess(qint64 id, const QJsonObject& result)
{
    auto it = m_inFlight.find(id);
    if (it == m_inFlight.end())
    {
        return;
    }
    const PollKind kind = it.value();
    m_inFlight.erase(it);

    // A transport-level success is the only proof of freshness. Record it
    // before the payload switch so every kind (including the ones whose
    // payload is ignored) updates its age and clears its own old error.
    markFresh(kind);

    switch (kind)
    {
    case PollKind::Status:
    {
        // 1. Scalars first; every one of these is always present.
        m_engineVersion = result.value(QStringLiteral("version")).toString();
        m_engineUptimeSec = result.value(QStringLiteral("uptime_sec")).toDouble();
        m_network = result.value(QStringLiteral("network")).toString();
        m_mode = result.value(QStringLiteral("mode")).toString(
            QStringLiteral("live"));
        m_simulated = result.value(QStringLiteral("simulated")).toBool();
        m_paperStatus = result.value(QStringLiteral("paper"))
                            .toObject()
                            .toVariantMap();
        m_tradingHalted = result.value(QStringLiteral("trading_halted")).toBool();
        // The gate is a plain boolean on every engine build that serves
        // get_status; the default keeps an older engine's absent field at the
        // fail-safe value (disabled) instead of inventing an enabled one.
        m_externalOrdersEnabled =
            result.value(QStringLiteral("external_orders_enabled")).toBool(false);
        m_activeMarket = result.value(QStringLiteral("active_market")).toString();
        m_openPositions = result.value(QStringLiteral("open_positions")).toInt();
        m_strategiesRunning = result.value(QStringLiteral("strategies_running")).toInt();
        m_strategiesTotal = result.value(QStringLiteral("strategies_total")).toInt();

        // 2. Symbol list, de-duplicated and sorted for a stable picker.
        QStringList list;
        const QJsonArray symbols = result.value(QStringLiteral("symbols")).toArray();
        for (const QJsonValue& value : symbols)
        {
            const QString symbol = value.toString();
            if (!symbol.isEmpty() && !list.contains(symbol))
            {
                list << symbol;
            }
        }
        list.sort();
        m_symbols = list;

        rebuildTeam();
        emit statusChanged();
        break;
    }
    case PollKind::TradeHistory:
    {
        if (m_historyRequestFromMs != m_historyFromMs
            || m_historyRequestToMs != m_historyToMs)
        {
            // The reply belongs to a window the operator already left. Drop
            // it and ask for the current window instead of publishing totals
            // that disagree with the filter row.
            m_historyDirty = true;
            fetchTradeHistory();
            break;
        }
        const QVariantList fresh =
            result.value(QStringLiteral("rows")).toArray().toVariantList();
        m_tradeHistorySummary = result.value(QStringLiteral("summary"))
                                    .toObject()
                                    .toVariantMap();
        // Requirement #27: full-scope account attribution + reconciliation
        // from the engine (independent of the 500-row page / local filters).
        m_accountAttribution = result.value(QStringLiteral("attribution"))
                                   .toObject()
                                   .toVariantMap();
        m_historyHasMore = fresh.size() >= m_historyRequestedLimit;
        // A head refresh in the SAME window must not throw away pages loaded
        // with "Load older": keep every loaded row strictly older than the
        // fresh head (by timestamp) that the head does not contain.
        if (m_historyAppliedFromMs == m_historyFromMs
            && m_historyAppliedToMs == m_historyToMs
            && m_tradeHistory.size() > fresh.size())
        {
            qint64 oldestFresh = 0;
            QSet<QString> seenFresh;
            for (const QVariant& item : fresh)
            {
                const QVariantMap row = item.toMap();
                const qint64 ms =
                    row.value(QStringLiteral("time_ms")).toLongLong();
                if (ms > 0 && (0 == oldestFresh || ms < oldestFresh))
                {
                    oldestFresh = ms;
                }
                seenFresh.insert(
                    row.value(QStringLiteral("order_id")).toString());
            }
            if (oldestFresh > 0)
            {
                QVariantList merged = fresh;
                for (const QVariant& item : m_tradeHistory)
                {
                    const QVariantMap row = item.toMap();
                    const qint64 ms =
                        row.value(QStringLiteral("time_ms")).toLongLong();
                    const QString orderId =
                        row.value(QStringLiteral("order_id")).toString();
                    if (ms > 0 && ms < oldestFresh
                        && !seenFresh.contains(orderId))
                    {
                        seenFresh.insert(orderId);
                        merged.append(item);
                    }
                }
                m_tradeHistory = merged;
            }
            else
            {
                m_tradeHistory = fresh;
            }
        }
        else
        {
            m_tradeHistory = fresh;
        }
        m_historyAppliedFromMs = m_historyFromMs;
        m_historyAppliedToMs = m_historyToMs;
        if (0 >= m_historyFromMs && 0 >= m_historyToMs)
        {
            // Only an unfiltered answer can teach the picker its day list; a
            // ranged reply would collapse the choices to the selected window.
            QStringList days;
            for (const QVariant& row : m_tradeHistory)
            {
                const qint64 ms =
                    row.toMap().value(QStringLiteral("time_ms")).toLongLong();
                if (ms <= 0)
                {
                    continue;
                }
                // The picker lists Beijing days, matching the window
                // `setHistoryDate` will request for the chosen entry.
                const QString day = beijingDayKey(ms);
                if (!day.isEmpty() && !days.contains(day))
                {
                    days << day;
                }
            }
            days.sort();
            std::reverse(days.begin(), days.end());
            if (days != m_historyDates)
            {
                m_historyDates = days;
                emit historyDatesChanged();
            }
        }
        rebuildTeam();
        emit tradeHistoryChanged();
        if (m_historyDirty)
        {
            // A refresh or window change arrived while this request was in
            // flight; honour it now that the old reply has landed.
            m_historyDirty = false;
            fetchTradeHistory();
        }
        break;
    }
    case PollKind::HistoryOlder:
    {
        if (m_historyRequestFromMs != m_historyFromMs
            || m_historyRequestToMs != m_historyToMs)
        {
            // The window changed while the older page was in flight; drop it
            // and refresh the current window from its head.
            m_historyDirty = true;
            fetchTradeHistory();
            break;
        }
        // Append, never replace: the anchor row is already on screen. A
        // defensive id check keeps an overlapping page from duplicating rows.
        QSet<QString> seen;
        for (const QVariant& item : m_tradeHistory)
        {
            seen.insert(item.toMap().value(QStringLiteral("order_id")).toString());
        }
        const QVariantList page =
            result.value(QStringLiteral("rows")).toArray().toVariantList();
        QVariantList merged = m_tradeHistory;
        for (const QVariant& item : page)
        {
            const QString orderId =
                item.toMap().value(QStringLiteral("order_id")).toString();
            if (orderId.isEmpty() || seen.contains(orderId))
            {
                continue;
            }
            seen.insert(orderId);
            merged.append(item);
        }
        m_tradeHistory = merged;
        m_historyHasMore = page.size() >= 500;
        emit tradeHistoryChanged();
        if (m_historyDirty)
        {
            m_historyDirty = false;
            fetchTradeHistory();
        }
        break;
    }
    case PollKind::Positions:
    {
        m_positionsModel->setRows(result.value(QStringLiteral("positions")).toArray());
        m_positionsRaw = result.value(QStringLiteral("positions"))
                             .toArray()
                             .toVariantList();

        // Totals row. Summing in QML is impossible (the model exposes roles
        // only through delegates), and the positions page needs one honest
        // aggregate instead of a per-row mental addition.
        double notional = 0.0;
        double unrealised = 0.0;
        for (const QVariant& row : m_positionsRaw)
        {
            const QVariantMap position = row.toMap();
            notional += position.value(QStringLiteral("notional_value")).toDouble();
            unrealised +=
                position.value(QStringLiteral("unrealized_pnl")).toDouble();
        }
        m_positionsNotional = notional;
        m_positionsUnrealised = unrealised;
        emit positionsSummaryChanged();

        rebuildTeam();
        break;
    }
    case PollKind::ClosePosition:
    {
        // The engine answers with the OrderResponse it synthesized for the
        // close; its order_id is the engine position id on the CFD path. The
        // request entry is already erased above, so the in-flight flag is
        // false by the time these signals reach QML.
        const QString orderId =
            result.value(QStringLiteral("order_id")).toString();
        emit closePositionInFlightChanged();
        emit closePositionFinished(
            true, QStringLiteral("Close submitted: ") + orderId);
        // Do not wait for the next timer tick: the operator must see the row
        // disappear and the close fill appear immediately.
        pollPositions();
        pollOrders();
        break;
    }
    case PollKind::SetExternalOrders:
    {
        // The engine answers with the authoritative flag value. Taking it
        // from the reply (instead of assuming the requested one) keeps the
        // dashboard switch exactly in step with what the engine enforces,
        // even if a future engine normalises the request.
        m_externalOrdersInFlight = false;
        m_externalOrdersEnabled = result
            .value(QStringLiteral("external_orders_enabled"))
            .toBool(m_externalOrdersEnabled);
        emit externalOrdersInFlightChanged();
        emit statusChanged();
        break;
    }
    case PollKind::TestAccount:
    {
        m_accountTestInFlight = false;
        emit accountTestInFlightChanged();

        if (!result.value(QStringLiteral("ok")).toBool(false))
        {
            QString error = result.value(QStringLiteral("error")).toString();

            if (error.isEmpty())
            {
                error = tr("Account test failed.");
            }

            emit accountTestFinished(false, error);
            break;
        }

        const QString market =
            result.value(QStringLiteral("market")).toString().toUpper();
        const QString currency =
            result.value(QStringLiteral("currency")).toString(
                QStringLiteral("USD"));
        const double equity =
            result.value(QStringLiteral("equity")).toDouble();
        emit accountTestFinished(
            true, tr("%1 OK · equity %2 %3")
                      .arg(market)
                      .arg(equity, 0, 'f', 2)
                      .arg(currency));
        break;
    }
    case PollKind::ListHedgeOrders:
    case PollKind::AddHedgeOrder:
    case PollKind::RemoveHedgeOrder:
    {
        // Every reply carries the authoritative registry snapshot.
        m_hedgeOrders = result.value(QStringLiteral("hedges"))
                            .toArray()
                            .toVariantList();
        emit hedgeOrdersChanged();
        if (PollKind::ListHedgeOrders != kind)
        {
            // A registration changes a position's origin (HEDGE badge).
            pollPositions();
        }
        break;
    }
    case PollKind::Orders:
        m_ordersModel->setRows(result.value(QStringLiteral("activeOrders")).toArray());
        m_reportsModel->setRows(result.value(QStringLiteral("recentReports")).toArray());
        break;
    case PollKind::Signals:
    {
        m_signalsModel->setRows(result.value(QStringLiteral("signals")).toArray());

        // The board publishes an aggregator consensus beside the per-source
        // rows; it used to be dropped on the floor. Keep it so the page can
        // pin one authoritative summary above the cards.
        const QVariantMap aggregate =
            result.value(QStringLiteral("aggregate")).toObject().toVariantMap();
        if (aggregate != m_signalAggregate)
        {
            m_signalAggregate = aggregate;
            emit signalAggregateChanged();
        }
        break;
    }
    case PollKind::Account:
        m_accountModel->setFromJson(result);
        m_paperLedger =
            result.value(QStringLiteral("paper_ledger")).toObject().toVariantMap();
        emit paperLedgerChanged();
        break;
    case PollKind::Market:
        // In-band logical failures arrive inside a successful result. They
        // are not transport failures, so mark them as a market-kind error
        // (the next successful market reply clears it).
        if (result.contains(QStringLiteral("error")))
        {
            const QString text =
                result.value(QStringLiteral("error")).toString();
            m_kindErrors[static_cast<int>(PollKind::Market)] = text;
            m_kindErrorMs[static_cast<int>(PollKind::Market)] =
                QDateTime::currentMSecsSinceEpoch();
            recomputeLastError();
            emit errorOccurred(text);
            break;
        }
        emit marketReceived(result.toVariantMap());
        break;
    case PollKind::Strategies:
        // list_strategies normally arrives as a top-level array through
        // handleArraySuccess(). If the engine ever answers with an object,
        // keep the last known list instead of clearing the page.
        break;
    case PollKind::StrategyPerformance:
        // Array-shaped as well; see handleArraySuccess().
        break;
    case PollKind::StrategyControl:
        // Array-shaped (the engine echoes the refreshed strategies list).
        break;
    case PollKind::Risk:
        m_riskModel->setFromJson(result);
        break;
    case PollKind::GoldTrader:
        m_goldTrader = result.toVariantMap();
        emit goldTraderChanged();
        break;
    case PollKind::GtStatus:
        m_gtStatus = result.toVariantMap();
        emit gtStatusChanged();
        break;
    case PollKind::StrategyParams:
    {
        // The reply never echoes the strategy id, so the request table is the
        // only attribution. A reply for an instance the user already left is
        // dropped inside setFromJson.
        const QString strategyId = m_paramsRequests.take(id);
        if (strategyId == m_selectedStrategyId)
        {
            m_strategyParamsModel->setFromJson(strategyId, result);
        }
        // A deferred selection (A in flight while B was clicked) issues B now.
        maybeReissueParams();
        break;
    }
    }
}

void EngineController::loadTeamRoster()
{
    // The GT runner's team JSON is the only place the configured member list
    // exists; the engine knows only client_order_id attribution. An absent
    // file is not an error — the page falls back to attributed rows. The env
    // override keeps other machines from needing this specific path.
    QString path = qEnvironmentVariable("GT_TEAM_CONFIG");
    // ETH mode pairs with the ETH GT roster (team.eth.paper.json); the gold
    // roster would show CFD members that can never be attributed on ETH.
    // A missing ETH roster falls back to the C++ strategy table.
    const bool wantEthRoster = QStringLiteral("eth") == m_paperProfile;
    if (path.isEmpty() && wantEthRoster)
    {
        path = qEnvironmentVariable("PULSE_ETH_TEAM_CONFIG");
        if (path.isEmpty())
        {
            QDir dir(QCoreApplication::applicationDirPath());
            for (int depth = 0; depth < 8; ++depth)
            {
                const QString candidate = dir.filePath(
                    QStringLiteral("gt/config/team.eth.paper.json"));
                if (QFileInfo::exists(candidate))
                {
                    path = candidate;
                    break;
                }
                if (!dir.cdUp())
                {
                    break;
                }
            }
        }
    }
    if (path.isEmpty())
    {
        path = QDir::homePath()
            + QStringLiteral(
                "/1_Code/11_gold-trader-mind/config/team.paper.json");
    }
    const bool ethRoster = wantEthRoster
        && path.endsWith(QStringLiteral("team.eth.paper.json"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        m_teamRoster.clear();
        m_ethGtRoster = false;
        return;
    }
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    const QJsonObject root = document.object();
    QVariantList roster;

    // The `team` block is the leader: it allocates capital and owns team
    // risk but never trades. Show it first with no budget/risk; the QML
    // renders those columns as dashes and the totals as the team's.
    const QJsonObject team = root.value(QStringLiteral("team")).toObject();
    const QString teamName = team.value(QStringLiteral("name")).toString();
    if (!teamName.isEmpty())
    {
        QVariantMap leader;
        leader[QStringLiteral("member")] = teamName;
        leader[QStringLiteral("role")] = QStringLiteral("leader");
        leader[QStringLiteral("budget")] = 0.0;
        leader[QStringLiteral("risk_per_trade")] = 0.0;
        leader[QStringLiteral("priority")] = -1;
        leader[QStringLiteral("strategy")] =
            QStringLiteral("app.team.leader:TEAM");
        leader[QStringLiteral("description")] = tr(
            "Leader: capital allocation, conflict arbitration and team-level "
            "risk; does not trade.");
        leader[QStringLiteral("summary")] =
            leader.value(QStringLiteral("description"));
        leader[QStringLiteral("details")] = tr(
            "The leader owns the team budget, arbitrates same-symbol "
            "conflicts, enforces the daily-loss, peak-drawdown and kill "
            "brakes, and attributes every fill to a member. It never places "
            "an order of its own.");
        leader[QStringLiteral("indicators")] = QStringList{};
        // Team envelope from the roster's `team` block: the guard/kill
        // budgets GT actually enforces. Exposed on the leader row so the Team
        // page can show them without a second config read.
        leader[QStringLiteral("capital_usdt")] =
            team.value(QStringLiteral("capital_usdt")).toDouble();
        leader[QStringLiteral("daily_loss_usdt")] =
            team.value(QStringLiteral("daily_loss_usdt")).toDouble();
        leader[QStringLiteral("max_drawdown_usdt")] =
            team.value(QStringLiteral("max_drawdown_usdt")).toDouble();
        leader[QStringLiteral("kill_usdt")] =
            team.value(QStringLiteral("kill_usdt")).toDouble();
        leader[QStringLiteral("max_open_positions")] =
            team.value(QStringLiteral("max_open_positions")).toInt();
        leader[QStringLiteral("leverage")] =
            team.value(QStringLiteral("leverage")).toDouble();
        leader[QStringLiteral("reserve_pct")] =
            team.value(QStringLiteral("reserve_pct")).toDouble();
        leader[QStringLiteral("allocation_mode")] =
            team.value(QStringLiteral("allocation_mode")).toString();
        roster.append(leader);
    }

    const QJsonArray members =
        root.value(QStringLiteral("members")).toArray();
    for (const QJsonValue& value : members)
    {
        const QJsonObject entry = value.toObject();
        if (!entry.value(QStringLiteral("enabled")).toBool(true))
        {
            continue;
        }
        const QString name = entry.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
        {
            continue;
        }
        QVariantMap row;
        row[QStringLiteral("member")] = name;
        row[QStringLiteral("role")] = QStringLiteral("member");
        row[QStringLiteral("budget")] =
            entry.value(QStringLiteral("budget_usdt")).toDouble();
        row[QStringLiteral("risk_per_trade")] =
            entry.value(QStringLiteral("risk_per_trade_usdt")).toDouble();
        row[QStringLiteral("priority")] =
            entry.value(QStringLiteral("priority")).toInt(100);
        row[QStringLiteral("max_open_positions")] =
            entry.value(QStringLiteral("max_open_positions")).toInt();
        row[QStringLiteral("weight")] =
            entry.value(QStringLiteral("weight")).toDouble();
        row[QStringLiteral("strategy")] =
            entry.value(QStringLiteral("strategy")).toString();
        row[QStringLiteral("description")] =
            entry.value(QStringLiteral("description")).toString();
        row[QStringLiteral("summary")] =
            entry.value(QStringLiteral("summary")).toString();
        row[QStringLiteral("details")] =
            entry.value(QStringLiteral("details")).toString();
        QStringList indicators;
        for (const QJsonValue& indicator :
             entry.value(QStringLiteral("indicators")).toArray())
        {
            if (indicator.isString())
            {
                indicators.append(indicator.toString());
            }
        }
        row[QStringLiteral("indicators")] = indicators;
        roster.append(row);
    }
    m_teamRoster = roster;
    m_ethGtRoster = ethRoster;
}

void EngineController::rebuildTeam()
{
    // ETH mode has no GT roster: the team is the engine's own eth_* pack.
    // Branch before the XAU roster merge so the CFD member rows never leak
    // into the ETH view.
    if (QStringLiteral("eth") == m_paperProfile && !m_ethGtRoster)
    {
        rebuildEthTeam();
        return;
    }

    // External traders are attributed by the client_order_id prefix the GT
    // runtime writes: `xau_team:<member>:<seq>`. PT records it as the
    // position's strategy_id and as the history row's client_order_id, so the
    // same parser serves both. Rows without the prefix (engine strategies,
    // venue exits) are deliberately excluded.
    struct Row
    {
        QString member;
        int openPositions = 0;
        double notional = 0.0;
        double unrealized = 0.0;
        int entries = 0;
        qint64 lastEntryMs = 0;
        QStringList symbols;
        double budget = 0.0;
        double riskPerTrade = 0.0;
        int priority = 100;
        int maxOpenPositions = 0;
        double weight = 0.0;
        QString strategy;
        QString description;
        QString summary;
        QString details;
        QStringList indicators;
        bool configured = false;
        QString role;
    };

    const auto memberOf = [](const QString& id) -> QString
    {
        static const QString xauPrefix = QStringLiteral("xau_team:");
        static const QString ethPrefix = QStringLiteral("eth_team:");
        QString prefix;
        if (id.startsWith(xauPrefix))
        {
            prefix = xauPrefix;
        }
        else if (id.startsWith(ethPrefix))
        {
            prefix = ethPrefix;
        }
        else
        {
            return {};
        }
        const QString rest = id.mid(prefix.size());
        const int colon = rest.indexOf(QLatin1Char(':'));
        return colon > 0 ? rest.left(colon) : rest;
    };

    QMap<QString, Row> byMember;
    QVariantMap leaderEntry;
    bool hasLeader = false;

    // 1. Seed the configured roster first, so a member with no fills yet is
    //    still visible (the engine only knows attribution, not the roster).
    //    The leader is display-only and never enters byMember: it has no
    //    fills, and its row shows the team totals instead.
    for (const QVariant& value : m_teamRoster)
    {
        const QVariantMap entry = value.toMap();
        if (entry.value(QStringLiteral("role")).toString()
            == QStringLiteral("leader"))
        {
            leaderEntry = entry;
            hasLeader = true;
            continue;
        }
        const QString member = entry.value(QStringLiteral("member")).toString();
        if (member.isEmpty())
        {
            continue;
        }
        Row& row = byMember[member];
        row.member = member;
        row.role = QStringLiteral("member");
        row.budget = entry.value(QStringLiteral("budget")).toDouble();
        row.riskPerTrade =
            entry.value(QStringLiteral("risk_per_trade")).toDouble();
        row.priority = entry.value(QStringLiteral("priority")).toInt();
        row.maxOpenPositions =
            entry.value(QStringLiteral("max_open_positions")).toInt();
        row.weight = entry.value(QStringLiteral("weight")).toDouble();
        row.strategy = entry.value(QStringLiteral("strategy")).toString();
        row.description =
            entry.value(QStringLiteral("description")).toString();
        row.summary = entry.value(QStringLiteral("summary")).toString();
        row.details = entry.value(QStringLiteral("details")).toString();
        const QVariantList indicators =
            entry.value(QStringLiteral("indicators")).toList();
        for (const QVariant& indicator : indicators)
        {
            row.indicators.append(indicator.toString());
        }
        row.configured = true;
    }

    // 2. Merge open positions.
    for (const QVariant& value : m_positionsRaw)
    {
        const QVariantMap position = value.toMap();
        const QString member = memberOf(
            position.value(QStringLiteral("strategy_id")).toString());
        if (member.isEmpty())
        {
            continue;
        }
        Row& row = byMember[member];
        row.member = member;
        ++row.openPositions;
        row.notional +=
            position.value(QStringLiteral("notional_value")).toDouble();
        row.unrealized +=
            position.value(QStringLiteral("unrealized_pnl")).toDouble();
        const QString symbol =
            position.value(QStringLiteral("symbol")).toString();
        if (!symbol.isEmpty() && !row.symbols.contains(symbol))
        {
            row.symbols.append(symbol);
        }
    }

    for (const QVariant& value : m_tradeHistory)
    {
        const QVariantMap fill = value.toMap();
        const QString member = memberOf(
            fill.value(QStringLiteral("client_order_id")).toString());
        if (member.isEmpty())
        {
            continue;
        }
        Row& row = byMember[member];
        row.member = member;
        ++row.entries;
        const qint64 timeMs =
            fill.value(QStringLiteral("time_ms")).toLongLong();
        if (timeMs > row.lastEntryMs)
        {
            row.lastEntryMs = timeMs;
        }
    }

    QVariantList rows;
    int openPositions = 0;
    int entries = 0;
    double notional = 0.0;
    double unrealized = 0.0;
    qint64 teamLastEntryMs = 0;
    QStringList teamSymbols;
    QStringList names = byMember.keys();
    std::sort(
        names.begin(), names.end(),
        [&byMember](const QString& left, const QString& right)
        {
            const Row& a = byMember[left];
            const Row& b = byMember[right];
            if (a.priority != b.priority)
            {
                return a.priority < b.priority;
            }
            return left < right;
        });
    for (const QString& name : names)
    {
        const Row& row = byMember[name];
        QVariantMap item;
        item[QStringLiteral("member")] = row.member;
        item[QStringLiteral("role")] = row.role;
        item[QStringLiteral("open_positions")] = row.openPositions;
        item[QStringLiteral("notional")] = row.notional;
        item[QStringLiteral("unrealized_pnl")] = row.unrealized;
        item[QStringLiteral("entries")] = row.entries;
        item[QStringLiteral("last_entry_ms")] = row.lastEntryMs;
        item[QStringLiteral("symbols")] =
            row.symbols.join(QStringLiteral(", "));
        item[QStringLiteral("budget")] = row.budget;
        item[QStringLiteral("risk_per_trade")] = row.riskPerTrade;
        item[QStringLiteral("priority")] = row.priority;
        item[QStringLiteral("max_open_positions")] = row.maxOpenPositions;
        item[QStringLiteral("weight")] = row.weight;
        // Used/Free are the same notional figure the table already shows, but
        // named the way the GT panel names them: a member's open exposure
        // against its budget, and what remains.
        item[QStringLiteral("used_usdt")] = row.notional;
        item[QStringLiteral("free_usdt")] =
            row.configured ? row.budget - row.notional : 0.0;
        item[QStringLiteral("strategy")] = row.strategy;
        item[QStringLiteral("description")] = row.description;
        item[QStringLiteral("summary")] = row.summary;
        item[QStringLiteral("details")] = row.details;
        item[QStringLiteral("indicators")] = row.indicators;
        item[QStringLiteral("configured")] = row.configured;
        rows.append(item);

        openPositions += row.openPositions;
        entries += row.entries;
        notional += row.notional;
        unrealized += row.unrealized;
        if (row.lastEntryMs > teamLastEntryMs)
        {
            teamLastEntryMs = row.lastEntryMs;
        }
        for (const QString& symbol : row.symbols)
        {
            if (!teamSymbols.contains(symbol))
            {
                teamSymbols.append(symbol);
            }
        }
    }

    // The leader is a display-only first row: no budget/risk of its own, and
    // the open/notional/PnL/entries columns show the team totals.
    if (hasLeader)
    {
        QVariantMap item;
        item[QStringLiteral("member")] =
            leaderEntry.value(QStringLiteral("member")).toString();
        item[QStringLiteral("role")] = QStringLiteral("leader");
        item[QStringLiteral("open_positions")] = openPositions;
        item[QStringLiteral("notional")] = notional;
        item[QStringLiteral("unrealized_pnl")] = unrealized;
        item[QStringLiteral("entries")] = entries;
        item[QStringLiteral("last_entry_ms")] = teamLastEntryMs;
        item[QStringLiteral("symbols")] =
            teamSymbols.join(QStringLiteral(", "));
        item[QStringLiteral("budget")] = 0.0;
        item[QStringLiteral("risk_per_trade")] = 0.0;
        item[QStringLiteral("priority")] = -1;
        item[QStringLiteral("strategy")] =
            leaderEntry.value(QStringLiteral("strategy")).toString();
        item[QStringLiteral("description")] =
            leaderEntry.value(QStringLiteral("description")).toString();
        item[QStringLiteral("summary")] =
            leaderEntry.value(QStringLiteral("summary")).toString();
        item[QStringLiteral("details")] =
            leaderEntry.value(QStringLiteral("details")).toString();
        item[QStringLiteral("indicators")] =
            leaderEntry.value(QStringLiteral("indicators")).toList();
        item[QStringLiteral("max_open_positions")] =
            leaderEntry.value(QStringLiteral("max_open_positions")).toInt();
        item[QStringLiteral("capital_usdt")] =
            leaderEntry.value(QStringLiteral("capital_usdt")).toDouble();
        item[QStringLiteral("daily_loss_usdt")] =
            leaderEntry.value(QStringLiteral("daily_loss_usdt")).toDouble();
        item[QStringLiteral("max_drawdown_usdt")] =
            leaderEntry.value(QStringLiteral("max_drawdown_usdt")).toDouble();
        item[QStringLiteral("kill_usdt")] =
            leaderEntry.value(QStringLiteral("kill_usdt")).toDouble();
        item[QStringLiteral("leverage")] =
            leaderEntry.value(QStringLiteral("leverage")).toDouble();
        item[QStringLiteral("configured")] = true;
        rows.prepend(item);
    }

    QVariantMap summary;
    summary[QStringLiteral("members")] =
        rows.size() - (hasLeader ? 1 : 0);
    summary[QStringLiteral("leader")] =
        hasLeader ? leaderEntry.value(QStringLiteral("member")).toString()
                  : QString();
    summary[QStringLiteral("open_positions")] = openPositions;
    summary[QStringLiteral("notional")] = notional;
    summary[QStringLiteral("unrealized_pnl")] = unrealized;
    summary[QStringLiteral("entries")] = entries;
    summary[QStringLiteral("mode")] = m_mode;
    summary[QStringLiteral("equity")] =
        m_paperStatus.value(QStringLiteral("equity_usdt")).toDouble();
    summary[QStringLiteral("cash")] =
        m_paperStatus.value(QStringLiteral("cash_usdt")).toDouble();
    summary[QStringLiteral("fees")] =
        m_paperStatus.value(QStringLiteral("fees_paid_usdt")).toDouble();
    summary[QStringLiteral("margin_used")] =
        m_paperStatus.value(QStringLiteral("margin_used_usdt")).toDouble();
    // Team envelope (guard/kill brakes) from the roster's leader entry.
    summary[QStringLiteral("envelope_present")] = hasLeader;
    summary[QStringLiteral("capital_usdt")] =
        leaderEntry.value(QStringLiteral("capital_usdt")).toDouble();
    summary[QStringLiteral("daily_loss_usdt")] =
        leaderEntry.value(QStringLiteral("daily_loss_usdt")).toDouble();
    summary[QStringLiteral("max_drawdown_usdt")] =
        leaderEntry.value(QStringLiteral("max_drawdown_usdt")).toDouble();
    summary[QStringLiteral("kill_usdt")] =
        leaderEntry.value(QStringLiteral("kill_usdt")).toDouble();
    summary[QStringLiteral("max_open_positions")] =
        leaderEntry.value(QStringLiteral("max_open_positions")).toInt();
    if (QStringLiteral("eth") == m_paperProfile)
    {
        // The ETH GT roster path (team.eth.paper.json). The Team page shows
        // the member table instead of the C++ eth_* strategy table.
        summary[QStringLiteral("eth_gt_team")] = true;
    }

    m_teamRows = rows;
    m_teamSummary = summary;
    emit teamChanged();
}

void EngineController::rebuildEthTeam()
{
    // The pack's five instances, as the engine reports them. Names are
    // display-trimmed (the symbol suffix is implied by the ETH page).
    QVariantList rows;
    double totalTrades = 0.0;
    double totalPnl = 0.0;
    double totalFees = 0.0;
    int totalOpen = 0;
    double totalNotional = 0.0;
    double totalUpnl = 0.0;

    // One canonical base name per strategy. Historical rows carry the old
    // generic class names (pre-rename) and exit rows may carry the bare
    // instance name; both must fold into the same ETH row.
    const auto baseName = [](QString tag) -> QString
    {
        tag = tag.trimmed();
        static const QString suffix = QStringLiteral("_ETH_USDT");
        if (tag.endsWith(suffix))
        {
            tag.chop(suffix.size());
        }
        if (QStringLiteral("ema_resonance_scalper") == tag)
        {
            return QStringLiteral("eth_ema_resonance_scalper");
        }
        if (QStringLiteral("mean_reversion_scalper") == tag)
        {
            return QStringLiteral("eth_mean_reversion_scalper");
        }
        if (QStringLiteral("momentum_scalper") == tag)
        {
            return QStringLiteral("eth_momentum_scalper");
        }
        if (QStringLiteral("supertrend_scalper") == tag)
        {
            return QStringLiteral("eth_supertrend_scalper");
        }
        return tag;
    };

    for (const QJsonValue value : m_strategiesRaw)
    {
        const QJsonObject strategy = value.toObject();
        const QString id = strategy.value(QStringLiteral("id")).toString();
        const QString symbol =
            strategy.value(QStringLiteral("symbol")).toString();
        if (QStringLiteral("ETH_USDT") != symbol
            && !id.startsWith(QStringLiteral("eth_")))
        {
            continue;
        }
        const QString base = baseName(id);

        double trades = 0.0;
        double pnl = 0.0;
        double fees = 0.0;
        double weightedWinRate = 0.0;
        for (const QJsonValue perfValue : m_strategyPerformance)
        {
            const QJsonObject perf = perfValue.toObject();
            if (QStringLiteral("futures")
                != perf.value(QStringLiteral("market_type")).toString())
            {
                continue;
            }
            if (baseName(perf.value(QStringLiteral("strategy_name")).toString())
                != base)
            {
                continue;
            }
            const double count =
                perf.value(QStringLiteral("trade_count")).toDouble();
            trades += count;
            pnl += perf.value(QStringLiteral("total_pnl")).toDouble();
            fees += perf.value(QStringLiteral("total_fees")).toDouble();
            weightedWinRate +=
                perf.value(QStringLiteral("win_rate")).toDouble() * count;
        }

        int open = 0;
        double notional = 0.0;
        double upnl = 0.0;
        for (const QVariant& posValue : m_positionsRaw)
        {
            const QVariantMap position = posValue.toMap();
            if (QStringLiteral("futures")
                != position.value(QStringLiteral("market_type")).toString())
            {
                continue;
            }
            QString tag = position.value(QStringLiteral("attribution")).toString();
            if (tag.isEmpty())
            {
                tag = position.value(QStringLiteral("strategy_id")).toString();
            }
            if (baseName(tag) != base)
            {
                continue;
            }
            ++open;
            notional += position.value(QStringLiteral("notional_value")).toDouble();
            upnl += position.value(QStringLiteral("unrealized_pnl")).toDouble();
        }

        QVariantMap row;
        row[QStringLiteral("member")] = base;
        row[QStringLiteral("id")] = id;
        row[QStringLiteral("symbols")] = symbol;
        row[QStringLiteral("enabled")] =
            strategy.value(QStringLiteral("enabled")).toBool();
        row[QStringLiteral("running")] =
            strategy.value(QStringLiteral("running")).toBool();
        row[QStringLiteral("paused")] =
            strategy.value(QStringLiteral("paused")).toBool();
        row[QStringLiteral("auto_trade")] =
            strategy.value(QStringLiteral("auto_trade")).toBool();
        row[QStringLiteral("trades")] = trades;
        // The Team page labels this Net PnL: subtract the fees the engine
        // reports separately instead of showing the gross figure.
        row[QStringLiteral("net_pnl")] = pnl - fees;
        row[QStringLiteral("fees")] = fees;
        row[QStringLiteral("win_rate")] =
            trades > 0.0 ? weightedWinRate / trades : 0.0;
        row[QStringLiteral("open_positions")] = open;
        row[QStringLiteral("notional")] = notional;
        row[QStringLiteral("unrealized_pnl")] = upnl;
        rows.append(row);

        totalTrades += trades;
        totalPnl += pnl;
        totalFees += fees;
        totalOpen += open;
        totalNotional += notional;
        totalUpnl += upnl;
    }

    QVariantMap summary;
    summary[QStringLiteral("members")] = rows.size();
    summary[QStringLiteral("leader")] = QString();
    summary[QStringLiteral("open_positions")] = totalOpen;
    summary[QStringLiteral("notional")] = totalNotional;
    summary[QStringLiteral("unrealized_pnl")] = totalUpnl;
    summary[QStringLiteral("entries")] = totalTrades;
    summary[QStringLiteral("mode")] = m_mode;
    summary[QStringLiteral("equity")] =
        m_paperStatus.value(QStringLiteral("equity_usdt")).toDouble();
    summary[QStringLiteral("cash")] =
        m_paperStatus.value(QStringLiteral("cash_usdt")).toDouble();
    summary[QStringLiteral("fees")] =
        m_paperStatus.value(QStringLiteral("fees_paid_usdt")).toDouble();
    summary[QStringLiteral("margin_used")] =
        m_paperStatus.value(QStringLiteral("margin_used_usdt")).toDouble();
    // No leader envelope in ETH mode; the QML hides these cells.
    summary[QStringLiteral("envelope_present")] = false;
    summary[QStringLiteral("capital_usdt")] = 0.0;
    summary[QStringLiteral("daily_loss_usdt")] = 0.0;
    summary[QStringLiteral("max_drawdown_usdt")] = 0.0;
    summary[QStringLiteral("kill_usdt")] = 0.0;
    summary[QStringLiteral("max_open_positions")] = 0;
    summary[QStringLiteral("eth_team")] = true;
    summary[QStringLiteral("fees_reported")] = totalFees;
    summary[QStringLiteral("net_pnl")] = totalPnl - totalFees;

    m_teamRows = rows;
    m_teamSummary = summary;
    emit teamChanged();
}

void EngineController::handleArraySuccess(qint64 id, const QJsonArray& result)
{
    auto it = m_inFlight.find(id);
    if (it == m_inFlight.end())
    {
        return;
    }
    const PollKind kind = it.value();
    m_inFlight.erase(it);

    if (PollKind::StrategyPerformance == kind)
    {
        m_strategyPerformance = result;
        markFresh(kind);
        rebuildEthTeam();
        return;
    }
    if (PollKind::StrategyControl == kind)
    {
        // Write replies echo the refreshed list; fold it in so the checkbox
        // binding settles on the engine's state, not the click.
        m_strategiesRaw = result;
        m_strategiesModel->setRows(result);
        markFresh(kind);
        if (QStringLiteral("eth") == m_paperProfile)
        {
            rebuildEthTeam();
        }
        return;
    }

    // list_strategies is the other array-shaped read-only method. Anything
    // else is a protocol surprise; dropping it is safer than guessing a route.
    if (PollKind::Strategies != kind)
    {
        return;
    }

    m_strategiesRaw = result;
    m_strategiesModel->setRows(result);
    markFresh(kind);
    // ETH mode's team rows are seeded from this list; rebuild them before the
    // selection early-returns below can swallow the update.
    if (QStringLiteral("eth") == m_paperProfile)
    {
        rebuildEthTeam();
    }

    // A selected instance that vanished (engine restart, config reload) must
    // clear the panel instead of leaving stale parameters on screen.
    if (!m_selectedStrategyId.isEmpty() && selectedStrategy().isEmpty())
    {
        clearStrategySelection();
        return;
    }
    // The selected row itself may have changed (paused / auto_trade), so the
    // identity card needs a refresh even when the selection is still valid.
    emit selectedStrategyChanged();
}

void EngineController::handleParamsFailure(const QString& strategyId,
                                           const RpcError& error)
{
    if (strategyId == m_selectedStrategyId)
    {
        m_strategyParamsModel->setError(strategyId, error.toString());
    }
    // A stale failure leaves the current selection pending; request it now.
    maybeReissueParams();
}

void EngineController::maybeReissueParams()
{
    if (m_selectedStrategyId.isEmpty() || !m_strategyParamsModel->pending())
    {
        return;
    }
    if (isInFlight(PollKind::StrategyParams)
        || RpcClient::State::Ready != m_fast->state())
    {
        return;
    }
    issueStrategyParams(m_selectedStrategyId);
}

void EngineController::clearStrategySelection()
{
    if (m_selectedStrategyId.isEmpty())
    {
        return;
    }
    m_selectedStrategyId.clear();
    m_strategyParamsModel->clear();
    emit selectedStrategyChanged();
}

void EngineController::handleFailure(PollKind kind, const RpcError& error)
{
    // An engine built before P5 has no get_gt_status. That is a capability
    // gap, not an engine failure: keep polling quiet and let the Team page
    // hide its GT card (empty gtStatus + lastGtMs == 0).
    if (PollKind::GtStatus == kind && -32601 == error.jsonRpcCode)
    {
        m_kindErrors.remove(static_cast<int>(kind));
        m_kindErrorMs.remove(static_cast<int>(kind));
        recomputeLastError();
        return;
    }

    // Transport failures during connection establishment are expected: the
    // embedded backend is published a moment after the shell attaches, and
    // the live→paper handoff briefly has no registry. The status bar already
    // says "Connecting…", so do not turn these into an operator-facing red
    // banner. Only errors once Ready are real mid-session failures.
    if (RpcErrorKind::Transport == error.kind
        && (ConnectionState::Connecting == m_connectionState
            || QStringLiteral("reconnecting") == error.message))
    {
        return;
    }

    // The last known data stays on screen; pages render it with a stale badge.
    // Storing the message per kind means a later success of an unrelated poll
    // cannot erase it: only the same kind succeeding clears its own error.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_kindErrors[static_cast<int>(kind)] = error.toString();
    m_kindErrorMs[static_cast<int>(kind)] = now;
    recomputeLastError();
    emit errorOccurred(error.toString());

    // A failed close also has a one-shot consumer: the dashboard's status
    // line. The banner keeps the error after that line ages out, so the
    // operator can still see why the position did not close.
    if (PollKind::ClosePosition == kind)
    {
        emit closePositionInFlightChanged();
        emit closePositionFinished(false, error.toString());
    }

    // The gate write has no dedicated outcome signal: the switch re-reads its
    // state from the property, so emit statusChanged to snap it back to the
    // last value the engine confirmed. The error itself is already in
    // lastError through the per-kind bookkeeping above.
    if (PollKind::SetExternalOrders == kind)
    {
        m_externalOrdersInFlight = false;
        emit externalOrdersInFlightChanged();
        emit statusChanged();
    }

    if (PollKind::TestAccount == kind)
    {
        m_accountTestInFlight = false;
        emit accountTestInFlightChanged();
        emit accountTestFinished(false, error.toString());
    }
}

void EngineController::markFresh(PollKind kind)
{
    const int key = static_cast<int>(kind);
    m_lastSuccessMs[key] = QDateTime::currentMSecsSinceEpoch();
    m_kindErrors.remove(key);
    m_kindErrorMs.remove(key);

    // TradeHistory and HistoryOlder are two requests behind one user-facing
    // surface (the Orders history table). A successful refresh must clear an
    // older-page failure too, otherwise that error has no way to disappear
    // until the operator loads another older page.
    if (PollKind::TradeHistory == kind)
    {
        const int older = static_cast<int>(PollKind::HistoryOlder);
        m_kindErrors.remove(older);
        m_kindErrorMs.remove(older);
    }

    recomputeLastError();
    emit freshnessChanged();
}

double EngineController::lastSuccessMs(PollKind kind) const
{
    return static_cast<double>(
        m_lastSuccessMs.value(static_cast<int>(kind), 0));
}

void EngineController::recomputeLastError()
{
    // The newest outstanding error wins, so the banner describes the most
    // recent failure rather than an arbitrary map order.
    qint64 newest = -1;
    QString message;
    for (auto it = m_kindErrorMs.constBegin(); it != m_kindErrorMs.constEnd(); ++it)
    {
        if (it.value() >= newest)
        {
            newest = it.value();
            message = m_kindErrors.value(it.key());
        }
    }
    setLastError(message);
}

void EngineController::clearSessionData()
{
    // Everything below is scoped to one engine endpoint. Dropping it before a
    // new attach is what makes a paper <-> mainnet switch honest: a row from
    // the previous account can never be mistaken for the new one's.
    m_positionsModel->setRows(QJsonArray{});
    m_ordersModel->setRows(QJsonArray{});
    m_reportsModel->setRows(QJsonArray{});
    m_signalsModel->setRows(QJsonArray{});
    m_strategiesModel->setRows(QJsonArray{});
    // Both models interpret an empty object as "not reported" and emit
    // changed(), so the money tiles and the risk card drop to unknown instead
    // of showing the previous engine's account through the switch.
    m_accountModel->setFromJson(QJsonObject{});
    m_riskModel->setFromJson(QJsonObject{});
    // The live chart belongs to the old endpoint. stop() alone would let the
    // next start() resume the same symbol and keep the old candles; clearing
    // the series is what makes the next engine's chart honest.
    m_marketStream->stop();
    m_marketStream->clearCandles();
    m_positionsRaw.clear();
    m_tradeHistory.clear();
    m_tradeHistorySummary.clear();
    m_accountAttribution.clear();
    m_historyDates.clear();
    m_historyHasMore = false;
    m_historyDirty = false;
    m_historyRequestFromMs = 0;
    m_historyRequestToMs = 0;
    m_historyAppliedFromMs = 0;
    m_historyAppliedToMs = 0;
    m_teamRows.clear();
    m_teamSummary.clear();
    m_paperLedger.clear();
    m_goldTrader.clear();
    m_gtStatus.clear();
    m_hedgeOrders.clear();
    emit hedgeOrdersChanged();
    m_signalAggregate.clear();
    m_strategiesRaw = QJsonArray{};
    m_strategyPerformance = QJsonArray{};
    m_lastSuccessMs.clear();
    m_kindErrors.clear();
    m_kindErrorMs.clear();
    m_lastError.clear();

    // Status scalars are endpoint-scoped as well; leaving the old engine's
    // version/uptime on screen during the retry reads as a live connection.
    m_engineVersion.clear();
    m_engineUptimeSec = 0.0;
    m_network.clear();
    m_mode = m_paperMode ? QStringLiteral("paper") : QString();
    m_simulated = m_paperMode;
    m_paperStatus.clear();
    m_tradingHalted = false;
    m_activeMarket.clear();
    m_symbols.clear();
    m_openPositions = 0;
    m_positionsNotional = 0.0;
    m_positionsUnrealised = 0.0;
    m_strategiesRunning = 0;
    m_strategiesTotal = 0;

    clearStrategySelection();

    emit positionsSummaryChanged();

    emit statusChanged();
    emit tradeHistoryChanged();
    emit historyDatesChanged();
    emit teamChanged();
    emit paperLedgerChanged();
    emit goldTraderChanged();
    emit gtStatusChanged();
    emit signalAggregateChanged();
    emit freshnessChanged();
    emit lastErrorChanged();
}

void EngineController::onConnectionStateChanged()
{
    ConnectionState next = ConnectionState::Disconnected;
    switch (m_fast->state())
    {
    case RpcClient::State::Connecting:
    case RpcClient::State::Authenticating:
        next = ConnectionState::Connecting;
        break;
    case RpcClient::State::Ready:
        next = ConnectionState::Ready;
        break;
    case RpcClient::State::Disconnected:
        next = ConnectionState::Disconnected;
        break;
    }

    if (next == m_connectionState)
    {
        return;
    }
    m_connectionState = next;
    emit connectionStateChanged();

    if (ConnectionState::Ready == next && m_pollingEnabled)
    {
        startPolling();
    }
    else if (ConnectionState::Disconnected == next)
    {
        stopPolling();
        // A transport drop may leave a request id in the map forever (no
        // callFailed arrives). Every poll refuses to stack while its kind is
        // in flight, so a stale entry would freeze that panel until restart.
        // A pending close is reported to the dashboard for the same reason:
        // without it the Close buttons would never leave their disabled state.
        const bool closing = isInFlight(PollKind::ClosePosition);
        const bool gateWrite = isInFlight(PollKind::SetExternalOrders);
        const bool testing = isInFlight(PollKind::TestAccount);
        m_inFlight.clear();
        m_paramsRequests.clear();
        if (closing)
        {
            emit closePositionFinished(
                false,
                QStringLiteral(
                    "The control socket disconnected before the close was confirmed."));
            emit closePositionInFlightChanged();
        }
        if (gateWrite)
        {
            m_externalOrdersInFlight = false;
            emit externalOrdersInFlightChanged();
        }
        if (testing)
        {
            m_accountTestInFlight = false;
            emit accountTestInFlightChanged();
            emit accountTestFinished(
                false,
                QStringLiteral(
                    "The control socket disconnected before the test finished."));
        }
    }
}

void EngineController::setLastError(const QString& message)
{
    if (message == m_lastError)
    {
        return;
    }
    m_lastError = message;
    emit lastErrorChanged();
}

} // namespace pulse::client
