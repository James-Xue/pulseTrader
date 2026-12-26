#include "engine/EngineLauncher.hpp"

#include "engine/EmbeddedEngine.hpp"
#include "pack/PackPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>
#include <QTextStream>
#include <QVariantMap>

#ifdef Q_OS_LINUX
#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>
#endif

namespace pulse::client
{

namespace
{

/// Locate the repository root from the engine binary: the first ancestor that
/// carries `trading.paper.toml`. The generated live config carries a
/// co-hosted [sim_account] whose relative data paths (state, DB, lock)
/// resolve against the repository root — exactly like startPaper(). A desktop
/// launch must not drop the sim ledger into the user's home directory.
QString findRepoRoot(const QString& binary)
{
    QDir directory = QFileInfo(binary).absoluteDir();

    for (int depth = 0; depth < 8; ++depth)
    {
        if (QFileInfo::exists(
                directory.filePath(QStringLiteral("trading.paper.toml"))))
        {
            return directory.absolutePath();
        }

        if (!directory.cdUp())
        {
            break;
        }
    }

    return {};
}

/// Escape a value for a TOML basic string. API keys are alphanumeric in
/// practice, but the proxy URL and a pasted secret may contain anything.
QString tomlString(const QString& value)
{
    QString out;
    out.reserve(value.size());

    for (const QChar character : value)
    {
        switch (character.unicode())
        {
        case '\\':
            out += QStringLiteral("\\\\");
            break;
        case '"':
            out += QStringLiteral("\\\"");
            break;
        case '\n':
            out += QStringLiteral("\\n");
            break;
        case '\r':
            out += QStringLiteral("\\r");
            break;
        case '\t':
            out += QStringLiteral("\\t");
            break;
        default:
            out += character;
            break;
        }
    }

    return out;
}

/// Read the checked-in ETH pack — the canonical five-instance definition.
/// Empty when the repository root is unknown or the file is missing; callers
/// then use appendEthPackEmbedded().
QString readEthPack(const QString& repoRoot)
{
    if (repoRoot.isEmpty())
    {
        return {};
    }

    QFile file(QDir(repoRoot).filePath(QStringLiteral("config/eth-pack.toml")));

    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return {};
    }

    return QString::fromUtf8(file.readAll());
}

/// Embedded copy of the config/eth-pack.toml instance blocks (keep the two in
/// sync; the file additionally carries explanatory comments). Used by the
/// standalone build and by Qt tests whose repository root is synthetic.
/// Operator decisions pinned here: 200x cross, post-only, 10 contracts,
/// family = "eth".
void appendEthPackEmbedded(QTextStream& out)
{
    const auto appendInstance = [&out](const char* name,
                                       const char* customParams)
    {
        out << "\n[[strategy.instances]]\n";
        out << "name = \"" << name << "\"\n";
        out << "symbol = \"ETH_USDT\"\n";
        out << "market_type = \"futures\"\n";
        out << "family = \"eth\"\n";
        out << "leverage = 200\n";
        out << "margin_mode = \"cross\"\n";
        out << "order_type = \"post_only\"\n";
        // Resting maker orders expire and are cancelled without a taker
        // fallback; a stale order otherwise holds a risk reservation and can
        // block every later entry (2026-12-13 starvation).
        out << "maker_timeout_ms = 60000\n";
        out << "order_quantity = 10\n";
        out << "min_confidence = 0.6\n";
        out << "enabled = true\n";
        out << "poll_interval_ms = 500\n";

        if (nullptr != customParams && '\0' != customParams[0])
        {
            out << customParams << "\n";
        }
    };

    appendInstance("eth_momentum_scalper", "");
    appendInstance("eth_mean_reversion_scalper", "");
    appendInstance("eth_supertrend_scalper", "");
    appendInstance(
        "eth_scalper",
        "custom_params = { eth_spike_filter_usd = 120, "
        "eth_spike_filter_pct = 1.5, eth_spike_filter_atr = 3.0, "
        "eth_atr_step = 0.05, eth_min_confidence_scale = 20.0 }");
    appendInstance(
        "eth_ema_resonance_scalper",
        "custom_params = { res_ema_p1 = 7, res_ema_p2 = 14, "
        "res_ema_p3 = 30, res_ema_p4 = 60, res_ema_p5 = 200, "
        "res_conf_scale = 2.0 }");
}

/// Split "BTC_USDT, ETH_USDT" into a normalized watchlist for the engine's
/// `watch_symbols`. Uppercase, deduplicated, capped at 12; falls back to the
/// historical default when the profile has no valid entry.
QStringList watchSymbols(const QString& input)
{
    QString text = input;
    text.replace(QLatin1Char(','), QLatin1Char(' '));

    QStringList symbols;

    for (QString part : text.split(QLatin1Char(' '), Qt::SkipEmptyParts))
    {
        part = part.trimmed().toUpper();

        if (part.isEmpty() || !part.contains(QLatin1Char('_')))
        {
            continue;
        }

        if (!symbols.contains(part))
        {
            symbols.append(part);
        }

        if (symbols.size() >= 12)
        {
            break;
        }
    }

    if (symbols.isEmpty())
    {
        symbols << QStringLiteral("BTC_USDT") << QStringLiteral("ETH_USDT");
    }

    return symbols;
}

/// Private directory for the generated config and the engine log. Prefers
/// tmpfs (RuntimeLocation = /run/user/<uid>) so credentials never touch the
/// persistent disk, and falls back to the cache directory.
QString runtimeDirectory()
{
    QString directory = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);

    if (directory.isEmpty())
    {
        directory = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    }

    directory += QStringLiteral("/pulseTrader");
    QDir().mkpath(directory);
    QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

    return directory;
}

} // namespace

EngineLauncher::EngineLauncher(QObject* parent)
    : QObject(parent)
{
    // Normal quit (window closed, application quit) must stop the engine and
    // delete the runtime config before the event loop ends. Surviving a hard
    // kill is handled by the PDEATHSIG modifier in start().
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
            this, &EngineLauncher::stop);
}

EngineLauncher::~EngineLauncher()
{
    stop();
}

bool EngineLauncher::embedded() const
{
    return EmbeddedEngine::available();
}

QString EngineLauncher::findEngineBinary()
{
    // 1. Explicit override wins: useful for a packaged install and for tests.
    const QString envPath = qEnvironmentVariable("PULSE_ENGINE_BIN");

    if (!envPath.isEmpty() && QFileInfo(envPath).isExecutable())
    {
        return envPath;
    }

    // 2. Build-tree layout used during development. The client normally lives
    //    in build_qt/ next to build/, so ../build is the engine's tree.
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        appDir + QStringLiteral("/../build/apps/pulsetrader/pulsetrader"),
        appDir + QStringLiteral("/../build_headless/apps/pulsetrader/pulsetrader"),
        // The combined SPC build places the standalone binary beside the
        // client's own tree (build_single/client/qt -> build_single/apps).
        appDir + QStringLiteral("/../../apps/pulsetrader/pulsetrader"),
        appDir + QStringLiteral("/pulsetrader"),
    };

    for (const QString& candidate : candidates)
    {
        const QFileInfo info(candidate);

        if (info.isFile() && info.isExecutable())
        {
            return info.canonicalFilePath();
        }
    }

    // 3. Installed layout: rely on PATH.
    return QStandardPaths::findExecutable(QStringLiteral("pulsetrader"));
}

