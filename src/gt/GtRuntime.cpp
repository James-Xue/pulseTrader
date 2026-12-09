// GtRuntime.cpp — embedded CPython 3.14 host for the GT strategy runtime.
//
// See GtRuntime.hpp for the threading contract. This translation unit is the
// ONLY place in the engine that includes Python.h.

#include "gt/GtRuntime.hpp"

#include "logging/Logger.hpp"

#include <Python.h>

// Defined in PtBridge.cpp. Declared here because PyImport_AppendInittab()
// needs the module init function before the interpreter exists.
extern "C" PyMODINIT_FUNC PyInit__ptbridge(void);

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

// CMake passes the interpreter prefix it configured against; /usr is the
// standard Debian/Ubuntu location when the definition is absent (a standalone
// client configure that does not go through the top-level project).
#ifndef PULSE_GT_PYTHON_HOME
#define PULSE_GT_PYTHON_HOME "/usr"
#endif

namespace pulse::gt
{

namespace
{

/// Queue depth per stack. Closed bars are a few per minute and order events a
/// handful per order, so this is many hours of slack. Dropping the OLDEST
/// event when the queue is full keeps the freshest state, mirroring the
/// socket session policy (JsonRpcServer kMaxPendingNotifications).
constexpr std::size_t kMaxPendingPushes = 1024;

/// How long stop() waits for the interpreter thread. A runner may be inside a
/// REST-bound control call; 35 s covers the observed worst case (27.6 s for
/// get_account) with margin. After that we detach instead of hanging the UI.
constexpr auto kStopTimeout = std::chrono::seconds(35);

/// One in-process notification queue drained by wait_push().
class PushQueue
{
  public:
    /// Thread-safe and non-blocking: the market-data/order thread must never
    /// wait on Python. Bounded; the oldest line is dropped when full.
    void push(std::string line)
    {
        std::lock_guard lock(m_mutex);
        if (m_closed)
        {
            return;
        }
        if (m_lines.size() >= kMaxPendingPushes)
        {
            m_lines.pop_front();
            ++m_dropped;
        }
        m_lines.push_back(std::move(line));
        m_cv.notify_one();
    }

    [[nodiscard]] std::optional<std::string> pop(std::int64_t timeout_ms)
    {
        std::unique_lock lock(m_mutex);
        if (m_lines.empty() &&
            !m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return !m_lines.empty(); }))
        {
            return std::nullopt;
        }
        if (m_lines.empty())
        {
            return std::nullopt;
        }
        std::string line = std::move(m_lines.front());
        m_lines.pop_front();
        return line;
    }

  private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::string> m_lines;
    bool m_closed{ false };
    std::uint64_t m_dropped{ 0 };
};

/// The single active runtime. The _ptbridge module has no per-interpreter
/// state hook (PyImport_AppendInittab runs before start()), so bridge
/// functions resolve the runtime through this pointer.
std::atomic<Runtime *> g_activeRuntime{ nullptr };

/// Capture and clear the pending Python exception as a readable string.
std::string formatPythonError()
{
    PyObject *type = nullptr;
    PyObject *value = nullptr;
    PyObject *trace = nullptr;
    PyErr_Fetch(&type, &value, &trace);
    PyErr_NormalizeException(&type, &value, &trace);

    std::string message = "unknown Python error";

    if (nullptr != value)
    {
        PyObject *text = PyObject_Str(value);

        if (nullptr != text)
        {
            const char *utf8 = PyUnicode_AsUTF8(text);

            if (nullptr != utf8)
            {
                message = utf8;
            }
            Py_DECREF(text);
        }
    }

    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(trace);
    return message;
}

} // namespace

struct Runtime::Impl
{
    mutable std::mutex mutex;
    Options options;
    ControlCaller caller;
    std::thread thread;
    std::atomic<bool> running{ false };
    std::atomic<bool> stopRequested{ false };
    std::atomic<bool> finalized{ false };
    std::string lastError;

