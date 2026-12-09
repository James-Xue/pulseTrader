// PtBridge.cpp — the `_ptbridge` builtin module.
//
// Python calls into the engine through three functions:
//
//   call(method, params_json, stack) -> JSON envelope string
//       {"result": ...} or {"error": {"code", "message"}}. The GIL is
//       released around the control call: a REST-bound handler can take
//       seconds, and holding the GIL would freeze every GT thread.
//
//   wait_push(stack, timeout_ms) -> notification line or None
//       Blocks up to the timeout, WITH THE GIL RELEASED, on the stack's
//       bounded push queue. The line is the exact JSON-RPC notification the
//       socket sessions receive.
//
//   should_stop() -> bool
//       The host's stop flag. gt_runtime.start() polls it from Python.
//
// The module has no per-interpreter state (PyImport_AppendInittab runs
// before start()), so the functions resolve the active runtime through
// pulse::gt::activeRuntime().

#include <Python.h>

#include "gt/GtRuntime.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace
{

/// call(method: str, params_json: str, stack: str) -> str
PyObject *bridgeCall(PyObject * /*self*/, PyObject *args)
{
    const char *method = nullptr;
    const char *paramsJson = nullptr;
    const char *stack = nullptr;

    if (!PyArg_ParseTuple(args, "sss", &method, &paramsJson, &stack))
    {
        return nullptr;
    }

    pulse::gt::Runtime *runtime = pulse::gt::activeRuntime();

    if (nullptr == runtime)
    {
        PyErr_SetString(PyExc_RuntimeError, "GT runtime is not active");
        return nullptr;
    }

    nlohmann::json params = nlohmann::json::parse(paramsJson, nullptr, false);

    if (params.is_discarded())
    {
        params = nlohmann::json::object();
    }

    pulse::control::RpcResult result;

    // Release the GIL for the engine call. PyEval_SaveThread returns the
    // thread state only while the caller holds the GIL (true here: we are
    // inside a Python call), and RestoreThread reacquires it.
    PyThreadState *saved = PyEval_SaveThread();

    try
    {
        result = runtime->controlCall(stack, method, params);
    }
    catch (...)
    {
        PyEval_RestoreThread(saved);
        PyErr_SetString(PyExc_RuntimeError, "in-process control call threw an unknown error");
        return nullptr;
    }

    PyEval_RestoreThread(saved);

    nlohmann::json envelope;

    if (pulse::ok(result))
    {
        envelope["result"] = pulse::value(result);
    }
    else
    {
        const pulse::PulseError &failure = pulse::error(result);
        envelope["error"] = {
            { "code", static_cast<int>(failure.code) },
            { "message", failure.message },
        };
    }

    const std::string text = envelope.dump();
    return PyUnicode_DecodeUTF8(text.data(), static_cast<Py_ssize_t>(text.size()), "strict");
}

/// wait_push(stack: str, timeout_ms: int) -> str | None
PyObject *bridgeWaitPush(PyObject * /*self*/, PyObject *args)
{
    const char *stack = nullptr;
    long long timeoutMs = 0;

    if (!PyArg_ParseTuple(args, "sL", &stack, &timeoutMs))
    {
        return nullptr;
    }

    pulse::gt::Runtime *runtime = pulse::gt::activeRuntime();

    if (nullptr == runtime)
    {
        Py_RETURN_NONE;
    }

    std::optional<std::string> line;
    PyThreadState *saved = PyEval_SaveThread();

    try
    {
        line = runtime->waitPush(stack, timeoutMs);
    }
    catch (...)
    {
        PyEval_RestoreThread(saved);
        PyErr_SetString(PyExc_RuntimeError, "push queue wait failed");
        return nullptr;
    }

    PyEval_RestoreThread(saved);

    if (!line.has_value())
    {
        Py_RETURN_NONE;
    }

    return PyUnicode_DecodeUTF8(line->data(), static_cast<Py_ssize_t>(line->size()), "strict");
}

/// should_stop() -> bool
PyObject *bridgeShouldStop(PyObject * /*self*/, PyObject * /*args*/)
{
    pulse::gt::Runtime *runtime = pulse::gt::activeRuntime();

    if (nullptr == runtime)
    {
        Py_RETURN_TRUE;
    }

    return PyBool_FromLong(runtime->stopRequested() ? 1 : 0);
}

/// publish_status(json_string) -> bool
///
/// Private publication channel for the Python bootstrap's liveness snapshot.
/// Deliberately NOT a control method: control method names become MCP tool
/// names, and a client that could call this could forge GT status.
PyObject *bridgePublishStatus(PyObject * /*self*/, PyObject *args)
{
    const char *payload = nullptr;

    if (!PyArg_ParseTuple(args, "s", &payload))
    {
        return nullptr;
    }

    pulse::gt::Runtime *runtime = pulse::gt::activeRuntime();

    if (nullptr == runtime)
    {
        Py_RETURN_FALSE;
    }

    nlohmann::json snapshot = nlohmann::json::parse(payload, nullptr, false);

    if (snapshot.is_discarded())
    {
        PyErr_SetString(PyExc_ValueError, "publish_status: invalid JSON");
        return nullptr;
    }

    try
    {
        runtime->setStatusSnapshot(std::move(snapshot));
    }
    catch (const std::exception &exception)
    {
        PyErr_SetString(PyExc_RuntimeError, exception.what());
        return nullptr;
    }

    Py_RETURN_TRUE;
}

PyMethodDef kBridgeMethods[] = {
    { "call", bridgeCall, METH_VARARGS, "call(method, params_json, stack) -> JSON envelope string" },
    { "wait_push", bridgeWaitPush, METH_VARARGS, "wait_push(stack, timeout_ms) -> notification line or None" },
    { "should_stop", bridgeShouldStop, METH_NOARGS, "should_stop() -> True when the host asked the runtime to stop" },
    { "publish_status",
        bridgePublishStatus,
        METH_VARARGS,
        "publish_status(json_string) -> True when the snapshot was accepted" },
    { nullptr, nullptr, 0, nullptr },
};

PyModuleDef kBridgeModule = {
    PyModuleDef_HEAD_INIT,
    "_ptbridge",
    "In-process pulseTrader control bridge (embedded GT runtime).",
    -1,
    kBridgeMethods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

PyMODINIT_FUNC PyInit__ptbridge(void)
{
    return PyModule_Create(&kBridgeModule);
}
