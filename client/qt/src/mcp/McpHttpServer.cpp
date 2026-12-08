#ifdef PULSE_EMBEDDED_CLIENT

#include "mcp/McpHttpServer.hpp"

#include "control/McpServer.hpp"
#include "engine/EmbeddedEngine.hpp"

#include <QHostAddress>
#include <QTcpSocket>

#include <string>

namespace pulse::client
{

namespace
{

constexpr int kMaxRequestBytes = 1 << 20; ///< 1 MiB, same bound as RpcClient.

QByteArray response(const QByteArray& body)
{
    QByteArray out;
    out += "HTTP/1.1 200 OK\r\n";
    out += "Content-Type: application/json\r\n";
    out += "Content-Length: ";
    out += QByteArray::number(body.size());
    out += "\r\n";
    out += "Connection: close\r\n";
    out += "\r\n";
    out += body;
    return out;
}

QByteArray methodNotAllowed()
{
    return QByteArrayLiteral(
        "HTTP/1.1 405 Method Not Allowed\r\n"
        "Allow: POST\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n");
}

} // namespace

McpHttpServer::McpHttpServer(QObject* parent)
    : QObject(parent)
{
    connect(&m_server, &QTcpServer::newConnection, this,
            &McpHttpServer::onNewConnection);
}

McpHttpServer::~McpHttpServer()
{
    close();
}

bool McpHttpServer::listen(quint16 port)
{
    return m_server.listen(QHostAddress::LocalHost, port);
}

quint16 McpHttpServer::port() const
{
    return m_server.serverPort();
}

void McpHttpServer::close()
{
    m_server.close();

    for (QTcpSocket* socket : m_buffers.keys())
    {
        socket->abort();
        socket->deleteLater();
    }
    m_buffers.clear();
}

void McpHttpServer::onNewConnection()
{
    while (m_server.hasPendingConnections())
    {
        QTcpSocket* socket = m_server.nextPendingConnection();

        if (nullptr == socket)
        {
            continue;
        }

        m_buffers.insert(socket, QByteArray());

        connect(socket, &QTcpSocket::readyRead, this, [this, socket]()
        {
            onReadyRead(socket);
        });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]()
        {
            m_buffers.remove(socket);
            socket->deleteLater();
        });
    }
}

void McpHttpServer::onReadyRead(QTcpSocket* socket)
{
    QByteArray& buffer = m_buffers[socket];
    buffer.append(socket->readAll());

    if (buffer.size() > kMaxRequestBytes)
    {
        socket->abort();
        return;
    }

    // 1. Wait for the complete header block.
    const int headerEnd = buffer.indexOf("\r\n\r\n");

    if (headerEnd < 0)
    {
        return;
    }

    // 2. Parse Content-Length. A missing length means an empty body, which an
    //    MCP POST never is.
    int contentLength = 0;
    const QByteArray head = buffer.left(headerEnd);
    const QList<QByteArray> lines = head.split('\n');

    for (const QByteArray& rawLine : lines)
    {
        const QByteArray line = rawLine.trimmed();

        if (line.toLower().startsWith("content-length:"))
        {
            contentLength = line.mid(15).trimmed().toInt();
        }
    }

    if (contentLength < 0 || contentLength > kMaxRequestBytes)
    {
        socket->abort();
        return;
    }

    const int bodyOffset = headerEnd + 4;

    if (buffer.size() < bodyOffset + contentLength)
    {
        return; // Body still arriving.
    }

    const QByteArray body = buffer.mid(bodyOffset, contentLength);
    const QByteArray requestLine = lines.isEmpty() ? QByteArray() : lines.first();
    buffer.clear();

    // 3. Only POST /mcp carries MCP messages. GET is the optional SSE
    //    down-channel; this server is request/response only, and the spec
    //    lets a client fall back to JSON replies.
    if (!requestLine.startsWith("POST "))
    {
        socket->write(methodNotAllowed());
        socket->disconnectFromHost();
        return;
    }

    handleRequest(socket, body);
}

void McpHttpServer::handleRequest(QTcpSocket* socket, const QByteArray& body)
{
    bool shouldExit = false;

    pulse::control::McpServer::Backend backend =
        [](const std::string& method, const nlohmann::json& params)
    {
        return EmbeddedEngine::callControl(method, params);
    };

    // The protocol layer (server/discover, legacy initialize, tools/list,
    // tools/call) is the same code the stdio MCP subcommand uses.
    const std::string reply =
        pulse::control::McpServer::handleLine(body.toStdString(), backend,
                                              shouldExit);

    socket->write(response(QByteArray::fromStdString(reply)));
    socket->disconnectFromHost();
}

} // namespace pulse::client

#endif // PULSE_EMBEDDED_CLIENT
