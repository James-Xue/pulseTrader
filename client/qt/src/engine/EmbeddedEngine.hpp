#pragma once

#include <QString>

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
    /// registers the control ports.
    static bool start(const QString& configPath);

    /// Ask the engine to stop and wait for its thread to finish.
    static void stop();

    [[nodiscard]] static bool running();
};

} // namespace pulse::client
