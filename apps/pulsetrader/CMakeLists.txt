# apps/pulsetrader/CMakeLists.txt — pulseTrader trading engine executable
#
# Wires all 9 layers into a single trading process.

add_executable(pulsetrader
    main.cpp
    backtest_cli.cpp
    kline_store_cli.cpp
)

target_link_libraries(pulsetrader
    PRIVATE
        pulse::strategy
        pulse::market
        pulse::risk
        pulse::execution
        pulse::ai
        pulse::heartbeat
        pulse::exchange
        pulse::logging
        pulse::core
)

target_link_libraries(pulsetrader PRIVATE pulse::control)
target_link_libraries(pulsetrader PRIVATE pulse::backtest)
target_link_libraries(pulsetrader PRIVATE pulse::funding)

if(PULSE_ENABLE_SQLITE)
    target_compile_definitions(pulsetrader PRIVATE PULSE_ENABLE_SQLITE=1)
    target_link_libraries(pulsetrader PRIVATE pulse::trade_recorder)
endif()

# In-process build of the same engine for the Qt client. Defining PULSE_EMBEDDED
# hides the headless main() and exports pulse::engine::runEmbedded; the client
# links this static library so the engine and the UI share one process.
add_library(pulse_engine_embedded STATIC
    main.cpp
    backtest_cli.cpp
    kline_store_cli.cpp
)

target_compile_definitions(pulse_engine_embedded PRIVATE PULSE_EMBEDDED=1)
target_include_directories(pulse_engine_embedded PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(pulse_engine_embedded
    PUBLIC
        pulse::strategy
        pulse::market
        pulse::risk
        pulse::execution
        pulse::ai
        pulse::heartbeat
        pulse::exchange
        pulse::logging
        pulse::core
        pulse::control
        pulse::backtest
        pulse::funding
)

if(PULSE_ENABLE_SQLITE)
    # PUBLIC: the client embeds the same EngineServices ABI, so the definition
    # must agree across the library and its consumers.
    target_compile_definitions(pulse_engine_embedded PUBLIC PULSE_ENABLE_SQLITE=1)
    target_link_libraries(pulse_engine_embedded PUBLIC pulse::trade_recorder)
endif()

add_library(pulse::engine_embedded ALIAS pulse_engine_embedded)

# P4: embedded GT runtime. The engine starts it in runTrade() when [gt] is
# enabled, for both the headless binary and the in-process client build.
if(PULSE_ENABLE_GT)
    target_link_libraries(pulsetrader PRIVATE pulse::gt)
    target_compile_definitions(pulsetrader PRIVATE PULSE_ENABLE_GT=1)

    # PUBLIC: the client compiles the same runTrade() with the same
    # definition, so the preprocessor view must agree.
    target_link_libraries(pulse_engine_embedded PUBLIC pulse::gt)
    target_compile_definitions(pulse_engine_embedded PUBLIC PULSE_ENABLE_GT=1)
endif()
