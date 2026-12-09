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

# P5: the embedded paper entry point (runEmbedded(..., paper=true)) is defined
# in this directory's library, so the integration test lives here rather than
# in tests/ (which is configured before apps/ and cannot see the alias).
if(PULSE_BUILD_TESTS)
    add_executable(test_embedded_paper_engine
        ${PROJECT_SOURCE_DIR}/tests/integration/test_embedded_paper_engine.cpp
    )
    target_link_libraries(test_embedded_paper_engine
        PRIVATE
            pulse::engine_embedded
            GTest::gtest_main
    )
    if(PULSE_ENABLE_SQLITE)
        target_compile_definitions(test_embedded_paper_engine
            PRIVATE PULSE_ENABLE_SQLITE=1)
    endif()
    add_test(NAME embedded_paper_engine
             COMMAND test_embedded_paper_engine)
    set_tests_properties(embedded_paper_engine PROPERTIES TIMEOUT 120)
endif()
