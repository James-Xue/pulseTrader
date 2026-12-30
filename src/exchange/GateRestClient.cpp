// gate_rest_client.cpp — Gate.io v4 REST client implementation (Layer 1 Exchange)
//
// Architecture:
//   1. Each public method delegates to request() which handles the full lifecycle:
//      build URL → sign → send HTTP → retry on transient failure → parse JSON
//   2. curl_global_init is called exactly once via std::call_once (process-safe)
//   3. Each request creates its own curl easy handle — no persistent connections
//   4. Retries use exponential backoff for transient HTTP errors (5xx, timeout)
//
// Error classification:
//   - HTTP 429       → ErrorCode::RateLimitExceeded
//   - HTTP 4xx       → ErrorCode::HttpError (client error, no retry)
//   - HTTP 5xx       → ErrorCode::HttpError (server error, retry eligible)
//   - curl failure   → ErrorCode::NetworkDisconnected
//   - JSON parse fail → ErrorCode::ExchangeError
//   - HTTP timeout   → ErrorCode::NetworkTimeout

#include "exchange/GateRestClient.hpp"

#include "exchange/EndpointRouter.hpp"
#include "exchange/gate_auth.hpp"
#include "logging/Logger.hpp"

#include <curl/curl.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>

namespace pulse::exchange
{

namespace
{

/// Process-wide paper-mode guard (see GateRestClient::setPaperGuardEnabled).
std::atomic<bool> g_paperGuard{ false };

/// True when MODE + PATH is public market data.
///
/// The list is deliberately an allow-list, not a deny-list: a new private
/// endpoint added later is blocked by default, which is the failure direction
/// a paper process needs. Paths carry no query string (that is the separate
/// `query` argument), so suffix checks are unambiguous.
[[nodiscard]] bool isPublicPaperPath(const std::string &path)
{
    static constexpr std::array<std::string_view, 9> kPrefixes{
        "/api/v4/spot/currencies",
        "/api/v4/spot/currency_pairs",
        "/api/v4/spot/tickers",
        "/api/v4/spot/candlesticks",
        "/api/v4/spot/time",
        "/api/v4/futures/usdt/contracts",
        "/api/v4/futures/usdt/tickers",
        "/api/v4/futures/usdt/candlesticks",
        "/api/v4/futures/usdt/funding_rate",
    };

    for (const std::string_view prefix : kPrefixes)
    {
        if (path.starts_with(prefix))
        {
            return true;
        }
    }

    // TradFi: the bare symbol list and the per-symbol klines/tickers are
    // public, but /api/v4/tradfi/symbols/detail is AUTHENTICATED. A plain
    // prefix on "/symbols" would let it through, so match the suffix too.
    if ("/api/v4/tradfi/symbols" == path
        || "/api/v4/tradfi/tickers" == path)
    {
        return true;
    }
    if (path.starts_with("/api/v4/tradfi/symbols/")
        && (path.ends_with("/klines") || path.ends_with("/tickers")))
    {
        return true;
    }

    return false;
}

} // namespace

void GateRestClient::setPaperGuardEnabled(bool enabled)
{
    g_paperGuard.store(enabled, std::memory_order_release);
}

bool GateRestClient::paperGuardEnabled()
{
    return g_paperGuard.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Process-wide curl initialisation (RAII guard)
//
// curl_global_init must be called once per process before any curl_easy_init.
// curl_global_cleanup must be called once after the last curl operation.
// std::call_once guarantees thread-safe one-time initialisation.
// ---------------------------------------------------------------------------

namespace
{

std::once_flag g_curl_init_flag;

void ensureCurlInit()
{
    std::call_once(g_curl_init_flag, []()
            {
                curl_global_init(CURL_GLOBAL_DEFAULT);
                // Note: curl_global_cleanup is intentionally NOT registered with atexit().
                // In practice, the OS reclaims resources on process exit. If clean shutdown
                // is needed, call curl_global_cleanup() explicitly after all clients are destroyed.
            });
}

// libcurl write callback: appends received data chunks to a string buffer.
// 1. Cast the user-data pointer to our response body string
// 2. Append the received chunk
// 3. Return the number of bytes consumed (must equal size * nmemb or curl aborts)
size_t curlWriteCallback(void *contents, size_t size, size_t nmemb, std::string *output)
{
    const size_t total = size * nmemb;
    output->append(static_cast<char *>(contents), total);
    return total;
}

// Map HTTP status code to an ErrorCode.
// 1. 429 → RateLimitExceeded (exchange is throttling us)
// 2. 4xx → HttpError (client-side issue, retrying won't help)
// 3. 5xx → HttpError (server-side issue, retry may help — caller decides)
ErrorCode classifyHttpError(long status_code)
{
    if (429 == status_code)
    {
        return ErrorCode::RateLimitExceeded;
    }
    return ErrorCode::HttpError;
}

// Determine if an HTTP error is retryable (only 5xx server errors).
bool isRetryable(long status_code)
{
    return status_code >= 500 && status_code < 600;
}

// libcurl progress callback: checks an atomic abort flag.
// Returning non-zero tells curl to abort the transfer (CURLE_ABORTED_BY_CALLBACK).
int curlAbortCallback(void *clientp, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
                      curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
{
    auto *abort_flag = static_cast<std::atomic<bool> *>(clientp);
    return abort_flag->load(std::memory_order_acquire) ? 1 : 0;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// GateRestClient implementation
// ---------------------------------------------------------------------------

GateRestClient::GateRestClient(const ExchangeConfig &config,
                               MarketType market_type,
                               bool http2_prior_knowledge)
    : m_config(config)
    , m_marketType(market_type)
    , m_http2PriorKnowledge(http2_prior_knowledge)
{
    ensureCurlInit();
}

GateRestClient::~GateRestClient()
{
    if (nullptr != m_curl)
    {
        curl_easy_cleanup(static_cast<CURL *>(m_curl));
        m_curl = nullptr;
    }
}

GateRestClient::GateRestClient(GateRestClient &&other) noexcept
    : m_config(std::move(other.m_config))
    , m_marketType(other.m_marketType)
    , m_http2PriorKnowledge(other.m_http2PriorKnowledge)
    , m_abortRequested(other.m_abortRequested.load(std::memory_order_acquire))
{
    std::lock_guard<std::mutex> lock(other.m_curlMutex);
    m_curl = other.m_curl;
    other.m_curl = nullptr;
}

GateRestClient &GateRestClient::operator=(GateRestClient &&other) noexcept
{
    if (this != &other)
    {
        std::scoped_lock lock(m_curlMutex, other.m_curlMutex);
        if (nullptr != m_curl)
        {
            curl_easy_cleanup(static_cast<CURL *>(m_curl));
            m_curl = nullptr;
        }
        m_curl = other.m_curl;
        other.m_curl = nullptr;
        m_config = std::move(other.m_config);
        m_marketType = other.m_marketType;
        m_http2PriorKnowledge = other.m_http2PriorKnowledge;
        m_abortRequested.store(other.m_abortRequested.load(std::memory_order_acquire),
                               std::memory_order_release);
    }
    return *this;
}

bool GateRestClient::hasCredentials() const
{
    return !m_config.apiKey.empty() && !m_config.apiSecret.empty();
}

void GateRestClient::cancelRequests()
{
    m_abortRequested.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// doRequest — single HTTP request, no retry
//
// Steps:
//   1. Reuse the client's persistent curl easy handle (or create it lazily)
//      and reset its per-request options while keeping its connection cache
//   2. Set URL, headers (Content-Type + auth), write callback
//   3. Configure method-specific options (POST body, DELETE custom request)
//   4. Set timeout from config
//   5. Execute and collect response
//   6. Free the per-request header list; on success keep/reset the handle for
//      reuse, on a transport failure destroy it so the next attempt/request
//      starts with an empty connection cache (HTTP/2 stale-tunnel recovery)
// ---------------------------------------------------------------------------
HttpResponse GateRestClient::doRequest(
        const std::string &method,
        const std::string &url,
        const std::string &sign_header_key,
        const std::string &sign_header_sign,
        const std::string &sign_header_timestamp,
        const std::string &body,
        bool non_idempotent_post,
        std::uint32_t timeout_ms,
        std::uint32_t connect_timeout_ms)
{
    HttpResponse response;

    // One request at a time per client: the handle is not thread-safe, and
    // callers normally serialize via rest_mutex already. The lock also makes
    // incidental single-threaded callers safe.
    std::lock_guard<std::mutex> curl_lock(m_curlMutex);
    if (nullptr == m_curl)
    {
        m_curl = curl_easy_init();
    }
    CURL *curl = static_cast<CURL *>(m_curl);
    if (nullptr == curl)
    {
        response.body = "curl_easy_init failed";
        return response;
    }
    // Reset all options (method, POST body, headers, callbacks, timeouts)
    // while keeping live connections, the DNS cache and TLS session state.
    curl_easy_reset(curl);

    // 1. Build HTTP headers
    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    // 2. Add auth headers only when credentials are available
    if (!sign_header_key.empty())
    {
        headers = curl_slist_append(headers, ("KEY: " + sign_header_key).c_str());
        headers = curl_slist_append(headers, ("SIGN: " + sign_header_sign).c_str());
        headers = curl_slist_append(headers, ("Timestamp: " + sign_header_timestamp).c_str());
    }

    // 3. Configure the request
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (m_http2PriorKnowledge)
    {
        // Cleartext HTTP/2 for loopback tests; production HTTPS negotiates
        // HTTP/2 through ALPN by default.
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION,
                         CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(connect_timeout_ms));
    // Keep-alive policy: proactive keepalive probes and a bounded connection
    // age so a long-idle cached socket is not picked up indefinitely. A dead
    // reused connection on a GET is handled by the normal retry loop.
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 10L);
    curl_easy_setopt(curl, CURLOPT_MAXAGE_CONN, 300L);
    if (non_idempotent_post)
    {
        // A non-idempotent write must ALWAYS start from a fresh connection.
        // libcurl transparently resends a request when a REUSED keep-alive
        // connection fails after the request was written (reproduced with
        // libcurl 8.18: the server received the full POST body, reset the
        // socket, and libcurl delivered the identical POST again on a new
        // connection while returning 200). For a retry=false order, partial
        // close or transfer that duplicates real money. Fresh connections are
        // never auto-retried, so FRESH_CONNECT is the safe boundary. Reads
        // (GET/PUT/DELETE) still reuse healthy keep-alive connections.
        curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
    }

    // Abort callback — cancelRequests() sets m_abortRequested, and the progress
    // callback fires every ~1 s during transfer.  Returning 1 aborts curl_easy_perform.
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlAbortCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &m_abortRequested);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    // Proxy support — read from environment (HTTPS_PROXY / HTTP_PROXY).
    // An explicitly configured proxyUrl (including an explicit empty value,
    // proxyUrlExplicit=true) suppresses the environment fallback; loopback
    // test fixtures rely on this to stay independent of ambient proxies.
    if (!m_config.proxyUrl.empty())
    {
        curl_easy_setopt(curl, CURLOPT_PROXY, m_config.proxyUrl.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
    }
    else if (!m_config.proxyUrlExplicit)
    {
        if (const char *proxy = std::getenv("HTTPS_PROXY"); proxy)
        {
            curl_easy_setopt(curl, CURLOPT_PROXY, proxy);
            curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
        }
        else if (const char *http_proxy = std::getenv("HTTP_PROXY"); http_proxy)
        {
            curl_easy_setopt(curl, CURLOPT_PROXY, http_proxy);
            curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
        }
    }

    // 4. Method-specific configuration
    if ("POST" == method)
    {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }
    else if ("GET" != method)
    {
        // DELETE or other custom methods
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!body.empty())
        {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        }
    }
    // GET is the default — no extra configuration needed

    // 5. Execute
    CURLcode res = curl_easy_perform(curl);
    const bool transport_failed = CURLE_OK != res;
    if (CURLE_OK == res)
    {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status_code);
    }
    else
    {
        // Transport-level failure (DNS, TCP, TLS, timeout, etc.)
        response.status_code = 0;
        response.body = "curl error " + std::to_string(static_cast<int>(res)) + ": " + curl_easy_strerror(res);
    }

    // 6. Free the per-request header list. A successful request keeps the
    //    handle (and its warm connection cache) for reuse; a transport
    //    failure destroys the entire handle. With HTTP/2 libcurl leaves the
    //    timed-out connection in the cache and reuses it for retries and
    //    later polls, so FRESH_CONNECT alone only bypasses it for one request
    //    and the dead proxy tunnel keeps stalling every sync (2026-12-24).
    curl_slist_free_all(headers);
    if (transport_failed)
    {
        curl_easy_cleanup(curl);
        m_curl = nullptr;
    }
    else
    {
        curl_easy_reset(curl);
    }

    return response;
}

// ---------------------------------------------------------------------------
// request — full lifecycle: sign → send → retry → parse JSON
//
// Steps:
//   1. Generate timestamp and compute HMAC-SHA512 signature
//   2. Build full URL from base + path + query
//   3. Attempt the request up to maxRetries+1 times
//   4. On transient failure (5xx / transport error), sleep and retry
//   5. On success, parse the response body as JSON
//   6. Return Result<json> — either the parsed JSON or a PulseError
// ---------------------------------------------------------------------------
Result<nlohmann::json> GateRestClient::request(
        const std::string &method,
        const std::string &path,
        const std::string &query,
        const std::string &body,
        bool retry)
{
    RequestPolicy policy;
    policy.retry = retry;
    return request(method, path, query, body, policy);
}

Result<nlohmann::json> GateRestClient::request(
        const std::string &method,
        const std::string &path,
        const std::string &query,
        const std::string &body,
        const RequestPolicy &policy)
{
    // 0. Paper-mode guard: refuse private paths before signing, DNS or curl.
    //    This runs ahead of everything else on purpose — a blocked request
    //    must not even reveal whether credentials exist.
    if (g_paperGuard.load(std::memory_order_acquire)
        && !isPublicPaperPath(path))
    {
        PULSE_LOG_CRITICAL("exchange",
                           "paper mode blocked private request: {} {}",
                           method, path);
        return PulseError{ ErrorCode::InternalError,
                           "paper mode: private exchange access blocked ("
                               + method + " " + path + ")" };
    }

    // 1. Sign the request
    const std::string timestamp = unixSeconds();
    std::string sign;
    if (hasCredentials())
    {
        sign = signRequest(m_config.apiSecret, method, path, query, body, timestamp);
    }

    // 2. Build full URL
    std::string url = m_config.restBaseUrl + path;
    if (!query.empty())
    {
        url += "?" + query;
    }

    // Effective per-call policy. A non-idempotent POST is always exactly one
    // attempt regardless of what the caller put in maxAttempts: a timed-out
    // write may already have been accepted (audit B7, 2026-11-13).
    const bool non_idempotent_post = !policy.retry && "POST" == method;
    const std::uint32_t max_attempts =
        non_idempotent_post
            ? 1u
            : (policy.maxAttempts > 0
                   ? policy.maxAttempts
                   : (policy.retry ? (m_config.maxRetries + 1) : 1u));
    const std::uint32_t timeout_ms =
        policy.timeoutMs > 0 ? policy.timeoutMs : m_config.restTimeoutMs;
    const std::uint32_t connect_timeout_ms =
        policy.connectTimeoutMs > 0 ? policy.connectTimeoutMs : 5000u;
    const std::uint32_t backoff_base_ms =
        policy.backoffBaseMs > 0 ? policy.backoffBaseMs : 100u;

    PULSE_LOG_DEBUG("exchange",
                    "{} {} (timeout={}ms, connect_timeout={}ms, attempts={})",
                    method, url, timeout_ms, connect_timeout_ms, max_attempts);

    // 3. Retry loop.
    //
    //    Order-creating POSTs pass retry=false. A POST that timed out may
    //    already have been accepted by the exchange: re-sending the identical
    //    signed body would create a second position (audit B7, 2026-11-13).
    //    GET/DELETE keep retrying — they are safe to repeat. Read callers can
    //    pass RequestPolicy::boundedRead() to cap the attempt count/timeout
    //    tail.
    HttpResponse response;
    // Latency instrumentation (2026-12-17): time every attempt and carry the
    // method/path + duration into the existing retry and failure log lines.
    // This makes transport stalls (status=0) and the 403 flood attributable
    // to specific endpoints without adding new log volume.
    const auto request_start = std::chrono::steady_clock::now();

    for (std::uint32_t attempt = 1; attempt <= max_attempts; ++attempt)
    {
        const auto attempt_start = std::chrono::steady_clock::now();
        response = doRequest(method, url, m_config.apiKey, sign, timestamp,
                             body, non_idempotent_post, timeout_ms,
                             connect_timeout_ms);
        const auto attempt_ms = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - attempt_start).count();

        // Success — break out of retry loop
        if (response.status_code >= 200 && response.status_code < 300)
        {
            break;
        }

        // Retryable failure — exponential backoff (100ms, 200ms, 400ms, ...)
        if (0 == response.status_code || isRetryable(response.status_code))
        {
            if (attempt < max_attempts && !m_abortRequested.load(std::memory_order_acquire))
            {
                const auto backoff_ms = std::chrono::milliseconds(
                    backoff_base_ms * (1u << (attempt - 1)));
                // Per-attempt retry detail stays at DEBUG: the final failure
                // below (ERROR for transport, WARN for HTTP) is the single
                // visible line per failed request, so a 2-attempt bounded read
                // in a timeout storm no longer floods the log with one WARN
                // per attempt on top of the final error and caller warning.
                PULSE_LOG_DEBUG("exchange",
                        "attempt {}/{} failed (status={}) after {}ms on {} {}, "
                        "retrying in {}ms",
                        attempt,
                        max_attempts,
                        response.status_code,
                        attempt_ms,
                        method,
                        path,
                        backoff_ms.count());
                std::this_thread::sleep_for(backoff_ms);
                continue;
            }
        }

        // Non-retryable failure (4xx except 429 handled separately) — stop immediately
        break;
    }

    const auto request_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - request_start).count();

    // 4. Check transport-level failure (curl error, no HTTP status)
    if (0 == response.status_code)
    {
        PULSE_LOG_ERROR("exchange", "{} {} failed after {}ms: {}",
                        method, path, request_ms, response.body);
        return PulseError{ErrorCode::NetworkDisconnected, response.body};
    }

    // 5. Check HTTP error status
    if (response.status_code < 200 || response.status_code >= 300)
    {
        const ErrorCode code = classifyHttpError(response.status_code);
        std::string msg = "HTTP " + std::to_string(response.status_code) + ": " + response.body;
        PULSE_LOG_WARN("exchange", "{} {} → {} ({}ms)", method, path, msg, request_ms);
        return PulseError{code, std::move(msg)};
    }

    // 6. Parse JSON response
    auto json_data = nlohmann::json::parse(response.body, nullptr, false);
    if (json_data.is_discarded())
    {
        PULSE_LOG_ERROR("exchange", "JSON parse failed for {} {}: {}", method, path, response.body.substr(0, 200));
        return PulseError{ErrorCode::ExchangeError, "JSON parse failed"};
    }

    return json_data;
}

// ---------------------------------------------------------------------------
// TradFi (CFD) endpoint wrappers
// ---------------------------------------------------------------------------

Result<nlohmann::json> GateRestClient::getCfdSymbols()
{
    return request("GET", EndpointRouter::cfdSymbolsPath());
}

Result<nlohmann::json> GateRestClient::getCfdTicker(const std::string &symbol,
                                                    bool bounded_read)
{
    return request("GET", EndpointRouter::cfdTickerPath(symbol), "", "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::getCfdKlines(const std::string &symbol,
                                                    int limit, bool bounded_read)
{
    const std::string query = "kline_type=1m&limit=" + std::to_string(limit);
    return request("GET", EndpointRouter::cfdKlinesPath(symbol), query, "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

// ---------------------------------------------------------------------------
// Historical candlesticks (public, backtest data source)
// ---------------------------------------------------------------------------

Result<nlohmann::json> GateRestClient::getSpotKlines(const std::string &currency_pair,
    const std::string &interval, std::int64_t from_sec, std::int64_t to_sec, int limit)
{
    // Gate rejects `limit` when `from`/`to` are present (probed 2026-08-23:
    // "limit and from and to cannot be present at the same time").
    std::string query = "currency_pair=" + currency_pair
        + "&interval=" + interval
        + "&from=" + std::to_string(from_sec)
        + "&to=" + std::to_string(to_sec);
    if (0 < limit)
    {
        query += "&limit=" + std::to_string(limit);
    }
    return request("GET", EndpointRouter::klinesPath(MarketType::Spot), query);
}

Result<nlohmann::json> GateRestClient::getFuturesKlines(const std::string &contract,
    const std::string &interval, std::int64_t from_sec, std::int64_t to_sec, int limit)
{
    std::string query = "contract=" + contract
        + "&interval=" + interval
        + "&from=" + std::to_string(from_sec)
        + "&to=" + std::to_string(to_sec);
    if (0 < limit)
    {
        query += "&limit=" + std::to_string(limit);
    }
    return request("GET", EndpointRouter::klinesPath(MarketType::Futures), query);
}

Result<nlohmann::json> GateRestClient::getFuturesFundingRate(
    const std::string &contract, int limit)
{
    std::string query = "contract=" + contract
        + "&limit=" + std::to_string(limit);
    return request("GET", EndpointRouter::fundingRatePath(), query);
}

Result<nlohmann::json> GateRestClient::getCfdSymbolsDetail(const std::vector<std::string> &symbols)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access CFD contract details"};
    }
    std::string query = "symbols=";
    for (std::size_t i = 0; i < symbols.size(); ++i)
    {
        if (i > 0)
        {
            query += ",";
        }
        query += symbols[i];
    }
    return request("GET", EndpointRouter::cfdSymbolsDetailPath(), query);
}

Result<nlohmann::json> GateRestClient::getCfdAssets(bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access CFD assets"};
    }
    return request("GET", EndpointRouter::cfdAssetsPath(), "", "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::getCfdPositions(bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access CFD positions"};
    }
    return request("GET", EndpointRouter::cfdPositionsPath(), "", "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::getCfdTransfers(int page, int limit,
                                                       bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError,
                          "Missing API key/secret — cannot query CFD transfers"};
    }
    // One page is enough for a trading day: the endpoint returns the newest
    // rows first, and this account sees a handful of deposits/withdrawals per
    // day. The parser filters by the UTC day start, not by page position.
    const std::string query = "page=" + std::to_string(page)
        + "&limit=" + std::to_string(limit);
    return request("GET", EndpointRouter::cfdTransactionsPath(), query, "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::postCfdTransfer(const std::string &asset,
                                                       const std::string &change,
                                                       const std::string &type)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot transfer CFD funds"};
    }
    nlohmann::json body;
    body["asset"]  = asset;
    body["change"] = change;
    body["type"]   = type;
    // retry=false: a timed-out transfer may already have moved the funds.
    return request("POST", "/api/v4/tradfi/transactions", "", body.dump(), /*retry=*/false);
}

