// config_validator.cpp — Semantic validation for PulseConfig
//
// Checks business-logic constraints independent of TOML syntax:
//   - Required fields non-empty (exchange credentials, symbols list)
//   - Numeric parameters within safe ranges
//   - Cross-field consistency (strategy symbols ⊆ top-level symbols)
//
// Call after loadConfigFile() or buildDefaultConfig() before starting
// the trading engine.

#include "core/TimeUtil.hpp"
#include "core/config_validator.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace pulse
{

namespace
{

// ---------------------------------------------------------------------------
// validatePaperConfig — semantic rules for the [paper] simulated venue.
//
// Two jobs:
//   1. Keep the simulation numerically sane (fees, margin, cadence).
//   2. Keep a paper run physically separate from the live one: its own port,
//      lock, database and log directory. These are checked here rather than
//      documented, because a collision silently writes paper trades into the
//      live ledger — the failure mode a paper mode exists to prevent.
// ---------------------------------------------------------------------------
PulseError validatePaperConfig(const PulseConfig &cfg)
{
    const PaperConfig &p = cfg.paper;

    if (p.initial_balance_usdt <= 0.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] initial_balance_usdt must be > 0" };
    }

    // funded_legs selects which wallets the seed funds. Unknown names would
    // silently leave a leg unfunded (or fund nothing at all), so reject them.
    for (const auto &leg : p.funded_legs)
    {
        if ("spot" != leg && "futures" != leg && "cfd" != leg)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                "[paper] funded_legs entries must be spot/futures/cfd (got \""
                    + leg + "\")" };
        }
    }

    const auto rate_ok = [](double r) { return r >= 0.0 && r < 0.01; };
    if (!rate_ok(p.maker_fee_rate) || !rate_ok(p.taker_fee_rate)
        || !rate_ok(p.spot_fee_rate))
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] maker/taker/spot fee rates must be in "
                           "[0, 0.01)" };
    }

    if (p.cfd_commission_usdt_per_lot < 0.0
        || p.cfd_swap_usdt_per_lot_per_day < 0.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] CFD commission and swap must be >= 0" };
    }

    // The futures catastrophe stop is a fraction of entry; 1.0 or more would
    // mean "stop at zero or below", which the venue must never accept.
    if (p.futures_catastrophe_stop_pct < 0.0
        || p.futures_catastrophe_stop_pct >= 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] futures_catastrophe_stop_pct must be in "
                           "[0, 1)" };
    }

    if (p.slippage_bps < 0.0 || p.slippage_bps > 100.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] slippage_bps must be in [0, 100]" };
    }

    if (p.fill_ratio <= 0.0 || p.fill_ratio > 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] fill_ratio must be in (0, 1]" };
    }

    if (p.max_mark_age_ms < 100 || p.max_mark_age_ms > 600000)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] max_mark_age_ms must be in [100, 600000]" };
    }

    if (p.maintenance_rate <= 0.0 || p.maintenance_rate >= 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] maintenance_rate must be in (0, 1)" };
    }

    if (p.cfd_stop_out_level <= 0.0 || p.cfd_stop_out_level > 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] cfd_stop_out_level must be in (0, 1]" };
    }

    if (p.snapshot_interval_ms < 100 || p.snapshot_interval_ms > 60000)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] snapshot_interval_ms must be in "
                           "[100, 60000]" };
    }

    // Resource separation from the live engine. Both may run side by side,
    // and a shared resource would make paper trades indistinguishable from
    // live ones after the fact.
    if (8081 == cfg.control.port)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] control.port must differ from the live "
                           "engine port 8081" };
    }

    if ("trades.db" == cfg.sqlite.dbPath)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] sqlite.dbPath must differ from the live "
                           "database trades.db" };
    }

    if ("logs" == cfg.log.logDir)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] log.logDir must differ from the live "
                           "directory \"logs\"" };
    }

    if ("data/engine.lock" == p.lock_file)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] lock_file must differ from the live "
                           "lock data/engine.lock" };
    }

    if (cfg.grid.enabled)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[paper] grid.enabled must be false (grid is not "
                           "simulated in paper v1)" };
    }

    // CFD contract sizes cannot be fetched without credentials (the TradFi
    // detail endpoint is authenticated), so the paper config must carry them.
    for (const auto &inst : cfg.strategy.strategies)
    {
        if (MarketType::Cfd == inst.market_type
            && 0 == p.contract_volume.count(inst.symbol))
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               "[paper] contract_volume is missing the CFD "
                               "symbol \"" + inst.symbol
                                   + "\" (required: the authenticated detail "
                                     "endpoint is unavailable in paper)" };
        }
    }

    return {};
}

} // namespace

