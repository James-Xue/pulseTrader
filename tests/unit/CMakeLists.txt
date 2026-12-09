add_subdirectory(core)

# Uncomment as each module gets unit tests:
add_subdirectory(exchange)
add_subdirectory(execution)
add_subdirectory(logging)
add_subdirectory(market)
add_subdirectory(strategy)
add_subdirectory(risk)
add_subdirectory(ai)
add_subdirectory(heartbeat)
add_subdirectory(control)
add_subdirectory(grid)
add_subdirectory(funding)
add_subdirectory(backtest)

if(PULSE_ENABLE_SQLITE)
    add_subdirectory(trade_recorder)
endif()

# P4: embedded CPython host tests (only when the GT runtime is built).
if(PULSE_ENABLE_GT)
    add_subdirectory(gt)
endif()
