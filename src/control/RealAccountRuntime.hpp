#pragma once
// RealAccountRuntime.hpp — [[real_accounts]] co-hosted real follower stack
//
// Owns ONE isolated live execution stack for a bound Gate account inside the
// primary `trade` process (2026-12-16):
//   * its own credentialed CFD GateRestClient, OrderExecutor, OrderTracker,
//     PositionManager, DrawdownGuard, OrderRateLimiter, RiskManager,
//     OrderFlowExecutor, TradeRecorder, ManualHedgeRegistry and EngineServices;
//   * its own loopback JSON-RPC control socket (one MethodRegistry per stack,
//     so every control/MCP method works against this account unchanged).
//
// What is shared with the primary stack is read-only market data only: the
// primary CFD MarketFeed (ticker cache / marks) and the SymbolRegistry
// (XAUUSD contract metadata). No order, position, risk or ledger state is
// shared; a misrouted order cannot reach another account.
//
// Safety model:
//   1. The stack is CFD-only and exists to execute the sim→real mirror. Its
//      external-order gate is NOT forced open: it inherits the primary
//      [control] external_orders_enabled value (false in the generated live
//      profile), so the same operator confirmation that arms the primary must
//      also arm every follower via set_external_orders. The operator's
//      per-account follow switch lives in the pack control file
//      (gt.xau_pack.control/5 `accounts` map) and is enforced by the executor.
//   2. A startup failure is isolated: the primary account and the other
//      followers keep running (same policy as SimAccountRuntime).
//   3. State files (trade DB, drawdown-state.json, manual-hedge-orders.json)
//      live under this account's own directory; [config_validator] enforces
//      directory exclusivity.
//
// Thread-safety: start()/stop() are called from the engine's main thread. The
// tick thread owns mark updates, periodic position sync and the drawdown
// guard refresh; the RPC server runs its own threads. Every direct
// GateRestClient use is serialized on m_restMutex, the same mutex handed to
// OrderFlowExecutor and EngineServices.

#include "core/config.hpp"
#include "market/TickerCache.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace pulse::control
{
class EngineServices;
class ExecutorOrderPlacer;
class JsonRpcServer;
class ManualHedgeRegistry;
class OrderFlowExecutor;
} // namespace pulse::control

namespace pulse::exchange
{
class GateRestClient;
}

namespace pulse::execution
{
class OrderExecutor;
class OrderTracker;
}

namespace pulse::market
{
class MarketFeed;
class SymbolRegistry;
}

namespace pulse::risk
{
class DrawdownGuard;
class DrawdownStateStore;
class OrderRateLimiter;
class PositionManager;
class RiskManager;
}

namespace pulse::strategy
{
class SignalBoard;
class StrategyManager;
}

namespace pulse::trade_recorder
{
class TradeRecorder;
}

namespace pulse::control
{

/// Live-quote source shared with the primary CFD feed. Empty falls back to the
/// shared MarketFeed's own ticker cache (or no marks when both are absent).
using RealAccountTickerSource =
    std::function<std::optional<pulse::market::Ticker>(const pulse::Symbol &)>;

class RealAccountRuntime
{
  public:
    /// Build the isolated stack for `account` from the primary configuration.
    /// Nothing is started and no socket is bound until start(). `cfd_feed`
    /// and `registry` are borrowed read-only and must outlive this object.
    RealAccountRuntime(const PulseConfig &main_cfg,
                       const RealAccountConfig &account,
                       pulse::market::MarketFeed *cfd_feed,
                       std::shared_ptr<pulse::market::SymbolRegistry> registry,
                       RealAccountTickerSource ticker_source = {});
    ~RealAccountRuntime();

    RealAccountRuntime(const RealAccountRuntime &) = delete;
    RealAccountRuntime &operator=(const RealAccountRuntime &) = delete;
    RealAccountRuntime(RealAccountRuntime &&) = delete;
    RealAccountRuntime &operator=(RealAccountRuntime &&) = delete;

    /// Restore drawdown baselines, start the control socket and the tick
    /// thread. Returns false with a human-readable reason; the caller keeps
    /// the primary stack and the other accounts running.
    [[nodiscard]] bool start(std::string &error);