QString EngineLauncher::buildConfig(const QString& apiKey,
                                    const QString& apiSecret,
                                    const QString& network,
                                    const QString& market,
                                    const QString& proxy,
                                    const QString& symbols,
                                    int port,
                                    const QString& runtimeDir,
                                    const QString& simRepoRoot,
                                    const QVariantList& followAccounts)
{
    // 1. Gate.io testnet is futures-only; the config validator rejects spot
    //    and cfd instances in that mode, so the strategy market follows the
    //    network rather than failing at startup.
    const bool testnet = QStringLiteral("testnet") == network;
    const QString strategyMarket = testnet ? QStringLiteral("futures") : market;
    const QString activeMarket = strategyMarket;
    // The CFD venue only knows TradFi symbols. Emitting a BTC_USDT CFD
    // strategy makes the authenticated symbol-detail load retry for ~30 s
    // before the control socket can open (measured 2026-12-08: 36 s to
    // "CFD symbol metadata loaded (0 symbols)"), which is what delayed the
    // whole dashboard. Use the profile's CFD symbol instead.
    const bool cfdMarket = QStringLiteral("cfd") == strategyMarket;

    QString config;
    QTextStream out(&config);

    out << "# Generated by the pulseTrader Qt client.\n"
        << "# Rewritten on every start; edit the client profile instead.\n\n";

    if (cfdMarket)
    {
        out << "symbols = [\"XAUUSD\"]\n";
    }
    else
    {
        out << "symbols = [\"BTC_USDT\", \"ETH_USDT\"]\n";
    }

    // `watch_symbols` is streamed in the active market only; `symbols` stays
    // as the fallback list for markets without strategies.
    QStringList watchlist = watchSymbols(symbols);

    if (cfdMarket)
    {
        // Crypto pairs have no CFD ticker: polling them logs
        // SYMBOL_NOT_EXISTS every second. Keep the profile's TradFi names,
        // defaulting to the gold symbol.
        watchlist.removeAll(QStringLiteral("BTC_USDT"));
        watchlist.removeAll(QStringLiteral("ETH_USDT"));

        if (watchlist.isEmpty())
        {
            watchlist << QStringLiteral("XAUUSD");
        }
    }

    out << "watch_symbols = [";

    for (int index = 0; index < watchlist.size(); ++index)
    {
        out << (0 == index ? "\"" : ", \"")
            << tomlString(watchlist.at(index)) << "\"";
    }

    out << "]\n";
    out << "active_market = \"" << tomlString(activeMarket) << "\"\n\n";

    // 2. Exchange credentials. proxyUrl is omitted when the client profile has
    //    no proxy, so the engine falls back to HTTPS_PROXY in its environment.
    out << "[exchange]\n";
    out << "testnet = " << (testnet ? "true" : "false") << "\n";
    out << "apiKey = \"" << tomlString(apiKey) << "\"\n";
    out << "apiSecret = \"" << tomlString(apiSecret) << "\"\n";

    if (!proxy.trimmed().isEmpty())
    {
        out << "proxyUrl = \"" << tomlString(proxy.trimmed()) << "\"\n";
    }

    // 3. Logging to the console; the launcher redirects stdout/stderr to a
    //    file, so no per-module log files are needed.
    out << "\n[log]\n"
        << "level = \"info\"\n"
        << "logDir = \"" << tomlString(runtimeDir) << "/logs\"\n"
        << "toConsole = true\n"
        << "toFile = false\n";

    // 4. Strategies. The LIVE stack deliberately carries NONE: strategy
    //    execution belongs to the co-hosted simulated account (the embedded
    //    GT team), so the real account never evaluates or places a strategy
    //    order. signal_only stays as the fail-safe seed for any future live
    //    instance; the validator accepts the empty list because
    //    [sim_account] is enabled.
    out << "\n[strategy]\n"
        << "signal_only = true\n"
        << "signal_aggregator_threshold = 0.7\n"
        << "signal_cooldown_sec = 30\n";

    // 4b. Execution wiring. A strategy-free live stack is valid only when a
    //     market is explicitly wired: [execution] keeps the profile market's
    //     feed and order executor alive for manual orders and external
    //     runtimes (has_<market> in runTrade), and runTrade otherwise exits
    //     with "No strategies registered". The feed's symbols fall back to
    //     the generated `symbols` list, so no per-market list is needed.
    out << "\n[execution]\n"
        << "markets = [\"" << tomlString(strategyMarket) << "\"]\n";

    // 4c. Risk envelope for the real account's mirrored orders (live CFD
    //     profiles only; testnet and crypto profiles keep the engine
    //     defaults). The defaults (maxSymbolNotional 500, maxPositionNotional
    //     1000) reject every 0.01-lot XAUUSD CFD order (0.01 lot = 1 oz at
    //     ~3.8k USDT notional), so the external sim->real mirror could never
    //     place one. The notional caps admit THREE concurrent 0.01-lot
    //     XAUUSD positions (3 x ~3.8k = ~11.3k) so the account mirror can
    //     follow the team's multi-position book (operator decision
    //     2026-12-10; 6000 held only one). The drawdown guard is widened to
    //     20% / 40% for the ~70 USD CFD balance: 10% is ~7 USD, one normal
    //     0.01-lot swing, and it halted trading on 2026-12-10 at 11%.
    //     max_leverage 1000 admits the paper ladder value the pack mirror
    //     passes; the account mirror itself sizes at 500x. protective_exit_-
    //     enabled matches the live account's historical posture (false):
    //     every mirrored position carries its exchange-native SL/TP, so the
    //     engine must not invent exits.
    if (!testnet && cfdMarket)
    {
        out << "\n[risk]\n"
            << "maxPositionNotionalCfd = 12000\n"
            << "maxSymbolNotional = 12000\n"
            << "maxOpenPositions = 20\n"
            << "maxDailyDrawdown = 0.20\n"
            << "maxDrawdown = 0.40\n"
            // Operator decision 2026-12-14: a profitable withdrawal spends
            // the day's profit before it shrinks the principal base, so the
            // withdrawn profit cannot come back as a fresh loss buffer.
            << "drawdown_flow_policy = \"profit_first\"\n"
            << "max_leverage = 1000\n"
            << "minAvailableAfterStopUsd = 6.0\n"
            // P0 aggregate gate. The operator raised the fraction from 5% to
            // 10% on 2026-12-11: at ~56 USD equity the 5% cap was 2.79 USD,
            // so the 5 USD-stop upgraded members could not mirror at all.
            // 10% admits one 5.5 USD stop; a 10 USD-stop member is still
            // rejected, and two consecutive stops approach the 20% breaker.
            // 2026-12-17: raised to 12% after the Main follower's equity fell
            // to ~47.8 USD — its 10% cap (4.78) rejected the 4.97 USD stop of
            // xau_supertrend_1m and silently skipped a mirror open. This is a
            // single shared [risk] envelope (followers inherit it), so all
            // real accounts move together. Raise the fraction deliberately,
            // never silently.
            << "maxAggregateStopRiskFraction = 0.12\n"
            << "maxSameDirectionPositions = 1\n"
            << "protective_exit_enabled = false\n"
            << "maxOrdersPerSec = 5\n";
    }

    // 5. Control socket consumed by this client.
    out << "\n[control]\n"
        << "enabled = true\n"
        << "bindAddress = \"127.0.0.1\"\n"
        << "port = " << port << "\n";

    // 6. Trade/signal journal. Prefer the repository's data/ tree: that is
    //    the live account's persistent history (the external engine's
    //    data/trades.db) and survives reboots, unlike /run/user/<uid>
    //    (tmpfs). Without a repository root, fall back to the runtime
    //    directory so a relocated build still records something.
    const QString liveDb = simRepoRoot.isEmpty()
        ? runtimeDir + QStringLiteral("/trades.db")
        : QDir(simRepoRoot).filePath(QStringLiteral("data/trades.db"));

    out << "\n[sqlite]\n"
        << "enabled = true\n"
        << "dbPath = \"" << tomlString(liveDb) << "\"\n"
        // Every distinct Gate API key/secret gets its own trade DB and
        // drawdown/manual-hedge state; dbPath stays the shared market/kline
        // DB. The engine records the legacy DB's owner scope on first compare.
        << "trade_db_by_account = true\n"
        << "record_signals = true\n"
        // Persist closed bars in real time and pull a 500-bar CFD slice once
        // per UTC day. The startup warm-up reads this DB to give the GT 15m
        // member its 900 x 1m warm-up (2026-12-11).
        << "record_market = true\n"
        << "daily_kline_sync = true\n";

    // 7. Co-hosted simulated account (docs/sim-account.md). The live engine
    //    opens a second, isolated execution stack on 8082 with its own
    //    ledger; the client's mirror controller attaches to it. Testnet
    //    profiles cannot host it (the validator rejects testnet +
    //    [sim_account]; the TradFi CFD venue has no testnet), and an unknown
    //    repository root omits the block rather than writing a ledger into an
    //    arbitrary working directory.
    if (!testnet && !simRepoRoot.isEmpty())
    {
        const QString simData =
            simRepoRoot + QStringLiteral("/data");

        out << "\n[sim_account]\n"
            << "enabled = true\n"
            << "account_id = \"sim-default\"\n"
            << "db_path = \""
            << tomlString(simData + QStringLiteral("/trades-paper.db"))
            << "\"\n"
            << "history_db = \""
            << tomlString(simData + QStringLiteral("/trades.db"))
            << "\"\n"
            << "symbols = [\"XAUUSD\"]\n"
            << "state_file = \""
            << tomlString(simData + QStringLiteral("/paper-state.json"))
            << "\"\n"
            << "lock_file = \""
            << tomlString(simData + QStringLiteral("/engine.paper.lock"))
            << "\"\n"
            << "initial_balance_usdt = 10000.0\n"
            << "seed_from_live = true\n"
            << "maker_fee_rate = 0.0002\n"
            << "taker_fee_rate = 0.0005\n"
            << "spot_fee_rate = 0.001\n"
            << "cfd_commission_usdt_per_lot = 6.0\n"
            // P0 cost/risk alignment (2026-12-23): the gold sim account pays
            // the measured ~0.10 USD XAU CFD spread (~0.12 bp/side) and uses
            // the venue's CFD cross-margin stop-out (equity <= 40% of margin).
            << "slippage_bps = 0.12\n"
            << "cfd_stop_out_level = 0.4\n"
            << "stop_out_enabled = true\n"
            << "max_mark_age_ms = 5000\n"
            << "\n[sim_account.control]\n"
            << "bind_address = \"127.0.0.1\"\n"
            << "port = 8082\n"
            << "\n[sim_account.contract_volume]\n"
            << "XAUUSD = 100.0\n"
            << "\n[sim_account.price_tick]\n"
            << "XAUUSD = 0.01\n";
    }

    // 7b. Additional bound Gate accounts ([[real_accounts]]). Each entry is
    //     a co-hosted live CFD stack with its own credentials, control port
    //     and trade-directory root; the engine nests the effective trade DB
    //     under a fingerprint of api_key so different keys never share trade
    //     records. Only emitted for mainnet CFD profiles with a known repo
    //     root — every other profile either cannot host CFD followers or has
    //     no data directory to anchor their absolute paths.
    if (!testnet && cfdMarket && !simRepoRoot.isEmpty()
        && !followAccounts.isEmpty())
    {
        const QString accountDataRoot =
            simRepoRoot + QStringLiteral("/data/accounts");
        QSet<QString> usedIds;
        QSet<int> usedPorts;

        for (const QVariant& rawEntry : followAccounts)
        {
            const QVariantMap entry = rawEntry.toMap();
            const QString id = entry.value(QStringLiteral("id")).toString().trimmed();
            QString name = entry.value(QStringLiteral("name")).toString().trimmed();
            const QString accountKey =
                entry.value(QStringLiteral("apiKey")).toString().trimmed();
            const QString accountSecret =
                entry.value(QStringLiteral("apiSecret")).toString().trimmed();
            const int accountPort = entry.value(QStringLiteral("port")).toInt(0);

            // Defensive validation: the vault is normally written by
            // AccountService, but a hand-edited payload must not inject a path
            // component or collide with another stack's port.
            bool safeId = !id.isEmpty() && id.size() <= 40;

            for (const QChar character : id)
            {
                const ushort code = character.unicode();
                const bool ok = (code >= 'a' && code <= 'z')
                    || (code >= 'A' && code <= 'Z')
                    || (code >= '0' && code <= '9') || '_' == code
                    || '-' == code;

                if (!ok)
                {
                    safeId = false;
                    break;
                }
            }

            if (!safeId || accountKey.isEmpty() || accountSecret.isEmpty()
                || accountPort < 1 || accountPort > 65535
                || accountPort == port || accountPort == 8082
                || usedIds.contains(id) || usedPorts.contains(accountPort))
            {
                continue;
            }

            usedIds.insert(id);
            usedPorts.insert(accountPort);

            if (name.isEmpty())
            {
                name = id;
            }

            const QString dbPath =
                accountDataRoot + QStringLiteral("/") + id + QStringLiteral("/trades.db");

            out << "\n[[real_accounts]]\n"
                << "id = \"" << tomlString(id) << "\"\n"
                << "name = \"" << tomlString(name) << "\"\n"
                << "enabled = true\n"
                << "api_key = \"" << tomlString(accountKey) << "\"\n"
                << "api_secret = \"" << tomlString(accountSecret) << "\"\n"
                << "bind_address = \"127.0.0.1\"\n"
                << "control_port = " << accountPort << "\n"
                << "db_path = \"" << tomlString(dbPath) << "\"\n";
        }
    }

#ifdef PULSE_EMBEDDED_GT
    // 8. Embedded GT runtime (P4). Emitted only when this client links
    //    pulse::gt; a plain client build leaves the engine Python-free. All
    //    paths are absolute: the engine's working directory must never decide
    //    where the team ledger, the pack state or the signal directory live.
    if (!simRepoRoot.isEmpty())
    {
        const QString gtMind = pack_paths::gtMindRoot();
        const QString gtRuntime = pack_paths::gtRuntimeRoot(simRepoRoot);
        const QString gtData = QDir(gtMind).filePath(QStringLiteral("data"));
        const QString packData =
            QDir(gtData).filePath(QStringLiteral("xau_pack"));

        // Emergency switch for the migration period: an externally started
        // GT runner must not trade beside the embedded one. PULSE_GT_DISABLE=1
        // leaves the section present but disabled so the engine logs the
        // decision instead of silently inferring it.
        const bool gtEnabled = qEnvironmentVariableIsEmpty("PULSE_GT_DISABLE");

        out << "\n[gt]\n"
            << "enabled = " << (gtEnabled ? "true" : "false") << "\n"
            << "root = \"" << tomlString(gtRuntime) << "\"\n"
            << "stack = \"sim\"\n"
            << "team_config = \""
            << tomlString(QDir(gtMind).filePath(
                   QStringLiteral("config/team.paper.json")))
            << "\"\n"
            << "ledger_path = \""
            << tomlString(QDir(gtData).filePath(
                   QStringLiteral("pt_ledger-paper.db")))
            << "\"\n"
            << "risk_state_path = \""
            << tomlString(QDir(gtData).filePath(
                   QStringLiteral("team-risk-state.json")))
            << "\"\n"
            << "team_fee_bp = 3.85\n"
            << "xau_pack_config = \""
            << tomlString(QDir(gtMind).filePath(
                   QStringLiteral("config/xau_pack.json")))
            << "\"\n"
            << "control_file = \""
            << tomlString(pack_paths::controlPath()) << "\"\n"
            << "state_file = \""
            << tomlString(QDir(packData).filePath(
                   QStringLiteral("state.json")))
            << "\"\n"
            << "sim_data_dir = \""
            << tomlString(QDir(packData).filePath(
                   QStringLiteral("sim_data")))
            << "\"\n"
            << "log_dir = \""
            << tomlString(runtimeDir + QStringLiteral("/logs/gt"))
            << "\"\n";
    }
#endif

    out.flush();
    return config;
}

