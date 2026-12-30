#include <QtTest>

#include <QDate>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTimeZone>
#include <QVector>

#include <cmath>

#include "engine/AccountControllers.hpp"
#include "engine/EngineController.hpp"

using pulse::client::AccountControllers;
using pulse::client::EngineController;

/// Gold Traders wiring, end to end through the real RPC transport.
///
/// A scripted loopback server answers the methods the page polls, so this
/// exercises the parts the pure model tests cannot reach: the array-shaped
/// list_strategies path, selection, the on-demand parameter fetch and the
/// rapid A→B switch that must not let A's late reply overwrite B.
class TestEngineController : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void goldTradersAndSelection();
    void teamRosterIncludesTheLeader();
    void strategyLabelFormatting();
    void redUpSettingRoundTrips();
    void paperModeSettingRoundTrips();
    void tradeHistoryDateWindow();
    void mergedHistoryPairsLegs();
    void historyPaginationAppendsOlderRows();
    void freshnessAndPerKindErrors();
    void closePositionSendsFullClose();
    void externalOrdersGateRoundTrip();
    void accountControllersFanOutExternalOrders();
    void dailyPnlRollup();
    void dailyPnlSplitsManualAndStrategy();
    void attributionFromServerAndDailyPnlSumsToNet();
    void autoConnectCanBeDisabled();
    void lowRatePollingIntervals();
    void lowRatePollingThrottlesRequests();

private:
    QTemporaryDir m_settingsDir;
};

void TestEngineController::initTestCase()
{
    // Keep QSettings away from the operator's real dashboard preferences.
    QVERIFY(m_settingsDir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       m_settingsDir.path());

    // The auto-connect path would race the explicit connect below.
    qunsetenv("PULSE_CLIENT_HOST");
}

/// Build the reply payload for one request. Returns false when the method is
/// unknown, which the test treats as a server bug rather than a client one.
static bool resultFor(const QJsonObject& request, QJsonValue& result,
                      bool externalOrders = false)
{
    const QString method = request.value(QStringLiteral("method")).toString();

    if (QStringLiteral("get_status") == method)
    {
        QJsonObject status;
        status[QStringLiteral("version")] = QStringLiteral("test");
        status[QStringLiteral("uptime_sec")] = 1;
        status[QStringLiteral("network")] = QStringLiteral("test");
        status[QStringLiteral("trading_halted")] = false;
        status[QStringLiteral("external_orders_enabled")] = externalOrders;
        status[QStringLiteral("active_market")] = QStringLiteral("cfd");
        status[QStringLiteral("symbols")] = QJsonArray{ QStringLiteral("XAUUSD") };
        status[QStringLiteral("open_positions")] = 0;
        status[QStringLiteral("strategies_running")] = 2;
        status[QStringLiteral("strategies_total")] = 3;
        result = status;
        return true;
    }
    if (QStringLiteral("get_positions") == method)
    {
        result = QJsonObject{ { QStringLiteral("positions"), QJsonArray{} } };
        return true;
    }
    if (QStringLiteral("get_orders") == method)
    {
        result = QJsonObject{
            { QStringLiteral("activeOrders"), QJsonArray{} },
            { QStringLiteral("recentReports"), QJsonArray{} },
        };
        return true;
    }
    if (QStringLiteral("get_signals") == method)
    {
        result = QJsonObject{
            { QStringLiteral("signals"), QJsonArray{} },
            { QStringLiteral("aggregate"), QJsonValue::Null },
        };
        return true;
    }
    if (QStringLiteral("get_account") == method)
    {
        // The paper block also carries the reconciliation ledger the
        // Dashboard card renders (audit P4).
        result = QJsonObject{
            { QStringLiteral("available"), false },
            { QStringLiteral("spot"), QJsonObject{} },
            { QStringLiteral("cfd"), QJsonObject{} },
            { QStringLiteral("spot_balances"), QJsonArray{} },
            { QStringLiteral("paper_ledger"),
              QJsonObject{
                  { QStringLiteral("identity_ok"), true },
                  { QStringLiteral("legs"),
                    QJsonObject{
                        { QStringLiteral("cfd"),
                          QJsonObject{
                              { QStringLiteral("cash_usdt"), 93.59 },
                              { QStringLiteral("deposits_usdt"), 100.0 },
                              { QStringLiteral("identity_residual_usdt"),
                                0.0 },
                          } } } },
                  { QStringLiteral("capital_events"), QJsonArray{} },
              } },
        };
        return true;
    }
    if (QStringLiteral("list_strategies") == method)
    {
        const auto row = [](const QString& id, const QString& symbol)
        {
            QJsonObject r;
            r[QStringLiteral("id")] = id;
            r[QStringLiteral("name")] = QStringLiteral("MomentumScalper");
            r[QStringLiteral("symbol")] = symbol;
            r[QStringLiteral("enabled")] = true;
            r[QStringLiteral("running")] = true;
            r[QStringLiteral("paused")] = false;
            r[QStringLiteral("auto_trade")] = false;
            r[QStringLiteral("poll_interval_ms")] = 500;
            return r;
        };
        result = QJsonArray{
            row(QStringLiteral("momentum_scalper_XAUUSD"), QStringLiteral("XAUUSD")),
            row(QStringLiteral("mean_reversion_scalper_XAUUSD"), QStringLiteral("XAUUSD")),
            row(QStringLiteral("momentum_scalper_XAGUSD"), QStringLiteral("XAGUSD")),
        };
        return true;
    }
    if (QStringLiteral("get_risk") == method)
    {
        QJsonObject risk;
        risk[QStringLiteral("trading_halted")] = false;
        risk[QStringLiteral("haltReason")] = 0;
        risk[QStringLiteral("dailyDrawdown")] = 0.01;
        risk[QStringLiteral("maxDrawdown")] = 0.02;
        risk[QStringLiteral("rate_limiter_tokens")] = 5.0;
        risk[QStringLiteral("rate_limiter_exhausted")] = false;
        risk[QStringLiteral("portfolio")] = QJsonObject{
            { QStringLiteral("openPositionCount"), 0 },
            { QStringLiteral("total_notional"), 0.0 },
            { QStringLiteral("total_unrealized_pnl"), 0.0 },
            { QStringLiteral("net_exposure"), 0.0 },
        };
        risk[QStringLiteral("openPositionCount")] = 0;
        result = risk;
        return true;
    }
    if (QStringLiteral("get_gold_trader") == method)
    {
        result = QJsonObject{
            { QStringLiteral("armed"), true },
            { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
            { QStringLiteral("market_type"), QStringLiteral("cfd") },
            { QStringLiteral("config"),
              QJsonObject{
                  { QStringLiteral("hard_stop_usd"), 8.0 },
                  { QStringLiteral("breakeven_trigger_usd"), 2.0 },
                  { QStringLiteral("peak_drawdown_usd"), 5.0 },
                  { QStringLiteral("contract_volume"), 100.0 },
              } },
            { QStringLiteral("tracked_positions"), QJsonArray{} },
        };
        return true;
    }
    if (QStringLiteral("get_trade_history") == method)
    {
        result = QJsonObject{
            { QStringLiteral("rows"), QJsonArray{} },
            { QStringLiteral("summary"),
              QJsonObject{ { QStringLiteral("count"), 0 } } },
        };
        return true;
    }
    if (QStringLiteral("get_gt_status") == method)
    {
        result = QJsonObject{
            { QStringLiteral("schema"), QStringLiteral("gt.status/1") },
            { QStringLiteral("available"), true },
            { QStringLiteral("running"), true },
            { QStringLiteral("stack"), QStringLiteral("sim") },
            { QStringLiteral("team_enabled"), true },
            { QStringLiteral("xau_pack_enabled"), true },
            { QStringLiteral("snapshot"),
              QJsonObject{
                  { QStringLiteral("components"), QJsonArray{} },
              } },
        };
        return true;
    }
    if (QStringLiteral("get_strategy_params") == method)
    {
        const QJsonObject params = request.value(QStringLiteral("params")).toObject();
        const QString id = params.value(QStringLiteral("strategy_id")).toString();

        QJsonObject values;
        values[QStringLiteral("order_quantity")] =
            QStringLiteral("momentum_scalper_XAUUSD") == id ? 0.01 : 0.02;
        values[QStringLiteral("min_confidence")] = 0.6;
        values[QStringLiteral("auto_trade")] = 0.0;
        result = values;
        return true;
    }
    return false;
}

void TestEngineController::teamRosterIncludesTheLeader()
{
    // The GT team JSON's `team` block is the leader: display-only, first in
    // the Team page, with no budget/risk of its own and the team totals in
    // the open/notional/PnL/entries columns.
    QTemporaryFile teamFile;
    QVERIFY(teamFile.open());
    teamFile.write(R"({
        "team": {"name": "xau_team", "max_open_positions": 4},
        "members": [
            {"name": "m1", "strategy": "x:1", "budget_usdt": 5000,
             "risk_per_trade_usdt": 8, "priority": 1}
        ]
    })");
    teamFile.close();
    qputenv("GT_TEAM_CONFIG", teamFile.fileName().toUtf8());

    EngineController controller;
    controller.fetchTradeHistory();

    const QVariantList rows = controller.teamRows();
    QVERIFY(!rows.isEmpty());
    const QVariantMap leader = rows.first().toMap();
    QCOMPARE(leader.value(QStringLiteral("role")).toString(),
             QStringLiteral("leader"));
    QCOMPARE(leader.value(QStringLiteral("member")).toString(),
             QStringLiteral("xau_team"));
    QCOMPARE(leader.value(QStringLiteral("budget")).toDouble(), 0.0);
    QCOMPARE(controller.teamSummary().value(QStringLiteral("leader")).toString(),
             QStringLiteral("xau_team"));
    QCOMPARE(controller.teamSummary().value(QStringLiteral("members")).toInt(),
             1);

    qunsetenv("GT_TEAM_CONFIG");
}

void TestEngineController::strategyLabelFormatting()
{
    // The dashboard's Strategy column reduces engine tags to the strategy
    // that opened the position. Attribution wins over the client order tag;
    // recognised prefixes are unwrapped, an unknown bare tag is shown as-is
    // and an empty one becomes a dash.
    EngineController controller;

    // 1. Display attribution (account mirror) wins over the client tag.
    QCOMPARE(controller.strategyLabel(
                 QStringLiteral("xau_team:xau_supertrend_1m:000002"),
                 QStringLiteral("sim_mirror:XAUUSD_Buy_1")),
             QStringLiteral("xau_supertrend_1m"));

    // 2. Direct team fills carry the member in the client tag itself.
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("xau_team:xau_bouncy_1m:000001")),
             QStringLiteral("xau_bouncy_1m"));

    // 3. XAU pack fills, simulated and the :real: mirror.
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("xau_pack:v10_1m:3")),
             QStringLiteral("v10_1m"));
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("xau_pack:v10_1m:real:3")),
             QStringLiteral("v10_1m"));

    // 4. A pre-attribution mirror record names no strategy; say so instead
    //    of showing the opaque id. The translator may be English here (the
    //    test binary loads no catalog), so compare against the source string
    //    through tr() rather than a literal.
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("sim_mirror:XAUUSD_Buy_2")),
             EngineController::tr("SIM mirror"));

    // 5. Engine strategies: the symbol suffix is display-only and trimmed.
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("momentum_scalper_BTC_USDT")),
             QStringLiteral("momentum_scalper"));
    QCOMPARE(controller.strategyLabel(
                 QStringLiteral("eth_ema_resonance_scalper_ETH_USDT"),
                 QString()),
             QStringLiteral("eth_ema_resonance_scalper"));
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("iron_trader_BTC_USDT")),
             QStringLiteral("iron_trader"));
    // A legacy order-id tag is not a strategy name.
    QCOMPARE(controller.strategyLabel(
                 QString(), QStringLiteral("signalag-mxk1vl4j-1")),
             EngineController::tr("Unattributed"));
    QCOMPARE(controller.strategyLabel(QString(), QString()), QStringLiteral("—"));

    // 6. Whitespace-only values are treated as empty, not as a tag.
    QCOMPARE(controller.strategyLabel(QStringLiteral("  "), QString()),
             QStringLiteral("—"));
}

void TestEngineController::redUpSettingRoundTrips()
{
    // The Settings checkbox persists through QSettings; the test harness
    // redirects QSettings to a temporary directory.
    EngineController first;
    const bool original = first.redUp();
    first.setRedUp(!original);
    QCOMPARE(first.redUp(), !original);

    EngineController second;
    QCOMPARE(second.redUp(), !original);

    first.setRedUp(original);
}

