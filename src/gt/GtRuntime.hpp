#pragma once
// GtRuntime.hpp — embedded CPython host for the GT strategy runtime.
//
// P4 of docs/single-process-client.md. The engine and the Qt client share one
// process; this class hosts an isolated CPython 3.14 interpreter on a
// dedicated thread and runs the vendored GT live runtime (team runner + XAU
// pack executor) there. Python reaches the engine through the `_ptbridge`
// builtin module, which dispatches into the same MethodRegistry the control
// socket serves; push events (market.kline / order.update) arrive through
// JsonRpcServer push observers into per-stack queues that Python drains with
// wait_push().
//
// Threading contract:
//  - the interpreter is initialized, used and finalized on ONE dedicated
//    thread; the GUI and engine threads never enter Python;
//  - bridge calls release the GIL around the engine call and around queue
//    waits, so a slow REST round trip never freezes the other GT threads;
//  - postPushLine() is called from market-data/order threads and only
//    enqueues into a bounded queue: it never blocks and never calls Python.
//
// The GT strategy threads are joined by gt_runtime.start() before the
// interpreter is finalized (bounded by the bootstrap's join timeout).

#include "control/JsonRpcServer.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace pulse::gt
{

struct Options
{
    /// Directory containing gt_runtime.py and the vendored app/ package.
    std::string pythonRoot;
    /// Python installation prefix (usually /usr). Empty uses the build-time
    /// value detected by CMake from the interpreter used to configure.
    std::string pythonHome;
    /// JSON document handed to gt_runtime.start().
    std::string configJson;
    /// Account book the runtime targets ("sim" in P4). Reported by status().
    std::string stack = "sim";
    /// Configured components, reported by status() without asking Python.
    bool teamEnabled = false;
    bool xauPackEnabled = false;
};

class Runtime
{
  public:
    /// In-process control dispatcher supplied by the engine. `stack` is
    /// "sim" or "live"; the JSON parameter object is passed to the control
    /// handler UNCHANGED (no stack field is injected).
    using ControlCaller = std::function<
        control::RpcResult(const std::string &stack, const std::string &method, const nlohmann::json &params)>;

    Runtime();
    ~Runtime();

    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;
    Runtime(Runtime &&) = delete;
    Runtime &operator=(Runtime &&) = delete;

    /// Start the interpreter thread. Returns false when another runtime is
    /// active, when pythonRoot is empty/missing, or when a previous
    /// interpreter was already finalized (CPython is not re-initializable).
    [[nodiscard]] bool start(const Options &options, ControlCaller caller);

    /// Set the stop flag and join the interpreter thread (bounded). Idempotent.
    /// The GT bootstrap joins its component threads before start() returns,
    /// so finalization never runs underneath a live GT thread.
    void stop();

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool stopRequested() const noexcept;
    [[nodiscard]] std::string lastError() const;

    /// Process-global runtime status for the control plane (get_gt_status).
    ///
    /// Never touches Python and never blocks on the interpreter thread: it
    /// returns the atomic flags, the configured stack/components, the last
    /// error and the most recent snapshot published by the Python bootstrap
    /// through _ptbridge.publish_status. The JSON is small and suitable for a
    /// 2 s UI poll.
    [[nodiscard]] nlohmann::json status() const;

    /// Replace the Python-published snapshot (gt.runtime/1). Rejects a
    /// non-object or a payload larger than 64 KiB; publication is on the
    /// private _ptbridge surface, never a control method.
    void setStatusSnapshot(nlohmann::json snapshot);

    /// Enqueue one notification line for Python's wait_push(stack). Called by
    /// JsonRpcServer observers on market-data/order threads.
    void postPushLine(const std::string &stack, std::string line);

    /// Bridge entry points, also used by the _ptbridge builtin module.
    [[nodiscard]] control::RpcResult
    controlCall(const std::string &stack, const std::string &method, const nlohmann::json &params);
    [[nodiscard]] std::optional<std::string> waitPush(const std::string &stack, std::int64_t timeoutMs);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    /// Interpreter thread body: initialize, run gt_runtime.start(), finalize.
    void runInterpreter();

    /// Record lastError and mark the interpreter thread finished.
    void finishWithError(std::string message);
};

/// The runtime the _ptbridge module dispatches into, or null outside a start.
[[nodiscard]] Runtime *activeRuntime() noexcept;

} // namespace pulse::gt