QString EngineLauncher::buildPaperConfig(const QString& proxy,
                                         const QString& repoRoot,
                                         const QString& market,
                                         const QString& symbols)
{
    // 1. Symbols: uppercase and deduplicated, with the gold fallback. Paper
    //    execution is local, but market data is the real public feed.
    QStringList list;

    for (const QString& raw : symbols.split(QLatin1Char(','), Qt::SkipEmptyParts))
    {
        const QString symbol = raw.trimmed().toUpper();

        if (!symbol.isEmpty() && !list.contains(symbol))
        {
            list.append(symbol);
        }
    }

    if (list.isEmpty())
    {
        list.append(QStringLiteral("XAUUSD"));
    }

    QString activeMarket = market.trimmed().toLower();

    if (QStringLiteral("cfd") != activeMarket
        && QStringLiteral("futures") != activeMarket)
    {
        activeMarket = QStringLiteral("cfd");
    }

    // A futures profile whose symbol list carries ETH_USDT is the weekend ETH
    // simulation profile. It reuses the paper engine end to end (strategies,
    // signals, risk, control socket) and swaps only the venue economics and
    // the strategy set; the gold/CFD paper path below stays untouched.
    const bool ethFutures = (QStringLiteral("futures") == activeMarket)
                            && list.contains(QStringLiteral("ETH_USDT"));

    const QString data = QDir(repoRoot).filePath(QStringLiteral("data"));
    const QString logs = QDir(repoRoot).filePath(QStringLiteral("logs/paper"));
    const QString primary = list.first();
    const double quantity = primary.startsWith(QStringLiteral("XAU"))
                                ? 0.01 : 0.001;

    QString config;
    QTextStream out(&config);

    out << "symbols = [";

    for (int index = 0; index < list.size(); ++index)
    {
        out << (0 == index ? "\"" : ", \"") << tomlString(list.at(index))
            << "\"";
    }

    out << "]\n";
    out << "watch_symbols = []\n";
    out << "active_market = \"" << tomlString(activeMarket) << "\"\n\n";

    // 2. Paper holds no credentials. A proxy is still honoured for the public
    //    market-data feed; testnet is irrelevant in paper mode.
    out << "[exchange]\n";
    out << "testnet = false\n";
    out << "apiKey = \"\"\n";
    out << "apiSecret = \"\"\n";

    if (!proxy.trimmed().isEmpty())
    {
        out << "proxyUrl = \"" << tomlString(proxy.trimmed()) << "\"\n";
    }

    out << "\n[log]\n";
    out << "level = \"info\"\n";
    out << "logDir = \"" << tomlString(logs) << "\"\n";
    out << "toConsole = true\n";
    out << "toFile = false\n";

    if (ethFutures)
    {
        // Weekend ETH simulation (2026-12-12). Five 1m signal strategies run
        // with auto_trade ON against the paper venue's futures leg; the venue
        // charges maker/taker bps and applies a 5% catastrophe stop because
        // it cannot place exchange trigger orders.
        const QString ethDb = QDir(data).filePath(
            QStringLiteral("eth-trades-paper.db"));
        const QString ethState = QDir(data).filePath(
            QStringLiteral("eth-paper-state.json"));
        const QString ethLock = QDir(data).filePath(
            QStringLiteral("engine.eth-paper.lock"));

        out << "\n[strategy]\n";
        out << "signal_only = false\n";
        out << "signal_aggregator_threshold = 0.7\n";
        out << "signal_cooldown_sec = 30\n";
        // Bound the aggregation window: without it the buy/sell sums never
        // decay and a balanced mix can hold the ratio below the threshold
        // for hours (2026-12-13 ETH paper went silent for 16 hours).
        out << "signal_aggregator_window_sec = 300\n";

        // Phase 1 (ETH separation): the five instance blocks live in the
        // checked-in config/eth-pack.toml — the single source of truth for
        // names, sizing, leverage and execution semantics. A missing file
        // (standalone build, or the Qt tests that pass a synthetic repo root)
        // falls back to the embedded copy; both shapes are pinned by
        // tst_secretstore.
        const QString pack = readEthPack(repoRoot);

        if (!pack.trimmed().isEmpty())
        {
            out << "\n" << pack;

            if (!pack.endsWith(QLatin1Char('\n')))
            {
                out << "\n";
            }
        }
        else
        {
            appendEthPackEmbedded(out);
        }

        // Envelope for the 10-contract unit (operator decision 2026-12-12):
        // 10 contracts = 0.1 ETH, i.e. ~146 USDT at $1460 and ~300 USDT at
        // $3000. The 600 USDT caps admit two concurrent 10-contract positions
        // up to roughly $3000 ETH; maxOpenPositions still bounds the book to
        // two entries. Leverage is 200x cross: margin is ~0.75-1.5 USDT per
        // entry, while the cross account equity absorbs the drawdown.
        out << "\n[risk]\n";
        out << "maxPositionNotional = 600\n";
        out << "maxPositionNotionalFutures = 600\n";
        out << "maxSymbolNotional = 600\n";
        out << "maxOpenPositions = 2\n";
        out << "maxDailyDrawdown = 0.5\n";
        out << "maxDrawdown = 0.5\n";
        out << "max_leverage = 200\n";
        out << "protective_exit_enabled = false\n";
        out << "maxOrdersPerSec = 5\n";
        // External futures opens (the GT team runner through open_order)
        // require this flag, otherwise EngineServices refuses a position with
        // no protection floor. In paper mode ensureFuturesStops() is a no-op
        // (the venue cannot place exchange trigger orders); the floor is the
        // PaperVenue's own 5% stop-out, mirrored back into the engine view.
        out << "exchange_stop_enabled = true\n";

        out << "\n[control]\n";
        out << "enabled = true\n";
        out << "bindAddress = \"127.0.0.1\"\n";
        out << "port = 8082\n";
        // The standalone ETH GT team runner (scripts/run-eth-team.py) places
        // caller-authoritative futures orders through open_order. Paper only;
        // the live monitor profile does not enable this gate.
        out << "external_orders_enabled = true\n";

        out << "\n[sqlite]\n";
        out << "enabled = true\n";
        out << "dbPath = \"" << tomlString(ethDb) << "\"\n";
        out << "record_signals = true\n";

        out << "\n[paper]\n";
        out << "enabled = true\n";
        out << "account_id = \"eth-paper\"\n";
        out << "initial_balance_usdt = 100.0\n";
        // ETH mode trades the futures wallet only: leave spot and CFD at zero
        // so the account total and the drawdown baseline describe the one leg
        // the strategies actually use (operator preference 2026-12-13).
        out << "funded_legs = [\"futures\"]\n";
        out << "state_file = \"" << tomlString(ethState) << "\"\n";
        out << "lock_file = \"" << tomlString(ethLock) << "\"\n";
        out << "maker_fee_rate = 0.0002\n";
        out << "taker_fee_rate = 0.0005\n";
        out << "spot_fee_rate = 0.001\n";
        out << "cfd_commission_usdt_per_lot = 6.0\n";
        out << "cfd_swap_usdt_per_lot_per_day = 0.0\n";
        // No exchange trigger orders exist in the paper venue; this is the
        // futures floor tick() enforces (gap-honest, at the observed mark).
        out << "futures_catastrophe_stop_pct = 0.05\n";
        out << "slippage_bps = 0.0\n";
        out << "fill_ratio = 1.0\n";
        out << "max_mark_age_ms = 5000\n";
        out << "maintenance_rate = 0.005\n";
        // CFD cross-margin stop-out: total CFD equity <= 40% of locked margin.
        // ETH trades the futures leg (legacy per-position stop-out), so this
        // value only keeps generated configs aligned with the new default.
        out << "cfd_stop_out_level = 0.4\n";
        out << "stop_out_enabled = true\n";
        out << "snapshot_interval_ms = 1000\n";
        out << "\n[paper.contract_volume]\n";
        out << "ETH_USDT = 0.01\n";
        out << "\n[paper.price_tick]\n";
        out << "ETH_USDT = 0.01\n";

        out.flush();
        return config;
    }

    out << "\n[strategy]\n";
    out << "signal_only = true\n";
    out << "signal_aggregator_threshold = 0.7\n";
    out << "signal_cooldown_sec = 30\n";

    out << "\n[[strategy.instances]]\n";
    out << "name = \"momentum_scalper\"\n";
    out << "symbol = \"" << tomlString(primary) << "\"\n";
    out << "market_type = \"" << tomlString(activeMarket) << "\"\n";
    out << "order_quantity = " << quantity << "\n";
    out << "min_confidence = 0.6\n";
    out << "enabled = true\n";
    out << "poll_interval_ms = 500\n";

    // The CFD venue has no order-book channel and the validator rejects an
    // orderbook strategy on market_type "cfd".
    if (QStringLiteral("cfd") != activeMarket)
    {
        out << "\n[[strategy.instances]]\n";
        out << "name = \"orderbook_scalper\"\n";
        out << "symbol = \"" << tomlString(primary) << "\"\n";
        out << "market_type = \"" << tomlString(activeMarket) << "\"\n";
        out << "order_quantity = " << quantity << "\n";
        out << "min_confidence = 0.65\n";
        out << "enabled = true\n";
        out << "poll_interval_ms = 200\n";
    }

    out << "\n[control]\n";
    out << "enabled = true\n";
    out << "bindAddress = \"127.0.0.1\"\n";
    out << "port = 8082\n";

    out << "\n[sqlite]\n";
    out << "enabled = true\n";
    out << "dbPath = \"" << tomlString(QDir(data).filePath(
        QStringLiteral("trades-paper.db"))) << "\"\n";
    out << "record_signals = true\n";

    // 3. Paper economics and state. Repo-root paths keep the embedded paper
    //    engine on the SAME ledger/lock as the external `./run.sh paper`, so
    //    the two can never run side by side and the history continues.
    out << "\n[paper]\n";
    out << "enabled = true\n";
    out << "account_id = \"paper-client\"\n";
    out << "initial_balance_usdt = 10000.0\n";
    out << "state_file = \""
        << tomlString(QDir(data).filePath(QStringLiteral("paper-state.json")))
        << "\"\n";
    out << "lock_file = \""
        << tomlString(QDir(data).filePath(
               QStringLiteral("engine.paper.lock"))) << "\"\n";
    out << "maker_fee_rate = 0.0002\n";
    out << "taker_fee_rate = 0.0005\n";
    out << "spot_fee_rate = 0.001\n";
    out << "cfd_commission_usdt_per_lot = 6.0\n";
    out << "cfd_swap_usdt_per_lot_per_day = 0.0\n";
    out << "slippage_bps = 0.0\n";
    out << "fill_ratio = 1.0\n";
    out << "max_mark_age_ms = 5000\n";
    out << "maintenance_rate = 0.005\n";
    // CFD cross-margin stop-out: total CFD equity <= 40% of locked margin.
    out << "cfd_stop_out_level = 0.4\n";
    out << "stop_out_enabled = true\n";
    out << "snapshot_interval_ms = 1000\n";
    out << "\n[paper.contract_volume]\n";
    out << "XAUUSD = 100.0\n";
    out << "XAGUSD = 5000.0\n";
    out << "\n[paper.price_tick]\n";
    out << "XAUUSD = 0.01\n";
    out << "XAGUSD = 0.001\n";

    out.flush();
    return config;
}

