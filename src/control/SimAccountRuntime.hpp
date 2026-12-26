#pragma once
// SimAccountRuntime.hpp — [sim_account] co-hosted simulated account
//
// Owns a SECOND, complete execution stack inside the live `trade` process:
// its own public CFD market feed, PaperVenue, position/risk books, trade
// recorder, EngineServices and JSON-RPC control socket (8082). The live stack
// is untouched; the two books share nothing but the process.
//
// Safety model (see docs/sim-account.md):
//   1. The process-wide paper REST/WS guard stays OFF (it would break the live
//      account). The sim stack is safe because its Gate client is constructed
//      with empty credentials and its only order path is PaperVenue.
//   2. No PositionManager / RiskManager / DrawdownGuard / OrderFlowExecutor /
//      TradeRecorder is shared with the live stack.
//   3. The sim runtime takes the standalone paper lock, so a paper engine and
//      a co-hosted sim can never write the same state file.
//
// Thread-safety: start()/stop() are called from the engine's main thread. The
// tick thread owns venue advancement and drawdown seeding; the RPC server and
// the account-store writer run their own threads.

#include "core/config.hpp"
#include "market/TickerCache.hpp"

#include <nlohmann/json_fwd.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace pulse { class SingleInstanceGuard; }

namespace pulse::control { class EngineServices; class JsonRpcServer; class OrderFlowExecutor; }
namespace pulse::execution { class PaperAccount; class PaperVenue; class PaperAccountStore; }
namespace pulse::exchange { class GateRestClient; }
namespace pulse::market { class MarketFeed; class SymbolRegistry; }
namespace pulse::risk { class PositionManager; class DrawdownGuard; class OrderRateLimiter; class RiskManager; }
namespace pulse::strategy { class StrategyManager; class SignalBoard; }
namespace pulse::trade_recorder { class TradeRecorder; }

namespace pulse::control
{

/// Per-leg opening balances for a first-run simulated ledger.
///
/// The live stack supplies these when [sim_account].seed_from_live is set so
/// the sim starts where the real account actually stands. A missing optional
/// from the provider means the live lookup failed and the runtime keeps the
/// configured initial_balance_usdt seed.
struct SimSeedBalances
{
    double spot_usdt{ 0.0 };
    double futures_usdt{ 0.0 };
    double cfd_usdt{ 0.0 };
};

/// Callback into the live stack's account snapshot. Returns nullopt when the
/// live account cannot be read; runs on the engine's startup thread only.
using SimSeedProvider = std::function<std::optional<SimSeedBalances>()>;

/// Live-quote source for the simulated stack.
///
/// When supplied, the sim tick loop copies this ticker into the sim feed's
/// cache every 200 ms and the sim feed's own REST ticker poll is disabled.
/// Both accounts then mark positions against the exact same quote, so the
/// dashboard's LIVE and SIM cards show identical prices and floating PnL.
/// K-line polling is untouched: the sim stack still owns its bar history.
/// Return nullopt while the live feed has no usable quote.
using SimTickerSource =
    std::function<std::optional<pulse::market::Ticker>(const pulse::Symbol &)>;

/// Parse the live get_account snapshot into first-run seed balances.
///
/// Requires ALL THREE wallet legs: the futures `available` flag and top-level
/// `total`, plus the spot and cfd objects with their `total`. A partial
/// snapshot is rejected as a whole — seeding a missing leg as zero would look
/// like a successful live seed and be persisted for the ledger's lifetime.
/// Returns nullopt for a malformed payload and never throws.
[[nodiscard]] std::optional<SimSeedBalances> seedBalancesFromAccountJson(
    const nlohmann::json &snapshot) noexcept;

class SimAccountRuntime
{
  public:
    /// Build the isolated stack from the live configuration. Nothing is
    /// started and no lock is taken until start(). `seed_provider` is only
    /// consulted on a first run with [sim_account].seed_from_live enabled.
    explicit SimAccountRuntime(const PulseConfig &live_cfg,
                               SimSeedProvider seed_provider = {},
                               SimTickerSource ticker_source = {});
    ~SimAccountRuntime();