namespace
{

/// Normalize a configured path for the isolation comparisons. The paths need
/// not exist yet, so weakly_canonical (which resolves the existing prefix and
/// normalizes the rest) is the right tool; on error fall back to lexical
/// normalization so validation never throws.
std::filesystem::path normalizedPath(const std::string &path)
{
    std::error_code ec;
    auto absolutePath = std::filesystem::absolute(
        std::filesystem::path(path), ec);

    if (ec)
    {
        absolutePath = std::filesystem::path(path);
    }

    ec.clear();
    auto normalized = std::filesystem::weakly_canonical(absolutePath, ec);

    if (ec)
    {
        return absolutePath.lexically_normal();
    }

    return normalized;
}

bool samePath(const std::string &lhs, const std::string &rhs)
{
    return normalizedPath(lhs) == normalizedPath(rhs);
}

// ---------------------------------------------------------------------------
// validateSimAccountConfig — [sim_account] co-hosted simulated account
//
// The sim account rides INSIDE a credentialed live process (unlike [paper],
// which forbids credentials), so every isolation rule below is about keeping
// the two books apart: a distinct control port, distinct state/DB files, and
// no shared lock with the live engine.
// ---------------------------------------------------------------------------
PulseError validateSimAccountConfig(const PulseConfig &cfg)
{
    const auto &sim = cfg.sim_account;

    if (cfg.paper.enabled)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account] and [paper] are mutually exclusive "
                           "(one simulation identity per process)" };
    }

    if (cfg.exchange.testnet)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account] requires testnet = false (the TradFi "
                           "CFD venue has no testnet)" };
    }

    if (sim.bind_address != "127.0.0.1" && sim.bind_address != "localhost")
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].control.bind_address must be "
                           "loopback (127.0.0.1 or localhost)" };
    }

    if (0 >= sim.control_port || 65535 < sim.control_port)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].control.port must be in 1..65535" };
    }

    if (sim.control_port == cfg.control.port)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].control.port must differ from the "
                           "live [control].port" };
    }

    if (sim.symbols.empty())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].symbols must not be empty" };
    }

    // The simulated venue sizes CFD margin from the contract volume. The
    // authenticated symbol-detail endpoint is unavailable to a credential-less
    // sim client, so every symbol must carry its contract size here.
    for (const auto &symbol : sim.symbols)
    {
        const auto volume = sim.paper.contract_volume.find(symbol);

        if (sim.paper.contract_volume.end() == volume || 0.0 >= volume->second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               "[sim_account].contract_volume is missing a "
                               "positive entry for \"" + symbol + "\"" };
        }
    }

    // Paths are compared after normalization: './data/trades.db' and an
    // absolute spelling of the same file must not slip past the isolation.
    if (sim.db_path.empty() || samePath(sim.db_path, cfg.sqlite.dbPath))
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].db_path must differ from the live "
                           "[sqlite].dbPath" };
    }

    if (sim.paper.state_file.empty()
        || samePath(sim.paper.state_file, cfg.sqlite.dbPath)
        || samePath(sim.paper.state_file, sim.db_path))
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].state_file must differ from the "
                           "live [sqlite].dbPath and the sim db_path" };
    }

    if (samePath(sim.paper.lock_file, "data/engine.lock"))
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].lock_file must differ from the live "
                           "lock data/engine.lock" };
    }

    if (0.0 >= sim.paper.initial_balance_usdt)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].initial_balance_usdt must be > 0" };
    }

    // The simulator accepts the same venue knobs as [paper], so it must
    // enforce the same ranges. Weaker checks here are a typo hazard: a 50%
    // fee rate or a 0 ms mark age would pass validation and poison every
    // simulated fill.
    const auto rate_ok = [](double rate)
    { return rate >= 0.0 && rate < 0.01; };

    if (!rate_ok(sim.paper.maker_fee_rate) || !rate_ok(sim.paper.taker_fee_rate)
        || !rate_ok(sim.paper.spot_fee_rate))
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account] maker/taker/spot fee rates must be "
                           "in [0, 0.01)" };
    }

    if (sim.paper.cfd_commission_usdt_per_lot < 0.0
        || sim.paper.cfd_swap_usdt_per_lot_per_day < 0.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account] CFD commission and swap must be "
                           ">= 0" };
    }

    if (sim.paper.slippage_bps < 0.0 || sim.paper.slippage_bps > 100.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].slippage_bps must be in [0, 100]" };
    }

    if (sim.paper.fill_ratio <= 0.0 || sim.paper.fill_ratio > 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].fill_ratio must be in (0, 1]" };
    }

    if (sim.paper.max_mark_age_ms < 100 || sim.paper.max_mark_age_ms > 600000)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].max_mark_age_ms must be in "
                           "[100, 600000]" };
    }

    if (sim.paper.maintenance_rate <= 0.0
        || sim.paper.maintenance_rate >= 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].maintenance_rate must be in (0, 1)" };
    }

    if (sim.paper.cfd_stop_out_level <= 0.0
        || sim.paper.cfd_stop_out_level > 1.0)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].cfd_stop_out_level must be in "
                           "(0, 1]" };
    }

    if (sim.paper.snapshot_interval_ms < 100
        || sim.paper.snapshot_interval_ms > 60000)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[sim_account].snapshot_interval_ms must be in "
                           "[100, 60000]" };
    }

    return {};
}