    /// Stop the tick thread and the RPC server. Idempotent; safe from the
    /// destructor.
    void stop();

    [[nodiscard]] bool running() const noexcept { return m_running.load(); }
    [[nodiscard]] const std::string &id() const noexcept { return m_account.id; }
    [[nodiscard]] const std::string &name() const noexcept
    {
        return m_account.name;
    }
    [[nodiscard]] int port() const noexcept
    {
        return m_account.control_port;
    }

    /// This stack's control-plane services. Valid for the runtime's lifetime.
    [[nodiscard]] EngineServices *services() noexcept { return m_services.get(); }

    /// This stack's JSON-RPC server. Valid for the runtime's lifetime.
    [[nodiscard]] JsonRpcServer *server() noexcept { return m_server.get(); }

  private:
    /// Construct the components in dependency order (called from the ctor).
    void build();

    /// 200 ms cadence: refresh CFD marks against the shared quote, sync the
    /// exchange book every ~10 s and refresh the drawdown guard every ~60 s.
    void tickLoop(std::stop_token stop);

    /// Fetch the account's CFD equity, apply the transfer-flow adjustment and
    /// feed the drawdown guard, then persist the baselines + halt latch.
    void refreshDrawdown();

    /// Persist the guard's baselines + halt latch + flow checkpoint now.
    /// Installed as the EngineServices drawdown persist hook so a manual
    /// halt/resume (control RPC) is durable before the call returns (#29).
    void persistDrawdownState();

    /// Holds a copy of the primary config with this account's exchange,
    /// control, sqlite and account-identity fields applied.
    PulseConfig m_cfg;
    RealAccountConfig m_account;
    /// Effective per-credential trade DB and account-state directory. The
    /// configured db_path names the account directory; storage is nested under
    /// the API-key scope (see core/AccountScope.hpp).
    std::string m_tradeDbPath;
    std::string m_stateDir;
    /// Shared read-only market data (borrowed; owned by the primary stack).
    pulse::market::MarketFeed *m_cfdFeed{ nullptr };
    RealAccountTickerSource m_tickerSource;
    std::shared_ptr<pulse::market::SymbolRegistry> m_registry;

    std::mutex m_restMutex;

    std::unique_ptr<pulse::exchange::GateRestClient> m_rest;
    std::unique_ptr<pulse::execution::OrderExecutor> m_executor;
    std::unique_ptr<pulse::execution::OrderTracker> m_tracker;
    std::unique_ptr<pulse::control::ExecutorOrderPlacer> m_placer;

    std::unique_ptr<pulse::risk::PositionManager> m_positionMgr;
    std::unique_ptr<pulse::risk::DrawdownGuard> m_drawdown;
    std::unique_ptr<pulse::risk::DrawdownStateStore> m_drawdownStore;
    /// Serializes the guard update + flow checkpoint + save sequence with the
    /// control-plane persist hook (manual halt/resume), which snapshots the
    /// same guard + checkpoint under this lock (requirement #29). Declared
    /// before m_services so it outlives the EngineServices hook capture.
    /// Lock order: m_restMutex -> m_drawdownStateMutex -> store I/O mutex.
    std::mutex m_drawdownStateMutex;
    std::unique_ptr<pulse::risk::OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<pulse::risk::RiskManager> m_riskMgr;

#ifdef PULSE_ENABLE_SQLITE
    std::unique_ptr<pulse::trade_recorder::TradeRecorder> m_recorder;
#endif

    std::unique_ptr<pulse::control::ManualHedgeRegistry> m_manualHedges;
    std::unique_ptr<pulse::control::OrderFlowExecutor> m_orderFlow;
    std::unique_ptr<pulse::strategy::StrategyManager> m_strategies;
    std::unique_ptr<pulse::strategy::SignalBoard> m_board;
    std::unique_ptr<pulse::control::EngineServices> m_services;
    std::unique_ptr<pulse::control::JsonRpcServer> m_server;

    /// Drawdown cash-flow checkpoint (mirrors main.cpp's LiveDrawdownState).
    std::int64_t m_flowAppliedThroughS{ 0 };
    bool m_flowInitialized{ false };

    std::jthread m_tickThread;
    std::atomic<bool> m_running{ false };
};

} // namespace pulse::control
