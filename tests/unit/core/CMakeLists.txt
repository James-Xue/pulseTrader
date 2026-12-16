add_executable(test_core
    testTypes.cpp
    testTimeUtil.cpp
    test_single_instance_guard.cpp
)

target_link_libraries(test_core
    PRIVATE
        pulse::core
        GTest::gtest_main
)

add_executable(test_config_loader
    test_config_loader.cpp
)

target_link_libraries(test_config_loader
    PRIVATE
        pulse::core
        GTest::gtest_main
)

add_executable(test_config_validator
    test_config_validator.cpp
    test_config_paper.cpp
    test_config_sim_account.cpp
)

target_link_libraries(test_config_validator
    PRIVATE
        pulse::core
        GTest::gtest_main
)

add_executable(test_config_real_accounts
    test_real_accounts.cpp
)

target_link_libraries(test_config_real_accounts
    PRIVATE
        pulse::core
        GTest::gtest_main
)

add_executable(test_param_change_log
    test_param_change_log.cpp
)

target_link_libraries(test_param_change_log
    PRIVATE
        pulse::core
        GTest::gtest_main
)

# Shared fill arithmetic (src/core/fill_math.hpp) — golden values pinned from
# BacktestAccount's pre-refactor formulas (2026-11-25).
add_executable(test_fill_math
    test_fill_math.cpp
)

target_link_libraries(test_fill_math
    PRIVATE
        pulse::core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(test_core)
gtest_discover_tests(test_config_loader)
gtest_discover_tests(test_config_validator)
gtest_discover_tests(test_config_real_accounts)
gtest_discover_tests(test_param_change_log)
gtest_discover_tests(test_fill_math)