QString EngineLauncher::buildMonitorConfig(const QString& apiKey,
                                           const QString& apiSecret,
                                           const QString& network,
                                           const QString& proxy,
                                           int port,
                                           const QString& runtimeDir,
                                           const QString& repoRoot)
{
    const bool testnet = QStringLiteral("testnet") == network;

    QString config;
    QTextStream out(&config);

    out << "# Generated by the pulseTrader client (ETH live trading).\n"
        << "# Real-account engine: the five ETH strategies trade with 200x\n"
        << "# cross and post-only execution; no GT/sim, gold stack stopped.\n\n";
    out << "symbols = [\"ETH_USDT\"]\n";
    out << "watch_symbols = [\"ETH_USDT\"]\n";
    out << "active_market = \"futures\"\n\n";

    out << "[exchange]\n";
    out << "testnet = " << (testnet ? "true" : "false") << "\n";
    out << "apiKey = \"" << tomlString(apiKey) << "\"\n";
    out << "apiSecret = \"" << tomlString(apiSecret) << "\"\n";

    if (!proxy.trimmed().isEmpty())
    {
        out << "proxyUrl = \"" << tomlString(proxy.trimmed()) << "\"\n";
    }

    out << "\n[log]\n"
        << "level = \"info\"\n"
        << "logDir = \"" << tomlString(runtimeDir + QStringLiteral("/logs"))
        << "\"\n"
        << "toConsole = true\n"
        << "toFile = false\n";

    // Real-account ETH trading engine (operator decision 2026-12-12): the
    // five ETH strategies run against the live futures account with 200x
    // cross and post-only execution. The gold GT/sim stack stays stopped in
    // ETH mode, so this process is the only live engine on the account.
    out << "\n[strategy]\n"
        << "signal_only = false\n"
        << "signal_aggregator_threshold = 0.7\n"
        << "signal_cooldown_sec = 30\n"
        << "signal_aggregator_window_sec = 300\n";

    const QString pack = readEthPack(repoRoot);

    if (!pack.trimmed().isEmpty())
    {
        out << "\n" << pack;

        if (!pack.endsWith(QLatin1Char('\n')))
        {
            out << "\n";
        }
    }
    else
    {
        appendEthPackEmbedded(out);
    }

    // Real-account risk envelope (operator decision 2026-12-12): 200x cross,
    // one 10-contract unit, at most two concurrent positions. Without this
    // block the default max_leverage (10) would reject the 200x instance.
    out << "\n[risk]\n"
        << "maxPositionNotional = 600\n"
        << "maxPositionNotionalFutures = 600\n"
        << "maxSymbolNotional = 600\n"
        << "maxOpenPositions = 2\n"
        << "maxDailyDrawdown = 0.5\n"
        << "maxDrawdown = 0.5\n"
        << "max_leverage = 200\n"
        << "maxOrdersPerSec = 5\n";

    // Trade history: the live account card and the ETH history table read
    // this DB. Only emitted when the repository root is known (the Qt tests
    // pass a synthetic root and do not need a real DB path).
    if (!repoRoot.isEmpty())
    {
        out << "\n[sqlite]\n"
            << "enabled = true\n"
            << "dbPath = \""
            << tomlString(QDir(repoRoot).filePath(
                   QStringLiteral("data/trades.db")))
            << "\"\n"
            // Per-API-key trade history: the ETH monitor's account gets its
            // own TradeRecorder DB when its key differs from the gold account.
            << "trade_db_by_account = true\n"
            << "record_signals = true\n";
    }

    // Wire the futures feed/executor: the LIVE account card, positions table
    // and the order path all read this stack.
    out << "\n[execution]\n"
        << "markets = [\"futures\"]\n"
        << "\n[execution.symbols_by_market]\n"
        << "futures = [\"ETH_USDT\"]\n";

    out << "\n[control]\n"
        << "enabled = true\n"
        << "bindAddress = \"127.0.0.1\"\n"
        << "port = " << port << "\n";

    out.flush();
    return config;
}