void TestEngineController::paperModeSettingRoundTrips()
{
    EngineController first;
    const bool original = first.paperMode();
    first.setPaperMode(!original);
    QCOMPARE(first.paperMode(), !original);

    EngineController second;
    QCOMPARE(second.paperMode(), !original);

    first.setPaperMode(original);
}

void TestEngineController::goldTradersAndSelection()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    // Every accepted socket gets its own line buffer: requests can arrive in
    // fragments and several sockets are attached at once.
    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&server, &buffers, &context]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context, [peer, &buffers]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());

                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }

                    const QJsonObject request = QJsonDocument::fromJson(line).object();
                    QJsonValue result;
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] = request.value(QStringLiteral("id"));
                    if (resultFor(request, result))
                    {
                        reply[QStringLiteral("result")] = result;
                    }
                    else
                    {
                        reply[QStringLiteral("error")] = QJsonObject{
                            { QStringLiteral("code"), -32601 },
                            { QStringLiteral("message"),
                              QStringLiteral("method not found: ")
                                  + request.value(QStringLiteral("method")).toString() },
                        };
                    }
                    peer->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"), server.serverPort(),
                               false, QString());

    // The array-shaped list_strategies result must reach the model; a
    // toObject()-only transport would leave this at zero forever.
    QTRY_VERIFY_WITH_TIMEOUT(2 == controller.goldStrategies()->count(), 5000);
    QCOMPARE(3, controller.strategiesModel()->count());
    QTRY_VERIFY_WITH_TIMEOUT(controller.riskModel()->present(), 5000);
    QCOMPARE(0.01, controller.riskModel()->dailyDrawdown());

    // The account poll fills the paper-ledger card (audit P4 identity).
    QTRY_VERIFY_WITH_TIMEOUT(!controller.paperLedger().isEmpty(), 5000);
    QVERIFY(controller.paperLedger().value(QStringLiteral("identity_ok"))
                .toBool());

    // The L7 status card gets its data from get_gold_trader.
    QTRY_VERIFY_WITH_TIMEOUT(controller.goldTrader().value(QStringLiteral("armed")).toBool(), 5000);
    QCOMPARE(QStringLiteral("XAUUSD"),
             controller.goldTrader().value(QStringLiteral("symbol")).toString());
    QCOMPARE(8.0,
             controller.goldTrader()
                 .value(QStringLiteral("config"))
                 .toMap()
                 .value(QStringLiteral("hard_stop_usd"))
                 .toDouble());

    // The embedded GT runtime card polls get_gt_status on the same socket.
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastGtMs() > 0, 5000);
    QVERIFY(controller.gtStatus().value(QStringLiteral("running")).toBool());
    QCOMPARE(QStringLiteral("sim"),
             controller.gtStatus().value(QStringLiteral("stack")).toString());
    QVERIFY(controller.gtStatus()
                .value(QStringLiteral("team_enabled")).toBool());

    // Selecting a trader fetches its parameters on demand.
    controller.selectStrategy(QStringLiteral("momentum_scalper_XAUUSD"));
    QTRY_VERIFY_WITH_TIMEOUT(controller.strategyParamsModel()->present(), 5000);
    QCOMPARE(QStringLiteral("momentum_scalper_XAUUSD"),
             controller.strategyParamsModel()->strategyId());
    QCOMPARE(3, controller.strategyParamsModel()->count());
    QCOMPARE(QStringLiteral("MomentumScalper"),
             controller.selectedStrategy().value(QStringLiteral("name")).toString());

    // Rapid A→B: A's in-flight reply must not overwrite B. The scripted server
    // answers immediately, so both selects run before the event loop delivers
    // the first reply — exactly the deferral path in selectStrategy().
    controller.selectStrategy(QStringLiteral("momentum_scalper_XAUUSD"));
    controller.selectStrategy(QStringLiteral("mean_reversion_scalper_XAUUSD"));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.strategyParamsModel()->present()
            && QStringLiteral("mean_reversion_scalper_XAUUSD")
                   == controller.strategyParamsModel()->strategyId(),
        5000);
    QCOMPARE(0.02, controller.strategyParamsModel()
                       ->params().at(0).toMap()
                       .value(QStringLiteral("value")).toDouble());

    controller.disconnectFromEngine();
}


void TestEngineController::tradeHistoryDateWindow()
{
    // The date picker must reach the engine as a LOCAL-midnight window, not as
    // a client-side filter: a day older than the newest page would otherwise
    // stay invisible.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QVector<QJsonObject> requests;
    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context, [peer, &buffers, &requests]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());
                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }
                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    requests.append(request);
                    QJsonValue result;
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));
                    if (resultFor(request, result))
                    {
                        reply[QStringLiteral("result")] = result;
                    }
                    else
                    {
                        reply[QStringLiteral("error")] = QJsonObject{
                            { QStringLiteral("code"), -32601 },
                            { QStringLiteral("message"),
                              QStringLiteral("method not found") },
                        };
                    }
                    peer->write(
                        QJsonDocument(reply).toJson(QJsonDocument::Compact)
                        + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"),
                               server.serverPort(), false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.connectionState()
                                 == EngineController::ConnectionState::Ready,
                             5000);

    const QDate day(2026, 11, 27);
    // Accounting day = Beijing time (UTC+8): 00:00 through 23:59:59.999 CST.
    const QTimeZone beijing = QTimeZone::fromSecondsAheadOfUtc(8 * 3600);
    const QDateTime start(day, QTime(0, 0), beijing);
    const qint64 expectedFrom = start.toMSecsSinceEpoch();
    const qint64 expectedTo =
        start.addDays(1).toMSecsSinceEpoch() - 1;

    controller.setHistoryDate(day.toString(QStringLiteral("yyyy-MM-dd")));

    bool sawWindow = false;
    QTRY_VERIFY_WITH_TIMEOUT(([&]()
    {
        for (const QJsonObject& request : requests)
        {
            if (request.value(QStringLiteral("method")).toString()
                != QStringLiteral("get_trade_history"))
            {
                continue;
            }
            const QJsonObject params =
                request.value(QStringLiteral("params")).toObject();
            if (!params.contains(QStringLiteral("from_ms")))
            {
                continue;
            }
            const qint64 from = static_cast<qint64>(
                params.value(QStringLiteral("from_ms")).toDouble());
            const qint64 to = static_cast<qint64>(
                params.value(QStringLiteral("to_ms")).toDouble());
            if (from == expectedFrom && to == expectedTo)
            {
                sawWindow = true;
                return true;
            }
        }
        return false;
    }()), 5000);
    QVERIFY(sawWindow);

    // Clearing the filter requests the newest page again (no from_ms).
    controller.setHistoryDate(QString());
    bool sawUnfiltered = false;
    QTRY_VERIFY_WITH_TIMEOUT(([&]()
    {
        for (const QJsonObject& request : requests)
        {
            if (request.value(QStringLiteral("method")).toString()
                != QStringLiteral("get_trade_history"))
            {
                continue;
            }
            const QJsonObject params =
                request.value(QStringLiteral("params")).toObject();
            if (!params.contains(QStringLiteral("from_ms"))
                && params.value(QStringLiteral("limit")).toInt() == 500)
            {
                sawUnfiltered = true;
                return true;
            }
        }
        return false;
    }()), 5000);
    QVERIFY(sawUnfiltered);

    // A custom window is forwarded verbatim: the scroll wheels pick minutes,
    // not whole days.
    const qint64 rangeFrom = 1795000000000LL;
    const qint64 rangeTo = rangeFrom + 3LL * 3600LL * 1000LL;
    controller.setHistoryRange(static_cast<double>(rangeFrom),
                               static_cast<double>(rangeTo));
    bool sawCustom = false;
    QTRY_VERIFY_WITH_TIMEOUT(([&]()
    {
        for (const QJsonObject& request : requests)
        {
            if (request.value(QStringLiteral("method")).toString()
                != QStringLiteral("get_trade_history"))
            {
                continue;
            }
            const QJsonObject params =
                request.value(QStringLiteral("params")).toObject();
            const qint64 from = static_cast<qint64>(
                params.value(QStringLiteral("from_ms")).toDouble());
            const qint64 to = static_cast<qint64>(
                params.value(QStringLiteral("to_ms")).toDouble());
            if (from == rangeFrom && to == rangeTo
                && params.value(QStringLiteral("limit")).toInt() == 1000)
            {
                sawCustom = true;
                return true;
            }
        }
        return false;
    }()), 5000);
    QVERIFY(sawCustom);
    QCOMPARE(controller.historyFromMs(), static_cast<double>(rangeFrom));
    QCOMPARE(controller.historyToMs(), static_cast<double>(rangeTo));
    // A multi-hour window is not a calendar day, so the day label clears.
    QVERIFY(controller.historyDate().isEmpty());

    // Ends picked backwards are swapped instead of emptying the view.
    controller.setHistoryRange(static_cast<double>(rangeTo),
                               static_cast<double>(rangeFrom));
    QCOMPARE(controller.historyFromMs(), static_cast<double>(rangeFrom));
    QCOMPARE(controller.historyToMs(), static_cast<double>(rangeTo));

    // A whole Beijing-day window restores the day label without a second setter.
    controller.setHistoryRange(static_cast<double>(expectedFrom),
                               static_cast<double>(expectedTo));
    QCOMPARE(controller.historyDate(),
             day.toString(QStringLiteral("yyyy-MM-dd")));

    // Quick ranges count Beijing days from today's 00:00 CST: "Today" starts
    // at Beijing midnight and reports back as 1.
    const QDate beijingToday =
        QDateTime::currentDateTimeUtc().toTimeZone(beijing).date();
    const qint64 beijingTodayStart =
        QDateTime(beijingToday, QTime(0, 0), beijing).toMSecsSinceEpoch();
    controller.setHistoryQuickRange(1);
    QCOMPARE(controller.historyFromMs(),
             static_cast<double>(beijingTodayStart));
    QCOMPARE(controller.historyToMs(), 0.0);
    QCOMPARE(controller.historyQuickRangeDays(), 1);
    controller.setHistoryQuickRange(7);
    const qint64 beijingSevenDayStart =
        QDateTime(beijingToday.addDays(-6), QTime(0, 0), beijing)
            .toMSecsSinceEpoch();
    QCOMPARE(controller.historyFromMs(),
             static_cast<double>(beijingSevenDayStart));
    QCOMPARE(controller.historyQuickRangeDays(), 7);
    // A custom window is not one of the quick buttons.
    controller.setHistoryRange(static_cast<double>(rangeFrom),
                               static_cast<double>(rangeTo));
    QCOMPARE(controller.historyQuickRangeDays(), -1);

    // Zero on both ends clears the window and returns to the newest page.
    controller.setHistoryRange(0, 0);
    QCOMPARE(controller.historyFromMs(), 0.0);
    QCOMPARE(controller.historyToMs(), 0.0);
    QVERIFY(controller.historyDate().isEmpty());
}