// ---------------------------------------------------------------------------
// validateGtConfig — [gt] embedded GT Python runtime (P4)
//
// P4 is deliberately SIM-ONLY: the runtime hosts strategies that place
// orders on their own, so a live target would turn every client launch into
// an unattended live strategy host. The validator refuses "live" here; a
// future phase that wants live embedding must make that an explicit,
// reviewed change rather than a config typo.
// ---------------------------------------------------------------------------
PulseError validateGtConfig(const PulseConfig &cfg)
{
    const auto &gt = cfg.gt;

    if (!gt.enabled)
    {
        return {};
    }

    if (gt.root.empty())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt].root must not be empty when [gt] is enabled" };
    }

    if ("sim" != gt.stack)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt].stack must be \"sim\" (P4 embeds the runtime "
                           "against the simulated account only)" };
    }

    if (!cfg.sim_account.enabled)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt] requires [sim_account] to be enabled" };
    }

    if (gt.team_enabled && gt.team_config.empty())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt].team_config must not be empty when "
                           "team_enabled is true" };
    }

    if (gt.xau_pack_enabled && gt.xau_pack_config.empty())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt].xau_pack_config must not be empty when "
                           "xau_pack_enabled is true" };
    }

    if (gt.team_enabled && gt.ledger_path.empty())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[gt].ledger_path must not be empty when "
                           "team_enabled is true (the team ledger must be "
                           "explicit, never relative to the client CWD)" };
    }

    return {};
}

