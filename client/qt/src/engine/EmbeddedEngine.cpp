#include "engine/EmbeddedEngine.hpp"

#ifdef PULSE_EMBEDDED_CLIENT

#include "embedded_api.hpp"
#include "rpc/RpcClient.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QMetaObject>

#include <atomic>
#include <memory>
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

bool EmbeddedEngine::start(const QString& configPath)
{
    if (g_running.load(std::memory_order_acquire))
    {
        return false;
    }

    RpcClient::setEmbeddedMode(true);

    const std::string path = configPath.toStdString();
    g_alive = std::make_shared<std::atomic<bool>>(true);
    g_running.store(true, std::memory_order_release);

    g_thread = std::jthread([path]()
    {
        const auto alive = g_alive;

        // Called on the engine thread when a stack is ready. The registry is
        // owned by runEmbedded()'s stack frame and lives until that function
        // returns; `alive` gates the window between shutdown and teardown.
        auto ready = [alive](const pulse::engine::EmbeddedStack& stack)
        {
            const quint16 port = stack.port;
            const auto* registry = stack.registry;

            auto dispatcher = [alive, registry](const QByteArray& line) -> QByteArray
            {
                if (!alive->load(std::memory_order_acquire) || nullptr == registry)
                {
                    return engineStoppedReply();
                }

                const std::string reply =
                    pulse::control::JsonRpcServer::dispatchLine(
                        line.toStdString(), *registry);
                return QByteArray::fromStdString(reply);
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

        pulse::engine::runEmbedded(path, ready);

        alive->store(false, std::memory_order_release);
        g_running.store(false, std::memory_order_release);

        QCoreApplication* app = QCoreApplication::instance();
        if (nullptr != app)
        {
            QMetaObject::invokeMethod(app, []()
            {
                RpcClient::clearLocalDispatchers();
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

bool EmbeddedEngine::start(const QString& /*configPath*/)
{
    return false;
}

void EmbeddedEngine::stop()
{
}

} // namespace pulse::client

#endif // PULSE_EMBEDDED_CLIENT