void TestEngineController::mergedHistoryPairsLegs()
{
    // get_trade_history returns raw fills. The UI needs one row per round
    // trip: the entry and exit legs of a venue position must fold into one
    // order, while a pre-v2 row with no venue id stays on its own.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    const QJsonArray rows{
        QJsonObject{ { QStringLiteral("order_id"), QStringLiteral("paper-cfd-9") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("xau_team:m1:000009") },
                     { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
                     { QStringLiteral("side"), QStringLiteral("buy") },
                     { QStringLiteral("quantity"), 0.01 },
                     { QStringLiteral("price"), 3600.0 },
                     { QStringLiteral("time_ms"), 1000000 },
                     { QStringLiteral("fees"), 0.06 },
                     { QStringLiteral("pnl"), 0.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("xau_team:m1:000009") },
                     { QStringLiteral("market_type"), QStringLiteral("cfd") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-9") } },
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper_exit_pp-9_1") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("paper_exit_pp-9_1") },
                     { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 0.01 },
                     { QStringLiteral("price"), 3610.0 },
                     { QStringLiteral("time_ms"), 2000000 },
                     { QStringLiteral("fees"), 0.0 },
                     { QStringLiteral("pnl"), 10.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("paper_exit") },
                     { QStringLiteral("market_type"), QStringLiteral("cfd") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-9") },
                     // Close-only excursions persist on the exit fill.
                     { QStringLiteral("mfe_usd"), 12.5 },
                     { QStringLiteral("mae_usd"), -3.0 } },
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("close_XAUUSD_Buy_1") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("close_XAUUSD_Buy_1") },
                     { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 0.01 },
                     { QStringLiteral("price"), 3550.0 },
                     { QStringLiteral("time_ms"), 500000 },
                     { QStringLiteral("fees"), 0.0 },
                     { QStringLiteral("pnl"), 2.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("close_XAUUSD_Buy_1") },
                     { QStringLiteral("market_type"), QStringLiteral("cfd") },
                     { QStringLiteral("exchange_position_id"), QString() } },
        // A pre-fix paper-futures close: the venue stamped it paper-fut-N, so
        // there is no exit prefix — the merge must infer it from the side.
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper-fut-1") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-1") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("buy") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3000.0 },
                     { QStringLiteral("time_ms"), 3000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 0.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"), QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-10") } },
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper-fut-2") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-2") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3010.0 },
                     { QStringLiteral("time_ms"), 4000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 1.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"), QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-10") } },
        // A partial reduce-only close (4 of 10) must NOT close the round trip.
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper-fut-3") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-3") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("buy") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3000.0 },
                     { QStringLiteral("time_ms"), 10000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 0.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"), QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-11") } },
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper-fut-4") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-4") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 4.0 },
                     { QStringLiteral("price"), 3010.0 },
                     { QStringLiteral("time_ms"), 20000 },
                     { QStringLiteral("fees"), 0.004 },
                     { QStringLiteral("pnl"), 0.4 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"), QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-11") } },
        // A lone untagged close (entry outside the fetched window) is an
        // orphan exit, not a phantom open trade.
        QJsonObject{ { QStringLiteral("order_id"),
                       QStringLiteral("paper-fut-5") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-5") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3000.0 },
                     { QStringLiteral("time_ms"), 30000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 1.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"), QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"),
                       QStringLiteral("pp-12") } },
        // A live-futures pair carries no venue position id; the engine-local
        // position_id is the grouping key (schema v4, 2026-12-13).
        QJsonObject{ { QStringLiteral("order_id"), QStringLiteral("sig-7") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-7") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("buy") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3000.0 },
                     { QStringLiteral("time_ms"), 40000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 0.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"),
                       QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"), QString() },
                     { QStringLiteral("position_id"),
                       QStringLiteral("ETH_USDT_Buy_7") } },
        QJsonObject{ { QStringLiteral("order_id"), QStringLiteral("sig-8") },
                     { QStringLiteral("client_order_id"),
                       QStringLiteral("sig-8") },
                     { QStringLiteral("symbol"), QStringLiteral("ETH_USDT") },
                     { QStringLiteral("side"), QStringLiteral("sell") },
                     { QStringLiteral("quantity"), 10.0 },
                     { QStringLiteral("price"), 3010.0 },
                     { QStringLiteral("time_ms"), 50000 },
                     { QStringLiteral("fees"), 0.01 },
                     { QStringLiteral("pnl"), 2.0 },
                     { QStringLiteral("status"), QStringLiteral("filled") },
                     { QStringLiteral("strategy"),
                       QStringLiteral("eth_momentum_scalper_ETH_USDT") },
                     { QStringLiteral("market_type"),
                       QStringLiteral("futures") },
                     { QStringLiteral("exchange_position_id"), QString() },
                     { QStringLiteral("position_id"),
                       QStringLiteral("ETH_USDT_Buy_7") } },
    };

    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context, [peer, &buffers, rows]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());
                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }
                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));
                    if (request.value(QStringLiteral("method")).toString()
                        == QStringLiteral("get_trade_history"))
                    {
                        reply[QStringLiteral("result")] = QJsonObject{
                            { QStringLiteral("rows"), rows },
                            { QStringLiteral("summary"),
                              QJsonObject{ { QStringLiteral("count"), 3 } } },
                        };
                    }
                    else
                    {
                        QJsonValue result;
                        if (resultFor(request, result))
                        {
                            reply[QStringLiteral("result")] = result;
                        }
                        else
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32601 },
                                { QStringLiteral("message"),
                                  QStringLiteral("method not found") },
                            };
                        }
                    }
                    peer->write(
                        QJsonDocument(reply).toJson(QJsonDocument::Compact)
                        + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"),
                               server.serverPort(), false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.connectionState()
                                 == EngineController::ConnectionState::Ready,
                             5000);
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(controller.mergedTradeHistory().size() == 6, 5000);

    const QVariantList orders = controller.mergedTradeHistory();
    const QVariantMap paired = orders.at(0).toMap();
    QCOMPARE(paired.value(QStringLiteral("key")).toString(),
             QStringLiteral("pp-9"));
    QCOMPARE(paired.value(QStringLiteral("side")).toString(),
             QStringLiteral("buy"));
    QCOMPARE(paired.value(QStringLiteral("status")).toString(),
             QStringLiteral("closed"));
    QCOMPARE(paired.value(QStringLiteral("entry_price")).toDouble(), 3600.0);
    QCOMPARE(paired.value(QStringLiteral("exit_price")).toDouble(), 3610.0);
    QCOMPARE(paired.value(QStringLiteral("gross_pnl")).toDouble(), 10.0);
    QCOMPARE(paired.value(QStringLiteral("fees")).toDouble(), 0.06);
    // Net PnL subtracts both legs' fees, so the row reconciles with the
    // Fees column (2026-12-13: the UI showed gross PnL under "Net PnL").
    QCOMPARE(paired.value(QStringLiteral("net_pnl")).toDouble(), 9.94);
    // A strategy entry closed by the engine is not a manual order.
    QCOMPARE(paired.value(QStringLiteral("manual")).toBool(), false);
    // The round trip carries the exit row's peak/trough excursions.
    QCOMPARE(paired.value(QStringLiteral("mfe_usd")).toDouble(), 12.5);
    QCOMPARE(paired.value(QStringLiteral("mae_usd")).toDouble(), -3.0);
    const QVariantList legs = paired.value(QStringLiteral("legs")).toList();
    QCOMPARE(legs.size(), 2);
    QCOMPARE(legs.at(0).toMap().value(QStringLiteral("side")).toString(),
             QStringLiteral("buy"));
    QCOMPARE(legs.at(0).toMap().value(QStringLiteral("is_exit")).toBool(),
             false);
    QCOMPARE(legs.at(1).toMap().value(QStringLiteral("is_exit")).toBool(),
             true);

    // The id-less legacy exit is its own single-leg order.
    const QVariantMap unpaired = orders.at(1).toMap();
    QCOMPARE(unpaired.value(QStringLiteral("legs")).toList().size(), 1);

    // A lone untagged close (entry outside the window) is an orphan exit.
    const QVariantMap orphan = orders.at(3).toMap();
    QCOMPARE(orphan.value(QStringLiteral("key")).toString(),
             QStringLiteral("pp-12"));
    QCOMPARE(orphan.value(QStringLiteral("status")).toString(),
             QStringLiteral("closed"));
    QCOMPARE(orphan.value(QStringLiteral("exit_time_ms")).toLongLong(),
             static_cast<qint64>(30000));
    // The close row must not be reused as the entry: no open time, entry
    // price or side is known for an orphan exit (2026-12-17 manual trades).
    QVERIFY(orphan.value(QStringLiteral("orphan")).toBool());
    QCOMPARE(orphan.value(QStringLiteral("entry_time_ms")).toLongLong(),
             static_cast<qint64>(0));
    QCOMPARE(orphan.value(QStringLiteral("entry_price")).toDouble(), 0.0);
    QVERIFY(orphan.value(QStringLiteral("side")).toString().isEmpty());

    // A partial reduce-only close (4 of 10) stays open: the remaining six
    // lots must not disappear behind a fabricated close time.
    const QVariantMap partial = orders.at(4).toMap();
    QCOMPARE(partial.value(QStringLiteral("key")).toString(),
             QStringLiteral("pp-11"));
    QCOMPARE(partial.value(QStringLiteral("status")).toString(),
             QStringLiteral("open"));
    QCOMPARE(partial.value(QStringLiteral("quantity")).toDouble(), 10.0);
    const QVariantList partialLegs =
        partial.value(QStringLiteral("legs")).toList();
    QCOMPARE(partialLegs.at(1).toMap()
                 .value(QStringLiteral("is_exit")).toBool(),
             true);

    // The unprefixed paper-futures full close is inferred from its side:
    // status closed and a real close time, not an eternal "open" row.
    const QVariantMap inferred = orders.at(5).toMap();
    QCOMPARE(inferred.value(QStringLiteral("key")).toString(),
             QStringLiteral("pp-10"));
    QCOMPARE(inferred.value(QStringLiteral("status")).toString(),
             QStringLiteral("closed"));
    QCOMPARE(inferred.value(QStringLiteral("exit_time_ms")).toLongLong(),
             static_cast<qint64>(4000));
    QCOMPARE(inferred.value(QStringLiteral("pnl")).toDouble(), 1.0);
    const QVariantList inferredLegs =
        inferred.value(QStringLiteral("legs")).toList();
    QCOMPARE(inferredLegs.at(1).toMap()
                 .value(QStringLiteral("is_exit")).toBool(),
             true);

    // A live-futures pair (no venue position id) folds on the engine
    // position id instead, so the entry and exit still render as one order.
    const QVariantMap livePair = orders.at(2).toMap();
    QCOMPARE(livePair.value(QStringLiteral("key")).toString(),
             QStringLiteral("ETH_USDT_Buy_7"));
    QCOMPARE(livePair.value(QStringLiteral("status")).toString(),
             QStringLiteral("closed"));
    QCOMPARE(livePair.value(QStringLiteral("gross_pnl")).toDouble(), 2.0);
    QCOMPARE(livePair.value(QStringLiteral("net_pnl")).toDouble(), 1.98);
    QCOMPARE(livePair.value(QStringLiteral("legs")).toList().size(), 2);
}


void TestEngineController::historyPaginationAppendsOlderRows()
{
    // The history page is capped at 500 rows. "Load older" must ask for rows
    // strictly before the oldest one shown and APPEND them, never replace the
    // current page.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QVector<QJsonObject> requests;
    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context,
                    [peer, &buffers, &requests]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());
                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }
                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    requests.append(request);
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));
                    if (request.value(QStringLiteral("method")).toString()
                        == QStringLiteral("get_trade_history"))
                    {
                        const QJsonObject params =
                            request.value(QStringLiteral("params")).toObject();
                        QJsonArray rows;
                        if (params.contains(QStringLiteral("to_ms")))
                        {
                            // Older page: a single row below the anchor.
                            rows.append(QJsonObject{
                                { QStringLiteral("order_id"),
                                  QStringLiteral("old-1") },
                                { QStringLiteral("time_ms"), 500000 },
                                { QStringLiteral("symbol"),
                                  QStringLiteral("XAUUSD") },
                                { QStringLiteral("side"),
                                  QStringLiteral("buy") },
                                { QStringLiteral("quantity"), 0.01 },
                                { QStringLiteral("price"), 3500.0 },
                                { QStringLiteral("fees"), 0.06 },
                                { QStringLiteral("pnl"), 0.0 },
                                { QStringLiteral("status"),
                                  QStringLiteral("filled") },
                                { QStringLiteral("strategy"), QString() },
                                { QStringLiteral("market_type"),
                                  QStringLiteral("cfd") },
                                { QStringLiteral("exchange_position_id"),
                                  QString() },
                            });
                        }
                        else
                        {
                            for (int i = 0; i < 500; ++i)
                            {
                                rows.append(QJsonObject{
                                    { QStringLiteral("order_id"),
                                      QStringLiteral("row-")
                                          + QString::number(i) },
                                    { QStringLiteral("time_ms"),
                                      1000000 - i * 1000 },
                                    { QStringLiteral("symbol"),
                                      QStringLiteral("XAUUSD") },
                                    { QStringLiteral("side"),
                                      QStringLiteral("buy") },
                                    { QStringLiteral("quantity"), 0.01 },
                                    { QStringLiteral("price"), 3500.0 },
                                    { QStringLiteral("fees"), 0.06 },
                                    { QStringLiteral("pnl"), 0.0 },
                                    { QStringLiteral("status"),
                                      QStringLiteral("filled") },
                                    { QStringLiteral("strategy"), QString() },
                                    { QStringLiteral("market_type"),
                                      QStringLiteral("cfd") },
                                    { QStringLiteral("exchange_position_id"),
                                      QString() },
                                });
                            }
                        }
                        reply[QStringLiteral("result")] = QJsonObject{
                            { QStringLiteral("rows"), rows },
                            { QStringLiteral("summary"),
                              QJsonObject{ { QStringLiteral("count"),
                                             rows.size() } } },
                        };
                    }
                    else
                    {
                        QJsonValue result;
                        if (resultFor(request, result))
                        {
                            reply[QStringLiteral("result")] = result;
                        }
                        else
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32601 },
                                { QStringLiteral("message"),
                                  QStringLiteral("method not found") },
                            };
                        }
                    }
                    peer->write(
                        QJsonDocument(reply).toJson(QJsonDocument::Compact)
                        + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"),
                               server.serverPort(), false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.connectionState()
                                 == EngineController::ConnectionState::Ready,
                             5000);
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(controller.tradeHistory().size() == 500, 5000);
    QVERIFY(controller.canLoadOlderHistory());

    controller.fetchOlderTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(controller.tradeHistory().size() == 501, 5000);
    QVERIFY(!controller.canLoadOlderHistory());

    // The second page was requested strictly below the oldest shown row
    // (1_000_000 - 499*1000 = 501_000).
    bool sawWindow = false;
    for (const QJsonObject& request : requests)
    {
        if (request.value(QStringLiteral("method")).toString()
            != QStringLiteral("get_trade_history"))
        {
            continue;
        }
        const QJsonObject params =
            request.value(QStringLiteral("params")).toObject();
        if (params.contains(QStringLiteral("to_ms"))
            && qint64(params.value(QStringLiteral("to_ms")).toDouble())
                   == 500999)
        {
            sawWindow = true;
        }
    }
    QVERIFY(sawWindow);
    QCOMPARE(controller.tradeHistory().last().toMap()
                 .value(QStringLiteral("order_id")).toString(),
             QStringLiteral("old-1"));

    // A later head refresh (the live timers / Refresh) must merge the fresh
    // head with the older page instead of replacing the whole list and losing
    // the operator's loaded history.
    const auto headRequestCount = [&]()
    {
        int count = 0;
        for (const QJsonObject& request : requests)
        {
            if (QStringLiteral("get_trade_history")
                    == request.value(QStringLiteral("method")).toString()
                && !request.value(QStringLiteral("params"))
                        .toObject()
                        .contains(QStringLiteral("to_ms")))
            {
                ++count;
            }
        }
        return count;
    };
    const int headsBefore = headRequestCount();
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(([&]()
    {
        return headRequestCount() > headsBefore
               && controller.tradeHistory().size() == 501
               && controller.tradeHistory().last().toMap()
                          .value(QStringLiteral("order_id")).toString()
                      == QStringLiteral("old-1");
    }()), 5000);
}