    /// Interpreter start time and the most recent Python-published snapshot.
    /// Guarded by mutex (status() copies them out; it never calls Python).
    std::chrono::steady_clock::time_point startedAt{};
    nlohmann::json snapshot;
    std::int64_t snapshotMs{ 0 };

    /// Completion signal for stop(); guarded by doneMutex.
    std::mutex doneMutex;
    std::condition_variable doneCv;
    bool done{ false };

    PushQueue liveQueue;
    PushQueue simQueue;
};

Runtime::Runtime() : m_impl(std::make_unique<Impl>())
{
}

Runtime::~Runtime()
{
    stop();
}

Runtime *activeRuntime() noexcept
{
    return g_activeRuntime.load(std::memory_order_acquire);
}

bool Runtime::start(const Options &options, ControlCaller caller)
{
    if (options.pythonRoot.empty())
    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->lastError = "[gt] pythonRoot is empty";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(options.pythonRoot, ec))
    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->lastError = "[gt] vendored runtime directory not found: " + options.pythonRoot;
        return false;
    }

    Runtime *expected = nullptr;
    if (!g_activeRuntime.compare_exchange_strong(expected, this, std::memory_order_acq_rel))
    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->lastError = "[gt] another runtime is already active";
        return false;
    }

    {
        std::lock_guard lock(m_impl->mutex);

        if (m_impl->running.load(std::memory_order_acquire))
        {
            g_activeRuntime.store(nullptr, std::memory_order_release);
            m_impl->lastError = "[gt] runtime is already running";
            return false;
        }

        if (m_impl->finalized.load(std::memory_order_acquire))
        {
            g_activeRuntime.store(nullptr, std::memory_order_release);
            m_impl->lastError = "[gt] the interpreter was finalized; restart the process";
            return false;
        }

        m_impl->options = options;
        m_impl->caller = std::move(caller);
        m_impl->stopRequested.store(false, std::memory_order_release);
        m_impl->lastError.clear();
        m_impl->startedAt = std::chrono::steady_clock::now();
        m_impl->snapshot = nlohmann::json();
        m_impl->snapshotMs = 0;
        {
            std::lock_guard doneLock(m_impl->doneMutex);
            m_impl->done = false;
        }

        m_impl->running.store(true, std::memory_order_release);
        m_impl->thread = std::thread([this] { runInterpreter(); });
    }

    return true;
}

void Runtime::stop()
{
    std::thread *thread = nullptr;
    bool wasRunning = false;
    {
        std::lock_guard lock(m_impl->mutex);

        m_impl->stopRequested.store(true, std::memory_order_release);
        thread = &m_impl->thread;
        wasRunning = m_impl->running.load(std::memory_order_acquire);
    }

    // Join whenever a thread exists, even if it has already finished: a
    // joinable std::thread destroyed without join() terminates the process.
    // This is the self-exit path (a Python error ends the bootstrap before
    // anyone calls stop()).
    if (thread->joinable())
    {
        if (thread->get_id() == std::this_thread::get_id())
        {
            // stop() from inside the interpreter thread (should not happen):
            // detaching is the only safe option.
            thread->detach();
        }
        else if (!wasRunning)
        {
            thread->join();
        }
        else
        {
            std::unique_lock lock(m_impl->doneMutex);
            const bool finished = m_impl->doneCv.wait_for(lock, kStopTimeout, [this] { return m_impl->done; });
            lock.unlock();

            if (finished)
            {
                thread->join();
            }
            else
            {
                PULSE_LOG_ERROR("gt", "interpreter thread did not stop within {} s; detaching", kStopTimeout.count());
                thread->detach();
            }
        }
    }

    if (g_activeRuntime.load(std::memory_order_acquire) == this)
    {
        g_activeRuntime.store(nullptr, std::memory_order_release);
    }
}

bool Runtime::running() const noexcept
{
    return m_impl->running.load(std::memory_order_acquire);
}

bool Runtime::stopRequested() const noexcept
{
    return m_impl->stopRequested.load(std::memory_order_acquire);
}

std::string Runtime::lastError() const
{
    std::lock_guard lock(m_impl->mutex);
    return m_impl->lastError;
}

