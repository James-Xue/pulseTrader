cmake_minimum_required(VERSION 3.25)

# vcpkg toolchain — must be set before project()
if(DEFINED ENV{VCPKG_ROOT} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "Vcpkg toolchain file")
endif()

project(pulseTrader
    VERSION     0.1.0
    DESCRIPTION "AI-driven scalping framework with adaptive strategy tuning via real-time social signals"
    LANGUAGES   CXX
)

# ---------------------------------------------------------------------------
# Global C++ standard
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD          20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS        OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Build options
# ---------------------------------------------------------------------------
option(PULSE_BUILD_TESTS   "Build unit and integration tests" ON)
option(PULSE_BUILD_DEMOS   "Build demo programs"              OFF)
option(PULSE_ENABLE_SQLITE "Enable SQLite trade recorder"     OFF)
# The Qt client is a standalone CMake project under client/qt. It is off by
# default so the engine configure path stays byte-identical.
option(PULSE_BUILD_QT_CLIENT "Build the Qt 6 client under client/qt" OFF)
# Fetch third-party dependencies at configure time instead of using system
# packages. Intended for Windows machines with CMake + MSVC + Qt only; CURL and
# OpenSSL still need prebuilt binaries (see cmake/DependenciesFetch.cmake).
option(PULSE_USE_FETCHCONTENT "Fetch dependencies instead of using system packages" OFF)
# P4: embed CPython 3.14 and the vendored GT runtime in the engine/client
# process. OFF keeps the engine Python-free and the configure path unchanged.
option(PULSE_ENABLE_GT "Embed the GT CPython runtime (requires python3-embed)" OFF)

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------
include(cmake/compiler_flags.cmake)

# ---------------------------------------------------------------------------
# Third-party dependencies
# ---------------------------------------------------------------------------
if(PULSE_USE_FETCHCONTENT)
    # No package manager required: header-only libraries are fetched and built
    # by CMake. CURL and OpenSSL must still be provided as binaries
    # (-DCURL_ROOT, -DOPENSSL_ROOT_DIR) because both are platform-specific C
    # libraries that cannot be header-only.
    include(cmake/DependenciesFetch.cmake)
else()
    find_package(nlohmann_json CONFIG REQUIRED)
    find_package(spdlog        CONFIG REQUIRED)
    find_package(fmt           CONFIG REQUIRED)
    find_package(toml11        CONFIG REQUIRED)

    # asio and websocketpp ship headers only; CONFIG mode may not be available
    # on all vcpkg triples — fall back to finding the include path manually.
    # asio include dir is hoisted so exchange and control targets share it.
    find_package(asio        CONFIG QUIET)
    find_package(websocketpp CONFIG QUIET)

    find_path(PULSE_ASIO_INCLUDE_DIR asio.hpp)
    if(NOT PULSE_ASIO_INCLUDE_DIR)
        message(FATAL_ERROR
            "asio.hpp not found. Install via vcpkg or apt (libasio-dev), or "
            "configure with -DPULSE_USE_FETCHCONTENT=ON.")
    endif()
endif()

find_package(CURL          REQUIRED)
find_package(OpenSSL       REQUIRED)

# P4: embedded GT runtime. Python3::Python is a shared library target; link it
# PUBLIC from pulse::gt so the final executable records the runtime dependency.
# The interpreter's base prefix is baked in as the default PyConfig home; the
# engine may override it through [gt].python_home.
if(PULSE_ENABLE_GT)
    find_package(Python3 3.14 REQUIRED COMPONENTS Interpreter Development.Embed)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c "import sys; print(sys.base_prefix)"
        OUTPUT_VARIABLE PULSE_GT_PYTHON_HOME
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _pulse_python_prefix_result)
    if(NOT _pulse_python_prefix_result EQUAL 0 OR PULSE_GT_PYTHON_HOME STREQUAL "")
        message(FATAL_ERROR
            "Could not determine the Python base prefix from ${Python3_EXECUTABLE}")
    endif()
    message(STATUS "GT runtime: Python ${Python3_VERSION} at ${PULSE_GT_PYTHON_HOME}")
endif()

if(PULSE_BUILD_TESTS)
    if(NOT PULSE_USE_FETCHCONTENT)
        find_package(GTest CONFIG REQUIRED)
    endif()
    enable_testing()
endif()

if(PULSE_ENABLE_SQLITE)
    find_package(SQLiteCpp CONFIG REQUIRED)
endif()

# ---------------------------------------------------------------------------
# Subdirectories
# ---------------------------------------------------------------------------
add_subdirectory(src)

if(PULSE_BUILD_TESTS)
    add_subdirectory(tests)
endif()

if(PULSE_BUILD_DEMOS)
    add_subdirectory(demos)
endif()

add_subdirectory(tools)
add_subdirectory(apps)

if(PULSE_BUILD_QT_CLIENT)
    add_subdirectory(client/qt)
endif()