void TestEngineController::freshnessAndPerKindErrors()
{
    // 1. Every poll kind records its own success time. The pages depend on
    //    these timestamps for their "updated Ns ago" labels, so a regression
    //    here would silently turn every freshness label into "waiting".
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    // 2. Fail get_trade_history, an on-demand method that is not polled, so
    //    no later failure re-arms the error. The old controller cleared its
    //    single error string on ANY successful reply; the per-kind map must
    //    keep this one until the same kind succeeds.
    bool failHistory = true;

    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&server, &buffers,
                                                            &context, &failHistory]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context, [peer, &buffers, &failHistory]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());

                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }

                    const QJsonObject request = QJsonDocument::fromJson(line).object();
                    const QString method =
                        request.value(QStringLiteral("method")).toString();
                    QJsonValue result;
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] = request.value(QStringLiteral("id"));

                    if (failHistory && QStringLiteral("get_trade_history") == method)
                    {
                        reply[QStringLiteral("error")] = QJsonObject{
                            { QStringLiteral("code"), -32000 },
                            { QStringLiteral("message"),
                              QStringLiteral("history unavailable") },
                        };
                    }
                    else if (resultFor(request, result))
                    {
                        reply[QStringLiteral("result")] = result;
                    }
                    else
                    {
                        reply[QStringLiteral("error")] = QJsonObject{
                            { QStringLiteral("code"), -32601 },
                            { QStringLiteral("message"),
                              QStringLiteral("method not found: ") + method },
                        };
                    }
                    peer->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"), server.serverPort(),
                               false, QString());

    QTRY_VERIFY_WITH_TIMEOUT(controller.lastStatusMs() > 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastPositionsMs() > 0, 5000);

    // 3. One failing history request; afterwards only unrelated polls run.
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.lastError().isEmpty(), 5000);

    // 4. Several status/positions/orders successes follow (they run at
    //    2 Hz / 0.5 Hz). The history error must survive all of them.
    QTest::qWait(2500);
    QVERIFY(controller.lastStatusMs() > 0);
    QVERIFY2(!controller.lastError().isEmpty(),
             "an unrelated successful poll cleared the history error");

    // 5. Once the same kind succeeds, its own error clears.
    failHistory = false;
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastError().isEmpty(), 5000);

    controller.disconnectFromEngine();
}

void TestEngineController::closePositionSendsFullClose()
{
    // 1. Scripted control socket. It answers the polls the controller issues
    //    and records every close_position request so the test can inspect the
    //    exact wire params.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QList<QJsonObject> closeRequests;
    QHash<QTcpSocket*, QByteArray> buffers;
    // The same fixture flips this to cover the engine-rejection path.
    bool failClose = false;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context,
            [&server, &buffers, &context, &closeRequests, &failClose]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context,
                    [peer, &buffers, &closeRequests, &failClose]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());

                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }

                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    const QString method =
                        request.value(QStringLiteral("method")).toString();
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));

                    if (QStringLiteral("close_position") == method)
                    {
                        closeRequests.append(request);
                        if (failClose)
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32000 },
                                { QStringLiteral("message"),
                                  QStringLiteral(
                                      "close_position: position not found") },
                            };
                        }
                        else
                        {
                            reply[QStringLiteral("result")] = QJsonObject{
                                { QStringLiteral("order_id"),
                                  QStringLiteral("XAUUSD_Buy_1") },
                                { QStringLiteral("status"), 3 },
                                { QStringLiteral("submit_time"), 1 },
                            };
                        }
                    }
                    else
                    {
                        QJsonValue result;
                        if (resultFor(request, result))
                        {
                            reply[QStringLiteral("result")] = result;
                        }
                        else
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32601 },
                                { QStringLiteral("message"),
                                  QStringLiteral("method not found: ")
                                      + method },
                            };
                        }
                    }
                    peer->write(QJsonDocument(reply).toJson(
                                    QJsonDocument::Compact) + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"), server.serverPort(),
                               false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastPositionsMs() > 0, 5000);

    // 2. Full close: the request carries position_id and omits quantity,
    //    which is the engine's "close the whole position" contract.
    QSignalSpy spy(&controller, &EngineController::closePositionFinished);
    controller.closePosition(QStringLiteral("XAUUSD_Buy_1"));
    QVERIFY(controller.closePositionInFlight());
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 5000);
    QCOMPARE(spy.first().at(0).toBool(), true);
    QVERIFY(!controller.closePositionInFlight());
    QCOMPARE(closeRequests.size(), 1);
    {
        const QJsonObject params =
            closeRequests.first().value(QStringLiteral("params")).toObject();
        QCOMPARE(params.value(QStringLiteral("position_id")).toString(),
                 QStringLiteral("XAUUSD_Buy_1"));
        QVERIFY(!params.contains(QStringLiteral("quantity")));
    }

    // 3. Partial close: a positive quantity is forwarded verbatim.
    controller.closePosition(QStringLiteral("XAUUSD_Buy_1"), 0.01);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 2, 5000);
    QCOMPARE(closeRequests.size(), 2);
    QCOMPARE(closeRequests.last()
                 .value(QStringLiteral("params")).toObject()
                 .value(QStringLiteral("quantity")).toDouble(),
             0.01);

    // 4. Engine rejection: the error reaches the one-shot signal and the
    //    in-flight flag clears so the Close button re-enables.
    failClose = true;
    controller.closePosition(QStringLiteral("XAUUSD_Buy_1"));
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 3, 5000);
    QCOMPARE(spy.last().at(0).toBool(), false);
    QVERIFY(spy.last().at(1).toString().contains(
        QStringLiteral("position not found")));
    QVERIFY(!controller.closePositionInFlight());

    controller.disconnectFromEngine();
}

void TestEngineController::externalOrdersGateRoundTrip()
{
    // 1. Scripted control socket. get_status reports the mutable `gate`, and
    //    set_external_orders records the request and flips it, so the
    //    controller must take the value from the engine reply rather than
    //    assume the one it asked for.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    bool gate = false;
    bool failGate = false;
    QList<QJsonObject> gateRequests;
    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context,
            [&server, &buffers, &context, &gate, &failGate, &gateRequests]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context,
                    [peer, &buffers, &gate, &failGate, &gateRequests]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());

                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }

                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    const QString method =
                        request.value(QStringLiteral("method")).toString();
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));

                    if (QStringLiteral("set_external_orders") == method)
                    {
                        gateRequests.append(request);
                        if (failGate)
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32000 },
                                { QStringLiteral("message"),
                                  QStringLiteral("set_external_orders: engine "
                                                 "rejected the write") },
                            };
                        }
                        else
                        {
                            gate = request.value(QStringLiteral("params"))
                                       .toObject()
                                       .value(QStringLiteral("enabled"))
                                       .toBool();
                            reply[QStringLiteral("result")] = QJsonObject{
                                { QStringLiteral("external_orders_enabled"),
                                  gate },
                            };
                        }
                    }
                    else
                    {
                        QJsonValue result;
                        if (resultFor(request, result, gate))
                        {
                            reply[QStringLiteral("result")] = result;
                        }
                        else
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32601 },
                                { QStringLiteral("message"),
                                  QStringLiteral("method not found: ") + method },
                            };
                        }
                    }
                    peer->write(QJsonDocument(reply).toJson(
                                    QJsonDocument::Compact) + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"), server.serverPort(),
                               false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastStatusMs() > 0, 5000);

    // 2. The status poll seeds the property; the gate starts closed.
    QVERIFY(!controller.externalOrdersEnabled());
    QSignalSpy inFlight(&controller,
                        &EngineController::externalOrdersInFlightChanged);

    // 3. Enabling writes exactly {enabled:true}; the property follows the
    //    engine's reply, and the in-flight flag brackets the request.
    controller.setExternalOrdersEnabled(true);
    QVERIFY(controller.externalOrdersInFlight());
    QTRY_VERIFY_WITH_TIMEOUT(!controller.externalOrdersInFlight(), 5000);
    QCOMPARE(gateRequests.size(), 1);
    QCOMPARE(gateRequests.first()
                 .value(QStringLiteral("params")).toObject()
                 .value(QStringLiteral("enabled")).toBool(),
             true);
    QVERIFY(controller.externalOrdersEnabled());
    QVERIFY(inFlight.count() >= 2);

    // 4. A rejected write leaves the property at the engine's last confirmed
    //    value, clears the in-flight flag and surfaces the error.
    failGate = true;
    controller.setExternalOrdersEnabled(false);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.externalOrdersInFlight(), 5000);
    QCOMPARE(gateRequests.size(), 2);
    QVERIFY(controller.externalOrdersEnabled());
    QVERIFY(controller.lastError().contains(
        QStringLiteral("engine rejected the write")));

    // 5. Disabling round-trips once the engine accepts writes again.
    failGate = false;
    controller.setExternalOrdersEnabled(false);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.externalOrdersInFlight(), 5000);
    QCOMPARE(gateRequests.size(), 3);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.externalOrdersEnabled(), 5000);

    controller.disconnectFromEngine();
}