nlohmann::json Runtime::status() const
{
    const auto now = std::chrono::steady_clock::now();

    nlohmann::json status;
    status["schema"] = "gt.status/1";
    status["available"] = true;
    status["running"] = running();
    status["stop_requested"] = stopRequested();

    {
        std::lock_guard lock(m_impl->mutex);

        status["finalized"] = m_impl->finalized.load(std::memory_order_acquire);
        status["last_error"] = m_impl->lastError;
        status["stack"] = m_impl->options.stack;
        status["team_enabled"] = m_impl->options.teamEnabled;
        status["xau_pack_enabled"] = m_impl->options.xauPackEnabled;

        if (m_impl->snapshot.is_null())
        {
            status["snapshot"] = nullptr;
            status["snapshot_age_ms"] = -1;
        }
        else
        {
            status["snapshot"] = m_impl->snapshot;
            status["snapshot_age_ms"] =
                static_cast<std::int64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count()) -
                m_impl->snapshotMs;
        }

        status["uptime_sec"] =
            status["running"].get<bool>()
                ? static_cast<std::int64_t>(
                      std::chrono::duration_cast<std::chrono::seconds>(now - m_impl->startedAt).count())
                : 0;
    }

    return status;
}

void Runtime::setStatusSnapshot(nlohmann::json snapshot)
{
    // The publisher is the embedded Python bootstrap. Keep the payload small
    // and object-shaped so a bug there cannot grow every get_gt_status reply
    // or replace the document with an array/string.
    if (!snapshot.is_object())
    {
        PULSE_LOG_WARN("gt", "ignoring non-object status snapshot");
        return;
    }

    if (snapshot.dump().size() > 64u * 1024u)
    {
        PULSE_LOG_WARN("gt", "ignoring oversized status snapshot ({} bytes)", snapshot.dump().size());
        return;
    }

    const auto nowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();

    std::lock_guard lock(m_impl->mutex);
    m_impl->snapshot = std::move(snapshot);
    m_impl->snapshotMs = nowMs;
}

void Runtime::postPushLine(const std::string &stack, std::string line)
{
    if ("sim" == stack)
    {
        m_impl->simQueue.push(std::move(line));
        return;
    }

    m_impl->liveQueue.push(std::move(line));
}

control::RpcResult
Runtime::controlCall(const std::string &stack, const std::string &method, const nlohmann::json &params)
{
    ControlCaller caller;
    {
        std::lock_guard lock(m_impl->mutex);
        caller = m_impl->caller;
    }

    if (!caller)
    {
        return PulseError{ ErrorCode::ControlEngineUnreachable, "embedded GT runtime is not running" };
    }

    try
    {
        return caller(stack, method, params);
    }
    catch (const std::exception &exception)
    {
        return PulseError{ ErrorCode::ControlProtocolError, exception.what() };
    }
    catch (...)
    {
        return PulseError{ ErrorCode::ControlProtocolError, "control call threw an unknown error" };
    }
}

std::optional<std::string> Runtime::waitPush(const std::string &stack, std::int64_t timeoutMs)
{
    if (timeoutMs < 0)
    {
        timeoutMs = 0;
    }

    if ("sim" == stack)
    {
        return m_impl->simQueue.pop(timeoutMs);
    }

    return m_impl->liveQueue.pop(timeoutMs);
}