bool EngineLauncher::startEthMonitor(const QString& apiKey,
                                     const QString& apiSecret,
                                     const QString& network,
                                     const QString& proxy,
                                     int port)
{
    // 1. One process per launcher. The paper engine owns the in-process slot;
    //    this launcher only ever owns the external monitor process.
    if (m_running)
    {
        setError(tr("The ETH monitor engine is already running."));
        return false;
    }

    if (port <= 0 || port > 65535)
    {
        setError(tr("Invalid monitor control port."));
        return false;
    }

    const QString binary = findEngineBinary();

    if (binary.isEmpty())
    {
        setError(tr("Engine binary not found. Set PULSE_ENGINE_BIN or build "
                    "apps/pulsetrader."));
        return false;
    }

    const QString runtimeDir = runtimeDirectory();
    QDir().mkpath(runtimeDir);
    m_configPath = runtimeDir + QStringLiteral("/eth-monitor.toml");

    // The repo root supplies config/eth-pack.toml and the live trades DB;
    // without it the generated profile falls back to the embedded pack.
    const QString repoRoot =
        findRepoRoot(QCoreApplication::applicationFilePath());

    QFile configFile(m_configPath);

    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        setError(tr("Cannot write the monitor config: ")
                 + configFile.errorString());
        return false;
    }

    configFile.write(buildMonitorConfig(apiKey, apiSecret, network, proxy,
                                        port, runtimeDir, repoRoot)
                         .toUtf8());
    configFile.close();
    QFile::setPermissions(m_configPath,
                          QFile::ReadOwner | QFile::WriteOwner);

    m_process = new QProcess(this);
    m_process->setProgram(binary);
    m_process->setArguments({ QStringLiteral("--config"), m_configPath });

    if (!repoRoot.isEmpty())
    {
        m_process->setWorkingDirectory(repoRoot);
    }

    m_process->setStandardOutputFile(
        runtimeDir + QStringLiteral("/eth-monitor.log"), QIODevice::Append);
    m_process->setStandardErrorFile(
        runtimeDir + QStringLiteral("/eth-monitor.log"), QIODevice::Append);