// ---------------------------------------------------------------------------
// validateRealAccountsConfig — [[real_accounts]] extra live follower stacks
//
// Each entry is a real-money execution stack that mirrors the simulated book.
// Every rule is isolation: unique ids/ports, a private data directory the
// platform cannot share with the primary account or another follower, and
// loopback-only control sockets (the Python mirror dials them over TCP).
// ---------------------------------------------------------------------------
PulseError validateRealAccountsConfig(const PulseConfig &cfg)
{
    const auto &accounts = cfg.real_accounts;

    if (cfg.paper.enabled)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[[real_accounts]] cannot be combined with [paper] "
                           "(a paper process must hold no live credentials)" };
    }

    if (cfg.exchange.testnet)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[[real_accounts]] requires testnet = false (the "
                           "TradFi CFD venue has no testnet)" };
    }

    if (32 < accounts.size())
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[[real_accounts]] supports at most 32 accounts" };
    }

    // The follower stack shares the primary CFD feed for marks and contract
    // metadata. Without a wired CFD path it would have no market data at all.
    const bool cfd_wired = cfg.gold_trader.enabled
        || std::find(cfg.execution.markets.begin(), cfg.execution.markets.end(),
                     std::string{ "cfd" }) != cfg.execution.markets.end()
        || std::any_of(cfg.strategy.strategies.begin(),
                       cfg.strategy.strategies.end(),
                       [](const StrategyInstanceConfig &inst)
                       { return inst.enabled && MarketType::Cfd == inst.market_type; });

    if (!cfd_wired)
    {
        return PulseError{ ErrorCode::ConfigValidationError,
                           "[[real_accounts]] requires the CFD execution path "
                           "([execution] markets = [\"cfd\"])" };
    }

    const std::filesystem::path primary_db = normalizedPath(cfg.sqlite.dbPath);
    const std::filesystem::path primary_dir = primary_db.parent_path();
    const std::filesystem::path sim_db = normalizedPath(cfg.sim_account.db_path);
    const std::filesystem::path sim_dir = sim_db.parent_path();

    std::set<std::string> ids;
    std::set<std::string> api_keys;
    std::set<int> ports;
    std::set<std::string> db_files;
    std::set<std::string> data_dirs;

    // The primary account's key owns the legacy history and must not be bound
    // a second time as a follower: two stacks signing with one account would
    // trade independently against the same funds and split the trade records.
    api_keys.insert(cfg.exchange.apiKey);

    for (std::size_t index = 0; index < accounts.size(); ++index)
    {
        const auto &acct = accounts[index];
        const std::string where =
            "[[real_accounts]] entry " + std::to_string(index)
            + (acct.id.empty() ? "" : " (" + acct.id + ")");

        if (acct.id.empty())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": id must not be empty" };
        }

        if (40 < acct.id.size())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": id must be at most 40 characters" };
        }

        for (const char ch : acct.id)
        {
            const bool ok = (ch >= 'a' && ch <= 'z')
                || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || '_' == ch || '-' == ch;

            if (!ok)
            {
                return PulseError{ ErrorCode::ConfigValidationError,
                                   where + ": id may contain only letters, "
                                           "digits, '_' and '-'" };
            }
        }

        if ("live" == acct.id)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": id \"live\" is reserved for the "
                                       "primary account" };
        }

        if (!ids.insert(acct.id).second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               "[[real_accounts]] duplicate id: " + acct.id };
        }

        if (acct.apiKey.empty() || acct.apiSecret.empty())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": api_key and api_secret are required" };
        }

        if (!api_keys.insert(acct.apiKey).second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": duplicate api_key (already bound)" };
        }

        if (!acct.enabled)
        {
            continue;
        }

        if ("127.0.0.1" != acct.bind_address
            && "localhost" != acct.bind_address)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": bind_address must be loopback "
                                       "(127.0.0.1 or localhost)" };
        }

        if (0 >= acct.control_port || 65535 < acct.control_port)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": control_port must be in 1..65535" };
        }

        if (acct.control_port == cfg.control.port)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": control_port must differ from the "
                                       "primary [control].port" };
        }

        if (cfg.sim_account.enabled
            && acct.control_port == cfg.sim_account.control_port)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": control_port must differ from "
                                       "[sim_account].control.port" };
        }

        if (!ports.insert(acct.control_port).second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": duplicate control_port "
                                       + std::to_string(acct.control_port) };
        }

        if (acct.db_path.empty())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": db_path must not be empty" };
        }

        const std::filesystem::path db = normalizedPath(acct.db_path);

        if (!db_files.insert(db.string()).second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": db_path is shared with another "
                                       "account" };
        }

        if (db == primary_db || db == sim_db
            || (cfg.sim_account.enabled
                && db == normalizedPath(cfg.sim_account.paper.state_file)))
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": db_path must differ from the primary "
                                       "and simulated account databases" };
        }

        // The manual-hedge registry and drawdown baselines are stored next to
        // the trade DB. Two accounts sharing a directory would silently share
        // those files, which is why the whole directory must be exclusive.
        const auto dir = db.parent_path();

        if (dir == primary_dir || (cfg.sim_account.enabled && dir == sim_dir))
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": db_path parent directory must not be "
                                       "shared with the primary or simulated "
                                       "account" };
        }

        if (!data_dirs.insert(dir.string()).second)
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               where + ": db_path parent directory is shared "
                                       "with another account" };
        }
    }

    return {};
}

} // namespace