void Runtime::runInterpreter()
{
    Options options;
    {
        std::lock_guard lock(m_impl->mutex);
        options = m_impl->options;
    }

    // 1. Register the bridge module BEFORE Py_Initialize: the interpreter
    //    resolves builtin modules from the inittab at import time. The
    //    inittab is process-global, so append exactly once.
    static std::once_flag inittabOnce;
    std::call_once(inittabOnce,
        []
        {
            if (0 != PyImport_AppendInittab("_ptbridge", PyInit__ptbridge))
            {
                PULSE_LOG_ERROR("gt", "PyImport_AppendInittab(_ptbridge) failed");
            }
        });

    // 2. Isolated configuration: no environment, no site-packages, no user
    //    site, no bytecode writes into the vendored tree, no signal handlers
    //    (this is not the process main thread). The system stdlib stays
    //    importable through the configured home.
    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    config.site_import = 0;
    config.user_site_directory = 0;
    config.use_environment = 0;
    config.parse_argv = 0;
    config.write_bytecode = 0;
    config.install_signal_handlers = 0;
    config.optimization_level = 0;

    const std::string home = options.pythonHome.empty() ? std::string(PULSE_GT_PYTHON_HOME) : options.pythonHome;

    PyStatus status = PyConfig_SetBytesString(&config, &config.home, home.c_str());

    if (!PyStatus_Exception(status))
    {
        status = Py_InitializeFromConfig(&config);
    }

    PyConfig_Clear(&config);

    if (PyStatus_Exception(status))
    {
        const std::string detail = nullptr != status.err_msg ? status.err_msg : "unknown error";
        finishWithError("Python initialization failed: " + detail);
        return;
    }

    bool ok = true;

    // 3. Make the vendored runtime the first import root. Python's own
    //    stdlib entries remain behind it.
    PyObject *sysPath = PySys_GetObject("path"); // borrowed reference
    PyObject *rootPath = PyUnicode_DecodeFSDefault(options.pythonRoot.c_str());

    if (nullptr == sysPath || nullptr == rootPath || 0 != PyList_Insert(sysPath, 0, rootPath))
    {
        finishWithError("cannot add the vendored GT root to sys.path: " + formatPythonError());
        ok = false;
    }
    Py_XDECREF(rootPath);

    // 4. Run the bootstrap. gt_runtime.start() blocks until should_stop(),
    //    joins its Python threads, and only then returns — the precondition
    //    for a safe Py_FinalizeEx.
    if (ok)
    {
        PyObject *module = PyImport_ImportModule("gt_runtime");

        if (nullptr == module)
        {
            finishWithError("cannot import gt_runtime: " + formatPythonError());
            ok = false;
        }
        else
        {
            PyObject *function = PyObject_GetAttrString(module, "start");
            PyObject *argument = PyUnicode_DecodeUTF8(
                options.configJson.data(), static_cast<Py_ssize_t>(options.configJson.size()), "strict");

            if (nullptr == function || nullptr == argument)
            {
                finishWithError("gt_runtime.start is unavailable: " + formatPythonError());
                ok = false;
            }
            else
            {
                PyObject *result = PyObject_CallOneArg(function, argument);

                if (nullptr == result)
                {
                    finishWithError("gt_runtime.start failed: " + formatPythonError());
                    ok = false;
                }
                Py_XDECREF(result);
            }

            Py_XDECREF(function);
            Py_XDECREF(argument);
            Py_DECREF(module);
        }
    }

    // 5. Finalize only after the bootstrap returned. If it timed out joining
    //    a component, Py_FinalizeEx would wait for that non-daemon thread;
    //    the bootstrap logs the timeout and returns anyway, so this is a
    //    best-effort finalize (the process is shutting down).
    if (0 != Py_IsInitialized())
    {
        if (Py_FinalizeEx() < 0)
        {
            PULSE_LOG_WARN("gt", "Py_FinalizeEx reported an error");
        }
    }

    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->finalized.store(true, std::memory_order_release);
    }

    {
        std::lock_guard lock(m_impl->doneMutex);
        m_impl->done = true;
    }
    m_impl->doneCv.notify_all();
    m_impl->running.store(false, std::memory_order_release);

    if (ok)
    {
        PULSE_LOG_INFO("gt", "interpreter thread exited cleanly");
    }
}

void Runtime::finishWithError(std::string message)
{
    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->lastError = std::move(message);
    }

    if (0 != Py_IsInitialized())
    {
        (void)Py_FinalizeEx();
    }

    {
        std::lock_guard lock(m_impl->mutex);
        m_impl->finalized.store(true, std::memory_order_release);
    }

    {
        std::lock_guard lock(m_impl->doneMutex);
        m_impl->done = true;
    }
    m_impl->doneCv.notify_all();
    m_impl->running.store(false, std::memory_order_release);
}

} // namespace pulse::gt