#ifdef Q_OS_LINUX
    // Tie the monitor's lifetime to this process, exactly like the standalone
    // live launch: an orphaned monitor would keep data/engine.lock and the
    // control port, blocking the next session.
    m_process->setChildProcessModifier([]
    {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);

        if (1 == ::getppid())
        {
            ::_exit(1);
        }
    });
#endif

    connect(m_process, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus)
    {
        onProcessFinished(exitCode);
    });

    m_process->start();

    if (!m_process->waitForStarted(5000))
    {
        setError(tr("The monitor engine failed to start: ")
                 + m_process->errorString());
        cleanupRuntimeFiles();
        m_process->deleteLater();
        m_process = nullptr;
        return false;
    }

    m_port = port;
    m_running = true;
    m_lastError.clear();
    emit lastErrorChanged();
    emit runningChanged();
    return true;
}

bool EngineLauncher::start(const QString& apiKey, const QString& apiSecret,
                           const QString& network, const QString& market,
                           const QString& proxy, const QString& symbols,
                           int port, const QVariantList& followAccounts)
{
    // 1. One engine per client: never spawn a second process on top of a
    //    running one, because two engines would trade independently.
    if (m_running)
    {
        setError(tr("The engine is already running."));
        return false;
    }

    if (port <= 0 || port > 65535)
    {
        setError(tr("Invalid control port."));
        return false;
    }

    // Embedded builds do not need a separate engine executable. The config
    // file is still generated (credentials from the unlocked vault) and is
    // read by runEmbedded() in this process.
    const bool embedded = EmbeddedEngine::available();

    // One in-process engine at a time, across BOTH launcher objects (live and
    // paper). The per-object m_running check above cannot see the other one.
    if (embedded && EmbeddedEngine::running())
    {
        setError(tr("The in-process engine is already running (live or "
                    "paper)."));
        return false;
    }

    const QString binary = embedded ? QString() : findEngineBinary();

    if (!embedded && binary.isEmpty())
    {
        setError(tr("Engine binary not found. Set PULSE_ENGINE_BIN or build "
                    "apps/pulsetrader."));
        return false;
    }

    // 2. Write the per-run config 0600 into the runtime directory. Configs
    //    left by an abrupt exit (crash, SIGKILL) are removed first: they hold
    //    the exchange credentials and are useless once their engine is gone.
    const QString runtimeDir = runtimeDirectory();
    QDir runtime(runtimeDir);
    const QStringList staleConfigs =
        runtime.entryList({ QStringLiteral("engine-*.toml") }, QDir::Files);

    for (const QString& name : staleConfigs)
    {
        QFile::remove(runtime.filePath(name));
    }

    m_configPath = QStringLiteral("%1/engine-%2.toml")
                       .arg(runtimeDir)
                       .arg(QCoreApplication::applicationPid());

    QFile configFile(m_configPath);

    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        setError(tr("Cannot write the engine config: ") + configFile.errorString());
        return false;
    }

    // Resolve the repository root BEFORE writing the config: the co-hosted
    // simulated account's data paths are emitted absolute, and a missing root
    // omits the [sim_account] block instead of writing a ledger into an
    // arbitrary working directory. Embedded mode has no engine binary, so the
    // client's own location is the anchor.
    const QString repoRoot =
        findRepoRoot(embedded ? QCoreApplication::applicationFilePath() : binary);

    const QByteArray config =
        buildConfig(apiKey, apiSecret, network, market, proxy, symbols, port,
                    runtimeDir, repoRoot, followAccounts)
            .toUtf8();
    configFile.write(config);
    configFile.close();
    QFile::setPermissions(m_configPath, QFile::ReadOwner | QFile::WriteOwner);

    if (embedded)
    {
        // Surface an engine that dies on its own (bad config, lock held,
        // fatal startup error) instead of leaving the dashboard waiting.
        EmbeddedEngine::setExitHandler([this](int exitCode)
        {
            if (0 == exitCode || !m_running)
            {
                return;
            }

            m_running = false;
            m_embeddedStarted = false;
            setError(tr("The in-process engine exited (code %1). "
                        "See the client log.").arg(exitCode));
            emit runningChanged();
        });

        // 3e. Start the engine in this process. It reports the live/sim
        //     registries through RpcClient's local dispatchers; no port is
        //     opened or dialed by the UI.
        if (!EmbeddedEngine::start(m_configPath))
        {
            setError(tr("The in-process engine failed to start."));
            cleanupRuntimeFiles();
            return false;
        }

        m_embeddedStarted = true;
        m_port = port;
        m_running = true;
        m_lastError.clear();
        emit lastErrorChanged();
        emit runningChanged();
        return true;
    }

    // 3. Spawn. Output goes to one log file in the runtime directory; a
    //    detached engine would outlive the client and keep trading.
    m_process = new QProcess(this);
    m_process->setProgram(binary);
    m_process->setArguments({ QStringLiteral("--config"), m_configPath });

    // The generated config carves the simulated account out of the live
    // profile with absolute data paths; the working directory still moves to
    // the repository root so any other relative path behaves like startPaper().
    if (!repoRoot.isEmpty())
    {
        m_process->setWorkingDirectory(repoRoot);
    }

    m_process->setStandardOutputFile(runtimeDir + QStringLiteral("/engine.log"),
                                     QIODevice::Append);
    m_process->setStandardErrorFile(runtimeDir + QStringLiteral("/engine.log"),
                                    QIODevice::Append);

