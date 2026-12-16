add_executable(test_execution_unit
    test_cfd_position_history.cpp
    test_execution_report.cpp
    test_order_executor.cpp
    test_order_tracker.cpp
    test_exchange_stop_plan.cpp
    test_paper_account.cpp
    test_paper_account_store.cpp
    test_paper_venue.cpp
)

target_link_libraries(test_execution_unit
    PRIVATE
        pulse::execution
        GTest::gtest_main
)

# Tests include the shared HTTP mock server (tests/support/HttpMockServer.hpp).
target_include_directories(test_execution_unit
    PRIVATE
        ${PROJECT_SOURCE_DIR}/tests
)

include(GoogleTest)
gtest_discover_tests(test_execution_unit)