Result<nlohmann::json> GateRestClient::postCfdPositionClose(const std::string &position_id,
                                                            int close_type,
                                                            double close_volume)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot close CFD position"};
    }
    nlohmann::json body;
    body["close_type"] = close_type;
    if (1 == close_type)
    {
        body["close_volume"] = std::to_string(close_volume);
    }
    // retry=false: a timed-out close may already have been executed.
    return request("POST", EndpointRouter::cfdPositionClosePath(position_id), "", body.dump(), /*retry=*/false);
}

Result<nlohmann::json> GateRestClient::postCfdOrder(const nlohmann::json &body)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot place CFD order"};
    }
    // retry=false: a timed-out POST may already have created the order.
    return request("POST", EndpointRouter::ordersPath(MarketType::Cfd), "", body.dump(), /*retry=*/false);
}

Result<nlohmann::json> GateRestClient::getCfdOrder(const std::string &order_id)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot query CFD order"};
    }
    return request("GET", EndpointRouter::orderPath(MarketType::Cfd, order_id));
}

Result<nlohmann::json> GateRestClient::getCfdOrders(bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot query CFD orders"};
    }
    return request("GET", EndpointRouter::ordersPath(MarketType::Cfd), "", "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::getCfdPositionHistory(
    const std::string &symbol, int page, int limit, bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError,
                          "Missing API key/secret — cannot query CFD position history"};
    }
    const std::string query = "symbol=" + symbol
        + "&page=" + std::to_string(page)
        + "&limit=" + std::to_string(limit);
    return request("GET", EndpointRouter::cfdPositionsHistoryPath(), query, "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::getCfdOrderHistory(
    const std::string &symbol, int page, int limit, bool bounded_read)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError,
                          "Missing API key/secret — cannot query CFD order history"};
    }
    const std::string query = "symbol=" + symbol
        + "&page=" + std::to_string(page)
        + "&limit=" + std::to_string(limit);
    return request("GET",
                   EndpointRouter::ordersPath(MarketType::Cfd) + "/history",
                   query, "",
                   bounded_read ? RequestPolicy::boundedRead() : RequestPolicy{});
}