void TestEngineController::accountControllersFanOutExternalOrders()
{
    // 1. Two scripted follower stacks. Each answers get_status with its own
    //    mutable gate flag and records every set_external_orders request, so
    //    the test proves the client arms and disarms followers together and
    //    rejects the old "follower is always open" shortcut.
    struct FollowerSocket
    {
        QTcpServer server;
        bool gate{ false };
        QList<QJsonObject> gateRequests;
        QHash<QTcpSocket*, QByteArray> buffers;
    };

    QObject context;
    const auto serveFollower = [&context](FollowerSocket& follower)
    {
        QObject::connect(&follower.server, &QTcpServer::newConnection,
                         &context, [&follower, &context]()
        {
            while (follower.server.hasPendingConnections())
            {
                QTcpSocket* peer = follower.server.nextPendingConnection();
                follower.buffers.insert(peer, QByteArray{});
                QObject::connect(peer, &QTcpSocket::readyRead, &context,
                                 [peer, &follower]()
                {
                    QByteArray& buffer = follower.buffers[peer];
                    buffer.append(peer->readAll());

                    int newline = buffer.indexOf('\n');
                    while (newline >= 0)
                    {
                        const QByteArray line = buffer.left(newline);
                        buffer.remove(0, newline + 1);
                        newline = buffer.indexOf('\n');
                        if (line.trimmed().isEmpty())
                        {
                            continue;
                        }

                        const QJsonObject request =
                            QJsonDocument::fromJson(line).object();
                        const QString method =
                            request.value(QStringLiteral("method")).toString();
                        QJsonObject reply;
                        reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                        reply[QStringLiteral("id")] =
                            request.value(QStringLiteral("id"));

                        if (QStringLiteral("set_external_orders") == method)
                        {
                            follower.gateRequests.append(request);
                            follower.gate =
                                request.value(QStringLiteral("params"))
                                    .toObject()
                                    .value(QStringLiteral("enabled"))
                                    .toBool();
                            reply[QStringLiteral("result")] = QJsonObject{
                                { QStringLiteral("external_orders_enabled"),
                                  follower.gate },
                            };
                        }
                        else
                        {
                            QJsonValue result;
                            if (resultFor(request, result, follower.gate))
                            {
                                reply[QStringLiteral("result")] = result;
                            }
                            else
                            {
                                reply[QStringLiteral("error")] = QJsonObject{
                                    { QStringLiteral("code"), -32601 },
                                    { QStringLiteral("message"),
                                      QStringLiteral("method not found: ")
                                          + method },
                                };
                            }
                        }
                        peer->write(QJsonDocument(reply).toJson(
                                        QJsonDocument::Compact) + '\n');
                        peer->flush();
                    }
                });
            }
        });
    };

    FollowerSocket first;
    FollowerSocket second;
    QVERIFY(first.server.listen(QHostAddress::LocalHost, 0));
    QVERIFY(second.server.listen(QHostAddress::LocalHost, 0));
    serveFollower(first);
    serveFollower(second);

    QVariantMap firstAccount;
    firstAccount[QStringLiteral("id")] = QStringLiteral("acct-first");
    firstAccount[QStringLiteral("name")] = QStringLiteral("First");
    firstAccount[QStringLiteral("port")] = first.server.serverPort();
    QVariantMap secondAccount;
    secondAccount[QStringLiteral("id")] = QStringLiteral("acct-second");
    secondAccount[QStringLiteral("name")] = QStringLiteral("Second");
    secondAccount[QStringLiteral("port")] = second.server.serverPort();

    AccountControllers controllers;
    controllers.sync(QVariantList{ firstAccount, secondAccount });
    QCOMPARE(controllers.controllers().size(), 2);

    auto* firstController = qobject_cast<EngineController*>(
        controllers.controllerFor(QStringLiteral("acct-first")));
    auto* secondController = qobject_cast<EngineController*>(
        controllers.controllerFor(QStringLiteral("acct-second")));
    QVERIFY(firstController != nullptr);
    QVERIFY(secondController != nullptr);

    controllers.connectAll();
    QTRY_VERIFY_WITH_TIMEOUT(
        firstController->connectionState() == EngineController::ConnectionState::Ready, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(
        secondController->connectionState() == EngineController::ConnectionState::Ready, 5000);

    // 2. Followers start with the engine gate closed; the combined property
    //    is false until every follower is armed.
    QVERIFY(!first.gate);
    QVERIFY(!second.gate);
    QVERIFY(!controllers.externalOrdersEnabled());

    // 3. One master call arms both followers.
    controllers.setExternalOrdersEnabled(true);
    QTRY_VERIFY_WITH_TIMEOUT(first.gate && second.gate, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(controllers.externalOrdersEnabled(), 5000);
    QCOMPARE(first.gateRequests.size(), 1);
    QCOMPARE(second.gateRequests.size(), 1);
    QCOMPARE(first.gateRequests.first()
                 .value(QStringLiteral("params")).toObject()
                 .value(QStringLiteral("enabled")).toBool(),
             true);

    // 4. One master call disarms both followers again.
    controllers.setExternalOrdersEnabled(false);
    QTRY_VERIFY_WITH_TIMEOUT(!first.gate && !second.gate, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!controllers.externalOrdersEnabled(), 5000);
    QCOMPARE(first.gateRequests.size(), 2);
    QCOMPARE(second.gateRequests.size(), 2);

    // 5. A choice made while followers are disconnected is remembered: no
    //    request is sent until each follower is Ready, then it is armed
    //    automatically (this is what happens when the operator confirms the
    //    startup prompt before the follower sockets finish attaching).
    controllers.disconnectAll();
    QTRY_VERIFY_WITH_TIMEOUT(
        firstController->connectionState() == EngineController::ConnectionState::Disconnected,
        5000);
    QTRY_VERIFY_WITH_TIMEOUT(
        secondController->connectionState() == EngineController::ConnectionState::Disconnected,
        5000);
    const int beforeFirst = first.gateRequests.size();
    const int beforeSecond = second.gateRequests.size();
    controllers.setExternalOrdersEnabled(true);
    QCOMPARE(first.gateRequests.size(), beforeFirst);
    QCOMPARE(second.gateRequests.size(), beforeSecond);

    controllers.connectAll();
    QTRY_VERIFY_WITH_TIMEOUT(first.gate && second.gate, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(controllers.externalOrdersEnabled(), 5000);
    QCOMPARE(first.gateRequests.size(), beforeFirst + 1);
    QCOMPARE(second.gateRequests.size(), beforeSecond + 1);

    controllers.disconnectAll();
}

void TestEngineController::dailyPnlRollup()
{
    // The Daily P&L view is a pure roll-up: same rows in, one bucket per
    // Beijing (UTC+8) calendar day out. No socket is needed.
    EngineController controller;

    const auto closed = [](const QString& day, double pnl, double fees)
    {
        QVariantMap row;
        row[QStringLiteral("dateKey")] = day;
        row[QStringLiteral("status")] = QStringLiteral("closed");
        row[QStringLiteral("pnl")] = pnl;
        row[QStringLiteral("fees")] = fees;
        return QVariant(row);
    };

    QVariantMap openRow;
    openRow[QStringLiteral("dateKey")] = QStringLiteral("2026-12-08");
    openRow[QStringLiteral("status")] = QStringLiteral("open");
    openRow[QStringLiteral("fees")] = 0.5;

    // No dateKey: the Beijing (UTC+8) calendar day is derived from
    // exit_time_ms.
    const QTimeZone beijing = QTimeZone::fromSecondsAheadOfUtc(8 * 3600);
    const QDateTime stamp(QDate(2026, 12, 7), QTime(12, 0), beijing);
    QVariantMap derived;
    derived[QStringLiteral("status")] = QStringLiteral("closed");
    derived[QStringLiteral("pnl")] = 5.0;
    derived[QStringLiteral("fees")] = 0.0;
    derived[QStringLiteral("exit_time_ms")] =
        static_cast<qint64>(stamp.toMSecsSinceEpoch());

    // Beijing midnight is the day boundary: one millisecond before
    // 2026-12-16 00:00 CST still belongs to the 15th (23:59:59.999 on the
    // 15th); 00:00:00.000 CST opens the 16th (16:00Z on the 15th).
    const qint64 beijingMidnight =
        QDateTime(QDate(2026, 12, 16), QTime(0, 0), beijing)
            .toMSecsSinceEpoch();
    QVariantMap beforeMidnight;
    beforeMidnight[QStringLiteral("status")] = QStringLiteral("closed");
    beforeMidnight[QStringLiteral("pnl")] = 1.0;
    beforeMidnight[QStringLiteral("fees")] = 0.0;
    beforeMidnight[QStringLiteral("exit_time_ms")] = beijingMidnight - 1;
    QVariantMap atMidnight = beforeMidnight;
    atMidnight[QStringLiteral("exit_time_ms")] = beijingMidnight;

    const QVariantList days = controller.dailyPnl(QVariantList{
        closed(QStringLiteral("2026-12-09"), 10.0, 1.0),
        closed(QStringLiteral("2026-12-09"), -4.0, 1.0),
        QVariant(openRow),
        QVariant(derived),
        QVariant(beforeMidnight),
        QVariant(atMidnight),
    });

    QCOMPARE(days.size(), 5);

    // Newest Beijing day first: the two boundary rows split 12-16 / 12-15.
    const QVariantMap newest = days.at(0).toMap();
    QCOMPARE(newest.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-16"));
    QCOMPARE(newest.value(QStringLiteral("trades")).toInt(), 1);
    QCOMPARE(newest.value(QStringLiteral("net")).toDouble(), 1.0);
    const QVariantMap previous = days.at(1).toMap();
    QCOMPARE(previous.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-15"));
    QCOMPARE(previous.value(QStringLiteral("trades")).toInt(), 1);
    QCOMPARE(previous.value(QStringLiteral("net")).toDouble(), 1.0);

    // Two closed trips, one winner. Net is after fees:
    // (10 - 1) + (-4 - 1) = 4.
    const QVariantMap third = days.at(2).toMap();
    QCOMPARE(third.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-09"));
    QCOMPARE(third.value(QStringLiteral("trades")).toInt(), 2);
    QCOMPARE(third.value(QStringLiteral("open")).toInt(), 0);
    QCOMPARE(third.value(QStringLiteral("wins")).toInt(), 1);
    QCOMPARE(third.value(QStringLiteral("net")).toDouble(), 4.0);
    QCOMPARE(third.value(QStringLiteral("fees")).toDouble(), 2.0);
    QCOMPARE(third.value(QStringLiteral("winRate")).toDouble(), 0.5);

    // An open trip is counted separately and contributes fees, not net.
    const QVariantMap fourth = days.at(3).toMap();
    QCOMPARE(fourth.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-08"));
    QCOMPARE(fourth.value(QStringLiteral("trades")).toInt(), 0);
    QCOMPARE(fourth.value(QStringLiteral("open")).toInt(), 1);
    QCOMPARE(fourth.value(QStringLiteral("net")).toDouble(), 0.0);
    QCOMPARE(fourth.value(QStringLiteral("fees")).toDouble(), 0.5);

    // The derived day lands on the stamp's Beijing calendar date.
    const QVariantMap fifth = days.at(4).toMap();
    QCOMPARE(fifth.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-07"));
    QCOMPARE(fifth.value(QStringLiteral("trades")).toInt(), 1);
    QCOMPARE(fifth.value(QStringLiteral("net")).toDouble(), 5.0);
}

void TestEngineController::dailyPnlSplitsManualAndStrategy()
{
    // The Daily P&L roll-up splits realised net into strategy vs manual by
    // opening origin; the overall net is always their sum.
    EngineController controller;

    const auto row = [](const QString& day, const QString& status, double pnl,
                        double fees, const QVariantMap& extra = {})
    {
        QVariantMap m;
        m[QStringLiteral("dateKey")] = day;
        m[QStringLiteral("status")] = status;
        m[QStringLiteral("pnl")] = pnl;
        m[QStringLiteral("fees")] = fees;
        for (auto it = extra.cbegin(); it != extra.cend(); ++it)
        {
            m.insert(it.key(), it.value());
        }
        return QVariant(m);
    };
    const auto leg = [](const QString& orderId, bool isExit,
                        const QString& strategy,
                        const QString& clientId = QString())
    {
        QVariantMap m;
        m[QStringLiteral("order_id")] = orderId;
        m[QStringLiteral("is_exit")] = isExit;
        m[QStringLiteral("strategy")] = strategy;
        m[QStringLiteral("client_order_id")] =
            clientId.isEmpty() ? orderId : clientId;
        return QVariant(m);
    };

    // 2026-12-21: explicit manual flags, plus an open manual trip whose fee
    // counts in the Fees column without entering any realised net.
    const QVariantList days = controller.dailyPnl(QVariantList{
        row(QStringLiteral("2026-12-21"), QStringLiteral("closed"), 10.0, 1.0,
            { { QStringLiteral("manual"), false } }),
        row(QStringLiteral("2026-12-21"), QStringLiteral("closed"), 4.0, 1.0,
            { { QStringLiteral("manual"), true } }),
        row(QStringLiteral("2026-12-21"), QStringLiteral("open"), 0.0, 0.5,
            { { QStringLiteral("manual"), true } }),

        // 2026-12-20: legs only (no explicit manual flag).
        // (a) ext_open_ entry -> manual order.
        row(QStringLiteral("2026-12-20"), QStringLiteral("closed"), 5.0, 0.12,
            { { QStringLiteral("legs"),
                QVariantList{
                    leg(QStringLiteral("ext_open_T1"), false,
                        QStringLiteral("ext_close_T1"),
                        QStringLiteral("close_T1")),
                    leg(QStringLiteral("ext_close_T1"), true,
                        QStringLiteral("ext_close_T1")) } } }),
        // (b) strategy entry closed manually in the app -> strategy.
        row(QStringLiteral("2026-12-20"), QStringLiteral("closed"), -2.0, 0.12,
            { { QStringLiteral("legs"),
                QVariantList{
                    leg(QStringLiteral("123"), false,
                        QStringLiteral("xau_team:m1:000001"),
                        QStringLiteral("sim_mirror:p1")),
                    leg(QStringLiteral("ext_close_123"), true,
                        QStringLiteral("ext_close_123")) } } }),
        // (c) orphan external close (is_exit omitted -> prefix inference).
        row(QStringLiteral("2026-12-20"), QStringLiteral("closed"), 1.5, 0.06,
            { { QStringLiteral("legs"),
                QVariantList{
                    leg(QStringLiteral("ext_close_T3"), true,
                        QStringLiteral("ext_close_T3")) } } }),
        // (d) manual entry whose backfilled exit strategy is close_<ticket>.
        row(QStringLiteral("2026-12-20"), QStringLiteral("closed"), -1.0, 0.06,
            { { QStringLiteral("legs"),
                QVariantList{
                    leg(QStringLiteral("ext_open_T4"), false,
                        QStringLiteral("close_T4")),
                    leg(QStringLiteral("close_T4"), true,
                        QStringLiteral("close_T4")) } } }),
        // (e) orphan strategy close -> strategy.
        row(QStringLiteral("2026-12-20"), QStringLiteral("closed"), 2.0, 0.0,
            { { QStringLiteral("legs"),
                QVariantList{
                    leg(QStringLiteral("close_T5"), true,
                        QStringLiteral("close_T5")) } } }),

        // 2026-12-19: rows without legs fall back to the History prefixes.
        row(QStringLiteral("2026-12-19"), QStringLiteral("closed"), 2.0, 0.0,
            { { QStringLiteral("strategy"),
                QStringLiteral("ext_close_999") } }),
        row(QStringLiteral("2026-12-19"), QStringLiteral("closed"), 3.0, 0.0,
            { { QStringLiteral("strategy"),
                QStringLiteral("xau_team:m1:000001") } }),
        row(QStringLiteral("2026-12-19"), QStringLiteral("closed"), -1.0, 0.0,
            { { QStringLiteral("strategy"),
                QStringLiteral("close_XAUUSD_Buy_sync") } }),
        row(QStringLiteral("2026-12-19"), QStringLiteral("closed"), 1.0, 0.0,
            { { QStringLiteral("strategy"),
                QStringLiteral("close_XAUUSD1000_Buy_sync_27895427") } }),
    });

    QCOMPARE(days.size(), 3);

    const QVariantMap newest = days.at(0).toMap();
    QCOMPARE(newest.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-21"));
    QCOMPARE(newest.value(QStringLiteral("trades")).toInt(), 2);
    QCOMPARE(newest.value(QStringLiteral("open")).toInt(), 1);
    QCOMPARE(newest.value(QStringLiteral("strategyNet")).toDouble(), 9.0);
    QCOMPARE(newest.value(QStringLiteral("manualNet")).toDouble(), 3.0);
    QCOMPARE(newest.value(QStringLiteral("net")).toDouble(), 12.0);
    QCOMPARE(newest.value(QStringLiteral("strategyTrades")).toInt(), 1);
    QCOMPARE(newest.value(QStringLiteral("manualTrades")).toInt(), 1);
    QCOMPARE(newest.value(QStringLiteral("fees")).toDouble(), 2.5);

    const QVariantMap middle = days.at(1).toMap();
    QCOMPARE(middle.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-20"));
    QCOMPARE(middle.value(QStringLiteral("trades")).toInt(), 5);
    QCOMPARE(middle.value(QStringLiteral("strategyNet")).toDouble(), -0.12);
    QCOMPARE(middle.value(QStringLiteral("manualNet")).toDouble(), 5.26);
    QCOMPARE(middle.value(QStringLiteral("net")).toDouble(), 5.14);
    QCOMPARE(middle.value(QStringLiteral("strategyTrades")).toInt(), 2);
    QCOMPARE(middle.value(QStringLiteral("manualTrades")).toInt(), 3);
    QCOMPARE(middle.value(QStringLiteral("fees")).toDouble(), 0.36);

    const QVariantMap oldest = days.at(2).toMap();
    QCOMPARE(oldest.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-19"));
    QCOMPARE(oldest.value(QStringLiteral("strategyNet")).toDouble(), 4.0);
    QCOMPARE(oldest.value(QStringLiteral("manualNet")).toDouble(), 1.0);
    QCOMPARE(oldest.value(QStringLiteral("net")).toDouble(), 5.0);
}

void TestEngineController::attributionFromServerAndDailyPnlSumsToNet()
{
    // Requirement #27: the client consumes the engine's canonical attribution
    // (per-row class/key, full-scope attribution block) instead of re-deriving
    // prefixes; dailyPnl's strategyNet + manualNet equals net, and
    // attributionBreakdown matches the server's by-strategy roll-up.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    const auto fill = [](const QString& orderId, const QString& client,
                         const QString& side, double price, qint64 timeMs,
                         double fees, double pnl, const QString& strategy,
                         const QString& posId, const QString& cls,
                         const QString& key, const QString& family,
                         const QString& source, bool ambiguous,
                         const QString& tripKey, const QString& tripStatus,
                         double tripGross, double tripFees, double tripNet,
                         int tripLegs, bool orphan, bool unpaired)
    {
        return QJsonObject{
            { QStringLiteral("order_id"), orderId },
            { QStringLiteral("client_order_id"), client },
            { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
            { QStringLiteral("side"), side },
            { QStringLiteral("quantity"), 0.01 },
            { QStringLiteral("price"), price },
            { QStringLiteral("time_ms"), timeMs },
            { QStringLiteral("fees"), fees },
            { QStringLiteral("pnl"), pnl },
            { QStringLiteral("status"), QStringLiteral("filled") },
            { QStringLiteral("strategy"), strategy },
            { QStringLiteral("market_type"), QStringLiteral("cfd") },
            { QStringLiteral("exchange_position_id"), posId },
            { QStringLiteral("attribution_class"), cls },
            { QStringLiteral("attribution_key"), key },
            { QStringLiteral("attribution_family"), family },
            { QStringLiteral("attribution_source"), source },
            { QStringLiteral("attribution_ambiguous"), ambiguous },
            { QStringLiteral("trip_key"), tripKey },
            { QStringLiteral("trip_status"), tripStatus },
            { QStringLiteral("trip_gross"), tripGross },
            { QStringLiteral("trip_fees"), tripFees },
            { QStringLiteral("trip_net"), tripNet },
            { QStringLiteral("trip_legs"), tripLegs },
            { QStringLiteral("trip_orphan"), orphan },
            { QStringLiteral("trip_unpaired"), unpaired },
        };
    };
    const qint64 base = 1797739200000LL; // 2026-12-20 12:00 CST
    QJsonArray rows{
        // Closed strategy trip: 3-row duplicate-exit mirror group.
        fill(QStringLiteral("m-entry-1"),
             QStringLiteral("sim_mirror:XAUUSD_Buy_1"),
             QStringLiteral("buy"), 4000.0, base, 0.054, 0.0,
             QStringLiteral("xau_team:supertrend_1m:000001"),
             QStringLiteral("pp-srv-1"), QStringLiteral("strategy"),
             QStringLiteral("xau_team:supertrend_1m"), QStringLiteral("team"),
             QStringLiteral("entry_team_tag"), false,
             QStringLiteral("pp-srv-1"), QStringLiteral("closed"), 4.27,
             0.054, 4.216, 3, false, false),
        fill(QStringLiteral("paper_exit_pp-srv-1_1"),
             QStringLiteral("xau_team:supertrend_1m:000001"),
             QStringLiteral("sell"), 4004.27, base + 10000, 0.0, 4.27,
             QStringLiteral("xau_team:supertrend_1m:000001"),
             QStringLiteral("pp-srv-1"), QStringLiteral("strategy"),
             QStringLiteral("xau_team:supertrend_1m"), QStringLiteral("team"),
             QStringLiteral("entry_team_tag"), false,
             QStringLiteral("pp-srv-1"), QStringLiteral("closed"), 4.27,
             0.054, 4.216, 3, false, false),
        // The duplicate ext_close_ row would look manual by prefix; the
        // server's full-table trip class (strategy) must win.
        fill(QStringLiteral("ext_close_pp-srv-1"),
             QStringLiteral("ext_close_pp-srv-1"), QStringLiteral("sell"),
             4000.0, base + 10100, 0.0, 0.0,
             QStringLiteral("ext_close_pp-srv-1"), QStringLiteral("pp-srv-1"),
             QStringLiteral("strategy"),
             QStringLiteral("xau_team:supertrend_1m"), QStringLiteral("team"),
             QStringLiteral("entry_team_tag"), false,
             QStringLiteral("pp-srv-1"), QStringLiteral("closed"), 4.27,
             0.054, 4.216, 3, false, false),
        // Recorded manual one-shot with a strategy-looking strategy_name.
        fill(QStringLiteral("oneshot-entry-2"), QString(), QStringLiteral("buy"),
             4000.0, base + 20000, 0.06, 0.0,
             QStringLiteral("xau_supertrend_1m"), QStringLiteral("pp-srv-2"),
             QStringLiteral("manual"), QStringLiteral("manual"),
             QStringLiteral("manual"), QStringLiteral("recorded"), false,
             QStringLiteral("pp-srv-2"), QStringLiteral("closed"), -0.30, 0.06,
             -0.36, 2, false, false),
        fill(QStringLiteral("oneshot-exit-2"), QString(), QStringLiteral("sell"),
             3999.7, base + 20100, 0.0, -0.30,
             QStringLiteral("xau_supertrend_1m"), QStringLiteral("pp-srv-2"),
             QStringLiteral("manual"), QStringLiteral("manual"),
             QStringLiteral("manual"), QStringLiteral("recorded"), false,
             QStringLiteral("pp-srv-2"), QStringLiteral("closed"), -0.30, 0.06,
             -0.36, 2, false, false),
        // Open strategy trip.
        fill(QStringLiteral("open-entry-3"),
             QStringLiteral("xau_team:xau_open:000003"),
             QStringLiteral("buy"), 4000.0, base + 30000, 0.06, 0.0,
             QStringLiteral("xau_team:xau_open:000003"),
             QStringLiteral("pp-srv-3"), QStringLiteral("strategy"),
             QStringLiteral("xau_team:xau_open"), QStringLiteral("team"),
             QStringLiteral("entry_team_tag"), false,
             QStringLiteral("pp-srv-3"), QStringLiteral("open"), 0.0, 0.06,
             -0.06, 1, false, false),
        // Orphan leg whose entry is off-page: ext_close_ would look manual
        // locally, but the server's full-table trip class is strategy.
        fill(QStringLiteral("ext_close_pp-srv-4"),
             QStringLiteral("ext_close_pp-srv-4"), QStringLiteral("sell"),
             4000.5, base + 40000, 0.0, 0.50,
             QStringLiteral("xau_team:legacy:000004"),
             QStringLiteral("pp-srv-4"), QStringLiteral("strategy"),
             QStringLiteral("xau_team:legacy"), QStringLiteral("team"),
             QStringLiteral("orphan_exit_strategy"), false,
             QStringLiteral("pp-srv-4"), QStringLiteral("closed"), 0.50, 0.0,
             0.50, 1, true, false),
    };
    // Unbounded trade-history pages also carry non-filled (cancelled) rows:
    // trip_status "non_filled", empty attribution, and deliberately non-zero
    // pnl/fees so the client must skip them instead of inventing a +0.44
    // closed strategy trip the server excludes from its totals/by_day.
    {
        QJsonObject cancelled = fill(
            QStringLiteral("cancelled-srv-5"),
            QStringLiteral("xau_team:cancelled:000005"),
            QStringLiteral("buy"), 4000.0, base + 50000, 0.06, 0.5,
            QStringLiteral("xau_team:cancelled:000005"),
            QStringLiteral("pp-srv-cancelled"), QString(), QString(), QString(),
            QString(), false, QStringLiteral("row:cancelled-srv-5"),
            QStringLiteral("non_filled"), 0.5, 0.06, 0.44, 0, false, false);
        cancelled[QStringLiteral("status")] = QStringLiteral("cancelled");
        rows.append(cancelled);
    }
    const QJsonObject summary{
        { QStringLiteral("count"), 8 },
        { QStringLiteral("filled"), 7 },
        { QStringLiteral("wins"), 2 },
        { QStringLiteral("win_rate"), 2.0 / 3.0 },
        { QStringLiteral("gross_pnl"), 4.47 },
        { QStringLiteral("net_pnl"), 4.296 },
        { QStringLiteral("fees"), 0.174 },
        { QStringLiteral("strategy_net"), 4.716 },
        { QStringLiteral("manual_net"), -0.36 },
        { QStringLiteral("strategy_trips"), 2 },
        { QStringLiteral("manual_trips"), 1 },
        { QStringLiteral("closed_net"), 4.356 },
        { QStringLiteral("open_trips"), 1 },
        { QStringLiteral("open_net"), -0.06 },
        { QStringLiteral("open_fees"), 0.06 },
        { QStringLiteral("ambiguous_trips"), 0 },
        { QStringLiteral("ambiguous_net"), 0.0 },
        { QStringLiteral("residual_usd"), 0.0 },
        { QStringLiteral("reconciliation_ok"), true },
    };
    const QJsonObject attribution{
        { QStringLiteral("account_id"), QStringLiteral("acct-test") },
        { QStringLiteral("scope"),
          QJsonObject{ { QStringLiteral("symbol"), QStringLiteral("XAUUSD") },
                       { QStringLiteral("market_type"), QString() },
                       { QStringLiteral("window_rule"),
                         QStringLiteral("trip close-else-entry") } } },
        { QStringLiteral("totals"),
          QJsonObject{
              { QStringLiteral("rows"), 8 },
              { QStringLiteral("filled_rows"), 7 },
              { QStringLiteral("non_filled_rows"), 1 },
              { QStringLiteral("trips"), 4 },
              { QStringLiteral("closed_trips"), 3 },
              { QStringLiteral("open_trips"), 1 },
              { QStringLiteral("gross"), 4.47 },
              { QStringLiteral("fees"), 0.174 },
              { QStringLiteral("net"), 4.296 },
              { QStringLiteral("closed_gross"), 4.47 },
              { QStringLiteral("closed_fees"), 0.114 },
              { QStringLiteral("closed_net"), 4.356 },
              { QStringLiteral("open_gross"), 0.0 },
              { QStringLiteral("open_fees"), 0.06 },
              { QStringLiteral("open_net"), -0.06 } } },
        { QStringLiteral("by_class"),
          QJsonArray{
              QJsonObject{ { QStringLiteral("class"), QStringLiteral("strategy") },
                           { QStringLiteral("trips"), 2 },
                           { QStringLiteral("gross"), 4.77 },
                           { QStringLiteral("fees"), 0.054 },
                           { QStringLiteral("net"), 4.716 },
                           { QStringLiteral("wins"), 2 } },
              QJsonObject{ { QStringLiteral("class"), QStringLiteral("manual") },
                           { QStringLiteral("trips"), 1 },
                           { QStringLiteral("gross"), -0.30 },
                           { QStringLiteral("fees"), 0.06 },
                           { QStringLiteral("net"), -0.36 },
                           { QStringLiteral("wins"), 0 } } } },
        { QStringLiteral("by_strategy"),
          QJsonArray{
              QJsonObject{ { QStringLiteral("class"), QStringLiteral("strategy") },
                           { QStringLiteral("key"),
                             QStringLiteral("xau_team:supertrend_1m") },
                           { QStringLiteral("family"), QStringLiteral("team") },
                           { QStringLiteral("trips"), 1 },
                           { QStringLiteral("gross"), 4.27 },
                           { QStringLiteral("fees"), 0.054 },
                           { QStringLiteral("net"), 4.216 },
                           { QStringLiteral("wins"), 1 },
                           { QStringLiteral("ambiguous"), false } },
              QJsonObject{ { QStringLiteral("class"), QStringLiteral("strategy") },
                           { QStringLiteral("key"),
                             QStringLiteral("xau_team:legacy") },
                           { QStringLiteral("family"), QStringLiteral("team") },
                           { QStringLiteral("trips"), 1 },
                           { QStringLiteral("gross"), 0.50 },
                           { QStringLiteral("fees"), 0.0 },
                           { QStringLiteral("net"), 0.50 },
                           { QStringLiteral("wins"), 1 },
                           { QStringLiteral("ambiguous"), false } } } },
        { QStringLiteral("by_manual_origin"),
          QJsonArray{
              QJsonObject{ { QStringLiteral("source"),
                             QStringLiteral("recorded") },
                           { QStringLiteral("trips"), 1 },
                           { QStringLiteral("gross"), -0.30 },
                           { QStringLiteral("fees"), 0.06 },
                           { QStringLiteral("net"), -0.36 } } } },
        { QStringLiteral("by_day"),
          QJsonArray{
              QJsonObject{
                  { QStringLiteral("dateKey"), QStringLiteral("2026-12-20") },
                  { QStringLiteral("trips"), 3 },
                  { QStringLiteral("open"), 1 },
                  { QStringLiteral("wins"), 2 },
                  { QStringLiteral("open_trips"), 1 },
                  { QStringLiteral("strategyNet"), 4.716 },
                  { QStringLiteral("manualNet"), -0.36 },
                  { QStringLiteral("net"), 4.356 },
                  { QStringLiteral("fees"), 0.174 },
                  { QStringLiteral("openFees"), 0.06 },
                  { QStringLiteral("ambiguousNet"), 0.0 } } } },
        { QStringLiteral("reconciliation"),
          QJsonObject{
              { QStringLiteral("ok"), true },
              { QStringLiteral("residual_usd"), 0.0 },
              { QStringLiteral("tolerance_usd"), 0.01 },
              { QStringLiteral("orphan_trips"), 1 },
              { QStringLiteral("multi_leg_trips"), 1 },
              { QStringLiteral("ambiguous"),
                QJsonObject{ { QStringLiteral("trips"), 0 },
                             { QStringLiteral("net"), 0.0 } } },
              { QStringLiteral("unpaired"),
                QJsonObject{ { QStringLiteral("trips"), 0 },
                             { QStringLiteral("net"), 0.0 } } } } },
    };

    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context,
                    [peer, &buffers, &rows, &summary, &attribution]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());
                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }
                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));
                    if (request.value(QStringLiteral("method")).toString()
                        == QStringLiteral("get_trade_history"))
                    {
                        reply[QStringLiteral("result")] = QJsonObject{
                            { QStringLiteral("rows"), rows },
                            { QStringLiteral("summary"), summary },
                            { QStringLiteral("attribution"), attribution },
                            { QStringLiteral("simulated"), false },
                        };
                    }
                    else
                    {
                        QJsonValue result;
                        if (resultFor(request, result))
                        {
                            reply[QStringLiteral("result")] = result;
                        }
                        else
                        {
                            reply[QStringLiteral("error")] = QJsonObject{
                                { QStringLiteral("code"), -32601 },
                                { QStringLiteral("message"),
                                  QStringLiteral("method not found") },
                            };
                        }
                    }
                    peer->write(
                        QJsonDocument(reply).toJson(QJsonDocument::Compact)
                        + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"),
                               server.serverPort(), false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.connectionState()
                                 == EngineController::ConnectionState::Ready,
                             5000);
    controller.fetchTradeHistory();
    QTRY_VERIFY_WITH_TIMEOUT(controller.mergedTradeHistory().size() == 4, 5000);

    // Full-scope attribution block stored on the controller.
    const QVariantMap account = controller.accountAttribution();
    QCOMPARE(account.value(QStringLiteral("account_id")).toString(),
             QStringLiteral("acct-test"));
    QVERIFY(account.value(QStringLiteral("reconciliation"))
                .toMap()
                .value(QStringLiteral("ok"))
                .toBool());
    QCOMPARE(account.value(QStringLiteral("by_strategy"))
                 .toList()
                 .size(),
             2);

    const QVariantList orders = controller.mergedTradeHistory();
    QHash<QString, QVariantMap> byKey;
    for (const QVariant& item : orders)
    {
        const QVariantMap order = item.toMap();
        byKey.insert(order.value(QStringLiteral("key")).toString(), order);
    }

    // 1. Duplicate-exit mirror trip: server class strategy despite an
    //    ext_close_ duplicate leg.
    // The cancelled row (trip_status "non_filled") must not become an order:
    // no fabricated key for its venue id or row fallback.
    QVERIFY(!byKey.contains(QStringLiteral("pp-srv-cancelled")));
    QVERIFY(!byKey.contains(QStringLiteral("row:cancelled-srv-5")));

    const QVariantMap strategy_trip =
        byKey.value(QStringLiteral("pp-srv-1"));
    QCOMPARE(strategy_trip.value(QStringLiteral("attribution_class")).toString(),
             QStringLiteral("strategy"));
    QCOMPARE(strategy_trip.value(QStringLiteral("attribution_key")).toString(),
             QStringLiteral("xau_team:supertrend_1m"));
    QCOMPARE(strategy_trip.value(QStringLiteral("manual")).toBool(), false);
    QCOMPARE(strategy_trip.value(QStringLiteral("net_pnl")).toDouble(), 4.216);
    QCOMPARE(strategy_trip.value(QStringLiteral("legs")).toList().size(), 3);

    // 2. Recorded manual one-shot: server class manual despite a
    //    strategy-looking strategy_name.
    const QVariantMap manual_trip =
        byKey.value(QStringLiteral("pp-srv-2"));
    QCOMPARE(manual_trip.value(QStringLiteral("attribution_class")).toString(),
             QStringLiteral("manual"));
    QCOMPARE(manual_trip.value(QStringLiteral("attribution_key")).toString(),
             QStringLiteral("manual"));
    QCOMPARE(manual_trip.value(QStringLiteral("manual")).toBool(), true);
    QCOMPARE(manual_trip.value(QStringLiteral("net_pnl")).toDouble(), -0.36);

    // 3. Open strategy trip.
    const QVariantMap open_trip = byKey.value(QStringLiteral("pp-srv-3"));
    QCOMPARE(open_trip.value(QStringLiteral("status")).toString(),
             QStringLiteral("open"));
    QCOMPARE(open_trip.value(QStringLiteral("attribution_class")).toString(),
             QStringLiteral("strategy"));
    QCOMPARE(open_trip.value(QStringLiteral("attribution_key")).toString(),
             QStringLiteral("xau_team:xau_open"));
    QCOMPARE(open_trip.value(QStringLiteral("manual")).toBool(), false);

    // 4. Orphan leg whose entry is off-page: server strategy wins over the
    //    local ext_close_ -> manual prefix rule.
    const QVariantMap orphan_trip = byKey.value(QStringLiteral("pp-srv-4"));
    QVERIFY(orphan_trip.value(QStringLiteral("orphan")).toBool());
    QCOMPARE(orphan_trip.value(QStringLiteral("attribution_class")).toString(),
             QStringLiteral("strategy"));
    QCOMPARE(orphan_trip.value(QStringLiteral("attribution_key")).toString(),
             QStringLiteral("xau_team:legacy"));
    QCOMPARE(orphan_trip.value(QStringLiteral("manual")).toBool(), false);
    QCOMPARE(orphan_trip.value(QStringLiteral("net_pnl")).toDouble(), 0.50);

    // Daily P&L: strategyNet + manualNet == net to the cent.
    const QVariantList days = controller.dailyPnl(orders);
    QCOMPARE(days.size(), 1);
    const QVariantMap day = days.at(0).toMap();
    QCOMPARE(day.value(QStringLiteral("dateKey")).toString(),
             QStringLiteral("2026-12-20"));
    QCOMPARE(day.value(QStringLiteral("trades")).toInt(), 3);
    QCOMPARE(day.value(QStringLiteral("open")).toInt(), 1);
    QCOMPARE(day.value(QStringLiteral("wins")).toInt(), 2);
    QCOMPARE(day.value(QStringLiteral("strategyTrades")).toInt(), 2);
    QCOMPARE(day.value(QStringLiteral("manualTrades")).toInt(), 1);
    const double strategyNet =
        day.value(QStringLiteral("strategyNet")).toDouble();
    const double manualNet = day.value(QStringLiteral("manualNet")).toDouble();
    const double net = day.value(QStringLiteral("net")).toDouble();
    QVERIFY(std::abs(strategyNet - 4.716) < 1e-9);
    QVERIFY(std::abs(manualNet - (-0.36)) < 1e-9);
    QVERIFY(std::abs(net - 4.356) < 1e-9);
    QVERIFY(std::abs((strategyNet + manualNet) - net) < 1e-9);
    QVERIFY(std::abs(day.value(QStringLiteral("fees")).toDouble() - 0.174) < 1e-9);
    QVERIFY(std::abs(day.value(QStringLiteral("openFees")).toDouble() - 0.06)
            < 1e-9);
    QVERIFY(std::abs(day.value(QStringLiteral("ambiguousNet")).toDouble())
            < 1e-9);
    // Rounded cents: 472 + (-36) == 436.
    QCOMPARE(qRound64(strategyNet * 100.0), 472LL);
    QCOMPARE(qRound64(manualNet * 100.0), -36LL);
    QCOMPARE(qRound64(net * 100.0), 436LL);

    // attributionBreakdown matches the server's by-strategy / manual-origin
    // roll-up and reconciles to the cent.
    const QVariantMap breakdown = controller.attributionBreakdown(orders);
    QCOMPARE(breakdown.value(QStringLiteral("trips")).toInt(), 4);
    QCOMPARE(breakdown.value(QStringLiteral("closed")).toInt(), 3);
    QCOMPARE(breakdown.value(QStringLiteral("open")).toInt(), 1);
    QVERIFY(std::abs(breakdown.value(QStringLiteral("net")).toDouble() - 4.356)
            < 1e-9);
    QVERIFY(std::abs(
                breakdown.value(QStringLiteral("strategyNet")).toDouble()
                - 4.716)
            < 1e-9);
    QVERIFY(std::abs(
                breakdown.value(QStringLiteral("manualNet")).toDouble()
                - (-0.36))
            < 1e-9);
    const QVariantList byStrategy =
        breakdown.value(QStringLiteral("byStrategy")).toList();
    QCOMPARE(byStrategy.size(), 2);
    double strategy_sum = 0.0;
    for (const QVariant& item : byStrategy)
    {
        strategy_sum += item.toMap().value(QStringLiteral("net")).toDouble();
    }
    QVERIFY(std::abs(strategy_sum - 4.716) < 1e-9);
    const QVariantList manualOrigins =
        breakdown.value(QStringLiteral("manualOrigins")).toList();
    QCOMPARE(manualOrigins.size(), 1);
    QCOMPARE(manualOrigins.at(0).toMap().value(QStringLiteral("source")).toString(),
             QStringLiteral("recorded"));
    const QVariantMap cents = breakdown.value(QStringLiteral("cents")).toMap();
    QCOMPARE(cents.value(QStringLiteral("net")).toLongLong(), 436LL);
    QCOMPARE(cents.value(QStringLiteral("strategyNet")).toLongLong(), 472LL);
    QCOMPARE(cents.value(QStringLiteral("manualNet")).toLongLong(), -36LL);
    QCOMPARE(cents.value(QStringLiteral("residual")).toLongLong(), 0LL);

    // Hand-built rows: attribution_class beats prefix inference in dailyPnl;
    // ambiguousNet / openFees are surfaced per day.
    const QVariantList custom = controller.dailyPnl(QVariantList{
        QVariant(QVariantMap{
            { QStringLiteral("dateKey"), QStringLiteral("2026-12-18") },
            { QStringLiteral("status"), QStringLiteral("closed") },
            { QStringLiteral("pnl"), 2.0 },
            { QStringLiteral("fees"), 0.0 },
            { QStringLiteral("attribution_class"), QStringLiteral("strategy") },
            { QStringLiteral("strategy"), QStringLiteral("ext_close_999") } }),
        QVariant(QVariantMap{
            { QStringLiteral("dateKey"), QStringLiteral("2026-12-18") },
            { QStringLiteral("status"), QStringLiteral("closed") },
            { QStringLiteral("pnl"), -0.5 },
            { QStringLiteral("fees"), 0.0 },
            { QStringLiteral("attribution_class"), QStringLiteral("manual") },
            { QStringLiteral("strategy"),
              QStringLiteral("xau_team:m1:000001") } }),
        QVariant(QVariantMap{
            { QStringLiteral("dateKey"), QStringLiteral("2026-12-18") },
            { QStringLiteral("status"), QStringLiteral("closed") },
            { QStringLiteral("pnl"), -0.20 },
            { QStringLiteral("fees"), 0.0 },
            { QStringLiteral("manual"), false },
            { QStringLiteral("attribution_ambiguous"), true } }),
        QVariant(QVariantMap{
            { QStringLiteral("dateKey"), QStringLiteral("2026-12-18") },
            { QStringLiteral("status"), QStringLiteral("open") },
            { QStringLiteral("fees"), 0.10 },
            { QStringLiteral("manual"), true } }),
    });
    QCOMPARE(custom.size(), 1);
    const QVariantMap customDay = custom.at(0).toMap();
    QVERIFY(std::abs(customDay.value(QStringLiteral("strategyNet")).toDouble()
                     - 1.80)
            < 1e-9);
    QVERIFY(std::abs(customDay.value(QStringLiteral("manualNet")).toDouble()
                     - (-0.50))
            < 1e-9);
    QVERIFY(std::abs(customDay.value(QStringLiteral("net")).toDouble() - 1.30)
            < 1e-9);
    QVERIFY(std::abs(customDay.value(QStringLiteral("ambiguousNet")).toDouble()
                     - (-0.20))
            < 1e-9);
    QVERIFY(std::abs(customDay.value(QStringLiteral("openFees")).toDouble()
                     - 0.10)
            < 1e-9);
}

void TestEngineController::autoConnectCanBeDisabled()
{
    // The dual-engine dashboard creates a second controller. It must not join
    // the PULSE_CLIENT_HOST headless path, or both controllers would race for
    // the same endpoint. Disabling the flag before the queued auto-connect
    // fires must leave the mirror completely silent.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    int accepted = 0;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context, [&server, &accepted]()
    {
        while (server.hasPendingConnections())
        {
            server.nextPendingConnection()->deleteLater();
            ++accepted;
        }
    });

    qputenv("PULSE_CLIENT_HOST", "127.0.0.1");
    qputenv("PULSE_CLIENT_PORT",
            QByteArray::number(server.serverPort()));

    {
        EngineController mirror;
        mirror.setAutoConnectEnabled(false);
        QTest::qWait(300);
        QCOMPARE(accepted, 0);
    }

    {
        EngineController primary;
        QTRY_VERIFY_WITH_TIMEOUT(accepted > 0, 3000);
        primary.disconnectFromEngine();
    }

    qunsetenv("PULSE_CLIENT_HOST");
    qunsetenv("PULSE_CLIENT_PORT");
}

void TestEngineController::lowRatePollingIntervals()
{
    // Opt-in low-rate poll profile for unattended read-only mirrors (MS Lab
    // :8182 labEngine card). Default-off must keep the exact shipping cadence
    // on every timer; enabling the profile slows the read-heavy kinds without
    // touching the live dashboard's cadence.
    EngineController controller;
    QSignalSpy spy(&controller, &EngineController::lowRatePollingChanged);

    // 1. Default: off, and every timer carries the original interval.
    QVERIFY(!controller.lowRatePolling());
    QCOMPARE(controller.property("lowRatePolling").toBool(), false);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("status")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("positions")), 500);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("orders")), 500);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("signals")), 10000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("account")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("strategies")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("risk")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("goldTrader")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("gtStatus")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("no_such_kind")), -1);

    // 2. Setting the current value is a no-op: no notify, same intervals.
    controller.setLowRatePolling(false);
    QCOMPARE(spy.count(), 0);

    // 3. Enable. The notify fires once and every timer drops to the low-rate
    //    profile; signals stay at 10 s because their default is already slow.
    controller.setLowRatePolling(true);
    QCOMPARE(spy.count(), 1);
    QVERIFY(controller.lowRatePolling());
    QCOMPARE(controller.property("lowRatePolling").toBool(), true);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("status")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("positions")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("orders")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("signals")), 10000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("account")), 15000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("strategies")), 10000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("risk")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("goldTrader")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("gtStatus")), 5000);

    // 4. Re-setting true is a no-op too.
    controller.setLowRatePolling(true);
    QCOMPARE(spy.count(), 1);

    // 5. Turning it off restores the exact default cadence; the QML property
    //    WRITE path reaches the same setter.
    controller.setProperty("lowRatePolling", false);
    QCOMPARE(spy.count(), 2);
    QVERIFY(!controller.lowRatePolling());
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("status")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("positions")), 500);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("orders")), 500);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("signals")), 10000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("account")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("strategies")), 5000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("risk")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("goldTrader")), 2000);
    QCOMPARE(controller.pollIntervalMs(QStringLiteral("gtStatus")), 2000);
}

