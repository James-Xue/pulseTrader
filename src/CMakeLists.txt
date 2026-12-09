add_subdirectory(core)

# Uncomment each module as it is implemented:
add_subdirectory(exchange)
add_subdirectory(market)
add_subdirectory(strategy)
add_subdirectory(heartbeat)
add_subdirectory(ai)
add_subdirectory(risk)
add_subdirectory(execution)
add_subdirectory(logging)
add_subdirectory(control)
add_subdirectory(grid)
add_subdirectory(funding)
add_subdirectory(backtest)

# P4: embedded CPython host for the GT runtime. Off by default; see the
# PULSE_ENABLE_GT option in the top-level CMakeLists.txt.
if(PULSE_ENABLE_GT)
    add_subdirectory(gt)
endif()

if(PULSE_ENABLE_SQLITE)
    add_subdirectory(trade_recorder)
endif()
