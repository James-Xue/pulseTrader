#pragma once
// embedded_api.hpp — in-process entry point for the trading engine.
//
// apps/pulsetrader/main.cpp is also compiled into the static library
// `pulse::engine_embedded` with PULSE_EMBEDDED defined. That build hides the
// headless main() and exports the functions below, so the Qt client can run
// the same engine — live stack plus [sim_account] — on a worker thread and
// dispatch control methods straight into the engine's MethodRegistry, with no
// socket between the UI and the engine.
//
// This header is the only contract between the client and the embedded build;
// keep it free of Qt types so the headless sources stay Qt-independent.

#include "control/JsonRpcServer.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace pulse::control
{
class EngineServices;
}

namespace pulse::engine
{

/// One ready engine stack. `registry` is the same MethodRegistry the control
/// socket serves, so a local caller sees byte-identical JSON shapes.
struct EmbeddedStack
{
    std::uint16_t port{ 0 };
    control::EngineServices *services{ nullptr };
    const control::MethodRegistry *registry{ nullptr };
    /// true for the co-hosted [sim_account] stack, false for the live book.
    bool simulated{ false };
    /// The stack's JSON-RPC server, or null when [control] is disabled. It
    /// outlives the engine and is the registration point for in-process push
    /// observers (the embedded GT runtime). Appended last so existing
    /// positional aggregate initializers keep their meaning.
    control::JsonRpcServer *server{ nullptr };
    /// True for the primary live stack only. Follower stacks from
    /// [[real_accounts]] publish simulated=false too, but must not replace
    /// the primary "live" slot in EmbeddedEngine/MCP routing.
    bool primary{ true };
};

/// Invoked on the engine thread as soon as a stack is ready: the live stack
/// once EngineServices exists, the sim stack once [sim_account] has started.
/// Callers must marshal to their own thread before touching UI state.
using StackReady = std::function<void(const EmbeddedStack &)>;

/// Invoked on the engine thread when runTrade() is leaving and its stack
/// frames (including every MethodRegistry) are still alive, immediately
/// before they are destroyed.
///
/// The client dispatches control methods through a thread pool, so a call
/// can be in flight while the engine stops. This hook is the only point where
/// the client can (1) reject new dispatches and (2) wait for the in-flight
/// ones before the registry frames die. Without it a live→paper switch can
/// dereference a destroyed registry (2026-12-12 segfault).
using StackStopping = std::function<void()>;

/// Run the engine on the calling thread until requestStop() is called.
/// `configPath` is a normal engine TOML (the client's generated profile).
/// `paper` must agree with the config's [paper] enabled flag, exactly like the
/// headless `paper` subcommand; a mismatch aborts with a diagnostic.
/// `onStackStopping` runs on the engine thread before the registries die;
/// pass an empty function when no local dispatch is possible.
/// Returns the same exit code the headless binary would use.
int runEmbedded(const std::string &configPath, StackReady onStackReady,
                StackStopping onStackStopping, bool paper = false);

/// Ask runEmbedded() to leave its main loop and shut the engine down.
void requestStop();

} // namespace pulse::engine
