// RealAccountRuntime.cpp — co-hosted real follower account (see header)

#include "control/RealAccountRuntime.hpp"

#include "control/EngineServices.hpp"
#include "control/JsonRpcServer.hpp"
#include "control/ManualHedgeRegistry.hpp"
#include "control/OrderFlowExecutor.hpp"
#include "core/AccountScope.hpp"
#include "core/PulseError.hpp"
#include "core/types.hpp"
#include "exchange/CfdTransfers.hpp"
#include "exchange/GateRestClient.hpp"
#include "execution/OrderExecutor.hpp"
#include "execution/OrderTracker.hpp"
#include "logging/Logger.hpp"
#include "market/MarketFeed.hpp"
#include "market/SymbolRegistry.hpp"
#include "risk/DrawdownGuard.hpp"
#include "risk/DrawdownStateStore.hpp"
#include "risk/OrderRateLimiter.hpp"
#include "risk/PositionManager.hpp"
#include "risk/RiskManager.hpp"
#include "strategy/StrategyManager.hpp"
#include "strategy/signal/SignalBoard.hpp"

#ifdef PULSE_ENABLE_SQLITE
#include "trade_recorder/TradeRecorder.hpp"
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <utility>

namespace pulse::control
{

RealAccountRuntime::RealAccountRuntime(const PulseConfig &main_cfg,
                                       const RealAccountConfig &account,
                                       pulse::market::MarketFeed *cfd_feed,
                                       std::shared_ptr<pulse::market::SymbolRegistry>
                                           registry,
                                       RealAccountTickerSource ticker_source)
    : m_cfg(main_cfg)
    , m_account(account)
    , m_cfdFeed(cfd_feed)
    , m_tickerSource(std::move(ticker_source))
    , m_registry(std::move(registry))
{
    // 1. This account's own exchange credentials, with everything else about
    //    network access (URLs, proxy, timeouts) inherited from [exchange].
    m_cfg.exchange.apiKey = m_account.apiKey;
    m_cfg.exchange.apiSecret = m_account.apiSecret;

    // 2. CFD-only, strategy-free stack. [execution] keeps the manual/external
    //    order path alive; strategies and signal aggregation are inert.
    m_cfg.symbols = main_cfg.symbols;
    m_cfg.watch_symbols = main_cfg.watch_symbols;
    m_cfg.active_market = MarketType::Cfd;
    m_cfg.strategy.strategies.clear();
    m_cfg.strategy.signal_only = true;
    m_cfg.execution.markets = { "cfd" };

    // 3. Per-account persistence: its own trade DB and sibling state files.
    //    The configured db_path names the account directory; the engine nests
    //    the storage under a fingerprint of the API key so different
    //    key/secret pairs never share trade records (core/AccountScope.hpp).
    //    The validator guarantees the directory is distinct from the primary
    //    and every other follower.
    const pulse::AccountTradeDb tradeDb =
        pulse::resolveFollowerTradeDb(m_account.db_path, m_account.apiKey);
    m_tradeDbPath = tradeDb.dbPath;
    m_stateDir = tradeDb.stateDir;
    m_cfg.sqlite.enabled = true;
    m_cfg.sqlite.dbPath = m_tradeDbPath;
    m_cfg.sqlite.tradeDbByAccount = false;
    m_cfg.sqlite.recordMarketData = false;
    m_cfg.sqlite.recordSignals = false;
    m_cfg.sqlite.dailyKlineSync = false;
    m_cfg.sqlite.skipKlineMarkets.clear();

    // 4. It is the only writer of its loopback control socket and the Python
    //    mirror connects without TLS/token (like the primary 8081 today).
    m_cfg.control.enabled = true;
    m_cfg.control.bindAddress = m_account.bind_address;
    m_cfg.control.port = m_account.control_port;
    m_cfg.control.tlsEnabled = false;
    m_cfg.control.tlsCertPath.clear();
    m_cfg.control.tlsKeyPath.clear();
    m_cfg.control.tlsCaPath.clear();
    m_cfg.control.tlsRequireClientCert = false;
    m_cfg.control.token.clear();
    // The external-order gate is intentionally NOT forced open here. Every
    // real stack — primary and followers alike — starts from the inherited
    // [control] value (false in the generated live profile) and is armed
    // together by the operator's External orders confirmation; the Qt client
    // fans that switch out to every account via set_external_orders. That
    // keeps a follower from placing caller-authoritative opens before the
    // operator has answered the startup gate. The operator's per-account
    // follow switch lives in the pack control file and is enforced by the
    // executor: disabling follow stops new opens while existing mirrored legs
    // are still managed to the close.

    // 5. The follower carries no strategy, gold-trader, grid or GT runtime.
    m_cfg.grid.enabled = false;
    m_cfg.funding_watch.enabled = false;
    m_cfg.gold_trader.enabled = false;
    m_cfg.paper.enabled = false;
    m_cfg.sim_account.enabled = false;
    m_cfg.gt.enabled = false;

    // 6. The primary [risk] envelope applies to this account's mirror orders
    //    (notional caps, leverage, aggregate stop-risk fraction, drawdown
    //    breakers). The drawdown guard is fed from this account's own CFD
    //    equity by refreshDrawdown().
    m_cfg.risk = main_cfg.risk;

    // 7. Runtime identity reported by get_status.account_id.
    m_cfg.account_id = m_account.id;

    build();
}

RealAccountRuntime::~RealAccountRuntime()
{
    stop();
}

void RealAccountRuntime::build()
{
    auto log = pulse::logging::Logger::get("real_account");

    // 1. Ensure the account's private data directory exists before opening
    //    the trade DB or state stores.
    if (!m_stateDir.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(m_stateDir, ec);

        if (ec)
        {
            log->warn("[real:{}] cannot create data directory {}: {}",
                      m_account.id, m_stateDir, ec.message());
        }
    }

    // 2. Credentialed CFD REST client, executor and REST-only tracker. The
    //    tracker opens no private WebSocket: CFD is REST-only on Gate TradFi.
    m_rest = std::make_unique<pulse::exchange::GateRestClient>(
        m_cfg.exchange, MarketType::Cfd);
    m_executor = std::make_unique<pulse::execution::OrderExecutor>(
        *m_rest, MarketType::Cfd);
    m_tracker = std::make_unique<pulse::execution::OrderTracker>(
        nullptr, *m_rest, MarketType::Cfd, /*enable_ws=*/false);
    m_placer = std::make_unique<pulse::control::ExecutorOrderPlacer>(
        *m_executor);

    // 3. An isolated risk book: sharing the primary book would let one
    //    account's positions consume the other's budgets and would let one
    //    exchange sync prune the other's rows.
    m_positionMgr =
        std::make_unique<pulse::risk::PositionManager>(m_cfg.risk);
    m_drawdown = std::make_unique<pulse::risk::DrawdownGuard>(m_cfg.risk);
    m_drawdownStore = std::make_unique<pulse::risk::DrawdownStateStore>(
        std::filesystem::path(m_stateDir) / "drawdown-state.json");
    m_rateLimiter = std::make_unique<pulse::risk::OrderRateLimiter>(
        m_cfg.risk.maxOrdersPerSec);
    m_riskMgr = std::make_unique<pulse::risk::RiskManager>(
        m_cfg.risk, *m_positionMgr, *m_drawdown, *m_rateLimiter);

    // 4. Per-account trade recorder.
#ifdef PULSE_ENABLE_SQLITE
    auto recorder = pulse::trade_recorder::TradeRecorder::open(m_tradeDbPath);

    if (pulse::ok(recorder))
    {
        m_recorder = std::make_unique<pulse::trade_recorder::TradeRecorder>(
            std::move(pulse::value(recorder)));
        log->info("[real:{}] trade recorder opened: '{}'", m_account.id,
                  m_tradeDbPath);
    }
    else
    {
        log->warn("[real:{}] trade recorder failed to open {}: {}",
                  m_account.id, m_tradeDbPath,
                  pulse::error(recorder).message);
    }
#endif

    // 5. Per-account manual-hedge registry (its own file next to the DB).
    m_manualHedges = std::make_unique<pulse::control::ManualHedgeRegistry>(
        std::filesystem::path(m_stateDir) / "manual-hedge-orders.json");
    (void)m_manualHedges->load();

#ifdef PULSE_ENABLE_SQLITE
    pulse::trade_recorder::TradeRecorder *recorder_ptr = m_recorder.get();
#else
    pulse::trade_recorder::TradeRecorder *recorder_ptr = nullptr;
#endif

    // 6. CFD-only order flow. Spot/futures placers and trackers are null so a
    //    misrouted order fails closed with "No executor for market_type".
    m_orderFlow = std::make_unique<pulse::control::OrderFlowExecutor>(
        m_cfg.strategy, *m_riskMgr, *m_positionMgr, *m_drawdown,
        /*spot_placer=*/nullptr, /*futures_placer=*/nullptr,
        /*cfd_placer=*/m_placer.get(), /*spot_tracker=*/nullptr,
        /*futures_tracker=*/nullptr, /*cfd_tracker=*/m_tracker.get(),
        /*spot_order_book=*/nullptr, /*futures_order_book=*/nullptr,
        m_restMutex
#ifdef PULSE_ENABLE_SQLITE
        , recorder_ptr
#else
        , nullptr
#endif
    );

    if (m_registry)
    {
        m_orderFlow->setSymbolRegistry(m_registry);
    }
    m_orderFlow->setActiveMarket(MarketType::Cfd);

    // 7. Empty strategy shell: keeps the control-plane queries well-formed.
    m_strategies = std::make_unique<pulse::strategy::StrategyManager>();
    m_board = std::make_unique<pulse::strategy::SignalBoard>(
        m_cfg.strategy.signal_aggregator_threshold);

    // 8. The account's control plane. Same MethodRegistry as 8081, so every
    //    existing client/REPL/MCP/GT call works against this port unchanged.
    m_services = std::make_unique<pulse::control::EngineServices>(
        "0.1.0", std::chrono::steady_clock::now(), m_cfg, *m_strategies,
        *m_riskMgr, *m_positionMgr,
        /*spot_feed=*/nullptr, /*futures_feed=*/nullptr,
        /*cfd_feed=*/m_cfdFeed, /*spot_rest=*/nullptr,
        /*futures_rest=*/nullptr, /*cfd_rest=*/m_rest.get(),
        /*spot_tracker=*/nullptr, /*futures_tracker=*/nullptr,
        /*cfd_tracker=*/m_tracker.get(), *m_orderFlow, *m_board, m_restMutex,
        m_registry, /*grid=*/nullptr, /*param_change_log=*/nullptr,
        recorder_ptr, /*paper_venue=*/nullptr, m_manualHedges.get());

    if (m_tickerSource)
    {
        // get_positions re-marks CFD rows from the live ticker cache, so every
        // account card shows the same current price as LIVE/SIM.
        m_services->setMarkSource(m_tickerSource);
    }

    // Requirement #29: manual halt/resume on this account's control port is
    // persisted to its own drawdown-state.json immediately (the m_drawdown /
    // m_drawdownStore members outlive m_services; see declaration order).
    m_services->setDrawdownStatePersistHook(
        [this]() { persistDrawdownState(); });

    auto registry = pulse::control::makeMethodRegistry(*m_services);
    m_server = std::make_unique<pulse::control::JsonRpcServer>(
        m_account.bind_address, m_account.control_port, std::move(registry));
}

bool RealAccountRuntime::start(std::string &error)
{
    auto log = pulse::logging::Logger::get("real_account");

    if (nullptr == m_cfdFeed)
    {
        error = "primary CFD market feed is not available";
        return false;
    }

    // 1. Restore the drawdown baselines AND the halt latch so a restart
    //    resumes the day's breaker and any active halt instead of re-arming
    //    or failing open on the first snapshot (requirement #29). Follower
    //    stacks are CFD-only (docs/multi-account-mirror.md): only a baseline
    //    written for this same leg set may seed their guard. A legacy file
    //    without a leg key came from this same CFD-only runtime, so it stays
    //    acceptable here (unlike the primary's legacy two-leg state).
    {
        std::lock_guard<std::mutex> state_lock(m_drawdownStateMutex);
        const auto restored = pulse::risk::restoreDrawdownGuard(
            *m_drawdownStore, *m_drawdown, /*futures_enabled=*/false,
            /*cfd_enabled=*/true, /*accept_legacy_empty_legs=*/true);

        if (restored.corrupt_halted)
        {
            log->error("[real:{}] drawdown state is corrupt or unreadable — "
                       "halting new entries fail-closed (reason "
                       "DrawdownLimitHit 3001) until operator resume_trading",
                       m_account.id);
        }
        if (restored.legs_mismatch && restored.state.has_value())
        {
            log->warn("[real:{}] ignoring persisted drawdown baselines: "
                      "written for legs '{}', follower stack is CFD-only — "
                      "re-arming on the next refresh",
                      m_account.id, restored.state->legs);
        }
        if (restored.halt_restored && restored.state.has_value())
        {
            log->warn("[real:{}] restored persisted halt latch (reason={}, "
                      "halted_at_s={}) — new entries are rejected until "
                      "resume_trading",
                      m_account.id, restored.state->halt_reason,
                      restored.state->halted_at_s);
        }
        if (restored.baselines_seeded && restored.state.has_value())
        {
            m_flowAppliedThroughS = restored.state->flow_applied_through_s;
            // Zero checkpoint = no transfer read ever succeeded for this
            // baseline; the next successful read anchors the window.
            m_flowInitialized = 0 < restored.state->flow_applied_through_s;
            log->info("[real:{}] restored drawdown baselines (UTC day {}, peak "
                      "{:.2f}, daily start {:.2f})",
                      m_account.id, restored.state->utc_day,
                      restored.state->peak_equity,
                      restored.state->daily_start_equity);
        }
    }

    // 2. Control socket. A bind failure must not take the primary engine (or
    //    the other accounts) down.
    if (!m_server->start())
    {
        error = "control port " + std::to_string(m_account.control_port)
            + " could not be bound";
        return false;
    }

    m_running.store(true);
    m_tickThread =
        std::jthread([this](std::stop_token stop) { tickLoop(stop); });

    log->info("[real:{}] account '{}' live on {}:{} (db {})", m_account.id,
              m_account.name, m_account.bind_address, m_account.control_port,
              m_tradeDbPath);
    return true;
}

void RealAccountRuntime::stop()
{
    if (m_tickThread.joinable())
    {
        m_tickThread.request_stop();
        m_tickThread.join();
    }

    // Stop the reconcile worker before the control server: a completion
    // callback can publish through m_server (declared after m_services, so
    // implicit member destruction would destroy the server first).
    if (m_services)
    {
        m_services->stopReconcileWorker();
    }

    if (m_server)
    {
        m_server->stop();
    }

    m_running.store(false);
}

void RealAccountRuntime::tickLoop(std::stop_token stop)
{
    // First tick syncs the exchange book quickly (the primary stack calls
    // syncPositions() at startup for the same reason).
    int syncCounter = 49;
    int drawdownCounter = 0;

    auto markFor = [this](const pulse::Symbol &symbol)
        -> std::optional<pulse::market::Ticker>
    {
        if (m_tickerSource)
        {
            return m_tickerSource(symbol);
        }

        if (nullptr != m_cfdFeed)
        {
            return m_cfdFeed->tickerCache().get(symbol);
        }

        return std::nullopt;
    };

    while (!stop.stop_requested())
    {
        // 1. Refresh CFD marks every 200 ms from the shared quote so the
        //    engine's position view and unrealized PnL track the market
        //    between the 10 s exchange syncs.
        if (m_positionMgr)
        {
            for (const auto &pos : m_positionMgr->getAllPositions())
            {
                if (pulse::MarketType::Cfd != pos.market_type)
                {
                    continue;
                }

                const auto ticker = markFor(pos.symbol);

                if (ticker.has_value() && ticker->last > 0.0)
                {
                    m_positionMgr->updatePrice(pos.position_id, ticker->last);
                }
            }
        }

        // 2. Exchange position reconciliation every ~10 s (same cadence as
        //    the primary loop). Imports exchange-side positions and prunes
        //    local ghosts; failure is warn-only inside syncPositions().
        if (++syncCounter >= 50)
        {
            syncCounter = 0;

            if (m_services)
            {
                (void)m_services->syncPositions();
            }
        }

        // 3. Drawdown guard refresh every ~60 s, mirroring the primary
        //    heartbeat's equity update for this account's own wallet.
        if (++drawdownCounter >= 300)
        {
            drawdownCounter = 0;
            refreshDrawdown();
        }

        // 200 ms cadence, interruptible during shutdown.
        for (int i = 0; i < 20 && !stop.stop_requested(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

void RealAccountRuntime::refreshDrawdown()
{
    if (!m_rest || !m_drawdown)
    {
        return;
    }

    auto log = pulse::logging::Logger::get("real_account");
    std::optional<double> equity;
    std::int64_t assetTsMs = 0;

    {
        // GateRestClient is not thread-safe: serialize with the order flow
        // and the EngineServices account queries on this stack.
        std::lock_guard lock(m_restMutex);
        const auto assets = m_rest->getCfdAssets(/*bounded_read=*/true);

        if (!pulse::ok(assets))
        {
            log->debug("[real:{}] drawdown equity fetch failed: {}",
                       m_account.id, pulse::error(assets).message);
            return;
        }

        const auto &body = pulse::value(assets);

        if (body.is_object())
        {
            const auto ts = body.find("timestamp");

            if (ts != body.end() && ts->is_number())
            {
                assetTsMs = ts->get<std::int64_t>();
            }

            // Defensive shape handling: a transient 200 with {"data":null} or
            // a null equity must read as a failed fetch, not throw out of this
            // worker thread (an uncaught exception terminates the process).
            const auto data = body.find("data");
            if (data != body.end() && data->is_object())
            {
                const auto eq = data->find("equity");
                if (eq != data->end())
                {
                    if (eq->is_number())
                    {
                        equity = eq->get<double>();
                    }
                    else if (eq->is_string())
                    {
                        equity = pulse::safeParseDouble(eq->get<std::string>());
                    }
                }
            }
        }

        // External transfers move the CFD equity without trading PnL. Use the
        // same transfer window as the primary heartbeat: the equity and the
        // transfer history are separate reads, so defer the whole second that
        // contains the asset snapshot to the next refresh.
        if (equity.has_value() && std::isfinite(*equity) && assetTsMs > 1000)
        {
            const std::int64_t throughS = assetTsMs / 1000 - 1;
            const auto transfers =
                m_rest->getCfdTransfers(1, 100, /*bounded_read=*/true);

            if (pulse::ok(transfers))
            {
                // Hold the stack state mutex across read -> apply ->
                // checkpoint so the persist hook cannot snapshot a baseline
                // shifted by this flow with a stale checkpoint.
                std::lock_guard<std::mutex> state_lock(m_drawdownStateMutex);
                if (const auto delta = pulse::exchange::cfdTransferDelta(
                        pulse::value(transfers), m_flowAppliedThroughS,
                        throughS);
                    delta.has_value())
                {
                    if (!m_flowInitialized)
                    {
                        m_flowInitialized = true;
                    }
                    else if (0.0 != delta->flow)
                    {
                        m_drawdown->applyExternalFlow(delta->flow);
                    }

                    m_flowAppliedThroughS =
                        std::max(m_flowAppliedThroughS, throughS);
                }
            }
        }
    }

    if (!equity.has_value() || !std::isfinite(*equity))
    {
        // A missing/unparseable equity is a failed fetch, not a zero balance.
        return;
    }

    {
        std::lock_guard<std::mutex> state_lock(m_drawdownStateMutex);
        m_drawdown->updateEquity(*equity);

        // Persist baselines + halt latch (incl. a halt before any baseline)
        // so an auto-halt written by updateEquity() survives a restart.
        if (m_drawdownStore
            && (m_drawdown->peakEquity() > 0.0 || m_drawdown->isHalted()))
        {
            (void)m_drawdownStore->save(
                pulse::risk::snapshotDrawdownState(
                    *m_drawdown, m_flowAppliedThroughS,
                    pulse::risk::drawdownLegsKey(/*futures_enabled=*/false,
                                                 /*cfd_enabled=*/true)));
        }
    }
}

void RealAccountRuntime::persistDrawdownState()
{
    if (!m_drawdown || !m_drawdownStore)
    {
        return;
    }

    std::lock_guard<std::mutex> state_lock(m_drawdownStateMutex);
    (void)m_drawdownStore->save(pulse::risk::snapshotDrawdownState(
        *m_drawdown, m_flowAppliedThroughS,
        pulse::risk::drawdownLegsKey(/*futures_enabled=*/false,
                                     /*cfd_enabled=*/true)));
}

} // namespace pulse::control