void TestEngineController::lowRatePollingThrottlesRequests()
{
    // End to end through the scripted control sockets: the low-rate profile
    // must actually slow the rest socket's get_positions + get_orders pair
    // (the 4 req/s :8182 mirror traffic), and toggling it must re-arm live
    // timers in both directions.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QHash<QString, int> counts;
    QHash<QTcpSocket*, QByteArray> buffers;
    QObject context;
    connect(&server, &QTcpServer::newConnection, &context,
            [&server, &buffers, &counts, &context]()
    {
        while (server.hasPendingConnections())
        {
            QTcpSocket* peer = server.nextPendingConnection();
            buffers.insert(peer, QByteArray{});
            connect(peer, &QTcpSocket::readyRead, &context,
                    [peer, &buffers, &counts]()
            {
                QByteArray& buffer = buffers[peer];
                buffer.append(peer->readAll());

                int newline = buffer.indexOf('\n');
                while (newline >= 0)
                {
                    const QByteArray line = buffer.left(newline);
                    buffer.remove(0, newline + 1);
                    newline = buffer.indexOf('\n');
                    if (line.trimmed().isEmpty())
                    {
                        continue;
                    }

                    const QJsonObject request =
                        QJsonDocument::fromJson(line).object();
                    const QString method =
                        request.value(QStringLiteral("method")).toString();
                    ++counts[method];

                    QJsonValue result;
                    QJsonObject reply;
                    reply[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    reply[QStringLiteral("id")] =
                        request.value(QStringLiteral("id"));
                    if (resultFor(request, result))
                    {
                        reply[QStringLiteral("result")] = result;
                    }
                    else
                    {
                        reply[QStringLiteral("error")] = QJsonObject{
                            { QStringLiteral("code"), -32601 },
                            { QStringLiteral("message"),
                              QStringLiteral("method not found: ") + method },
                        };
                    }
                    peer->write(QJsonDocument(reply).toJson(QJsonDocument::Compact)
                                + '\n');
                    peer->flush();
                }
            });
        }
    });

    EngineController controller;
    controller.connectToEngine(QStringLiteral("127.0.0.1"), server.serverPort(),
                               false, QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastStatusMs() > 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastPositionsMs() > 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(controller.lastOrdersMs() > 0, 5000);

    // 1. Default-off window (2.6 s): positions/orders tick at 2 Hz (~5
    //    requests) and the 2 s kinds tick at least once.
    counts.clear();
    QTest::qWait(2600);
    QVERIFY2(counts.value(QStringLiteral("get_positions")) >= 3,
             "default profile did not poll get_positions at 2 Hz");
    QVERIFY2(counts.value(QStringLiteral("get_orders")) >= 3,
             "default profile did not poll get_orders at 2 Hz");
    QVERIFY(counts.value(QStringLiteral("get_status")) >= 1);

    // 2. Low-rate window (2.6 s): the rest pair is restarted onto 2 s, so
    //    exactly one tick lands; the 5 s kinds are restarted onto 5 s and
    //    stay silent inside the window, as do the 10 s/15 s kinds.
    controller.setLowRatePolling(true);
    counts.clear();
    QTest::qWait(2600);
    const int lowPositions = counts.value(QStringLiteral("get_positions"));
    const int lowOrders = counts.value(QStringLiteral("get_orders"));
    QVERIFY2(lowPositions >= 1 && lowPositions <= 2,
             qPrintable(QStringLiteral("low-rate positions polls: %1")
                            .arg(lowPositions)));
    QVERIFY2(lowOrders >= 1 && lowOrders <= 2,
             qPrintable(QStringLiteral("low-rate orders polls: %1")
                            .arg(lowOrders)));
    QCOMPARE(counts.value(QStringLiteral("get_status")), 0);
    QCOMPARE(counts.value(QStringLiteral("get_risk")), 0);
    QCOMPARE(counts.value(QStringLiteral("get_gold_trader")), 0);
    QCOMPARE(counts.value(QStringLiteral("get_gt_status")), 0);
    QCOMPARE(counts.value(QStringLiteral("list_strategies")), 0);
    QCOMPARE(counts.value(QStringLiteral("get_account")), 0);

    // 3. Turning the profile off re-arms the live rest timers on 500 ms, so
    //    the pair polls again well inside a 1.4 s window.
    controller.setLowRatePolling(false);
    counts.clear();
    QTest::qWait(1400);
    QVERIFY2(counts.value(QStringLiteral("get_positions")) >= 1,
             "default profile did not resume after disabling lowRatePolling");
    QVERIFY2(counts.value(QStringLiteral("get_orders")) >= 1,
             "default profile did not resume after disabling lowRatePolling");

    controller.disconnectFromEngine();
}

QTEST_MAIN(TestEngineController)
#include "tst_enginecontroller.moc"