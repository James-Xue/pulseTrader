#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <functional>

#include "rpc/RpcError.hpp"

class QTcpSocket;

namespace pulse::client
{

/// One control-socket connection speaking newline-delimited JSON-RPC 2.0.
///
/// Thread affinity: lives on the GUI thread and never blocks. Every socket
/// operation is asynchronous; call() only writes and arms a timer.
///
/// Protocol facts this class depends on (verified against src/control/):
/// 1. The server writes exactly one compact JSON object followed by '\n'.
/// 2. It echoes the request id verbatim, including a non-numeric id.
/// 3. It never pushes unsolicited messages, so an unknown id is a desync.
/// 4. The server has no frame limit, so the client enforces its own.
class RpcClient : public QObject
{
    Q_OBJECT

public:
    /// Connection lifecycle as seen by the UI.
    enum class State
    {
        Disconnected,   ///< No socket, or a reconnect is pending.
        Connecting,     ///< TCP connect (and TLS handshake) in progress.
        Authenticating, ///< Token handshake sent, waiting for the verdict.
        Ready,          ///< Connected and able to carry calls.
    };
    Q_ENUM(State)

    explicit RpcClient(QString name, QObject* parent = nullptr);
    ~RpcClient() override;

    /// Configure the endpoint. A state change while connected forces a reconnect.
    void setEndpoint(const QString& host, quint16 port, bool tls);

    /// Store the bearer token. The auth handshake itself lands in M-Q4; until
    /// then the token is unused and never written to the socket.
    void setToken(const QString& token);

    /// Offset the request-id space. Each connection numbers its own requests
    /// from 1, so a caller that routes replies through one shared table must
    /// give every RpcClient a disjoint range or the ids collide.
    void setIdBase(qint64 base);

    /// Start connecting and keep reconnecting until disconnectFromEngine().
    void connectToEngine();

    /// Stop reconnecting and close the socket now.
    void disconnectFromEngine();

    // -- In-process transport (single-process client) ----------------------
    //
    // When the client hosts the engine, the UI must not open a socket. A
    // dispatcher takes the same newline-delimited JSON-RPC request line the
    // socket would carry, runs it against the engine's MethodRegistry, and
    // returns the same reply line. Replies are delivered through the normal
    // callSucceeded/callFailed signals, asynchronously, so EngineController
    // needs no special case.
    using LocalDispatcher = std::function<QByteArray(const QByteArray& requestLine)>;

    /// Put the client into embedded mode: connectToEngine() waits for a
    /// dispatcher for the requested port instead of dialing a socket.
    static void setEmbeddedMode(bool enabled);

    /// Opt this ONE client out of the process-wide embedded transport.
    ///
    /// The ETH weekend mode hosts the paper engine in-process (local
    /// dispatchers) while its LIVE monitor is a separate process on 8081; the
    /// secondary controller must therefore dial a real socket even though the
    /// primary is embedded. Default false (follow the process mode).
    void setForceSocketTransport(bool enabled);

    /// Register (or replace) the in-process backend for one control port.
    /// Safe to call from the GUI thread only; the engine's ready callback
    /// must marshal here before calling it.
    static void setLocalDispatcher(quint16 port, LocalDispatcher dispatcher);

    /// Drop every in-process backend. In-flight calls complete against the
    /// dispatcher they captured; new calls fail with "not connected".
    static void clearLocalDispatchers();

    /// Send one request. Returns the request id; the reply arrives through
    /// callSucceeded() or callFailed(). The timeout is per call, in ms.
    [[nodiscard]] qint64 call(const QString& method, const QJsonObject& params,
                              int timeoutMs);

    [[nodiscard]] State state() const
    {
        return m_state;
    }

    [[nodiscard]] QString name() const
    {
        return m_name;
    }

signals:
    void stateChanged(pulse::client::RpcClient::State state);

    /// Success carrying a JSON object. The engine's read-only methods return
    /// objects; `list_strategies` is the documented exception and arrives
    /// through callSucceededArray() instead. Exactly one of the two signals is
    /// emitted per successful call.
    void callSucceeded(qint64 id, const QJsonObject& result);

    /// Success carrying a top-level JSON array. Without this path
    /// QJsonValue::toObject() would silently turn the array into an empty
    /// object, so a caller would see a successful call with no rows.
    void callSucceededArray(qint64 id, const QJsonArray& result);

    void callFailed(qint64 id, const pulse::client::RpcError& error);

    /// The engine rejected the configured token. Retrying is pointless, so the
    /// client stops reconnecting until connectToEngine() is called again.
    void authenticationFailed(const QString& message);

private:
    /// Per-request bookkeeping: the method name for diagnostics and the timer
    /// that turns a missing reply into a Timeout error.
    struct Pending
    {
        QString method;
        QTimer* timer = nullptr;
    };

    static constexpr int kMaxFrameBytes = 1 << 20; ///< 1 MiB per line.
    /// Reconnect backoff. The control socket is local, so retries are cheap;
    /// a long cap only delays attaching after the engine's ~10 s boot (the
    /// launcher spawns it, then the first attempts are refused until the
    /// socket binds). 250 ms doubling to 2 s keeps the attach within one
    /// retry of the bind instead of one 8–30 s backoff step.
    static constexpr int kMaxBackoffMs = 2000;

    void setState(State state);
    void handleLocalReply(qint64 id, const QByteArray& payload);
    void failAll(const RpcError& error);
    void onReadyRead();
    void onConnected();
    void onDisconnected();
    void handleLine(const QByteArray& line);
    void handleReply(const QJsonObject& reply);
    void scheduleReconnect();
    void clearPending(qint64 id);

    QString m_name;
    QString m_host = QStringLiteral("127.0.0.1");
    quint16 m_port = 8081;
    bool m_tls = false;
    QString m_token;

    QTcpSocket* m_socket = nullptr;
    QByteArray m_buffer;
    QHash<qint64, Pending> m_pending;
    qint64 m_nextId = 1;
    qint64 m_authId = -1; ///< Request id of the in-flight auth handshake.

    State m_state = State::Disconnected;
    bool m_wantConnected = false;
    bool m_local = false; ///< Using the in-process dispatcher, not a socket.
    /// Dial a real socket even when the process is in embedded mode (the
    /// external ETH LIVE monitor). Always false for the primary controller.
    bool m_forceSocket = false;
    int m_backoffMs = 250;
    QTimer m_reconnectTimer;

    static bool s_embeddedMode;
    static QHash<quint16, LocalDispatcher> s_localDispatchers;
    /// Every live RpcClient, so a dispatcher registered after the controllers
    /// started connecting can flip them to Ready without a polling race.
    static QList<QPointer<RpcClient>> s_instances;
};

} // namespace pulse::client

Q_DECLARE_METATYPE(pulse::client::RpcError)
