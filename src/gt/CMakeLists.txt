# src/gt — embedded CPython host for the GT strategy runtime (P4).
#
# Only configured when the top-level PULSE_ENABLE_GT option is ON. The
# interpreter is a shared library (Python3::Python); linking it PUBLIC here
# propagates the dependency and the CMake-provided include directories to the
# engine library and, through it, to the Qt client executable.

add_library(pulse_gt STATIC
    GtRuntime.cpp
    PtBridge.cpp
)
add_library(pulse::gt ALIAS pulse_gt)

target_include_directories(pulse_gt
    PUBLIC ${PROJECT_SOURCE_DIR}/src
)

target_link_libraries(pulse_gt
    PUBLIC
        pulse::control
        pulse::core
        pulse::logging
        nlohmann_json::nlohmann_json
        Python3::Python
)

# Default interpreter prefix (PyConfig.home). The engine can override it via
# [gt].python_home for a relocated Python installation.
target_compile_definitions(pulse_gt
    PRIVATE PULSE_GT_PYTHON_HOME="${PULSE_GT_PYTHON_HOME}"
)

target_compile_features(pulse_gt PUBLIC cxx_std_20)