PulseError validateConfig(const PulseConfig &cfg)
{
    // -----------------------------------------------------------------------
    // 1. Symbols list
    // -----------------------------------------------------------------------
    if (cfg.symbols.empty())
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "symbols list must not be empty"};
    }

    // -----------------------------------------------------------------------
    // 2. Exchange credentials and paper-mode isolation
    // -----------------------------------------------------------------------
    if (cfg.paper.enabled)
    {
        // First isolation layer: a paper process must hold no signing
        // capability. A paper config accidentally launched as `trade` fails
        // here instead of starting the live path with live keys.
        if (!cfg.exchange.apiKey.empty() || !cfg.exchange.apiSecret.empty())
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                "[paper] enabled requires empty exchange.apiKey and "
                "exchange.apiSecret (paper mode must not hold live "
                "credentials)"};
        }

        if (cfg.exchange.testnet)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                "[paper] enabled and exchange.testnet are mutually exclusive "
                "(testnet is futures-only; paper simulates locally)"};
        }

        const PulseError paper_err = validatePaperConfig(cfg);
        if (ErrorCode::Ok != paper_err.code)
        {
            return paper_err;
        }
    }
    else
    {
        if (cfg.exchange.apiKey.empty())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               "exchange.apiKey must not be empty" };
        }

        if (cfg.exchange.apiSecret.empty())
        {
            return PulseError{ ErrorCode::ConfigValidationError,
                               "exchange.apiSecret must not be empty" };
        }
    }

    if (0 == cfg.exchange.restTimeoutMs)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "exchange.restTimeoutMs must be > 0"};
    }

    // -----------------------------------------------------------------------
    // 2b. Co-hosted simulated account ([sim_account])
    // -----------------------------------------------------------------------
    if (cfg.sim_account.enabled)
    {
        const PulseError sim_err = validateSimAccountConfig(cfg);

        if (ErrorCode::Ok != sim_err.code)
        {
            return sim_err;
        }
    }

    // -----------------------------------------------------------------------
    // 2c. Embedded GT runtime ([gt])
    // -----------------------------------------------------------------------
    if (cfg.gt.enabled)
    {
        const PulseError gt_err = validateGtConfig(cfg);

        if (ErrorCode::Ok != gt_err.code)
        {
            return gt_err;
        }
    }

    // -----------------------------------------------------------------------
    // 2d. Extra live follower accounts ([[real_accounts]])
    // -----------------------------------------------------------------------
    if (!cfg.real_accounts.empty())
    {
        const PulseError real_err = validateRealAccountsConfig(cfg);

        if (ErrorCode::Ok != real_err.code)
        {
            return real_err;
        }
    }

    // -----------------------------------------------------------------------
    // 3. Risk parameter ranges
    // -----------------------------------------------------------------------
    if (cfg.risk.maxPositionNotional <= 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxPositionNotional must be > 0"};
    }

    if (cfg.risk.maxOpenPositions < 1)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxOpenPositions must be >= 1"};
    }

    if (cfg.risk.maxDailyDrawdown <= 0.0 || cfg.risk.maxDailyDrawdown > 1.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxDailyDrawdown must be in (0.0, 1.0]"};
    }

    if (cfg.risk.maxDrawdown <= 0.0 || cfg.risk.maxDrawdown > 1.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxDrawdown must be in (0.0, 1.0]"};
    }

    if (cfg.risk.exchange_stop.enabled
        && (cfg.risk.exchange_stop.pct <= 0.0
            || cfg.risk.exchange_stop.pct >= 1.0))
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.exchange_stop_pct must be in (0.0, 1.0)"};
    }

    if (0 == cfg.risk.maxOrdersPerSec)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxOrdersPerSec must be > 0"};
    }

    if (cfg.risk.maxSymbolNotional <= 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxSymbolNotional must be > 0"};
    }

    // Optional per-market notional overrides — must be positive when set.
    if (cfg.risk.maxPositionNotionalFutures.has_value()
        && cfg.risk.maxPositionNotionalFutures.value() <= 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxPositionNotionalFutures must be > 0"};
    }

    if (cfg.risk.maxPositionNotionalCfd.has_value()
        && cfg.risk.maxPositionNotionalCfd.value() <= 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxPositionNotionalCfd must be > 0"};
    }

    if (cfg.risk.maxPositionNotionalSpot.has_value()
        && cfg.risk.maxPositionNotionalSpot.value() <= 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.maxPositionNotionalSpot must be > 0"};
    }

    // Optional minimum-free-margin-after-stop gate — must be non-negative.
    if (cfg.risk.minAvailableAfterStopUsd.has_value()
        && cfg.risk.minAvailableAfterStopUsd.value() < 0.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.minAvailableAfterStopUsd must be >= 0"};
    }

    // Futures-specific risk limits (paper CFD ladder goes up to 1000).
    if (cfg.risk.max_leverage < 1.0 || cfg.risk.max_leverage > 1000.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.max_leverage must be in [1.0, 1000.0]"};
    }

    if (cfg.risk.max_margin_used < 0.0 || cfg.risk.max_margin_used > 1.0)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.max_margin_used must be in [0.0, 1.0]"};
    }

    // -----------------------------------------------------------------------
    // 4. Stop-loss parameters
    // -----------------------------------------------------------------------
    if (cfg.risk.stop_loss.fixed_pct <= 0.0
        || cfg.risk.stop_loss.fixed_pct > 0.5)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.stop_loss.fixed_pct must be in (0.0, 0.5]"};
    }

    if (cfg.risk.stop_loss.trailing_pct <= 0.0
        || cfg.risk.stop_loss.trailing_pct > 0.5)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "risk.stop_loss.trailing_pct must be in (0.0, 0.5]"};
    }

    // -----------------------------------------------------------------------
    // 5. Take-profit consistency
    // -----------------------------------------------------------------------
    if (cfg.risk.take_profit.enabled)
    {
        if (cfg.risk.take_profit.targets_pct.size()
            != cfg.risk.take_profit.fractions.size())
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                "risk.take_profit.targets_pct and fractions must have "
                "the same length"};
        }

        double fraction_sum = 0.0;

        for (double f : cfg.risk.take_profit.fractions)
        {
            fraction_sum += f;
        }

        if (fraction_sum > 1.0 + 1e-9)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                "risk.take_profit.fractions must sum to <= 1.0 (got "
                    + std::to_string(fraction_sum) + ")"};
        }
    }

    // -----------------------------------------------------------------------
    // 6. Strategy instances
    // -----------------------------------------------------------------------
    // A strategy-free engine is valid when the L7 gold trader supervises
    // positions by itself, or when the process hosts a simulated account: in
    // the single-process client every strategy runs on the sim stack, so the
    // live side deliberately carries none.
    if (cfg.strategy.strategies.empty() && !cfg.gold_trader.enabled
        && !cfg.sim_account.enabled)
    {
        return PulseError{ErrorCode::ConfigValidationError,
                          "at least one strategy instance must be defined "
                          "(or [gold_trader] enabled = true)"};
    }

    // Runtime id uniqueness (2026-12-12 ETH separation). The id is
    // "<name>_<symbol>" (UnifiedScalper::id()) and keys the signal board, the
    // parameter lookup and trade attribution. Two instances sharing an id
    // would silently overwrite each other, so duplicates are a hard error.
    std::set<std::string> runtime_ids;

    for (std::size_t i = 0; i < cfg.strategy.strategies.size(); ++i)
    {
        const auto &s = cfg.strategy.strategies[i];
        std::string prefix =
            "strategy.instances[" + std::to_string(i) + "]";

        if (s.name.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + ".name must not be empty"};
        }

        if (s.symbol.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + ".symbol must not be empty"};
        }

        // Duplicate runtime id — see the set declaration above.
        const std::string runtime_id = s.name + "_" + s.symbol;
        if (!runtime_ids.insert(runtime_id).second)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + " duplicates runtime id \"" + runtime_id
                                  + "\" — strategy ids must be unique"};
        }

        // Symbol must appear in top-level symbols list.
        bool found = false;

        for (const auto &sym : cfg.symbols)
        {
            if (sym == s.symbol)
            {
                found = true;
                break;
            }
        }

        if (!found)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix + ".symbol \"" + s.symbol
                    + "\" not found in top-level symbols list"};
        }

        if (s.order_quantity <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + ".order_quantity must be > 0"};
        }

        if (s.min_confidence < 0.0 || s.min_confidence > 1.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + ".min_confidence must be in [0.0, 1.0]"};
        }

        // Futures-specific: leverage must be >= 1.0 and <= risk.max_leverage.
        if (s.leverage < 1.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              prefix + ".leverage must be >= 1.0"};
        }

        if (s.leverage > cfg.risk.max_leverage)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix + ".leverage (" + std::to_string(s.leverage)
                    + ") exceeds risk.max_leverage ("
                    + std::to_string(cfg.risk.max_leverage) + ")"};
        }

        // Testnet only supports futures — spot has no testnet endpoint and
        // CFD (TradFi) has no testnet sandbox.
        if (cfg.exchange.testnet
            && (MarketType::Spot == s.market_type
                || MarketType::Cfd == s.market_type))
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix + ".market_type \"" + toString(s.market_type)
                    + "\" is not supported in testnet "
                    "mode (Gate.io testnet is futures-only; CFD has no "
                    "testnet sandbox). "
                    "Set market_type = \"futures\" or testnet = false."};
        }

        // Post-only / maker-first need an order book and exchange-side
        // post-only support. TradFi CFD only accepts price_type
        // "market"|"trigger" (docs/CFD_TRADFI.md) — no post-only orders.
        if (OrderType::Market != s.order_type && MarketType::Cfd == s.market_type)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix + ".order_type \"" + toString(s.order_type)
                    + "\" is not supported on market_type \"cfd\" (TradFi "
                      "API has no post-only orders; only \"market\" is "
                      "allowed)"};
        }

        // maker_first must know when to give up and take liquidity.
        if (OrderType::MakerFirst == s.order_type && 0 == s.maker_timeout_ms)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix + ".maker_timeout_ms must be > 0 when "
                        "order_type = \"maker_first\""};
        }

        // OrderBookScalper needs the WS order-book channel — CFD has none.
        if ("orderbook_scalper" == s.name && MarketType::Cfd == s.market_type)
        {
            return PulseError{
                ErrorCode::ConfigValidationError,
                prefix
                    + " strategy \"orderbook_scalper\" cannot run on "
                      "market_type \"cfd\" (CFD has no order-book channel). "
                      "Use momentum_scalper, mean_reversion_scalper or "
                      "supertrend_scalper."};
        }
    }

    // -----------------------------------------------------------------------
    // 7. Aggregator threshold
    // -----------------------------------------------------------------------
    if (cfg.strategy.signal_aggregator_threshold < 0.0
        || cfg.strategy.signal_aggregator_threshold > 1.0)
    {
        return PulseError{
            ErrorCode::ConfigValidationError,
            "strategy.signal_aggregator_threshold must be in [0.0, 1.0]"};
    }

    // -----------------------------------------------------------------------
    // 8. AI config (only validate when enabled via heartbeat > 0)
    // -----------------------------------------------------------------------
    if (cfg.ai.heartbeatIntervalSec > 0)
    {
        if (cfg.ai.stats_lookback_hours < 1)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "ai.stats_lookback_hours must be ≥ 1 when AI is enabled"};
        }

        if (cfg.ai.apiKey.empty())
        {
            // No key → the AI stays offline (main.cpp gates the scheduler on
            // !apiKey.empty()). The config remains valid so the key can be
            // dropped into .env later without touching the toml.
            return {};
        }

        if ("openai" != cfg.ai.backend && "claude" != cfg.ai.backend)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "ai.backend must be \"openai\" or \"claude\""};
        }

        if (cfg.ai.model.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "ai.model must not be empty when AI is enabled"};
        }
    }

    // -----------------------------------------------------------------------
    // 9. Log level
    // -----------------------------------------------------------------------
    static const std::vector<std::string> kValidLevels = {
        "trace", "debug", "info", "warn", "error", "critical", "off"};
    bool level_ok = false;

    for (const auto &lvl : kValidLevels)
    {
        if (lvl == cfg.log.level)
        {
            level_ok = true;
            break;
        }
    }

    if (!level_ok)
    {
        return PulseError{
            ErrorCode::ConfigValidationError,
            "log.level must be one of: trace, debug, info, warn, "
            "error, critical, off (got \""
                + cfg.log.level + "\")"};
    }

    // -----------------------------------------------------------------------
    // 10. SQLite config (only validate when enabled)
    // -----------------------------------------------------------------------
    if (cfg.sqlite.enabled)
    {
        if (cfg.sqlite.dbPath.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "sqlite.dbPath must not be empty when "
                              "sqlite.enabled is true"};
        }
    }

    // -----------------------------------------------------------------------
    // 11. Control plane config (only validate when enabled)
    // -----------------------------------------------------------------------
    if (cfg.control.enabled)
    {
        if (0 == cfg.control.port)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "control.port must be in [1, 65535] (got "
                                  + std::to_string(cfg.control.port) + ")"};
        }
        if (cfg.control.bindAddress.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "control.bindAddress must not be empty when "
                              "control.enabled is true"};
        }
        if (!parseDisplayTimezone(cfg.control.displayTimezone))
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "control.display_timezone must be \"local\", "
                              "\"utc\" or \"±HH:MM\" (got \""
                                  + cfg.control.displayTimezone + "\")"};
        }

        // -------------------------------------------------------------------
        // Transport security (M-Q4).
        //
        // Only hard failures are rejected here. Insecure-but-expressible
        // combinations (non-loopback without TLS, token over plaintext, TLS
        // without a token) are logged at startup by runTrade(), because the
        // validator has no warning channel.
        // -------------------------------------------------------------------
        if (cfg.control.tlsEnabled)
        {
            // 1. Both PEM files are mandatory; a half-configured TLS listener
            //    would otherwise fail at the first handshake.
            if (cfg.control.tlsCertPath.empty()
                || cfg.control.tlsKeyPath.empty())
            {
                return PulseError{
                    ErrorCode::ControlTlsInitFailed,
                    "control.tls_enabled requires both tls_cert_path and "
                    "tls_key_path"};
            }

            // 2. Fail before binding rather than at the first client: a missing
            //    or unreadable PEM is an operator error, not a runtime event.
            for (const std::string &path :
                 {cfg.control.tlsCertPath, cfg.control.tlsKeyPath})
            {
                std::ifstream probe(path);
                if (!probe.good())
                {
                    return PulseError{
                        ErrorCode::ControlTlsInitFailed,
                        "control TLS file is not readable: " + path};
                }
            }

            // 3. mTLS needs a CA bundle to verify against.
            if (cfg.control.tlsRequireClientCert && cfg.control.tlsCaPath.empty())
            {
                return PulseError{
                    ErrorCode::ControlTlsInitFailed,
                    "control.tls_require_client_cert requires tls_ca_path"};
            }
        }
    }

    // [grid] section (M27 grid service). Validated when enabled — the grid
    // trades real money on a futures contract, so bad geometry must fail
    // loudly at startup, not mid-run.
    if (cfg.grid.enabled)
    {
        if (cfg.grid.symbol.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.symbol must not be empty when grid.enabled"};
        }
        if (cfg.grid.market_type != "futures")
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.market_type must be \"futures\" (got \""
                                  + cfg.grid.market_type + "\")"};
        }
        if (cfg.grid.levels < 1 || cfg.grid.levels > 24)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.levels must be in [1, 24] (got "
                                  + std::to_string(cfg.grid.levels) + ")"};
        }
        if (cfg.grid.qty_per_level <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.qty_per_level must be > 0"};
        }
        if (cfg.grid.step_mode != "atr" && cfg.grid.step_mode != "fixed")
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.step_mode must be \"atr\" or \"fixed\" "
                              "(got \"" + cfg.grid.step_mode + "\")"};
        }
        if (cfg.grid.step_mode == "atr"
            && (cfg.grid.step_min <= 0.0 || cfg.grid.step_max < cfg.grid.step_min))
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.step_min/step_max invalid for atr mode"};
        }
        if (cfg.grid.step_mode == "fixed" && cfg.grid.step_fixed <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "grid.step_fixed must be > 0 in fixed mode"};
        }
    }

    // [funding_watch] section (funding-window monitor). Validated when
    // enabled — the service is pure observation, but a nonsense gate would
    // spam the signal board.
    if (cfg.funding_watch.enabled)
    {
        if (cfg.funding_watch.symbols.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "funding_watch.symbols must not be empty when "
                              "funding_watch.enabled"};
        }
        if (cfg.funding_watch.threshold <= 0.0
            || cfg.funding_watch.threshold > 0.01)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "funding_watch.threshold must be in (0, 0.01] "
                              "(got "
                                  + std::to_string(cfg.funding_watch.threshold)
                                  + ")"};
        }
        if (cfg.funding_watch.consec_events < 1
            || cfg.funding_watch.consec_events > 24)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "funding_watch.consec_events must be in [1, 24] "
                              "(got "
                                  + std::to_string(cfg.funding_watch.consec_events)
                                  + ")"};
        }
        if (cfg.funding_watch.poll_sec < 60
            || cfg.funding_watch.poll_sec > 86400)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "funding_watch.poll_sec must be in [60, 86400] "
                              "(got "
                                  + std::to_string(cfg.funding_watch.poll_sec)
                                  + ")"};
        }
    }

    // [gold_trader] USD dynamic stop supervisor. Validated when enabled:
    // the thresholds become real close orders, so a zero or negative value
    // would either never fire or fire on every tick.
    if (cfg.gold_trader.enabled)
    {
        if (cfg.gold_trader.symbol.empty())
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.symbol must not be empty"};
        }

        if (MarketType::Cfd != cfg.gold_trader.market_type)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.market_type must be \"cfd\" — the "
                              "USD stop ladder is implemented for TradFi CFD "
                              "positions only"};
        }

        if (cfg.gold_trader.hard_stop_usd <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.hard_stop_usd must be > 0 (got "
                                  + std::to_string(cfg.gold_trader.hard_stop_usd)
                                  + ")"};
        }
        if (cfg.gold_trader.breakeven_trigger_usd <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.breakeven_trigger_usd must be > 0 "
                              "(got "
                                  + std::to_string(
                                        cfg.gold_trader.breakeven_trigger_usd)
                                  + ")"};
        }
        if (cfg.gold_trader.peak_drawdown_usd <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.peak_drawdown_usd must be > 0 (got "
                                  + std::to_string(
                                        cfg.gold_trader.peak_drawdown_usd)
                                  + ")"};
        }
        if (cfg.gold_trader.supertrend_buffer_usd < 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.supertrend_buffer_usd must be >= 0"};
        }
        if (cfg.gold_trader.peak_trail_arm_usd < 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.peak_trail_arm_usd must be >= 0"};
        }
        if (cfg.gold_trader.supertrend_period < 1.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.supertrend_period must be >= 1"};
        }
        if (cfg.gold_trader.supertrend_period > 499.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.supertrend_period must be <= 499 "
                              "(KlineBuffer capacity is 500)"};
        }
        if (cfg.gold_trader.supertrend_multiplier <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.supertrend_multiplier must be > 0"};
        }
        if (cfg.gold_trader.contract_volume <= 0.0)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.contract_volume must be > 0 (XAUUSD "
                              "is 100 oz per lot)"};
        }
        if (cfg.gold_trader.poll_interval_ms < 100)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.poll_interval_ms must be >= 100"};
        }
        if (0 == cfg.gold_trader.retry_cooldown_sec)
        {
            return PulseError{ErrorCode::ConfigValidationError,
                              "gold_trader.retry_cooldown_sec must be > 0"};
        }
    }

    return {}; // All checks passed.
}

} // namespace pulse
