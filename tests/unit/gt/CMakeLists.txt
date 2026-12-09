add_executable(test_gt_runtime
    test_gt_runtime.cpp
)
target_link_libraries(test_gt_runtime
    PRIVATE
        pulse::gt
        pulse::core
        pulse::logging
        GTest::gtest_main
)
include(GoogleTest)
gtest_discover_tests(test_gt_runtime)

# Separate binary: CPython cannot be initialized twice in one process. This
# one exercises the interpreter thread exiting before stop() is called.
add_executable(test_gt_runtime_selfexit
    test_gt_runtime_selfexit.cpp
)
target_link_libraries(test_gt_runtime_selfexit
    PRIVATE
        pulse::gt
        pulse::core
        pulse::logging
        GTest::gtest_main
)
include(GoogleTest)
gtest_discover_tests(test_gt_runtime_selfexit)
