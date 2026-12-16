#include "engine/EmbeddedEngine.hpp"

#ifdef PULSE_EMBEDDED_CLIENT

#include "embedded_api.hpp"
#include "rpc/RpcClient.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QMetaObject>

#include <QHash>
#include <QMutex>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace pulse::client
{

namespace
{

std::jthread g_thread;
std::atomic<bool> g_running{ false };
/// Cleared before requestStop(): a dispatcher that races the engine shutdown
/// returns a JSON-RPC error instead of touching freed services.
std::shared_ptr<std::atomic<bool>> g_alive;

/// Registries published by the engine thread. Guarded because the MCP HTTP
/// server and the UI's local dispatchers call them from different threads.
std::mutex g_registryMutex;
QHash<quint16, const pulse::control::MethodRegistry*> g_registries;
quint16 g_livePort = 0;
quint16 g_simPort = 0;

/// GUI-thread callback for an engine that exits on its own.
EmbeddedEngine::ExitHandler g_exitHandler;

QByteArray engineStoppedReply()
{
    return QByteArrayLiteral(
        "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":"
        "{\"code\":-32603,\"message\":\"engine stopped\"}}");
}

} // namespace

bool EmbeddedEngine::available()
{
    return true;
}

bool EmbeddedEngine::running()
{
    return g_running.load(std::memory_order_acquire);
}

void EmbeddedEngine::setExitHandler(ExitHandler handler)
{
    g_exitHandler = std::move(handler);
}

bool EmbeddedEngine::start(const QString& configPath, bool paper)
{
    if (g_running.load(std::memory_order_acquire))
    {
        return false;
    }

    RpcClient::setEmbeddedMode(true);

    const std::string path = configPath.toStdString();
    g_alive = std::make_shared<std::atomic<bool>>(true);
    g_running.store(true, std::memory_order_release);

    g_thread = std::jthread([path, paper]()
    {
        const auto alive = g_alive;

        // Called on the engine thread when a stack is ready. The registry is
        // owned by runEmbedded()'s stack frame and lives until that function
        // returns; `alive` gates the window between shutdown and teardown.
        auto ready = [alive](const pulse::engine::EmbeddedStack& stack)
        {
            const quint16 port = stack.port;
            const auto* registry = stack.registry;

            {
                std::lock_guard<std::mutex> lock(g_registryMutex);
                g_registries.insert(port, registry);

                if (stack.simulated)
                {
                    g_simPort = port;
                }
                else if (stack.primary)
                {
                    // Only the primary live stack owns the "live" slot;
                    // follower [[real_accounts]] stacks are registered by
                    // port but must not replace it.
                    g_livePort = port;
                }
            }

            // Route every local call through the locked dispatcher: it
            // re-checks liveness and reads g_registries under g_registryMutex.
            // Capturing the raw registry here let an in-flight call outlive
            // the engine's stack frame and dereference a destroyed registry
            // during a live→paper switch (2026-12-12 segfault).
            auto dispatcher = [port](const QByteArray& line) -> QByteArray
            {
                return EmbeddedEngine::dispatch(port, line);
            };

            QCoreApplication* app = QCoreApplication::instance();
            if (nullptr == app)
            {
                return;
            }

            QMetaObject::invokeMethod(app, [port, dispatcher]()
            {
                RpcClient::setLocalDispatcher(port, dispatcher);
            }, Qt::QueuedConnection);
        };

        // The engine calls this on its own thread while its registry frames
        // are still alive. Flip liveness first (new dispatches short-circuit),
        // then take the dispatch mutex: that waits for calls already inside
        // EmbeddedEngine::dispatch() and guarantees none can obtain a registry
        // pointer once the engine unwinds.
        auto stopping = [alive]()
        {
            alive->store(false, std::memory_order_release);

            std::lock_guard<std::mutex> lock(g_registryMutex);
            g_registries.clear();
            g_livePort = 0;
            g_simPort = 0;
        };

        const int exitCode =
            pulse::engine::runEmbedded(path, ready, stopping, paper);

        alive->store(false, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(g_registryMutex);
            g_registries.clear();
            g_livePort = 0;
            g_simPort = 0;
        }

        g_running.store(false, std::memory_order_release);

        QCoreApplication* app = QCoreApplication::instance();
        if (nullptr != app)
        {
            QMetaObject::invokeMethod(app, [exitCode]()
            {
                RpcClient::clearLocalDispatchers();

                if (g_exitHandler)
                {
                    g_exitHandler(exitCode);
                }
            }, Qt::QueuedConnection);
        }
    });

    return true;
}

void EmbeddedEngine::stop()
{
    if (!g_thread.joinable())
    {
        g_running.store(false, std::memory_order_release);
        return;
    }

    if (g_alive)
    {
        g_alive->store(false, std::memory_order_release);
    }

    pulse::engine::requestStop();
    g_thread.join();
    g_running.store(false, std::memory_order_release);
}

QByteArray EmbeddedEngine::dispatch(quint16 port, const QByteArray& line)
{
    if (!g_alive || !g_alive->load(std::memory_order_acquire))
    {
        return engineStoppedReply();
    }

    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto it = g_registries.constFind(port);

    if (g_registries.cend() == it)
    {
        return engineStoppedReply();
    }

    return QByteArray::fromStdString(
        pulse::control::JsonRpcServer::dispatchLine(line.toStdString(),
                                                    *it.value()));
}

pulse::control::RpcResult
EmbeddedEngine::callControl(const std::string& method,
                            const nlohmann::json& params)
{
    if (!g_alive || !g_alive->load(std::memory_order_acquire))
    {
        return pulse::PulseError{ pulse::ErrorCode::ControlEngineUnreachable,
                                  "embedded engine is not running" };
    }

    bool simulated = false;

    if (params.is_object() && params.contains("stack")
        && params["stack"].is_string())
    {
        simulated = ("sim" == params["stack"].get<std::string>());
    }

    std::lock_guard<std::mutex> lock(g_registryMutex);
    const quint16 port = simulated ? g_simPort : g_livePort;
    const auto it = g_registries.constFind(port);

    if (g_registries.cend() == it)
    {
        return pulse::PulseError{ pulse::ErrorCode::ControlEngineUnreachable,
                                  "no embedded stack is ready" };
    }

    const auto handler = it.value()->find(method);

    if (it.value()->end() == handler)
    {
        return pulse::PulseError{ pulse::ErrorCode::ControlMethodNotFound,
                                  "method not found: " + method };
    }

    try
    {
        return handler->second(params);
    }
    catch (const std::exception& exception)
    {
        return pulse::PulseError{ pulse::ErrorCode::ControlProtocolError,
                                  exception.what() };
    }
}

} // namespace pulse::client

#else // !PULSE_EMBEDDED_CLIENT

namespace pulse::client
{

bool EmbeddedEngine::available()
{
    return false;
}

bool EmbeddedEngine::running()
{
    return false;
}

bool EmbeddedEngine::start(const QString& /*configPath*/, bool /*paper*/)
{
    return false;
}

void EmbeddedEngine::stop()
{
}

void EmbeddedEngine::setExitHandler(ExitHandler /*handler*/)
{
    // A standalone client build never runs an in-process engine, so there is
    // no exit to report. The definition exists so EngineLauncher links in
    // both builds.
}

} // namespace pulse::client

#endif // PULSE_EMBEDDED_CLIENT
