#include "engine/EngineLauncher.hpp"

#include "engine/EmbeddedEngine.hpp"
#include "pack/PackPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QStringList>
#include <QTextStream>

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
                                    const QString& simRepoRoot)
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
    const QString primarySymbol = cfdMarket ? QStringLiteral("XAUUSD")
                                            : QStringLiteral("BTC_USDT");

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

    // 4. Strategies. signal_only keeps auto_trade off for every instance: the
    //    engine streams signals and balances, and places no orders.
    out << "\n[strategy]\n"
        << "signal_only = true\n"
        << "signal_aggregator_threshold = 0.7\n"
        << "signal_cooldown_sec = 30\n";

    const auto writeInstance = [&out, &strategyMarket,
                                &primarySymbol](const char* name,
                                                double quantity,
                                                double confidence,
                                                int pollMs)
    {
        out << "\n[[strategy.instances]]\n"
            << "name = \"" << name << "\"\n"
            << "symbol = \"" << tomlString(primarySymbol) << "\"\n"
            << "market_type = \"" << tomlString(strategyMarket) << "\"\n"
            << "order_quantity = " << quantity << "\n"
            << "min_confidence = " << confidence << "\n"
            << "enabled = true\n"
            << "poll_interval_ms = " << pollMs << "\n";
    };

    writeInstance("momentum_scalper", 0.001, 0.6, 500);

    // The CFD venue has no order-book channel, and the engine's config
    // validator rejects orderbook_scalper on market_type "cfd". Keep the
    // generated monitor config valid for whichever market the profile picks.
    if (!cfdMarket)
    {
        writeInstance("orderbook_scalper", 0.001, 0.65, 200);
    }

    // 5. Control socket consumed by this client.
    out << "\n[control]\n"
        << "enabled = true\n"
        << "bindAddress = \"127.0.0.1\"\n"
        << "port = " << port << "\n";

    // 6. Trade/signal journal inside the runtime directory.
    out << "\n[sqlite]\n"
        << "enabled = true\n"
        << "dbPath = \"" << tomlString(runtimeDir) << "/trades.db\"\n"
        << "record_signals = true\n";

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
            << "maker_fee_rate = 0.0002\n"
            << "taker_fee_rate = 0.0005\n"
            << "spot_fee_rate = 0.001\n"
            << "cfd_commission_usdt_per_lot = 6.0\n"
            << "max_mark_age_ms = 5000\n"
            << "\n[sim_account.control]\n"
            << "bind_address = \"127.0.0.1\"\n"
            << "port = 8082\n"
            << "\n[sim_account.contract_volume]\n"
            << "XAUUSD = 100.0\n"
            << "\n[sim_account.price_tick]\n"
            << "XAUUSD = 0.01\n";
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

bool EngineLauncher::start(const QString& apiKey, const QString& apiSecret,
                           const QString& network, const QString& market,
                           const QString& proxy, const QString& symbols,
                           int port)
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
                    runtimeDir, repoRoot)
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
    // 1. One process per launcher. The live launcher and this one are
    //    separate objects, so the operator can run both engines at once.
    if (m_running)
    {
        setError(tr("The paper engine is already running."));
        return false;
    }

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
    if (EmbeddedEngine::running())
    {
        // Join the engine thread before returning: the runtime owns SQLite
        // handles and the venue state file, and the next profile switch must
        // not overlap the previous engine's shutdown.
        EmbeddedEngine::stop();
    }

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
