#pragma once

#ifdef PULSE_EMBEDDED_CLIENT

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QTcpServer>

class QTcpSocket;

namespace pulse::client
{

/// Embedded MCP server, Streamable HTTP transport (POST /mcp).
///
/// The MCP protocol layer is pulse::control::McpServer — the same code the
/// headless `mcp` subcommand runs over stdio — so this class only does HTTP
/// framing and routes tools/call into the in-process engine registry.
///
/// One JSON-RPC message per POST; the reply is application/json and the
/// connection closes afterwards. The listener binds loopback only.
class McpHttpServer : public QObject
{
    Q_OBJECT

public:
    explicit McpHttpServer(QObject* parent = nullptr);
    ~McpHttpServer() override;

    /// Bind 127.0.0.1:<port>. Returns false when the port is taken.
    bool listen(quint16 port);

    [[nodiscard]] quint16 port() const;
    void close();

private:
    void onNewConnection();
    void onReadyRead(QTcpSocket* socket);
    void handleRequest(QTcpSocket* socket, const QByteArray& body);

    QTcpServer m_server;
    QHash<QTcpSocket*, QByteArray> m_buffers;
};

} // namespace pulse::client

#endif // PULSE_EMBEDDED_CLIENT
