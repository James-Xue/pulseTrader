# tests/unit/trade_recorder/CMakeLists.txt

add_executable(test_trade_recorder_unit
    test_trade_recorder.cpp
    test_trade_queries.cpp
    test_market_recorder.cpp
    test_strategy_summary.cpp
    test_signal_recorder.cpp
    test_trade_attribution.cpp
)

target_link_libraries(test_trade_recorder_unit
    PRIVATE
        pulse::trade_recorder
        pulse::execution
        SQLiteCpp
        GTest::gtest_main
)

# Requirement #27: committed attribution fixture + the legacy epoch fixture
# used to prove v1 -> v5 migration and unpaired reconciliation.
target_compile_definitions(test_trade_recorder_unit
    PRIVATE
        PULSE_ATTRIBUTION_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/fixtures/attribution"
        PULSE_RECONCILIATION_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/fixtures/reconciliation"
)

include(GoogleTest)
gtest_discover_tests(test_trade_recorder_unit)
