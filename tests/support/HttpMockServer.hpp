#pragma once
// HttpMockServer.hpp — tiny loopback HTTP/1.1 mock for unit tests.
//
// GateRestClient talks real HTTP through libcurl. Tests that exercise the
// live CFD REST paths (close fill lookup, quick-fill history fallback) point
// ExchangeConfig::restBaseUrl at this server instead of Gate.io, so the
// request signing, JSON parsing and EngineServices/OrderTracker wiring are
// all covered without any external network or credentials.
//
// Single-threaded io_context: requests are served one at a time in arrival
// order. By default every response closes the connection (Connection: close);
// setKeepAlive(true) keeps the socket open for follow-up requests so tests can
// verify GateRestClient's persistent-handle connection reuse.

#if !defined(ASIO_STANDALONE)
#define ASIO_STANDALONE
#endif

#include <asio.hpp>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pulse::test
{

struct HttpMockRequest
{
    std::string method;
    std::string target; ///< Raw request target (path + optional query).
    std::string path;   ///< Target before '?'.
    std::string query;  ///< Target after '?' (empty when absent).
    std::string body;
};

struct HttpMockResponse
{
    int status = 200;
    std::string body = "{}";
};

class HttpMockServer
{
  public:
    using Handler = std::function<HttpMockResponse(const HttpMockRequest &)>;

    HttpMockServer()
    {
        asio::error_code ec;
        m_acceptor.open(asio::ip::tcp::v4(), ec);
        m_acceptor.set_option(asio::socket_base::reuse_address(true), ec);
        m_acceptor.bind(asio::ip::tcp::endpoint(
            asio::ip::make_address("127.0.0.1"), 0), ec);
        m_acceptor.listen(asio::socket_base::max_listen_connections, ec);
        m_port = m_acceptor.local_endpoint().port();
        startAccept();
        m_thread = std::thread([this] { m_io.run(); });
    }

    ~HttpMockServer() { stop(); }

    HttpMockServer(const HttpMockServer &) = delete;
    HttpMockServer &operator=(const HttpMockServer &) = delete;

    [[nodiscard]] std::uint16_t port() const { return m_port; }

    [[nodiscard]] std::string baseUrl() const
    {
        return "http://127.0.0.1:" + std::to_string(m_port);
    }

    void setHandler(Handler handler)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_handler = std::move(handler);
    }

    [[nodiscard]] std::vector<HttpMockRequest> requests() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_requests;
    }

    void clearRequests()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_requests.clear();
    }

    /// Keep accepted sockets open for follow-up HTTP/1.1 requests. The default
    /// (false) preserves the historical one-request-per-connection fixtures.
    void setKeepAlive(bool enabled)
    {
        m_keepAlive.store(enabled, std::memory_order_relaxed);
    }

    /// Number of TCP connections accepted so far (for reuse assertions).
    [[nodiscard]] int acceptedConnections() const
    {
        return m_accepted.load(std::memory_order_relaxed);
    }

  private:
    void startAccept()
    {
        auto socket = std::make_shared<asio::ip::tcp::socket>(m_io);
        m_acceptor.async_accept(*socket,
            [this, socket](asio::error_code ec)
            {
                if (ec)
                {
                    return; // Stopping: accept was cancelled/closed.
                }
                m_accepted.fetch_add(1, std::memory_order_relaxed);
                // One worker per connection so a keep-alive socket waiting
                // for its next request does not block accepting a new
                // connection (needed to observe FRESH_CONNECT on POSTs).
                {
                    std::lock_guard<std::mutex> lock(m_workersMutex);
                    m_workers.emplace_back(
                        [this, socket]() { serveOne(*socket); });
                }
                startAccept();
            });
    }

    /// Read one HTTP request from `socket`, answer it, and close — or loop on
    /// the same socket when keep-alive is enabled. Runs on the io thread;
    /// libcurl sends requests synchronously and waits.
    void serveOne(asio::ip::tcp::socket &socket)
    {
        const bool keep_alive = m_keepAlive.load(std::memory_order_relaxed);
        for (;;)
        {
            asio::error_code ec;
            std::string raw;
            char buf[4096];

            // 1. Read headers up to the blank line.
            std::size_t header_end = std::string::npos;
            while (std::string::npos == (header_end = raw.find("\r\n\r\n")))
            {
                const std::size_t n =
                    socket.read_some(asio::buffer(buf), ec);
                if (ec || 0 == n)
                {
                    socket.close(ec);
                    return;
                }
                raw.append(buf, n);
            }

            HttpMockRequest req;
            const std::string head = raw.substr(0, header_end);
            const std::size_t line_end = head.find("\r\n");
            const std::string request_line =
                head.substr(0, std::string::npos == line_end ? head.size()
                                                             : line_end);
            {
                const std::size_t sp1 = request_line.find(' ');
                const std::size_t sp2 = request_line.find(' ', sp1 + 1);
                if (std::string::npos != sp1)
                {
                    req.method = request_line.substr(0, sp1);
                }
                if (std::string::npos != sp2 && std::string::npos != sp1)
                {
                    req.target =
                        request_line.substr(sp1 + 1, sp2 - sp1 - 1);
                }
            }
            const std::size_t qpos = req.target.find('?');
            if (std::string::npos == qpos)
            {
                req.path = req.target;
            }
            else
            {
                req.path = req.target.substr(0, qpos);
                req.query = req.target.substr(qpos + 1);
            }

            // 2. Content-Length (case-insensitive header name).
            std::size_t content_length = 0;
            {
                std::string lower;
                lower.reserve(head.size());
                for (const char ch : head)
                {
                    lower.push_back(static_cast<char>(
                        std::tolower(static_cast<unsigned char>(ch))));
                }
                const std::size_t at = lower.find("\r\ncontent-length:");
                if (std::string::npos != at)
                {
                    const std::size_t val_at = at + 17;
                    const std::size_t val_end = lower.find("\r\n", val_at);
                    const std::string val = head.substr(
                        val_at,
                        std::string::npos == val_end ? std::string::npos
                                                     : val_end - val_at);
                    content_length = static_cast<std::size_t>(
                        std::strtoull(val.c_str(), nullptr, 10));
                }
            }

            // 3. Read the rest of the body.
            std::string body = raw.substr(header_end + 4);
            while (body.size() < content_length)
            {
                const std::size_t n =
                    socket.read_some(asio::buffer(buf), ec);
                if (ec || 0 == n)
                {
                    break;
                }
                body.append(buf, n);
            }
            if (body.size() > content_length)
            {
                body.resize(content_length);
            }
            req.body = std::move(body);

            // 4. Invoke the scripted handler under the lock and answer.
            HttpMockResponse resp;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_requests.push_back(req);
                if (m_handler)
                {
                    resp = m_handler(req);
                }
            }
            const char *reason = "OK";
            if (404 == resp.status)
            {
                reason = "Not Found";
            }
            else if (500 == resp.status)
            {
                reason = "Internal Server Error";
            }
            else if (400 == resp.status)
            {
                reason = "Bad Request";
            }
            std::string out = "HTTP/1.1 " + std::to_string(resp.status) + " "
                + reason
                + "\r\nContent-Type: application/json\r\nContent-Length: "
                + std::to_string(resp.body.size())
                + (keep_alive ? "\r\nConnection: keep-alive\r\n\r\n"
                              : "\r\nConnection: close\r\n\r\n")
                + resp.body;
            asio::write(socket, asio::buffer(out), ec);
            if (!keep_alive)
            {
                socket.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                socket.close(ec);
                return;
            }
        }
    }

    void stop()
    {
        bool expected = false;
        if (!m_stopped.compare_exchange_strong(expected, true))
        {
            return;
        }
        // Closing the acceptor from the io thread cancels the pending
        // async_accept; with no remaining work io_context::run() returns.
        asio::post(m_io,
            [this]
            {
                asio::error_code ec;
                m_acceptor.cancel(ec);
                m_acceptor.close(ec);
            });
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        // Clients are destroyed before the server in these tests (keep-alive
        // workers then see EOF and exit); join them after the accept loop is
        // closed so no new worker can be appended.
        std::lock_guard<std::mutex> lock(m_workersMutex);
        for (std::thread &worker : m_workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        m_workers.clear();
    }

    asio::io_context m_io;
    asio::ip::tcp::acceptor m_acceptor{ m_io };
    std::uint16_t m_port{ 0 };
    std::thread m_thread;
    std::mutex m_workersMutex;
    std::vector<std::thread> m_workers;
    std::atomic<bool> m_stopped{ false };
    std::atomic<bool> m_keepAlive{ false };
    std::atomic<int> m_accepted{ 0 };
    mutable std::mutex m_mutex;
    Handler m_handler;
    std::vector<HttpMockRequest> m_requests;
};

} // namespace pulse::test