Result<nlohmann::json> GateRestClient::cancelCfdOrder(const std::string &order_id)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot cancel CFD order"};
    }
    return request("DELETE", EndpointRouter::orderPath(MarketType::Cfd, order_id));
}

Result<nlohmann::json> GateRestClient::putCfdPositionModify(
    const std::string &position_id, const std::string &sl_price,
    const std::string &tp_price)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError,
                          "Missing API key/secret — cannot modify CFD position"};
    }
    // MT5-style modify: the request body carries the new protective prices
    // as strings ("0" clears the stop). Both fields are always sent; the
    // caller fills omitted ones with the current attached values.
    nlohmann::json body{
        { "price_sl", sl_price },
        { "price_tp", tp_price },
    };
    return request("PUT", EndpointRouter::cfdPositionModifyPath(position_id),
                   "", body.dump());
}

// ---------------------------------------------------------------------------
// Public endpoint wrappers
// ---------------------------------------------------------------------------

Result<nlohmann::json> GateRestClient::getCurrencies()
{
    return request("GET", "/api/v4/spot/currencies");
}

Result<nlohmann::json> GateRestClient::getCurrencyPairs()
{
    return request("GET", "/api/v4/spot/currency_pairs");
}

Result<nlohmann::json> GateRestClient::getTicker(const std::string &currency_pair)
{
    return request("GET", "/api/v4/spot/tickers", "currency_pair=" + currency_pair);
}