#ifdef Q_OS_LINUX
    // Tie the engine's lifetime to this process. Without this, killing the
    // client (or a crash) leaves an orphaned engine: it keeps the single
    // instance lock and the credentials file, and the next launch cannot
    // start a replacement. PR_SET_PDEATHSIG delivers SIGTERM when the parent
    // dies; the getppid check closes the fork()/prctl() race.
    m_process->setChildProcessModifier([]
    {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);

        if (1 == ::getppid())
        {
            ::_exit(1);
        }
    });
#endif

    connect(m_process, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus)
    {
        onProcessFinished(exitCode);
    });

    m_process->start();

    if (!m_process->waitForStarted(5000))
    {
        setError(tr("The engine failed to start: ") + m_process->errorString());
        cleanupRuntimeFiles();
        m_process->deleteLater();
        m_process = nullptr;
        return false;
    }

    m_port = port;
    m_running = true;
    m_lastError.clear();
    emit lastErrorChanged();
    emit runningChanged();
    return true;
}

bool EngineLauncher::startPaper()
{
    // No credentials exist in paper mode, but the public market-data feed
    // still goes through the operator's proxy when one is exported.
    return startPaperWithProxy(qEnvironmentVariable("HTTPS_PROXY"));
}

bool EngineLauncher::startPaperWithProxy(const QString& proxy)
{
    return startPaperEngine(proxy, QStringLiteral("cfd"),
                            QStringLiteral("XAUUSD"),
                            QStringLiteral("paper-engine.toml"));
}

bool EngineLauncher::startEthPaperWithProxy(const QString& proxy)
{
    return startPaperEngine(proxy, QStringLiteral("futures"),
                            QStringLiteral("ETH_USDT"),
                            QStringLiteral("eth-paper-engine.toml"));
}

