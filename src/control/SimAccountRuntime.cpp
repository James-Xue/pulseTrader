// SimAccountRuntime.cpp — co-hosted simulated account (see header)

#include "control/SimAccountRuntime.hpp"

#include "control/EngineServices.hpp"
#include "control/JsonRpcServer.hpp"
#include "control/OrderFlowExecutor.hpp"
#include "core/PulseError.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "core/snapshot_types.hpp"
#include "core/types.hpp"
#include "exchange/GateRestClient.hpp"
#include "execution/PaperAccount.hpp"
#include "execution/PaperAccountStore.hpp"
#include "execution/PaperVenue.hpp"
#include "logging/Logger.hpp"
#include "market/MarketFeed.hpp"
#include "market/SymbolRegistry.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/OrderRateLimiter.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"
#include "strategy/StrategyManager.hpp"
#include "strategy/signal/SignalBoard.hpp"

#ifdef PULSE_ENABLE_SQLITE
#include "trade_recorder/TradeRecorder.hpp"
#include "backtest/SqliteKlineReader.hpp"
#endif

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <utility>

namespace pulse::control
{

namespace
{

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::optional<SimSeedBalances> seedBalancesFromAccountJson(
    const nlohmann::json &snapshot) noexcept
{
    try
    {
        // 1. Every wallet leg must be present. EngineServices::account()
        //    fills the futures fields (available/total) only when its REST
        //    call succeeds, and the spot/cfd objects appear only on their own
        //    success. A missing leg means a partial snapshot; defaulting it
        //    to zero would permanently seed a wrong first-run balance.
        if (!snapshot.is_object() || !snapshot.value("available", false)
            || !snapshot.contains("total") || !snapshot.contains("spot")
            || !snapshot["spot"].is_object()
            || !snapshot["spot"].contains("total")
            || !snapshot.contains("cfd") || !snapshot["cfd"].is_object()
            || !snapshot["cfd"].contains("total"))
        {
            return std::nullopt;
        }

        SimSeedBalances out;
        out.spot_usdt = snapshot["spot"].value("total", 0.0);
        // The top-level total is the futures wallet; the CFD wallet is
        // reported separately in USD.
        out.futures_usdt = snapshot.value("total", 0.0);
        out.cfd_usdt = snapshot["cfd"].value("total", 0.0);

        // 2. Reject values that cannot seed a ledger. Zero is legitimate (an
        //    empty real account mirrors as empty); NaN/inf/negative are not.
        if (!std::isfinite(out.spot_usdt)
            || !std::isfinite(out.futures_usdt)
            || !std::isfinite(out.cfd_usdt) || 0.0 > out.spot_usdt
            || 0.0 > out.futures_usdt || 0.0 > out.cfd_usdt)
        {
            return std::nullopt;
        }

        return out;
    }
    catch (const std::exception &)
    {
        // nlohmann::json::type_error on a balance field that is not a number
        // must degrade to the configured seed, never escape into engine
        // startup: a sim failure must not stop the live engine.
        return std::nullopt;
    }
}

SimAccountRuntime::SimAccountRuntime(const PulseConfig &live_cfg,
                                     SimSeedProvider seed_provider,
                                     SimTickerSource ticker_source)
    : m_sim(live_cfg.sim_account)
    , m_paper(live_cfg.sim_account.paper)
    , m_seedProvider(std::move(seed_provider))
    , m_tickerSource(std::move(ticker_source))
    , m_cfg(live_cfg)
{
    // 1. Build the sim-scoped config handed to EngineServices. The live
    //    values stay unless the field belongs to the simulated stack.
    m_cfg.paper = m_paper;
    m_cfg.paper.enabled = true; // this stack is paper-shaped for EngineServices
    m_cfg.symbols = m_sim.symbols;
    m_cfg.watch_symbols.clear();
    m_cfg.active_market = MarketType::Cfd;
    m_cfg.control.enabled = true;
    m_cfg.control.bindAddress = m_sim.bind_address;
    m_cfg.control.port = m_sim.control_port;
    // The external-order gate protects REAL money. The sim stack's exposure is
    // virtual, so external runtimes (GT) may place orders on 8082 regardless
    // of the live profile's [control] external_orders_enabled value. The live
    // stack's own gate is untouched.
    m_cfg.control.externalOrdersEnabled = true;
    m_cfg.sqlite.enabled = true;
    m_cfg.sqlite.dbPath = m_sim.db_path;
    // The simulated ledger is its own database; never let the live profile's
    // per-API-key trade scoping rewrite it.
    m_cfg.sqlite.tradeDbByAccount = false;
    m_cfg.sqlite.recordMarketData = false;
    m_cfg.sqlite.recordSignals = false;
    m_cfg.strategy.strategies.clear();
    m_cfg.strategy.signal_only = true;
    // Runtime identity reported by get_status.account_id.
    m_cfg.account_id = m_sim.account_id;

    // 2. The simulated ledger must not inherit the LIVE risk brakes. The paper
    //    wallet sits below its 11-27 peak, so the live 2%/5% drawdown gates
    //    would halt the sim on the first tick, and the live CFD notional cap
    //    (6000) cannot fit a 0.01-lot XAUUSD leg at current gold prices.
    //    The drawdown gates are disabled entirely: virtual money is protected
    //    by the venue's margin stop-out, not by the live account's breaker.
    //    The notional caps/leverage mirror trading.paper.toml, the profile the
    //    paper account already traded under. A per-account risk overlay is P2.
    m_cfg.risk.maxDailyDrawdown = 1.0;
    m_cfg.risk.maxDrawdown = 1.0;
    m_cfg.risk.maxPositionNotionalCfd = 20000.0;
    m_cfg.risk.maxSymbolNotional = 20000.0;
    m_cfg.risk.max_leverage = 1000.0;
    m_cfg.risk.maxOpenPositions = 80;
    m_cfg.risk.minAvailableAfterStopUsd = 6.0;
    m_cfg.risk.protectiveExitEnabled = false;
    m_cfg.risk.exchange_stop.enabled = false;

    // 3. No signing capability in this stack. Even a routing bug cannot reach
    //    a private Gate endpoint: the client has no key, and the paper venue
    //    never calls Gate at all.
    m_cfg.exchange.apiKey.clear();
    m_cfg.exchange.apiSecret.clear();

    build();
}

SimAccountRuntime::~SimAccountRuntime()
{
    stop();
}

void SimAccountRuntime::build()
{
    auto log = pulse::logging::Logger::get("sim");

    // 1. Public CFD market data. REST polling only: TradFi has no public WS
    //    channel, and the credential-less client reaches the public endpoints
    //    (tickers/klines) without the authenticated symbol-detail call. The
    //    feed is built with symbol-metadata loading disabled: the CFD detail
    //    endpoint requires credentials this stack never has (cleared in the
    //    ctor), so attempting it could only log misleading startup warnings.
    //    Contract volumes are seeded from [sim_account.contract_volume] in
    //    step 6 instead. The feed gets its own client and no shared mutex: its
    //    kline poll runs once per minute (and the ticker poll whenever no live
    //    ticker source is wired), and must never block paper order
    //    placement/cancel behind m_restMutex. m_rest stays for the paper
    //    guards and EngineServices.
    m_rest = std::make_unique<pulse::exchange::GateRestClient>(
        m_cfg.exchange, MarketType::Cfd);
    m_feedRest = std::make_unique<pulse::exchange::GateRestClient>(
        m_cfg.exchange, MarketType::Cfd);
    m_feed = std::make_unique<pulse::market::MarketFeed>(
        nullptr, *m_feedRest, MarketType::Cfd, nullptr,
        /*load_symbol_metadata=*/false);

    // The sim account may mark against the LIVE stack's quote instead of its
    // own REST poll. Disabling the poll here is what makes the two caches
    // identical: the tick loop below is then the only ticker writer, and it
    // copies the live ticker verbatim. K-line polling stays on.
    if (m_tickerSource)
    {
        m_feed->setTickerPollingEnabled(false);
        log->info("[sim] marks mirror the live CFD feed (ticker poll off)");
    }

    // 2. The ledger and venue. Declaration order in the header is
    //    account -> venue -> store so destruction runs store -> venue ->
    //    account (the store references the account).
    m_account = std::make_unique<pulse::execution::PaperAccount>(m_paper);
    m_venue = std::make_unique<pulse::execution::PaperVenue>(
        m_paper, std::vector<pulse::Symbol>(m_sim.symbols.begin(),
                                            m_sim.symbols.end()),
        *m_account);
    m_store = std::make_unique<pulse::execution::PaperAccountStore>(
        m_paper.state_file, m_paper.snapshot_interval_ms);

    // 3. Isolated risk book. A second PositionManager is mandatory: sharing
    //    the live book would let exchange sync prune sim rows (and vice
    //    versa), and live exit supervisors would manage sim positions.
    m_positionMgr = std::make_unique<pulse::risk::PositionManager>(m_cfg.risk);
    m_drawdown = std::make_unique<pulse::risk::DrawdownGuard>(m_cfg.risk);
    m_rateLimiter = std::make_unique<pulse::risk::OrderRateLimiter>(
        m_cfg.risk.maxOrdersPerSec);
    m_riskMgr = std::make_unique<pulse::risk::RiskManager>(
        m_cfg.risk, *m_positionMgr, *m_drawdown, *m_rateLimiter);

    // 4. Sim-only trade recorder. Live trades never enter this file, and an
    //    id collision between the two books is impossible by construction.
#ifdef PULSE_ENABLE_SQLITE
    auto recorder = pulse::trade_recorder::TradeRecorder::open(m_sim.db_path);

    if (pulse::ok(recorder))
    {
        m_recorder = std::make_unique<pulse::trade_recorder::TradeRecorder>(
            std::move(pulse::value(recorder)));
        log->info("[sim] trade recorder opened: '{}'", m_sim.db_path);
    }
    else
    {
        log->warn("[sim] trade recorder failed to open {}: {}",
                  m_sim.db_path, pulse::error(recorder).message);
    }
#endif

    // 5. Execution: PaperVenue is the ONLY CFD placer/tracker, and there is
    //    no spot/futures placer at all. A misrouted order therefore fails
    //    closed with "No executor for market_type" instead of reaching Gate.
#ifdef PULSE_ENABLE_SQLITE
    pulse::trade_recorder::TradeRecorder *recorder_ptr = m_recorder.get();
#else
    pulse::trade_recorder::TradeRecorder *recorder_ptr = nullptr;
#endif

    m_orderFlow = std::make_unique<pulse::control::OrderFlowExecutor>(
        m_cfg.strategy,
        *m_riskMgr,
        *m_positionMgr,
        *m_drawdown,
        /*spot_placer=*/nullptr,
        /*futures_placer=*/nullptr,
        /*cfd_placer=*/m_venue.get(),
        /*spot_tracker=*/nullptr,
        /*futures_tracker=*/nullptr,
        /*cfd_tracker=*/m_venue.get(),
        /*spot_order_book=*/nullptr,
        /*futures_order_book=*/nullptr,
        m_restMutex
#ifdef PULSE_ENABLE_SQLITE
        , recorder_ptr
#else
        , nullptr
#endif
    );

    // 6. CFD contract sizes come from [sim_account.contract_volume]: the
    //    authenticated detail endpoint is unavailable without credentials, so
    //    the venue would otherwise size margin at 1 unit per lot.
    m_registry = std::make_shared<pulse::market::SymbolRegistry>(
        *m_rest, MarketType::Cfd);

    for (const auto &entry : m_paper.contract_volume)
    {
        pulse::market::SymbolInfo info{};
        info.symbol = entry.first;
        info.quanto_multiplier = entry.second;
        const auto tick = m_paper.price_tick.find(entry.first);
        info.tick_size =
            (m_paper.price_tick.end() != tick) ? tick->second : 0.0;
        info.trading_enabled = true;
        info.market_type = MarketType::Cfd;
        m_registry->upsert(info);
    }

    m_orderFlow->setSymbolRegistry(m_registry);
    // The sim stack trades CFD only. Without this the executor keeps its
    // default active market (futures) and every 8082 call that omits
    // market_type resolves to a venue the stack does not have. The live stack
    // makes the equivalent call in main.cpp.
    m_orderFlow->setActiveMarket(MarketType::Cfd);

    // 7. Marks are pull-based from the simulated feed's ticker cache. An old
    //    quote (outside the CFD session) refuses new orders and matches.
    m_venue->setMarkProvider(
        [this](const pulse::Symbol &symbol, MarketType)
            -> std::optional<pulse::execution::PaperMark>
        {
            const auto ticker = m_feed->tickerCache().get(symbol);

            if (!ticker.has_value() || ticker->last <= 0.0
                || ticker->timestamp <= 0)
            {
                return std::nullopt;
            }

            if (nowMs() - ticker->timestamp > m_paper.max_mark_age_ms)
            {
                return std::nullopt;
            }

            return pulse::execution::PaperMark{ ticker->last,
                                                ticker->timestamp,
                                                ticker->bid,
                                                ticker->ask };
        });

    // 8. No strategies in P1: the sim account accepts manual, REPL, MCP and
    //    external-runtime (GT) orders only. An empty StrategyManager keeps
    //    the control-plane strategy queries well-formed.
    m_strategies = std::make_unique<pulse::strategy::StrategyManager>();
    m_board = std::make_unique<pulse::strategy::SignalBoard>(
        m_cfg.strategy.signal_aggregator_threshold);

    // 9. The sim control plane. Same method registry as 8081, so every
    //    existing client/REPL/MCP/GT call works unchanged against 8082.
    m_services = std::make_unique<pulse::control::EngineServices>(
        "0.1.0",
        std::chrono::steady_clock::now(),
        m_cfg,
        *m_strategies,
        *m_riskMgr,
        *m_positionMgr,
        /*spot_feed=*/nullptr,
        /*futures_feed=*/nullptr,
        /*cfd_feed=*/m_feed.get(),
        /*spot_rest=*/nullptr,
        /*futures_rest=*/nullptr,
        /*cfd_rest=*/m_rest.get(),
        /*spot_tracker=*/nullptr,
        /*futures_tracker=*/nullptr,
        /*cfd_tracker=*/m_venue.get(),
        *m_orderFlow,
        *m_board,
        m_restMutex,
        m_registry,
        /*grid=*/nullptr,
        /*param_change_log=*/nullptr,
        recorder_ptr,
        m_venue.get());

    // The sim's get_positions snapshot re-marks CFD positions from the LIVE
    // ticker cache, the same object the live stack serializes from. Both
    // replies therefore carry the SAME current price even between their
    // independent 200 ms mark loops — the dashboard's LIVE/SIM cards compare
    // them side by side.
    if (m_tickerSource)
    {
        m_services->setMarkSource(m_tickerSource);
    }

    auto registry = pulse::control::makeMethodRegistry(*m_services);
    m_server = std::make_unique<pulse::control::JsonRpcServer>(
        m_sim.bind_address, m_sim.control_port, std::move(registry));

    // 10. Push parity with 8081. The closed-kline push is what drives an
    //     external runtime's on_bar (GT's runner), and order.update lets it
    //     react before its next poll. Publish targets capture the server,
    //     which outlives the feed: stop() joins the feed thread and then
    //     stops the server, and the members are destroyed server-first.
    const auto kline_listener = [server = m_server.get()](
                                    const pulse::Symbol &symbol,
                                    MarketType market_type,
                                    const pulse::market::Kline &kline)
    {
        const std::string market_label = pulse::toString(market_type);
        nlohmann::json params;
        params["symbol"] = symbol;
        params["market_type"] = market_label;
        params["open_time"] = kline.open_time;
        params["close_time"] = kline.close_time;
        params["open"] = kline.open;
        params["high"] = kline.high;
        params["low"] = kline.low;
        params["close"] = kline.close;
        params["volume"] = kline.volume;
        params["closed"] = kline.closed;
        server->publish({ "kline", symbol, market_label },
                        "market.kline", params);
    };
    m_feed->setKlineListener(kline_listener);

    m_services->setOrderEventSink(
        [server = m_server.get()](const nlohmann::json &event)
        {
            server->publish(
                { "order",
                  event.value("symbol", std::string{}),
                  event.value("market_type", std::string{}) },
                "order.update", event);
        });
    m_orderFlow->setOrderUpdateCallback(
        [server = m_server.get()](
            MarketType market_type,
            const pulse::execution::ExecutionReport &report)
        {
            nlohmann::json event;
            event["event"] = "completed";
            event["order_id"] = report.order_id;
            event["client_order_id"] = report.client_order_id;
            event["symbol"] = report.symbol;
            event["market_type"] = pulse::toString(market_type);
            event["side"] = (pulse::Side::Buy == report.side) ? "buy" : "sell";
            event["type"] = pulse::toString(report.type);
            event["requested_quantity"] = report.requested_qty;
            event["filled_quantity"] = report.filled_qty;
            event["avg_fill_price"] = report.avg_fill_price;
            event["fees"] = report.fees;
            event["status"] =
                pulse::execution::orderStatusToString(report.final_status);
            event["ts"] = std::chrono::duration_cast<
                              std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
            server->publish(
                { "order", report.symbol, pulse::toString(market_type) },
                "order.update", event);
        });
}

bool SimAccountRuntime::start(std::string &error)
{
    auto log = pulse::logging::Logger::get("sim");

    // 1. Take the standalone paper lock. This keeps a paper process from
    //    writing the same state file behind the co-hosted account's back.
    m_guard = std::make_unique<pulse::SingleInstanceGuard>(m_paper.lock_file);

    if (!m_guard->acquired())
    {
        error = "simulated account lock is held: " + m_paper.lock_file
                + " (is a standalone paper engine running?)";
        return false;
    }

    // 2. Restore the ledger, then the venue book it refers to.
    const auto loaded = m_store->load(*m_account);

    if (pulse::execution::PaperStoreLoad::Corrupt == loaded)
    {
        error = "simulated account state is corrupt: " + m_paper.state_file;
        return false;
    }

    if (pulse::execution::PaperStoreLoad::FirstRun == loaded)
    {
        // First-run seeding policy:
        // 1. With seed_from_live set and a live provider available, open the
        //    wallets with the real per-leg balances. The simulated account
        //    should start where the operator's account actually stands, not
        //    at the synthetic initial_balance_usdt.
        // 2. A provider failure (offline, unauthenticated, REST error) returns
        //    nullopt. Startup must never depend on the exchange being
        //    reachable, so fall back to the deterministic configured seed.
        bool seeded_from_live = false;

        if (m_sim.seed_from_live && m_seedProvider)
        {
            const auto live = m_seedProvider();

            if (live.has_value() && std::isfinite(live->spot_usdt)
                && std::isfinite(live->futures_usdt)
                && std::isfinite(live->cfd_usdt) && 0.0 <= live->spot_usdt
                && 0.0 <= live->futures_usdt && 0.0 <= live->cfd_usdt)
            {
                m_account->seedOpeningBalances(live->spot_usdt,
                                               live->futures_usdt,
                                               live->cfd_usdt);
                seeded_from_live = true;
                log->warn("[sim] first run: ledger seeded from the live "
                          "account (spot={:.2f}, futures={:.2f}, "
                          "cfd={:.2f} USDT)",
                          live->spot_usdt, live->futures_usdt,
                          live->cfd_usdt);
            }
            else
            {
                log->warn("[sim] first run: live balances unavailable; "
                          "falling back to {:.2f} USDT per leg",
                          m_paper.initial_balance_usdt);
            }
        }

        if (!seeded_from_live)
        {
            log->warn("[sim] ledger seeded with {:.2f} USDT per leg",
                      m_paper.initial_balance_usdt);
        }
    }

    const auto &venue_state = m_store->loadedVenue();

    if (venue_state.is_object() && !venue_state.empty())
    {
        if (!m_venue->restore(venue_state))
        {
            error = "simulated venue state is invalid: " + m_paper.state_file;
            return false;
        }

        log->info("[sim] venue restored {} open position(s)",
                  m_venue->openPositionCount());
    }

    if (0 == m_venue->openPositionCount())
    {
        m_account->releaseOrphanedMargin();
    }

    m_drawdown->seedEquity(m_account->peakEquity(),
                           m_account->dailyStartEquity());

    m_store->setVenueProvider([this]() { return m_venue->toJson(); });
    m_store->start(*m_account);
    m_storeStarted = true;

    // 3. Warm the CFD buffer from the local history DB BEFORE the feed starts.
    //    KlineBuffer assumes a single writer, and an external runtime (GT)
    //    reconnects the moment the control port opens: without this, its
    //    first get_market(klines=500) can see an empty buffer and every
    //    member starts cold. The feed's REST poll then continues from live
    //    data; the DB is read-only here.
#ifdef PULSE_ENABLE_SQLITE
    if (!m_sim.history_db.empty()
        && std::filesystem::exists(m_sim.history_db))
    {
        pulse::backtest::SqliteKlineReader history(m_sim.history_db);
        const auto warm_now_ms = nowMs();
        // 1000 x 1m: the shared feed buffer now holds 1000 bars, and the GT
        // 15m member needs 900 x 1m for its 60-bucket warm-up (2026-12-11).
        // Look back a week of wall-clock time and let the ring trim: a
        // 1000-minute window is too short across a weekend/CFD closure (it
        // can contain only today's session), while the ring keeps the newest
        // 1000 AVAILABLE bars regardless of market-closed gaps.
        constexpr std::int64_t kCfdWarmupLookbackMs =
            7LL * 24 * 60 * 60 * 1000;
        const auto warm_from_ms = warm_now_ms - kCfdWarmupLookbackMs;

        for (const auto &symbol : m_sim.symbols)
        {
            auto candles = history.fetch(symbol, MarketType::Cfd,
                                         warm_from_ms, warm_now_ms);

            if (!pulse::ok(candles))
            {
                log->warn("[sim] warmup history unavailable for {}: {}",
                          symbol, pulse::error(candles).message);
                continue;
            }

            auto &buffer = m_feed->getKlineBuffer(symbol);
            auto &bars = pulse::value(candles);
            std::size_t closed_count = 0;
            for (const auto &candle : bars)
            {
                if (candle.open_time + 60'000 <= warm_now_ms)
                {
                    ++closed_count;
                }
            }
            const std::size_t excess =
                closed_count > buffer.capacity()
                    ? closed_count - buffer.capacity()
                    : 0;
            std::size_t skip = excess;
            std::size_t seeded = 0;

            for (auto &candle : bars)
            {
                // Drop the still-forming bar: the strategy loop only fires on
                // closed candles.
                if (candle.open_time + 60'000 > warm_now_ms)
                {
                    continue;
                }
                if (skip > 0)
                {
                    --skip;
                    continue;
                }

                candle.closed = true;
                buffer.push(candle);
                ++seeded;
            }

            log->info("[sim] warmup seeded {} candles into {} from {}",
                      seeded, symbol, m_sim.history_db);
        }
    }
#endif

    // 4. Real public market data for the simulated fills.
    std::vector<pulse::Symbol> symbols(m_sim.symbols.begin(),
                                       m_sim.symbols.end());
    m_feed->start(symbols);

    // 4b. Open the control port only once the buffer is warm: seeded history
    //     counts immediately, otherwise wait (15 s max) for the REST
    //     backfill. A runtime reconnecting right after start therefore never
    //     sees an empty book.
    for (int attempt = 0; attempt < 150; ++attempt)
    {
        bool warm = true;

        for (const auto &symbol : m_sim.symbols)
        {
            if (0 == m_feed->getKlineBuffer(symbol).size()
                && !m_feed->lastKlineFetchMs(symbol).has_value())
            {
                warm = false;
                break;
            }
        }

        if (warm)
        {
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // 5. Mirror the restored venue positions into the sim PositionManager so
    //    the control plane, the dashboard and the risk gate see them.
    m_services->importPaperPositions();

    // 6. Control socket. A bind failure must not take the live engine down.
    if (!m_server->start())
    {
        error = "simulated control port " + std::to_string(m_sim.control_port)
                + " could not be bound";
        m_feed->stop();
        m_store->stop();
        return false;
    }

    m_running.store(true);
    m_tickThread = std::jthread(
        [this](std::stop_token stop) { tickLoop(stop); });

    log->info("[sim] simulated account '{}' live on {}:{} (state {}, db {})",
              m_sim.account_id, m_sim.bind_address, m_sim.control_port,
              m_paper.state_file, m_sim.db_path);
    return true;
}

void SimAccountRuntime::stop()
{
    if (m_tickThread.joinable())
    {
        m_tickThread.request_stop();
        m_tickThread.join();
    }

    // Stop the reconcile worker before the feed/server/recorder teardown: its
    // completion callbacks can publish through m_server and write trades.
    if (m_services)
    {
        m_services->stopReconcileWorker();
    }

    // Stop the feed BEFORE the server: the kline listener publishes through
    // the server, and member destruction also destroys the server first.
    if (m_feed)
    {
        m_feed->stop();
    }

    if (m_server)
    {
        m_server->stop();
    }

    // Final ledger snapshot while the logger is still alive, then detach so
    // ~PaperAccountStore does not save into a dead logger. Only save when the
    // store actually loaded the real file (a lock/corruption failure must not
    // overwrite it with a freshly seeded ledger).
    if (m_store && m_storeStarted)
    {
        m_store->stop();

        if (m_account)
        {
            m_store->saveNow(*m_account);
        }

        m_store->detach();
        m_storeStarted = false;
    }

    m_running.store(false);
}

void SimAccountRuntime::tickLoop(std::stop_token stop)
{
    while (!stop.stop_requested())
    {
        // 0. Mirror the LIVE quote into the sim cache BEFORE the venue ticks.
        //    Both dashboard cards then mark positions against the exact same
        //    price, and the paper venue's fills/stops use it too. The sim
        //    feed's own ticker poll is disabled when this source is present.
        if (m_tickerSource)
        {
            for (const auto &symbol : m_sim.symbols)
            {
                if (auto ticker = m_tickerSource(symbol); ticker.has_value())
                {
                    m_feed->tickerCache().update(symbol, *ticker);
                }
            }
        }

        // 1. Advance matching, fills, protective stops and the stop-out check
        //    against the freshest marks.
        m_services->tickPaperVenue(nowMs());

        // 2. Feed the sim drawdown guard once per tick. The venue owns the
        //    open-position marks, so the unrealised PnL comes from the sim
        //    book only; live equity never leaks into this guard.
        const auto summary = m_positionMgr->portfolioSummary();
        const auto snapshot =
            m_account->snapshot(0.0, 0.0, summary.total_unrealized_pnl);
        m_drawdown->updateEquity(snapshot.equity_usdt);

        // 3. 200 ms matches the live engine's main-loop cadence, which is
        //    also the paper engine's venue tick rate.
        for (int i = 0; i < 20 && !stop.stop_requested(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

} // namespace pulse::control