Result<nlohmann::json> GateRestClient::getSpotAccounts()
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access authenticated endpoint"};
    }
    return request("GET", "/api/v4/spot/accounts");
}

// ---------------------------------------------------------------------------
// Futures endpoint wrappers
// ---------------------------------------------------------------------------

Result<nlohmann::json> GateRestClient::getFuturesContracts()
{
    return request("GET", EndpointRouter::contractsPath(MarketType::Futures));
}

Result<nlohmann::json> GateRestClient::getFuturesTicker(const std::string &contract)
{
    return request("GET", EndpointRouter::tickersPath(MarketType::Futures), "contract=" + contract);
}

Result<nlohmann::json> GateRestClient::getFuturesAccounts()
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access authenticated endpoint"};
    }
    return request("GET", EndpointRouter::accountsPath(MarketType::Futures));
}

Result<nlohmann::json> GateRestClient::getFuturesPositions()
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot access authenticated endpoint"};
    }

    auto result = request("GET", EndpointRouter::positionsPath(MarketType::Futures));
    if (!ok(result))
    {
        return result;
    }

    // The positions endpoint returns one object PER CONTRACT, including
    // contracts with no open position (size == 0). Keep only real exposure.
    const auto &raw = value(result);
    nlohmann::json open = nlohmann::json::array();
    if (raw.is_array())
    {
        for (const auto &p : raw)
        {
            if (0 != p.value("size", 0))
            {
                open.push_back(p);
            }
        }
    }
    return open;
}

