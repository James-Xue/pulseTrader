#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include "rpc/RpcClient.hpp"

// The models are Q_PROPERTY pointer types, so moc needs their complete
// definitions: a forward declaration trips the "Pointer Meta Types must either
// point to fully-defined types" static assertion.
#include "market/MarketStream.hpp"
#include "models/AccountModel.hpp"
#include "models/MarketFilterModel.hpp"
#include "models/OrdersModel.hpp"
#include "models/PositionsModel.hpp"
#include "models/ReportsModel.hpp"
#include "models/RiskModel.hpp"
#include "models/SignalsModel.hpp"
#include "models/StrategiesModel.hpp"
#include "models/StrategyParamsModel.hpp"
#include "models/SymbolFilterModel.hpp"

namespace pulse::client
{

/// Facade between the QML layer and the engine's read-only control methods.
///
/// Responsibilities:
/// 1. Own three RpcClient connections, because the engine dispatches one
///    request at a time per connection and serialises REST calls behind a
///    global mutex. Separate sockets keep a slow `get_account` from delaying
///    `get_status`.
/// 2. Poll the read-only methods on independent timers, never stacking a
///    second request while one of that kind is still in flight.
/// 3. Map wire payloads onto models and scalar properties, preserving the
///    distinction between "absent" and "zero".
///
/// Thread affinity: GUI thread only.
class EngineController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(ConnectionState connectionState READ connectionState NOTIFY connectionStateChanged)
    Q_PROPERTY(QString engineVersion READ engineVersion NOTIFY statusChanged)
    Q_PROPERTY(double engineUptimeSec READ engineUptimeSec NOTIFY statusChanged)
    Q_PROPERTY(QString network READ network NOTIFY statusChanged)
    /// Engine mode: "live" | "testnet" | "paper" (see get_status.mode).
    /// Empty until the first status reply, except for a paper attach where
    /// the persisted profile already knows the answer. The UI must not guess
    /// "live" while a testnet engine is still connecting.
    Q_PROPERTY(QString mode READ mode NOTIFY statusChanged)
    /// True when the engine runs the in-process simulated venue.
    Q_PROPERTY(bool simulated READ simulated NOTIFY statusChanged)
    /// Trade-history rows from get_trade_history (newest first).
    Q_PROPERTY(QVariantList tradeHistory READ tradeHistory NOTIFY tradeHistoryChanged)
    /// The same fills folded into round-trip ORDERS: one entry per venue
    /// position (entry + exit legs), or one per unpaired fill. Each order
    /// carries entry/exit prices and times plus a `legs` list for expansion.
    Q_PROPERTY(QVariantList mergedTradeHistory READ mergedTradeHistory
               NOTIFY tradeHistoryChanged)
    /// Aggregate over every matched row: count/filled/wins/win_rate/net_pnl/fees.
    Q_PROPERTY(QVariantMap tradeHistorySummary READ tradeHistorySummary NOTIFY tradeHistoryChanged)
    /// Top-level `attribution` block from the last get_trade_history reply:
    /// full-scope (independent of the page limit/filters) per-account
    /// strategy-vs-manual attribution, by-class/by-strategy/by-day roll-ups
    /// and the reconciliation of attributed sums against the raw DB rows to
    /// the cent. Empty until the first history reply (or an older engine).
    Q_PROPERTY(QVariantMap accountAttribution READ accountAttribution
               NOTIFY tradeHistoryChanged)
    /// Beijing (UTC+8) calendar day ("yyyy-MM-dd") the history is filtered to;
    /// empty = all. The accounting day rolls at 00:00 CST.
    Q_PROPERTY(QString historyDate READ historyDate NOTIFY historyDateChanged)
    /// Days (newest first) present in the newest UNFILTERED history fetch.
    Q_PROPERTY(QStringList historyDates READ historyDates NOTIFY historyDatesChanged)
    /// Inclusive history window in epoch milliseconds; 0 = unbounded on that
    /// side. This is what the two wheel pickers in the Orders page drive;
    /// `historyDate` is derived from it when the window spans exactly one day.
    Q_PROPERTY(double historyFromMs READ historyFromMs NOTIFY historyRangeChanged)
    Q_PROPERTY(double historyToMs READ historyToMs NOTIFY historyRangeChanged)
    /// Which quick-range button ("Today"/"7D"/"30D") matches the current
    /// window: 1/7/30, 0 when unbounded ("All"), -1 for a custom window.
    /// The start is a Beijing (UTC+8) day, matching `setHistoryQuickRange`.
    Q_PROPERTY(int historyQuickRangeDays READ historyQuickRangeDays NOTIFY historyRangeChanged)
    /// True when the last history page was full, i.e. older rows may exist.
    Q_PROPERTY(bool canLoadOlderHistory READ canLoadOlderHistory
               NOTIFY tradeHistoryChanged)
    /// External traders derived from `xau_team:<member>:<seq>` attribution:
    /// one row per member with open positions, notional, uPnL and entries.
    Q_PROPERTY(QVariantList teamRows READ teamRows NOTIFY teamChanged)
    /// Team totals plus the paper account line (equity/cash/fees/mode).
    Q_PROPERTY(QVariantMap teamSummary READ teamSummary NOTIFY teamChanged)
    /// Paper mode only: per-leg capital identity from get_account and the
    /// recent capital events. Empty for a live engine.
    Q_PROPERTY(QVariantMap paperLedger READ paperLedger NOTIFY paperLedgerChanged)
    Q_PROPERTY(bool tradingHalted READ tradingHalted NOTIFY statusChanged)
    Q_PROPERTY(QString activeMarket READ activeMarket NOTIFY statusChanged)
    Q_PROPERTY(QStringList symbols READ symbols NOTIFY statusChanged)
    Q_PROPERTY(int openPositions READ openPositions NOTIFY statusChanged)
    /// Sum of notional_value / unrealized_pnl across every open position.
    /// QML cannot iterate a list model by index, and the positions page needs
    /// a totals row, so the controller sums the raw rows once per poll.
    Q_PROPERTY(double positionsNotional READ positionsNotional
               NOTIFY positionsSummaryChanged)
    Q_PROPERTY(double positionsUnrealised READ positionsUnrealised
               NOTIFY positionsSummaryChanged)
    /// True while a `close_position` request is outstanding. The dashboard
    /// disables every Close button during that window, so one position cannot
    /// be submitted twice while the engine is still closing it.
    Q_PROPERTY(bool closePositionInFlight READ closePositionInFlight
               NOTIFY closePositionInFlightChanged)
    /// Engine-side external-order gate (`get_status.external_orders_enabled`).
    /// While false the engine rejects caller-authoritative opens — the path the
    /// GT runtime and the sim→real mirror use — so a mirror switch can look
    /// armed while every real order is refused. The dashboard renders this as
    /// the "External orders" switch. Engine-sized orders (REPL/MCP/UI) and
    /// reduce-only closes stay live either way. False until the first status
    /// reply, which matches the engine's own fail-safe default.
    Q_PROPERTY(bool externalOrdersEnabled READ externalOrdersEnabled
               NOTIFY statusChanged)
    /// True while a `set_external_orders` request is outstanding. The
    /// dashboard switch disables itself during that window so two opposite
    /// clicks cannot race on the wire.
    Q_PROPERTY(bool externalOrdersInFlight READ externalOrdersInFlight
               NOTIFY externalOrdersInFlightChanged)
    Q_PROPERTY(int strategiesRunning READ strategiesRunning NOTIFY statusChanged)
    Q_PROPERTY(int strategiesTotal READ strategiesTotal NOTIFY statusChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    /// Host:port of the control socket the controller is attached to.
    Q_PROPERTY(QString endpoint READ endpoint NOTIFY endpointChanged)
    /// `get_signals.aggregate` — the aggregator consensus row that used to be
    /// discarded. Empty until the engine publishes one.
    Q_PROPERTY(QVariantMap signalAggregate READ signalAggregate
               NOTIFY signalAggregateChanged)
    /// Epoch milliseconds of the last successful reply per poll kind. Pages
    /// turn these into a live age with FreshnessLabel; 0 means "not yet".
    Q_PROPERTY(double lastStatusMs READ lastStatusMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastPositionsMs READ lastPositionsMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastOrdersMs READ lastOrdersMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastAccountMs READ lastAccountMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastSignalsMs READ lastSignalsMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastHistoryMs READ lastHistoryMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastGoldMs READ lastGoldMs NOTIFY freshnessChanged)
    Q_PROPERTY(double lastGtMs READ lastGtMs NOTIFY freshnessChanged)
    Q_PROPERTY(bool pollingEnabled READ pollingEnabled NOTIFY pollingEnabledChanged)
    /// Opt-in low-rate poll profile (default false): slows the read-only
    /// poll timers so an unattended mirror such as the MS Lab :8182
    /// labEngine card stops pulling positions/orders at 4 req/s. When off,
    /// the original cadence is kept unchanged. Runtime-only (not persisted):
    /// the dashboard sets it per controller.
    Q_PROPERTY(bool lowRatePolling READ lowRatePolling WRITE setLowRatePolling
               NOTIFY lowRatePollingChanged)
    Q_PROPERTY(bool spotHoldingsEnabled READ spotHoldingsEnabled
               NOTIFY spotHoldingsEnabledChanged)
    /// Colour convention for price direction / PnL (Settings page checkbox).
    Q_PROPERTY(bool redUp READ redUp WRITE setRedUp NOTIFY redUpChanged)
    /// Live (launch 8081) vs paper (attach to the running 8082 engine).
    Q_PROPERTY(bool paperMode READ paperMode WRITE setPaperMode
               NOTIFY paperModeChanged)
    /// Which paper engine to start: "gold" (the historical CFD profile) or
    /// "eth" (the weekend ETH futures simulation). Persisted so reopening the
    /// client keeps the operator in the same paper mode.
    Q_PROPERTY(QString paperProfile READ paperProfile WRITE setPaperProfile
               NOTIFY paperProfileChanged)
    /// Operator-facing identity of the account this controller is attached to
    /// (set by the client's account hub; not part of the engine protocol).
    Q_PROPERTY(QString accountId READ accountId WRITE setAccountId
               NOTIFY accountMetaChanged)
    Q_PROPERTY(QString accountName READ accountName WRITE setAccountName
               NOTIFY accountMetaChanged)
    Q_PROPERTY(int accountPort READ accountPort WRITE setAccountPort
               NOTIFY accountMetaChanged)
    /// True while a `test_account` credential probe is outstanding.
    Q_PROPERTY(bool accountTestInFlight READ accountTestInFlight
               NOTIFY accountTestInFlightChanged)
    Q_PROPERTY(bool autoConnect READ autoConnect CONSTANT)
    /// Lets a second controller (the dual-engine dashboard's read-only mirror)
    /// join the object graph without also honouring PULSE_CLIENT_HOST. The
    /// primary controller leaves this true; the mirror sets it false before
    /// the queued auto-connect fires.
    Q_PROPERTY(bool autoConnectEnabled READ autoConnectEnabled
               WRITE setAutoConnectEnabled)

    Q_PROPERTY(pulse::client::PositionsModel* positionsModel READ positionsModel CONSTANT)
    Q_PROPERTY(pulse::client::OrdersModel* ordersModel READ ordersModel CONSTANT)
    Q_PROPERTY(pulse::client::ReportsModel* reportsModel READ reportsModel CONSTANT)
    Q_PROPERTY(pulse::client::SignalsModel* signalsModel READ signalsModel CONSTANT)
    Q_PROPERTY(pulse::client::AccountModel* accountModel READ accountModel CONSTANT)

    /// Read-only gold-trader surface. `strategiesModel` is the engine's full
    /// instance list; `goldStrategies` narrows it to symbol XAUUSD. The
    /// parameters model belongs to the currently selected instance and is
    /// fetched on demand, not polled.
    Q_PROPERTY(pulse::client::StrategiesModel* strategiesModel READ strategiesModel CONSTANT)
    Q_PROPERTY(pulse::client::SymbolFilterModel* goldStrategies READ goldStrategies CONSTANT)
    Q_PROPERTY(pulse::client::RiskModel* riskModel READ riskModel CONSTANT)
    Q_PROPERTY(pulse::client::StrategyParamsModel* strategyParamsModel READ strategyParamsModel CONSTANT)
    Q_PROPERTY(QString selectedStrategyId READ selectedStrategyId NOTIFY selectedStrategyChanged)
    Q_PROPERTY(QVariantMap selectedStrategy READ selectedStrategy NOTIFY selectedStrategyChanged)

    /// L7 gold trader status (`get_gold_trader`): armed/disabled, thresholds,
    /// and the tracked XAUUSD CFD positions with their peak PnL and stops.
    /// Empty until the first reply lands.
    Q_PROPERTY(QVariantMap goldTrader READ goldTrader NOTIFY goldTraderChanged)
    /// Embedded GT runtime status (get_gt_status): process-global; P4 pins the
    /// runtime to the simulated stack. Empty until the first reply.
    Q_PROPERTY(QVariantMap gtStatus READ gtStatus NOTIFY gtStatusChanged)
    /// Operator-recorded manual CFD hedges (list_hedge_orders). Each entry
    /// carries id/kind/status, the durable venue id and — while bound in this
    /// process — the process-local engine id. The Gold Traders page renders
    /// this as an add/remove card; positions with origin "hedge" show a badge
    /// and cannot be closed from the dashboard.
    Q_PROPERTY(QVariantList hedgeOrders READ hedgeOrders NOTIFY hedgeOrdersChanged)

    /// One-symbol 1 Hz price stream used by the Market page. The stream owns
    /// its own control socket and stays idle until the page calls start(), so
    /// the dashboard pays nothing for it.
    Q_PROPERTY(pulse::client::MarketStream* marketStream READ marketStream CONSTANT)

    // Per-market views over the three list models. The source models stay the
    // single polled snapshot; these proxies only narrow it, so switching a
    // dashboard tab costs no request. Empty marketType = all rows.
    Q_PROPERTY(pulse::client::MarketFilterModel* spotPositions READ spotPositions CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* cfdPositions READ cfdPositions CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* futuresPositions READ futuresPositions CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* spotOrders READ spotOrders CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* cfdOrders READ cfdOrders CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* futuresOrders READ futuresOrders CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* spotReports READ spotReports CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* cfdReports READ cfdReports CONSTANT)
    Q_PROPERTY(pulse::client::MarketFilterModel* futuresReports READ futuresReports CONSTANT)

public:
    /// Connection state aggregated from the three sockets. The UI only needs
    /// "can I read data or not", so the first ready socket is not enough: the
    /// state follows the fast socket and errors are surfaced separately.
    enum class ConnectionState
    {
        Disconnected,
        Connecting,
        Ready,
    };
    Q_ENUM(ConnectionState)

    explicit EngineController(QObject* parent = nullptr);

    Q_INVOKABLE void connectToEngine(const QString& host, int port, bool tls,
                                     const QString& token);
    Q_INVOKABLE void disconnectFromEngine();
    Q_INVOKABLE void refreshAll();

    /// Restart the active poll timers so their next tick lands in the same
    /// event-loop turn as another controller's. The dual-account dashboard
    /// attaches a SECOND controller to the opposite stack (live 8081 / sim
    /// 8082); both run the same cadence constants but start their timers when
    /// their sockets become ready, so without this the two account cards
    /// refresh on drifting phases. The dashboard calls this on both
    /// controllers back-to-back once both are Ready (and when polling is
    /// re-enabled), making every subsequent tick fetch both accounts together.
    Q_INVOKABLE void alignPolling();

    /// Close one open position by its engine `position_id` (the id shown in
    /// PositionDetailDialog). `quantity` <= 0 closes the whole position; a
    /// positive value performs a partial close. The request goes out on the
    /// REST socket; the outcome arrives through closePositionFinished(), and a
    /// success immediately re-polls positions and orders so the row and the
    /// fill report do not wait for the next timer tick.
    ///
    /// Risk note: this is a real write. The dashboard confirms every call and
    /// names the account (LIVE = real money, SIM = paper ledger).
    Q_INVOKABLE void closePosition(const QString& positionId,
                                   double quantity = 0.0);

    /// Arm or kill the engine's independent external-order gate
    /// (`set_external_orders`). Enabling lets external runtimes — notably the
    /// GT runtime's sim→real mirror — place REAL caller-authoritative orders;
    /// disabling kills that path without an engine restart. The property
    /// follows the engine's reply (or the next get_status poll), never an
    /// optimistic local guess, so the switch cannot claim a state the engine
    /// rejected. Engine-sized manual orders and closes are unaffected either
    /// way.
    Q_INVOKABLE void setExternalOrdersEnabled(bool enabled);

    /// Probe one Gate API key/secret through the engine (test_account).
    /// `market` is "cfd" | "futures" | "spot". The outcome arrives via
    /// accountTestFinished(); never places an order.
    Q_INVOKABLE void testAccount(const QString& apiKey,
                                 const QString& apiSecret,
                                 const QString& market);

    /// Record one operator-placed manual CFD hedge (add_hedge_order).
    /// `id` may be the opening-order ticket or the venue position-record id;
    /// the engine resolves it (an unmatched id waits until it fills).
    /// `volume` <= 0 leaves the size for the venue to supply. Never places
    /// an order.
    Q_INVOKABLE void addHedgeOrder(const QString& id, double volume = 0.0,
                                   const QString& note = QString());
    /// Remove a recorded hedge by its durable order/venue id (or a bound
    /// engine id) (remove_hedge_order).
    Q_INVOKABLE void removeHedgeOrder(const QString& id);
    /// Fetch the current registry (list_hedge_orders).
    Q_INVOKABLE void fetchHedgeOrders();

    Q_INVOKABLE void setPollingEnabled(bool enabled);
    /// Enable/disable the low-rate poll profile (`lowRatePolling`). Active
    /// timers are re-armed on the new cadence immediately; stopped timers
    /// carry it into the next startPolling().
    Q_INVOKABLE void setLowRatePolling(bool enabled);
    Q_INVOKABLE void fetchMarket(const QString& symbol);

    /// Select a gold instance and fetch its parameters on demand. An empty id
    /// clears the selection. Calling it again with the same id re-fetches,
    /// which is what the page's Retry button relies on.
    Q_INVOKABLE void selectStrategy(const QString& strategyId);

    /// Request the per-currency spot breakdown from get_account. Disabled by
    /// default: pricing every unpriced coin costs public REST ticker calls on
    /// the engine's shared REST mutex, which delays the account snapshot and
    /// every other REST consumer. The setting persists in the UI layer.
    Q_INVOKABLE void setSpotHoldingsEnabled(bool enabled);

    /// Persisted UI preference: true = red for up/profit, green for down/loss.
    Q_INVOKABLE void setRedUp(bool enabled);

    /// Persisted profile mode: false = live engine on 8081, true = attach to
    /// the paper engine on 8082 (no engine launch, no credentials).
    Q_INVOKABLE void setPaperMode(bool enabled);
    Q_INVOKABLE void setPaperProfile(const QString& profile);
    /// Force the three control clients onto a real TCP socket even though the
    /// process is in embedded mode. The dual dashboard's secondary controller
    /// targets the external ETH LIVE monitor, not an in-process stack.
    Q_INVOKABLE void setSocketTransport(bool enabled);

    [[nodiscard]] ConnectionState connectionState() const { return m_connectionState; }
    [[nodiscard]] QString engineVersion() const { return m_engineVersion; }
    [[nodiscard]] double engineUptimeSec() const { return m_engineUptimeSec; }
    [[nodiscard]] QString network() const { return m_network; }
    [[nodiscard]] QString mode() const { return m_mode; }
    [[nodiscard]] QVariantList tradeHistory() const { return m_tradeHistory; }
    /// Pair the raw fills into round-trip orders (see the property comment).
    [[nodiscard]] QVariantList mergedTradeHistory() const;
    [[nodiscard]] QVariantMap tradeHistorySummary() const { return m_tradeHistorySummary; }
    [[nodiscard]] QVariantMap accountAttribution() const { return m_accountAttribution; }
    [[nodiscard]] QString historyDate() const { return m_historyDate; }
    [[nodiscard]] QStringList historyDates() const { return m_historyDates; }
    [[nodiscard]] double historyFromMs() const
    {
        return static_cast<double>(m_historyFromMs);
    }
    [[nodiscard]] double historyToMs() const
    {
        return static_cast<double>(m_historyToMs);
    }
    [[nodiscard]] int historyQuickRangeDays() const;
    [[nodiscard]] QVariantList teamRows() const { return m_teamRows; }
    [[nodiscard]] QVariantMap teamSummary() const { return m_teamSummary; }
    [[nodiscard]] QVariantMap paperLedger() const { return m_paperLedger; }

    /// One-shot fetch of the persisted history (opens the dialog).
    Q_INVOKABLE void fetchTradeHistory();

    /// Fetch per-strategy aggregates for the ETH team view. The Team page
    /// calls this on its 10 s cadence; the reply arrives as a top-level array.
    Q_INVOKABLE void fetchStrategyPerformance();

    /// Per-strategy runtime controls used by the ETH team table.
    /// setStrategyTrading flips the auto_trade gate; setStrategyPaused stops
    /// or resumes the strategy thread. Both answer with the refreshed
    /// strategies array.
    Q_INVOKABLE void setStrategyTrading(const QString& strategyId, bool enabled);
    Q_INVOKABLE void setStrategyPaused(const QString& strategyId, bool paused);

    /// Filter the persisted history to one Beijing (UTC+8) calendar day
    /// ("yyyy-MM-dd", 00:00–23:59:59.999 CST); an empty string restores every
    /// date. A malformed day is ignored.
    Q_INVOKABLE void setHistoryDate(const QString& day);

    /// Restrict the persisted history to [fromMs, toMs] (epoch milliseconds,
    /// inclusive); 0 leaves that side unbounded. An inverted window is swapped
    /// rather than cleared, because a picker can emit either order. A window
    /// that spans exactly one Beijing day also updates `historyDate`.
    Q_INVOKABLE void setHistoryRange(double fromMs, double toMs);

    /// One-click history window over N Beijing (UTC+8) days ending today;
    /// 0 clears the window. "Today" therefore starts at 00:00 CST.
    Q_INVOKABLE void setHistoryQuickRange(int days);

    /// Append the next older page (bounded by the oldest loaded fill). No-op
    /// while a request is in flight or when the last page was short.
    Q_INVOKABLE void fetchOlderTradeHistory();

    /// Roll the merged round trips up one row per Beijing (UTC+8) calendar
    /// day, newest first, for the Daily P&L view. The caller passes the rows it is
    /// showing (already filtered), so the roll-up can never disagree with the
    /// table behind it. `trades` counts closed round trips, `open` counts the
    /// rest, `net` is realised P&L only and `fees` sums every trip that day.
    /// `strategyNet` / `manualNet` split the closed realised net by opening
    /// origin (manual = ext_open_ entry or an orphan external-close exit) and
    /// always sum to `net`; `strategyTrades` / `manualTrades` hold the same
    /// split in closed-trip counts.
    Q_INVOKABLE QVariantList dailyPnl(const QVariantList& orders) const;

    /// Per-strategy / per-manual-origin attribution roll-up over the passed
    /// merged rows (the page the caller is showing). Returns trips/closed/open
    /// counts, closed gross/fees/net split into strategyNet + manualNet
    /// (always their sum), byStrategy [{key, family, class, trips, gross,
    /// fees, net, ambiguous}], manualOrigins [{source, trips, gross, fees,
    /// net}], ambiguous {trips, net}, and integer cents {net, strategyNet,
    /// manualNet, residual} proving the split reconciles to the cent.
    Q_INVOKABLE QVariantMap attributionBreakdown(const QVariantList& orders) const;

    /// Human-readable attribution for one open position, or "—" when unknown.
    ///
    /// `attribution` is the engine's display field (set when an order
    /// re-issues another strategy's position, e.g. the sim→live account
    /// mirror); `strategyId` is the client order tag every position carries.
    /// The engine order is: attribution, then strategyId, then a dash.
    /// Recognised tags are reduced to their strategy segment:
    ///   1. "xau_team:<member>:<seq>"  -> <member>
    ///   2. "xau_pack:<strategy>:..."  -> <strategy> (sim and :real: mirrors)
    ///   3. "sim_mirror:<id>"          -> the localized "SIM mirror" placeholder
    ///      (a pre-attribution mirror record; the source strategy is unknown)
    ///   4. anything else              -> the raw tag (engine strategy name)
    Q_INVOKABLE QString strategyLabel(const QString& attribution,
                                      const QString& strategyId) const;
    [[nodiscard]] bool canLoadOlderHistory() const { return m_historyHasMore; }
    [[nodiscard]] bool simulated() const { return m_simulated; }
    [[nodiscard]] bool tradingHalted() const { return m_tradingHalted; }
    [[nodiscard]] QString activeMarket() const { return m_activeMarket; }
    [[nodiscard]] QStringList symbols() const { return m_symbols; }
    [[nodiscard]] int openPositions() const { return m_openPositions; }
    [[nodiscard]] double positionsNotional() const { return m_positionsNotional; }
    [[nodiscard]] double positionsUnrealised() const
    {
        return m_positionsUnrealised;
    }
    [[nodiscard]] bool closePositionInFlight() const
    {
        return isInFlight(PollKind::ClosePosition);
    }
    [[nodiscard]] bool externalOrdersEnabled() const { return m_externalOrdersEnabled; }
    [[nodiscard]] bool externalOrdersInFlight() const { return m_externalOrdersInFlight; }
    [[nodiscard]] QString accountId() const { return m_accountId; }
    [[nodiscard]] QString accountName() const { return m_accountName; }
    [[nodiscard]] int accountPort() const { return m_accountPort; }
    [[nodiscard]] bool accountTestInFlight() const { return m_accountTestInFlight; }
    void setAccountId(const QString& id);
    void setAccountName(const QString& name);
    void setAccountPort(int port);
    [[nodiscard]] int strategiesRunning() const { return m_strategiesRunning; }
    [[nodiscard]] int strategiesTotal() const { return m_strategiesTotal; }
    [[nodiscard]] QString lastError() const { return m_lastError; }
    [[nodiscard]] QString endpoint() const { return m_endpoint; }
    [[nodiscard]] QVariantMap signalAggregate() const { return m_signalAggregate; }
    [[nodiscard]] double lastStatusMs() const { return lastSuccessMs(PollKind::Status); }
    [[nodiscard]] double lastPositionsMs() const
    {
        return lastSuccessMs(PollKind::Positions);
    }
    [[nodiscard]] double lastOrdersMs() const { return lastSuccessMs(PollKind::Orders); }
    [[nodiscard]] double lastAccountMs() const
    {
        return lastSuccessMs(PollKind::Account);
    }
    [[nodiscard]] double lastSignalsMs() const
    {
        return lastSuccessMs(PollKind::Signals);
    }
    [[nodiscard]] double lastHistoryMs() const
    {
        return lastSuccessMs(PollKind::TradeHistory);
    }
    [[nodiscard]] double lastGoldMs() const
    {
        return lastSuccessMs(PollKind::GoldTrader);
    }
    [[nodiscard]] double lastGtMs() const
    {
        return lastSuccessMs(PollKind::GtStatus);
    }
    [[nodiscard]] bool pollingEnabled() const { return m_pollingEnabled; }
    [[nodiscard]] bool lowRatePolling() const { return m_lowRatePolling; }
    /// Effective poll interval (ms) currently armed on the timer for one
    /// kind: "status", "positions", "orders", "signals", "account",
    /// "strategies", "risk", "goldTrader" or "gtStatus"; -1 when unknown.
    /// Reads the live QTimer so tests can assert the poll profile without
    /// waiting for timer ticks.
    [[nodiscard]] int pollIntervalMs(const QString& kind) const;
    [[nodiscard]] bool spotHoldingsEnabled() const { return m_spotHoldingsEnabled; }
    [[nodiscard]] bool redUp() const { return m_redUp; }
    [[nodiscard]] bool paperMode() const { return m_paperMode; }
    [[nodiscard]] QString paperProfile() const { return m_paperProfile; }

    /// True when PULSE_CLIENT_HOST was set at startup, in which case the
    /// controller connected without waiting for the dialog. Used by smoke
    /// tests and headless runs.
    [[nodiscard]] bool autoConnect() const { return m_autoConnect; }
    [[nodiscard]] bool autoConnectEnabled() const
    {
        return m_autoConnectEnabled;
    }
    void setAutoConnectEnabled(bool enabled)
    {
        m_autoConnectEnabled = enabled;
    }

    [[nodiscard]] PositionsModel* positionsModel() const { return m_positionsModel; }
    [[nodiscard]] OrdersModel* ordersModel() const { return m_ordersModel; }
    [[nodiscard]] ReportsModel* reportsModel() const { return m_reportsModel; }
    [[nodiscard]] SignalsModel* signalsModel() const { return m_signalsModel; }
    [[nodiscard]] AccountModel* accountModel() const { return m_accountModel; }
    [[nodiscard]] StrategiesModel* strategiesModel() const { return m_strategiesModel; }
    [[nodiscard]] SymbolFilterModel* goldStrategies() const { return m_goldStrategies; }
    [[nodiscard]] RiskModel* riskModel() const { return m_riskModel; }
    [[nodiscard]] StrategyParamsModel* strategyParamsModel() const
    {
        return m_strategyParamsModel;
    }
    [[nodiscard]] QString selectedStrategyId() const { return m_selectedStrategyId; }
    [[nodiscard]] QVariantMap goldTrader() const { return m_goldTrader; }
    [[nodiscard]] QVariantMap gtStatus() const { return m_gtStatus; }
    [[nodiscard]] QVariantList hedgeOrders() const { return m_hedgeOrders; }

    /// The selected row as a plain map (empty when nothing is selected), so
    /// QML does not have to look a row up by index.
    [[nodiscard]] QVariantMap selectedStrategy() const;
    [[nodiscard]] MarketStream* marketStream() const { return m_marketStream; }

    [[nodiscard]] MarketFilterModel* spotPositions() const { return m_spotPositions; }
    [[nodiscard]] MarketFilterModel* cfdPositions() const { return m_cfdPositions; }
    [[nodiscard]] MarketFilterModel* futuresPositions() const { return m_futuresPositions; }
    [[nodiscard]] MarketFilterModel* spotOrders() const { return m_spotOrders; }
    [[nodiscard]] MarketFilterModel* cfdOrders() const { return m_cfdOrders; }
    [[nodiscard]] MarketFilterModel* futuresOrders() const { return m_futuresOrders; }
    [[nodiscard]] MarketFilterModel* spotReports() const { return m_spotReports; }
    [[nodiscard]] MarketFilterModel* cfdReports() const { return m_cfdReports; }
    [[nodiscard]] MarketFilterModel* futuresReports() const { return m_futuresReports; }

signals:
    void tradeHistoryChanged();
    void historyDateChanged();
    void historyDatesChanged();
    void historyRangeChanged();
    /// Rebuilt whenever positions, history or the paper status change.
    void teamChanged();
    void paperLedgerChanged();
    void connectionStateChanged();
    void statusChanged();
    /// Fires after each positions poll that changes the aggregate totals.
    void positionsSummaryChanged();
    /// Outcome of the most recent close_position call. `message` is the
    /// engine's error text on failure, or the submitted order id on success.
    void closePositionFinished(bool ok, const QString& message);
    /// Fires when a close_position request starts or stops being in flight.
    void closePositionInFlightChanged();
    /// Fires when a set_external_orders request starts or stops being in
    /// flight. Its outcome is reflected by statusChanged (the property) plus
    /// errorOccurred on failure.
    void externalOrdersInFlightChanged();
    /// Outcome of the most recent test_account probe (ok + human message).
    void accountTestFinished(bool ok, const QString& message);
    void accountTestInFlightChanged();
    void accountMetaChanged();
    void lastErrorChanged();
    void endpointChanged();
    void signalAggregateChanged();
    /// Fires when any poll kind records a successful reply.
    void freshnessChanged();
    void pollingEnabledChanged();
    void lowRatePollingChanged();
    void spotHoldingsEnabledChanged();
    void redUpChanged();
    void paperModeChanged();
    void paperProfileChanged();
    /// Fires on select, on selection loss, and on every strategies refresh.
    void selectedStrategyChanged();
    /// Fires on every successful `get_gold_trader` reply.
    void goldTraderChanged();
    void gtStatusChanged();
    void hedgeOrdersChanged();
    void errorOccurred(const QString& message);
    void marketReceived(const QVariantMap& market);

private:
    /// Which poll a response belongs to. Stored per request id so a reply can
    /// be routed without keeping a separate handler per socket.
    enum class PollKind
    {
        Status,
        Positions,
        Orders,
        Signals,
        Account,
        Market,
        Strategies,
        /// get_strategy_performance: array of per-strategy aggregates.
        StrategyPerformance,
        /// set_strategy_trading / pause_strategy / resume_strategy: answers
        /// with the refreshed strategies array.
        StrategyControl,
        Risk,
        StrategyParams,
        GoldTrader,
        GtStatus,
        TradeHistory,
        /// Older history page (appended, never replaces the current one).
        HistoryOlder,
        /// One-shot write: close_position. Not a poll, but the reply uses the
        /// same id -> kind routing table.
        ClosePosition,
        /// One-shot write: set_external_orders. Routed through the same table
        /// so its reply, timeout or transport failure reaches the switch.
        SetExternalOrders,
        /// One-shot read-only credential probe (test_account).
        TestAccount,
        /// Operator manual-hedge registry: list / add / remove. Every reply
        /// carries the refreshed hedges array.
        ListHedgeOrders,
        AddHedgeOrder,
        RemoveHedgeOrder,
    };

    /// Arm every poll timer with the interval of the active poll profile
    /// (default cadence unless lowRatePolling is on). Active timers restart
    /// on the new interval; stopped timers keep their state.
    void applyPollIntervals();
    void startPolling();
    void stopPolling();
    void pollStatus();
    void pollPositions();
    void pollOrders();
    void pollSignals();
    void pollAccount();
    void pollStrategies();
    void pollRisk();
    void pollGoldTrader();
    void pollGtStatus();
    void issueStrategyParams(const QString& strategyId);
    /// Recompute the external-trader view from raw positions + history.
    void rebuildTeam();
    /// ETH-mode replacement for rebuildTeam(): rows are the engine's
    /// eth_* strategies, not the GT/XAU roster.
    void rebuildEthTeam();
    /// Load the GT runner's member roster (optional external config).
    void loadTeamRoster();
    void handleSuccess(qint64 id, const QJsonObject& result);
    void handleArraySuccess(qint64 id, const QJsonArray& result);
    void handleParamsFailure(const QString& strategyId, const RpcError& error);
    void maybeReissueParams();
    void clearStrategySelection();
    void handleFailure(PollKind kind, const RpcError& error);
    void onConnectionStateChanged();
    void setLastError(const QString& message);
    void clearInFlight(PollKind kind);

    /// Record a successful reply of `kind` and publish the freshness change.
    void markFresh(PollKind kind);
    [[nodiscard]] double lastSuccessMs(PollKind kind) const;
    /// Recompute `lastError` from the newest outstanding per-kind error.
    void recomputeLastError();
    /// Drop every account-scoped row before attaching to another engine, so
    /// one engine's positions/history can never be read under another's
    /// header (the paper 8082 <-> mainnet 8081 switch).
    void clearSessionData();

    [[nodiscard]] bool isInFlight(PollKind kind) const;

    RpcClient* m_fast = nullptr; ///< get_status, get_signals, list_strategies, get_risk
    RpcClient* m_rest = nullptr; ///< get_positions, get_orders
    RpcClient* m_slow = nullptr; ///< get_account

    QTimer m_statusTimer;
    QTimer m_positionsTimer;
    QTimer m_ordersTimer;
    QTimer m_signalsTimer;
    QTimer m_accountTimer;
    QTimer m_strategiesTimer;
    QTimer m_riskTimer;
    QTimer m_goldTraderTimer;
    QTimer m_gtStatusTimer;

    QHash<qint64, PollKind> m_inFlight;
    /// Request id -> strategy id for in-flight get_strategy_params calls. The
    /// reply never echoes the id, so this is the only way to attribute it.
    QHash<qint64, QString> m_paramsRequests;

    PositionsModel* m_positionsModel = nullptr;
    OrdersModel* m_ordersModel = nullptr;
    ReportsModel* m_reportsModel = nullptr;
    SignalsModel* m_signalsModel = nullptr;
    AccountModel* m_accountModel = nullptr;
    MarketStream* m_marketStream = nullptr;
    StrategiesModel* m_strategiesModel = nullptr;
    SymbolFilterModel* m_goldStrategies = nullptr;
    RiskModel* m_riskModel = nullptr;
    StrategyParamsModel* m_strategyParamsModel = nullptr;

    MarketFilterModel* m_spotPositions = nullptr;
    MarketFilterModel* m_cfdPositions = nullptr;
    MarketFilterModel* m_futuresPositions = nullptr;
    MarketFilterModel* m_spotOrders = nullptr;
    MarketFilterModel* m_cfdOrders = nullptr;
    MarketFilterModel* m_futuresOrders = nullptr;
    MarketFilterModel* m_spotReports = nullptr;
    MarketFilterModel* m_cfdReports = nullptr;
    MarketFilterModel* m_futuresReports = nullptr;

    ConnectionState m_connectionState = ConnectionState::Disconnected;
    QString m_engineVersion;
    double m_engineUptimeSec = 0.0;
    QString m_network;
    QString m_mode;
    bool m_simulated{ false };
    QVariantList m_tradeHistory;
    /// Local day filter for the history view ("" = every date). Derived from
    /// the window below: it is set only when the window spans exactly one day.
    QString m_historyDate;
    /// Inclusive history window in epoch milliseconds (0 = unbounded).
    qint64 m_historyFromMs = 0;
    qint64 m_historyToMs = 0;
    /// Days seen in the newest UNFILTERED fetch, newest first.
    QStringList m_historyDates;
    /// A date change arrived while a history request was in flight; re-fetch
    /// once it lands instead of dropping the new window.
    bool m_historyDirty = false;
    /// The last history page was full, so an older page may exist.
    bool m_historyHasMore = false;
    /// Limit of the last request, used to decide `m_historyHasMore`.
    int m_historyRequestedLimit = 500;
    /// Window the in-flight TradeHistory / HistoryOlder request was issued
    /// for; a reply that no longer matches `m_historyFromMs/ToMs` is stale
    /// and must not publish totals for a window the operator already left.
    qint64 m_historyRequestFromMs = 0;
    qint64 m_historyRequestToMs = 0;
    /// Window the currently loaded rows and summary belong to; a head
    /// refresh in the same window keeps pages appended by "Load older".
    qint64 m_historyAppliedFromMs = 0;
    qint64 m_historyAppliedToMs = 0;
    QVariantMap m_tradeHistorySummary;
    /// Top-level `attribution` block of the last get_trade_history reply
    /// (full effective scope, independent of the page limit/filters).
    QVariantMap m_accountAttribution;
    /// Raw `get_positions` rows, kept for the team aggregation (the model
    /// exposes roles but is awkward to iterate from C++).
    QVariantList m_positionsRaw;
    /// The Team page asks for history at startup, often before the REST socket
    /// is Ready. Remember the request and issue it when that socket comes up.
    bool m_tradeHistoryRequested = false;
    /// `get_status.paper` (equity/cash/fees/margin); empty outside paper mode.
    QVariantMap m_paperStatus;
    QVariantList m_teamRows;
    QVariantMap m_teamSummary;
    QVariantMap m_paperLedger;
    /// Configured members from the GT runner's team JSON; empty when the
    /// file is absent (the page then shows only attributed traders).
    QVariantList m_teamRoster;
    /// True when m_teamRoster came from the ETH GT team config
    /// (gt/config/team.eth.paper.json). ETH mode then renders the GT member
    /// table instead of the C++ eth_* strategy table.
    bool m_ethGtRoster = false;
    bool m_tradingHalted = false;
    /// Mirror of `get_status.external_orders_enabled` (see the property doc).
    /// Written only from an engine reply, never from the UI's click.
    bool m_externalOrdersEnabled = false;
    /// Outstanding set_external_orders write; also reflected by isInFlight().
    bool m_externalOrdersInFlight = false;
    QString m_accountId;
    QString m_accountName;
    int m_accountPort = 0;
    bool m_accountTestInFlight = false;
    QString m_activeMarket;
    QStringList m_symbols;
    int m_openPositions = 0;
    double m_positionsNotional = 0.0;
    double m_positionsUnrealised = 0.0;
    int m_strategiesRunning = 0;
    int m_strategiesTotal = 0;
    /// Last `list_strategies` payload, so selectedStrategy() can return the
    /// row without a model-row lookup.
    QJsonArray m_strategiesRaw;
    /// Last `get_strategy_performance` payload (lifetime aggregates used by
    /// the ETH team view; the trade-history page has its own window).
    QJsonArray m_strategyPerformance;
    QVariantMap m_goldTrader;
    QVariantMap m_gtStatus;
    /// list_hedge_orders rows (operator manual hedges).
    QVariantList m_hedgeOrders;
    QVariantMap m_signalAggregate;
    QString m_selectedStrategyId;
    QString m_lastError;
    /// Target of the current connection, rendered by the chrome.
    QString m_endpoint;
    /// Last success time per poll kind (epoch ms). Stored as qint64 and
    /// exposed as double because QML numbers are doubles.
    QHash<int, qint64> m_lastSuccessMs;
    /// Newest outstanding error per poll kind. A successful poll of one kind
    /// clears only its own error; unrelated successes must not erase it.
    QHash<int, QString> m_kindErrors;
    QHash<int, qint64> m_kindErrorMs;
    bool m_pollingEnabled = true;
    /// Opt-in low-rate poll profile (default off = the original cadence).
    bool m_lowRatePolling = false;
    bool m_spotHoldingsEnabled = false;
    bool m_redUp = true;
    bool m_paperMode = false;
    /// "gold" = the historical CFD paper engine; "eth" = the weekend ETH
    /// futures simulation. Anything else falls back to "gold".
    QString m_paperProfile = QStringLiteral("gold");
    bool m_autoConnect = false;
    bool m_autoConnectEnabled = true;
};

} // namespace pulse::client
