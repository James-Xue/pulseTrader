# src/control — Control plane: JSON-RPC socket + CLI REPL + MCP stdio server
# ---------------------------------------------------------------------------
# Exposes the trading engine over:
#   1. OrderFlowExecutor — extracted order execution flow (aggregator + manual)
#   2. OrderIdempotency  — open_order duplicate suppression (client_order_id)
#   3. EngineServices    — thread-safe service bundle for all control methods
#   4. JsonRpcServer     — TCP control socket (newline-delimited JSON-RPC 2.0)
#   5. ControlClient     — blocking client for cli/mcp subcommands
#   6. CommandParser     — REPL command grammar shared by embedded/remote CLI
#   7. McpServer         — stdio MCP (Model Context Protocol) server
# ---------------------------------------------------------------------------
add_library(pulse_control STATIC
    OrderFlowExecutor.cpp
    OrderIdempotency.cpp
    EngineServices.cpp
    CfdTicketResolver.cpp
    ManualHedgeRegistry.cpp
    SimAccountRuntime.cpp
    RealAccountRuntime.cpp
    JsonRpcServer.cpp
    ControlClient.cpp
    CommandParser.cpp
    McpServer.cpp
    DecisionIntake.cpp
)
add_library(pulse::control ALIAS pulse_control)

target_include_directories(pulse_control
    PUBLIC ${PROJECT_SOURCE_DIR}/src
    # PUBLIC: ControlClient.hpp and JsonRpcServer.hpp include asio headers, so
    # consumers of this library need the same include path.
    SYSTEM PUBLIC ${PULSE_ASIO_INCLUDE_DIR}
)

target_link_libraries(pulse_control
    PUBLIC
        pulse::core
        pulse::logging
        pulse::strategy
        pulse::risk
        pulse::execution
        pulse::market
        pulse::exchange
        pulse::grid
        nlohmann_json::nlohmann_json
    PRIVATE
        spdlog::spdlog
        fmt::fmt
        # TLS for the control socket (M-Q4). OpenSSL already reached this
        # target transitively through pulse::exchange; make it explicit so the
        # dependency does not break if that layer changes.
        OpenSSL::SSL
        OpenSSL::Crypto
)

if(PULSE_ENABLE_SQLITE)
    target_compile_definitions(pulse_control PRIVATE PULSE_ENABLE_SQLITE=1)
    target_link_libraries(pulse_control PRIVATE pulse::trade_recorder)
endif()

target_compile_features(pulse_control PUBLIC cxx_std_20)