Result<AccountBalance> GateRestClient::getFuturesAccountBalance()
{
    auto result = getFuturesAccounts();
    if (!ok(result))
    {
        return error(result);
    }

    const auto &j = value(result);

    // `total` is the wallet's mark-to-market equity and the only field the
    // drawdown breaker trusts. A missing, blank, unparseable or non-finite
    // value must FAIL the call instead of defaulting to 0.0: a fabricated zero
    // is indistinguishable from a wiped account, so the breaker would read a
    // 100% drawdown and latch a halt that no later snapshot can clear
    // (2026-11-17, the same class as the spot-cash incident).
    const auto total = safeParseDouble(j.value("total", ""));
    if (!total.has_value() || !std::isfinite(*total))
    {
        PULSE_LOG_WARN("exchange",
            "Futures balance response has no usable 'total' — refusing to report 0");
        return PulseError{ErrorCode::ExchangeError,
                          "Futures balance response has no usable 'total' field"};
    }

    AccountBalance bal;
    bal.total           = *total;
    bal.available       = safeParseDouble(j.value("available", "0")).value_or(0.0);
    bal.unrealised_pnl  = safeParseDouble(j.value("unrealised_pnl", "0")).value_or(0.0);
    bal.position_margin = safeParseDouble(j.value("position_margin", "0")).value_or(0.0);
    bal.order_margin    = safeParseDouble(j.value("order_margin", "0")).value_or(0.0);
    bal.currency        = j.value("currency", "USDT");
    return bal;
}