    SimAccountRuntime(const SimAccountRuntime &) = delete;
    SimAccountRuntime &operator=(const SimAccountRuntime &) = delete;
    SimAccountRuntime(SimAccountRuntime &&) = delete;
    SimAccountRuntime &operator=(SimAccountRuntime &&) = delete;

    /// Take the sim lock, restore the ledger, start the feed and the control
    /// socket, then the tick thread. Returns false with a human-readable
    /// reason; the live engine must keep running.
    [[nodiscard]] bool start(std::string &error);

    /// Stop the tick thread, the RPC server, the state writer and the feed.
    /// Idempotent; safe to call from the destructor.
    void stop();

    [[nodiscard]] bool running() const noexcept { return m_running.load(); }
    [[nodiscard]] int port() const noexcept { return m_sim.control_port; }

    /// The sim stack's control-plane services. Valid only after a successful
    /// start(); the embedded client builds a MethodRegistry over it so the UI
    /// can talk to the sim book without the 8082 socket.
    [[nodiscard]] EngineServices *services() noexcept { return m_services.get(); }

    /// The sim stack's JSON-RPC server. It receives the sim feed's closed
    /// bars and can hand out in-process push observers (embedded GT runtime).
    /// Valid only after a successful start() and for the runtime's lifetime.
    [[nodiscard]] JsonRpcServer *server() noexcept { return m_server.get(); }

  private:
    /// Construct the components in dependency order. Called from the ctor;
    /// failures here are programming errors, not operator errors.
    void build();

    /// Advance the venue and feed the sim drawdown guard every 200 ms.
    void tickLoop(std::stop_token stop);

    SimAccountConfig m_sim;
    PaperConfig m_paper;
    /// Live-balance source for a first-run seed (may be empty).
    SimSeedProvider m_seedProvider;
    /// Live-quote source; when set, the sim marks mirror the live stack and
    /// its own REST ticker poll is disabled (may be empty).
    SimTickerSource m_tickerSource;
    /// Sim-scoped config handed to EngineServices (credentials cleared,
    /// sqlite/control/paper fields pointed at the sim stack).
    PulseConfig m_cfg;

    std::unique_ptr<pulse::SingleInstanceGuard> m_guard;
    std::mutex m_restMutex;

    std::shared_ptr<pulse::market::SymbolRegistry> m_registry;
    std::unique_ptr<pulse::exchange::GateRestClient> m_rest;
    /// Dedicated public market-data client for m_feed (declared before it so
    /// the feed thread stops before its client is destroyed). Nullptr mutex:
    /// the feed's kline/ticker polls must never serialize with m_restMutex.
    std::unique_ptr<pulse::exchange::GateRestClient> m_feedRest;
    std::unique_ptr<pulse::market::MarketFeed> m_feed;

    std::unique_ptr<pulse::execution::PaperAccount> m_account;
    std::unique_ptr<pulse::execution::PaperVenue> m_venue;
    std::unique_ptr<pulse::execution::PaperAccountStore> m_store;

    std::unique_ptr<pulse::risk::PositionManager> m_positionMgr;
    std::unique_ptr<pulse::risk::DrawdownGuard> m_drawdown;
    std::unique_ptr<pulse::risk::OrderRateLimiter> m_rateLimiter;
    std::unique_ptr<pulse::risk::RiskManager> m_riskMgr;

#ifdef PULSE_ENABLE_SQLITE
    std::unique_ptr<pulse::trade_recorder::TradeRecorder> m_recorder;
#endif

    std::unique_ptr<pulse::control::OrderFlowExecutor> m_orderFlow;
    std::unique_ptr<pulse::strategy::StrategyManager> m_strategies;
    std::unique_ptr<pulse::strategy::SignalBoard> m_board;
    std::unique_ptr<pulse::control::EngineServices> m_services;
    std::unique_ptr<pulse::control::JsonRpcServer> m_server;

    std::jthread m_tickThread;
    std::atomic<bool> m_running{ false };
    /// True once PaperAccountStore::start() ran. Gates the final snapshot so a
    /// failed start (lock held, corrupt state) can never overwrite the file.
    bool m_storeStarted{ false };
};

} // namespace pulse::control
