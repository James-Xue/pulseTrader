#pragma once
// H2cMockServer.hpp — tiny cleartext HTTP/2 (h2c, prior knowledge) mock server.
//
// Reproduces the production stale-proxy-tunnel failure: once libcurl
// negotiates HTTP/2, a timed-out stream leaves the underlying connection in
// its cache, so retries keep reusing the same blackholed connection instead
// of opening a fresh one. The default HttpMockServer speaks HTTP/1.1, which
// libcurl already discards after a timeout, so it cannot reproduce that path.
//
// The mock answers the first HEADERS stream on connection #1 normally, then
// stalls every later stream on that connection without sending any bytes.
// Later connections are served normally. Only enough HTTP/2 framing/HPACK
// (indexed :status 200) is implemented for these GET tests.

#if !defined(ASIO_STANDALONE)
#define ASIO_STANDALONE
#endif

#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pulse::test
{

class H2cMockServer
{
  public:
    H2cMockServer()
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

    ~H2cMockServer() { stop(); }

    H2cMockServer(const H2cMockServer &) = delete;
    H2cMockServer &operator=(const H2cMockServer &) = delete;

    [[nodiscard]] std::uint16_t port() const { return m_port; }

    [[nodiscard]] std::string baseUrl() const
    {
        return "http://127.0.0.1:" + std::to_string(m_port);
    }

    /// After the first response on connection #1, read and ignore further
    /// streams on that connection forever (blackholed keep-alive tunnel).
    void setStallAfterFirstResponseOnFirstConnection(bool enabled)
    {
        m_stallFirst.store(enabled, std::memory_order_relaxed);
    }

    /// Number of TCP connections accepted so far.
    [[nodiscard]] int acceptedConnections() const
    {
        return m_accepted.load(std::memory_order_relaxed);
    }

    /// Number of HEADERS streams received (one per request).
    [[nodiscard]] int requestsSeen() const
    {
        return m_requests.load(std::memory_order_relaxed);
    }

  private:
    static std::string frame(
        std::uint8_t type,
        std::uint8_t flags,
        std::uint32_t stream_id,
        const std::string &payload = {})
    {
        std::string out;
        out.reserve(9 + payload.size());
        const auto len = static_cast<std::uint32_t>(payload.size());
        out.push_back(static_cast<char>((len >> 16) & 0xFFu));
        out.push_back(static_cast<char>((len >> 8) & 0xFFu));
        out.push_back(static_cast<char>(len & 0xFFu));
        out.push_back(static_cast<char>(type));
        out.push_back(static_cast<char>(flags));
        out.push_back(static_cast<char>((stream_id >> 24) & 0x7Fu));
        out.push_back(static_cast<char>((stream_id >> 16) & 0xFFu));
        out.push_back(static_cast<char>((stream_id >> 8) & 0xFFu));
        out.push_back(static_cast<char>(stream_id & 0xFFu));
        out += payload;
        return out;
    }

    static bool readExact(
        asio::ip::tcp::socket &socket, void *data, std::size_t size)
    {
        asio::error_code ec;
        std::size_t done = 0;
        auto *bytes = static_cast<char *>(data);
        while (done < size)
        {
            const std::size_t n =
                socket.read_some(asio::buffer(bytes + done, size - done), ec);
            if (ec || 0 == n)
            {
                return false;
            }
            done += n;
        }
        return true;
    }

    void startAccept()
    {
        auto socket = std::make_shared<asio::ip::tcp::socket>(m_io);
        m_acceptor.async_accept(*socket,
            [this, socket](asio::error_code ec)
            {
                if (ec)
                {
                    return;
                }
                const int connection_id =
                    m_accepted.fetch_add(1, std::memory_order_relaxed) + 1;
                {
                    std::lock_guard<std::mutex> lock(m_workersMutex);
                    m_workers.emplace_back(
                        [this, socket, connection_id]()
                        { serve(*socket, connection_id); });
                }
                startAccept();
            });
    }

    void serve(asio::ip::tcp::socket &socket, int connection_id)
    {
        asio::error_code ec;
        // 1. HTTP/2 client connection preface: 24 octets.
        char preface[24];
        if (!readExact(socket, preface, sizeof(preface)))
        {
            socket.close(ec);
            return;
        }
        asio::write(socket, asio::buffer(frame(0x4, 0x0, 0)), ec);
        if (ec)
        {
            socket.close(ec);
            return;
        }

        int served = 0;
        for (;;)
        {
            // 2. Frame header: 24-bit length, 8-bit type, 8-bit flags, 31-bit
            //    stream id.
            char header[9];
            if (!readExact(socket, header, sizeof(header)))
            {
                break;
            }
            const auto length = (static_cast<std::uint32_t>(
                                     static_cast<unsigned char>(header[0]))
                                 << 16)
                | (static_cast<std::uint32_t>(
                       static_cast<unsigned char>(header[1]))
                   << 8)
                | static_cast<std::uint32_t>(
                    static_cast<unsigned char>(header[2]));
            const auto type = static_cast<std::uint8_t>(header[3]);
            const auto flags = static_cast<std::uint8_t>(header[4]);
            const auto stream_id =
                ((static_cast<std::uint32_t>(
                      static_cast<unsigned char>(header[5]))
                  & 0x7Fu)
                 << 24)
                | (static_cast<std::uint32_t>(
                       static_cast<unsigned char>(header[6]))
                   << 16)
                | (static_cast<std::uint32_t>(
                       static_cast<unsigned char>(header[7]))
                   << 8)
                | static_cast<std::uint32_t>(
                    static_cast<unsigned char>(header[8]));
            std::string payload(length, '\0');
            if (length > 0 && !readExact(socket, payload.data(), length))
            {
                break;
            }

            // 3. Acknowledge the client's initial SETTINGS; ignore the rest.
            if (0x4 == type && 0 == (flags & 0x1))
            {
                asio::write(socket, asio::buffer(frame(0x4, 0x1, 0)), ec);
                if (ec)
                {
                    break;
                }
                continue;
            }
            if (0x1 != type)
            {
                continue; // HEADERS carries our GET requests.
            }

            m_requests.fetch_add(1, std::memory_order_relaxed);
            const bool stall =
                m_stallFirst.load(std::memory_order_relaxed)
                && 1 == connection_id && served >= 1;
            ++served;
            if (stall)
            {
                while (!m_stopped.load(std::memory_order_relaxed))
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(5));
                }
                socket.close(ec);
                return;
            }
            // 4. Minimal HPACK response: indexed :status 200, then JSON body.
            const std::string status(1, static_cast<char>(0x88));
            asio::write(socket,
                asio::buffer(frame(0x1, 0x4, stream_id, status)), ec);
            if (ec)
            {
                break;
            }
            const std::string body = R"({"data":{}})";
            asio::write(socket,
                asio::buffer(frame(0x0, 0x1, stream_id, body)), ec);
            if (ec)
            {
                break;
            }
        }
        socket.close(ec);
    }

    void stop()
    {
        bool expected = false;
        if (!m_stopped.compare_exchange_strong(expected, true))
        {
            return;
        }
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
    std::atomic<bool> m_stallFirst{ false };
    std::atomic<int> m_accepted{ 0 };
    std::atomic<int> m_requests{ 0 };
};

} // namespace pulse::test