Result<nlohmann::json> GateRestClient::postFuturesOrder(const nlohmann::json &body)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot place futures order"};
    }
    // retry=false: a timed-out POST may already have created the order.
    return request("POST", EndpointRouter::ordersPath(MarketType::Futures), "", body.dump(), /*retry=*/false);
}

Result<nlohmann::json> GateRestClient::cancelFuturesOrder(const std::string &order_id)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot cancel futures order"};
    }
    return request("DELETE", EndpointRouter::orderPath(MarketType::Futures, order_id));
}

Result<nlohmann::json> GateRestClient::getFuturesOrder(const std::string &order_id)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot query futures order"};
    }
    return request("GET", EndpointRouter::orderPath(MarketType::Futures, order_id));
}

Result<nlohmann::json> GateRestClient::getFuturesOrders(const std::string &contract)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot list futures orders"};
    }
    const std::string query = "contract=" + contract + "&status=open";
    return request("GET", EndpointRouter::ordersPath(MarketType::Futures), query);
}

// ---------------------------------------------------------------------------
// Futures trigger orders (price_orders)
// ---------------------------------------------------------------------------
Result<nlohmann::json> GateRestClient::postFuturesPriceOrder(const nlohmann::json &body)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot place futures trigger order"};
    }
    // retry=false: a timed-out POST may already have created the trigger.
    return request("POST", EndpointRouter::priceOrdersPath(MarketType::Futures), "", body.dump(), /*retry=*/false);
}

