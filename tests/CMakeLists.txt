add_subdirectory(unit)

# Cross-layer flows (2026-11-27 audit P5). The paper flow needs the SQLite
# trade recorder (history + PnL rows), so the directory is SQLite-only.
if(PULSE_ENABLE_SQLITE)
    add_subdirectory(integration)
endif()

# P4: the embedded GT transport and bootstrap tests run as plain Python
# scripts against the vendored runtime; they do not need libpython.
if(PULSE_ENABLE_GT)
    add_test(NAME gt_embedded_transport
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/gt/tests/test_embedded_transport.py)
    add_test(NAME gt_runtime_bootstrap
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/gt/tests/test_runtime_bootstrap.py)
    set_tests_properties(gt_embedded_transport PROPERTIES TIMEOUT 60)
    set_tests_properties(gt_runtime_bootstrap PROPERTIES TIMEOUT 120)
endif()
