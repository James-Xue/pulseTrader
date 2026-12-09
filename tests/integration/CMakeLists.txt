# tests/integration — cross-layer flows.
#
# The paper engine flow needs the SQLite trade recorder (history + PnL rows),
# so the target exists only in SQLite builds. P5 of the 2026-11-27 audit
# enabled this directory; previously it was commented out of tests/CMakeLists.
add_executable(test_integration_paper_flow
    test_paper_engine_flow.cpp
)
target_link_libraries(test_integration_paper_flow
    PRIVATE
        pulse::control
        pulse::risk
        pulse::execution
        pulse::exchange
        pulse::core
        pulse::strategy
        pulse::logging
        pulse::trade_recorder
        GTest::gtest_main
)
target_compile_definitions(test_integration_paper_flow
    PRIVATE PULSE_ENABLE_SQLITE=1)
include(GoogleTest)
gtest_discover_tests(test_integration_paper_flow)

# P4: the embedded GT runtime against a real SimAccountRuntime. No live
# engine and no credentials; the sim feed's REST backfill targets a closed
# port, so startup spends the documented 15 s warm-up fallback.
if(PULSE_ENABLE_GT)
    add_executable(test_integration_embedded_gt_sim
        test_embedded_gt_sim.cpp
    )
    target_link_libraries(test_integration_embedded_gt_sim
        PRIVATE
            pulse::control
            pulse::gt
            pulse::backtest
            pulse::risk
            pulse::execution
            pulse::exchange
            pulse::core
            pulse::strategy
            pulse::logging
            pulse::trade_recorder
            GTest::gtest_main
    )
    target_compile_definitions(test_integration_embedded_gt_sim
        PRIVATE
            PULSE_ENABLE_SQLITE=1
            PULSE_GT_SOURCE_DIR="${PROJECT_SOURCE_DIR}/gt")
    add_test(NAME embedded_gt_sim
             COMMAND test_integration_embedded_gt_sim)
    set_tests_properties(embedded_gt_sim PROPERTIES TIMEOUT 120)
endif()
