add_executable(test_exchange
    test_endpoint_router.cpp
    test_cfd_transfers.cpp
    test_gate_auth.cpp
    test_gate_rest_client.cpp
    test_gate_ws_channels.cpp
    test_gate_ws_client.cpp
    test_proxy_tunnel.cpp
)

target_link_libraries(test_exchange
    PRIVATE
        pulse::exchange
        GTest::gtest_main
)

# Tests include the shared HTTP mock server (tests/support/HttpMockServer.hpp).
target_include_directories(test_exchange
    PRIVATE
        ${PROJECT_SOURCE_DIR}/tests
)

include(GoogleTest)
gtest_discover_tests(test_exchange)