Result<nlohmann::json> GateRestClient::getFuturesPriceOrders(const std::string &contract)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot query futures trigger orders"};
    }
    // status=open: only live triggers are useful to a grid agent; finished
    // ones are noise (each trigger creates a new object).
    const std::string query = "contract=" + contract + "&status=open";
    return request("GET", EndpointRouter::priceOrdersPath(MarketType::Futures), query);
}

Result<nlohmann::json> GateRestClient::cancelFuturesPriceOrder(const std::string &order_id)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot cancel futures trigger order"};
    }
    return request("DELETE", EndpointRouter::priceOrderPath(MarketType::Futures, order_id));
}

Result<nlohmann::json> GateRestClient::setFuturesLeverage(const std::string &contract,
                                                          double leverage)
{
    if (!hasCredentials())
    {
        return PulseError{ErrorCode::HttpError, "Missing API key/secret — cannot set futures leverage"};
    }

    // Hedge-mode endpoint; parameters go in the QUERY STRING (not body).
    // Cross margin: leverage=0 selects cross, cross_leverage_limit = multiple.
    const std::string path = "/api/v4/futures/usdt/dual_comp/positions/"
                           + contract + "/leverage";
    const std::string query = "leverage=0&cross_leverage_limit="
                            + std::to_string(static_cast<long long>(std::llround(leverage)));
    return request("POST", path, query);
}

} // namespace pulse::exchange