bool EngineLauncher::startPaperEngine(const QString& proxy,
                                      const QString& market,
                                      const QString& symbols,
                                      const QString& configName)
{
    // 1. One process per launcher. The live launcher and this one are
    //    separate objects, so the operator can run both engines at once.
    if (m_running)
    {
        setError(tr("The paper engine is already running."));
        return false;
    }

    // Embedded build: no process exists to attach to. Generate a
    // credential-free paper profile and run it in this process, exactly like
    // the live launcher does. It publishes the 8082 local dispatcher, which
    // is what the paper-mode controller attaches to.
    if (EmbeddedEngine::available())
    {
        if (EmbeddedEngine::running())
        {
            setError(tr("The in-process engine is already running (live or "
                        "paper)."));
            return false;
        }

        const QString repoRoot =
            findRepoRoot(QCoreApplication::applicationFilePath());

        if (repoRoot.isEmpty())
        {
            setError(tr("Cannot locate the repository root for the paper "
                        "profile."));
            return false;
        }

        const QString runtimeDir = runtimeDirectory();
        QDir().mkpath(runtimeDir);
        m_configPath = runtimeDir + QStringLiteral("/") + configName;

        QFile configFile(m_configPath);

        if (!configFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            setError(tr("Cannot write the paper engine config: ")
                     + configFile.errorString());
            return false;
        }

        configFile.write(buildPaperConfig(proxy, repoRoot, market, symbols)
                             .toUtf8());
        configFile.close();
        // The profile carries no credentials, but keep it owner-only: it is
        // still runtime state and the operator's proxy URL lives in it.
        QFile::setPermissions(m_configPath,
                              QFile::ReadOwner | QFile::WriteOwner);

        EmbeddedEngine::setExitHandler([this](int exitCode)
        {
            if (0 == exitCode || !m_running)
            {
                return;
            }

            m_running = false;
            m_embeddedStarted = false;
            setError(tr("The in-process paper engine exited (code %1). "
                        "See the client log.").arg(exitCode));
            emit runningChanged();
        });

        if (!EmbeddedEngine::start(m_configPath, /*paper=*/true))
        {
            setError(tr("The in-process paper engine failed to start."));
            cleanupRuntimeFiles();
            return false;
        }

        m_embeddedStarted = true;
        m_port = 8082;
        m_running = true;
        m_lastError.clear();
        emit lastErrorChanged();
        emit runningChanged();
        return true;
    }

    // A standalone client can only attach to the externally launched gold
    // paper profile (trading.paper.toml); the ETH profile exists only in the
    // embedded client. Failing loudly beats silently starting the gold paper
    // engine under an ETH switch.
    if (QStringLiteral("cfd") != market
        || QStringLiteral("XAUUSD") != symbols)
    {
        setError(tr("This paper profile requires the embedded client "
                    "(PULSE_BUILD_QT_CLIENT); the standalone paper process "
                    "only runs trading.paper.toml."));
        return false;
    }

    // Standalone build: the externally launched paper engine owns its profile,
    // so a caller-supplied proxy is not applied here.
    Q_UNUSED(proxy);

    const QString binary = findEngineBinary();

    if (binary.isEmpty())
    {
        setError(tr("Engine binary not found. Set PULSE_ENGINE_BIN or build "
                    "apps/pulsetrader."));
        return false;
    }

    // 2. Locate trading.paper.toml. The client normally lives in a build tree
    //    beside the repository; walk up from both the client directory and the
    //    engine binary so a relocated build still finds the profile.
    const auto findPaperConfig = [](const QString& startDirectory) -> QString
    {
        QDir directory(startDirectory);

        for (int depth = 0; depth < 6; ++depth)
        {
            const QString candidate =
                directory.filePath(QStringLiteral("trading.paper.toml"));

            if (QFileInfo::exists(candidate))
            {
                return candidate;
            }

            if (!directory.cdUp())
            {
                break;
            }
        }

        return QString();
    };

    QString configPath = findPaperConfig(QCoreApplication::applicationDirPath());

    if (configPath.isEmpty())
    {
        configPath = findPaperConfig(QFileInfo(binary).absolutePath());
    }

    if (configPath.isEmpty())
    {
        setError(tr("trading.paper.toml not found; start the paper engine with "
                    "./run.sh paper."));
        return false;
    }

    // 3. The profile's relative data/log paths are resolved against its own
    //    directory, so the working directory must be the repository root.
    const QString workingDirectory = QFileInfo(configPath).absolutePath();
    const QString runtimeDir = runtimeDirectory();

    m_process = new QProcess(this);
    m_process->setProgram(binary);
    m_process->setArguments({ QStringLiteral("paper"),
                              QStringLiteral("--config"), configPath });
    m_process->setWorkingDirectory(workingDirectory);
    m_process->setStandardOutputFile(
        runtimeDir + QStringLiteral("/paper-engine.log"), QIODevice::Append);
    m_process->setStandardErrorFile(
        runtimeDir + QStringLiteral("/paper-engine.log"), QIODevice::Append);

#ifdef Q_OS_LINUX
    // Same lifetime rule as the live engine: the paper engine belongs to this
    // client and must not survive it as an orphan.
    m_process->setChildProcessModifier([]
    {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);

        if (1 == ::getppid())
        {
            ::_exit(1);
        }
    });
#endif

    connect(m_process, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus)
    {
        onProcessFinished(exitCode);
    });

    m_process->start();

    if (!m_process->waitForStarted(5000))
    {
        setError(tr("The paper engine failed to start: ")
                 + m_process->errorString());
        m_process->deleteLater();
        m_process = nullptr;
        return false;
    }

    m_port = 8082;
    m_running = true;
    m_lastError.clear();
    emit lastErrorChanged();
    emit runningChanged();
    return true;
}

void EngineLauncher::stop()
{
    // Only the launcher that started the in-process engine may stop it. A
    // paper launcher pressing Stop must not kill a live engine it never
    // launched.
    if (m_embeddedStarted && EmbeddedEngine::running())
    {
        // Join the engine thread before returning: the runtime owns SQLite
        // handles and the venue state file, and the next profile switch must
        // not overlap the previous engine's shutdown.
        EmbeddedEngine::stop();
    }
    m_embeddedStarted = false;

    if (nullptr != m_process)
    {
        if (QProcess::Running == m_process->state())
        {
            // 1. Ask politely first: the engine closes SQLite and sockets on
            //    SIGTERM. Escalate only when it ignores the request.
            m_process->terminate();

            if (!m_process->waitForFinished(5000))
            {
                m_process->kill();
                m_process->waitForFinished(2000);
            }
        }

        m_process->deleteLater();
        m_process = nullptr;
    }

    cleanupRuntimeFiles();

    if (m_running)
    {
        m_running = false;
        emit runningChanged();
    }
}

void EngineLauncher::setError(const QString& message)
{
    m_lastError = message;
    emit lastErrorChanged();
}

void EngineLauncher::onProcessFinished(int exitCode)
{
    // A normal stop() nulls m_process first, so reaching here means the engine
    // died on its own (bad config, port busy, exchange auth failure).
    if (m_running)
    {
        m_running = false;
        setError(tr("The engine exited (code %1). See the runtime log.").arg(exitCode));
        emit runningChanged();
    }
}

void EngineLauncher::cleanupRuntimeFiles()
{
    // The config carries the exchange credentials; never leave it behind.
    if (!m_configPath.isEmpty())
    {
        QFile::remove(m_configPath);
        m_configPath.clear();
    }
}

} // namespace pulse::client
