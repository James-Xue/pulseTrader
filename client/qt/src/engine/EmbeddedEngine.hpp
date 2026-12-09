#pragma once

#include <QByteArray>
#include <QString>

#include <functional>

#ifdef PULSE_EMBEDDED_CLIENT
#include "control/JsonRpcServer.hpp"

#include <nlohmann/json.hpp>

#include <string>
#endif

namespace pulse::client
{

/// Hosts the trading engine inside the Qt process (single-process client).
///
/// When the top-level build links `pulse::engine_embedded`, start() runs the
/// same engine main the headless binary uses on a worker thread, and registers
/// each ready stack's MethodRegistry with RpcClient as an in-process backend.
/// A standalone client build (no engine library) reports available() == false
/// and keeps the historical QProcess launcher path.
class EmbeddedEngine
{
public:
    /// True when this build embeds the engine.
    [[nodiscard]] static bool available();

    /// Start the engine from a generated TOML profile. Returns as soon as the
    /// worker thread is launched; the UI attaches when the ready callback
    /// registers the control ports. `paper` must agree with the profile's
    /// [paper] enabled flag (the headless `paper` subcommand rule).
    static bool start(const QString& configPath, bool paper = false);

    /// Ask the engine to stop and wait for its thread to finish.
    static void stop();

    [[nodiscard]] static bool running();

    /// Called on the GUI thread when runEmbedded() returns. A non-zero code
    /// means the engine died on its own (bad config, lock held, fatal error);
    /// the launcher turns it into the UI's error banner.
    using ExitHandler = std::function<void(int exitCode)>;
    static void setExitHandler(ExitHandler handler);

#ifdef PULSE_EMBEDDED_CLIENT
    /// Run one newline-delimited JSON-RPC request line against the stack that
    /// was published on `port`. Used by the embedded MCP server and by any
    /// in-process consumer that wants the wire shape without a socket.
    [[nodiscard]] static QByteArray dispatch(quint16 port, const QByteArray& line);

    /// Invoke one control method synchronously for the embedded MCP server.
    /// `params["stack"]` may be "sim" to target the simulated book; every
    /// other parameter is passed to the control handler unchanged.
    [[nodiscard]] static pulse::control::RpcResult
    callControl(const std::string& method, const nlohmann::json& params);
#endif
};

} // namespace pulse::client
