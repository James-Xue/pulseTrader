#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

class QProcess;

namespace pulse::client
{

/// Owns the engine process started by the Qt client.
///
/// Lifecycle:
/// 1. start() writes a per-run TOML config (0600) into the user runtime
///    directory, spawns `pulsetrader --config <path>` and leaves the engine
///    running until stop() or process exit.
/// 2. The config carries the exchange credentials from the unlocked vault; it
///    lives on tmpfs (/run/user/<uid>) and is deleted on stop.
/// 3. The engine runs with signal_only=true, so strategies emit signals but
///    never place orders. The client is a monitor.
///
/// Thread affinity: GUI thread only. QProcess delivers readyRead/finished on
/// the thread that created it.
class EngineLauncher : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(int port READ port NOTIFY runningChanged)
    /// True when the engine runs inside this process (P2+ client). Paper mode
    /// then starts an in-process paper engine instead of expecting an
    /// externally launched 8082 process.
    Q_PROPERTY(bool embedded READ embedded CONSTANT)

public:
    explicit EngineLauncher(QObject* parent = nullptr);
    ~EngineLauncher() override;

    /// Write the config and spawn the engine. Returns false with lastError()
    /// set when the engine binary cannot be found or the process fails to
    /// start. `proxy` may be empty.
    Q_INVOKABLE bool start(const QString& apiKey, const QString& apiSecret,
                           const QString& network, const QString& market,
                           const QString& proxy, const QString& symbols,
                           int port,
                           const QVariantList& followAccounts = {});

    /// Start the SIMULATED engine. In a standalone build it spawns
    /// `pulsetrader paper --config trading.paper.toml`; in an embedded build
    /// it generates a credential-free paper profile and runs it in-process on
    /// 8082. No credentials are written or needed (paper forbids them).
    Q_INVOKABLE bool startPaper();

    /// Start the in-process paper engine with the profile's proxy (embedded
    /// builds only; a standalone build falls back to startPaper()). Needed
    /// because the paper profile carries no credentials but still reaches the
    /// public market-data feeds through the operator's proxy.
    Q_INVOKABLE bool startPaperWithProxy(const QString& proxy);

    /// Start the in-process ETH paper engine: the same full engine, configured
    /// for ETH_USDT futures with the five built-in ETH strategies and a
    /// 100 USDT ledger. Used by the one-click weekend ETH mode; the gold
    /// paper profile is untouched.
    Q_INVOKABLE bool startEthPaperWithProxy(const QString& proxy);

    /// Terminate the engine (SIGTERM, then SIGKILL after five seconds) and
    /// delete the runtime config that contains the credentials. In an embedded
    /// build only the launcher that started the engine stops it.
    Q_INVOKABLE void stop();

    [[nodiscard]] bool running() const { return m_running; }
    [[nodiscard]] QString lastError() const { return m_lastError; }
    [[nodiscard]] int port() const { return m_port; }
    [[nodiscard]] bool embedded() const;

    /// Build the engine TOML for a profile. Exposed as a static function so
    /// the unit test can assert on it without spawning a process.
    [[nodiscard]] static QString buildConfig(const QString& apiKey,
                                             const QString& apiSecret,
                                             const QString& network,
                                             const QString& market,
                                             const QString& proxy,
                                             const QString& symbols,
                                             int port,
                                             const QString& runtimeDir,
                                             const QString& simRepoRoot = QString(),
                                             const QVariantList& followAccounts = {});

    /// Build a credential-free paper profile for the in-process engine:
    /// [paper] enabled, control port 8082, repo-root data paths, no [gt].
    /// Static so the unit test can assert the TOML without starting anything.
    [[nodiscard]] static QString buildPaperConfig(
        const QString& proxy, const QString& repoRoot,
        const QString& market = QStringLiteral("cfd"),
        const QString& symbols = QStringLiteral("XAUUSD"));

    /// Build the real-account ETH trading profile used by the ETH mode: the
    /// five ETH strategies auto-trade on the live futures account with 200x
    /// cross and post-only execution, [execution] futures wiring, and no
    /// [gt]/[sim_account] — the gold stack stays stopped.
    [[nodiscard]] static QString buildMonitorConfig(
        const QString& apiKey, const QString& apiSecret,
        const QString& network, const QString& proxy,
        int port, const QString& runtimeDir,
        const QString& repoRoot = QString());

    /// Start the ETH LIVE trading engine as an external process.
    ///
    /// The client's single in-process engine slot is occupied by the paper
    /// engine, so this always spawns the standalone `pulsetrader` binary. It
    /// owns data/engine.lock and the control port (8081), exactly like a
    /// normal live engine, and trades the ETH pack against the real account
    /// (2026-12-12 operator decision). The gold team/sim stack stays stopped.
    Q_INVOKABLE bool startEthMonitor(const QString& apiKey,
                                     const QString& apiSecret,
                                     const QString& network,
                                     const QString& proxy,
                                     int port = 8081);

    /// Locate the engine binary: PULSE_ENGINE_BIN, then the build trees next
    /// to the client, then PATH. Empty when nothing executable was found.
    [[nodiscard]] static QString findEngineBinary();

signals:
    void runningChanged();
    void lastErrorChanged();

private:
    /// Shared implementation for the paper starters: writes a credential-free
    /// profile for `market`/`symbols` and runs it in-process.
    bool startPaperEngine(const QString& proxy, const QString& market,
                          const QString& symbols, const QString& configName);

    void setError(const QString& message);
    void onProcessFinished(int exitCode);
    void cleanupRuntimeFiles();

    QProcess* m_process = nullptr;
    QString m_configPath;
    bool m_running = false;
    /// True when this launcher started EmbeddedEngine; the stop() guard keeps
    /// the paper launcher from stopping a live engine it did not start.
    bool m_embeddedStarted = false;
    int m_port = 8081;
    QString m_lastError;
};

} // namespace pulse::client
