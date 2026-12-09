cmake_minimum_required(VERSION 3.16)
project(synql_cpp VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Optimised SQLite by default (an unspecified build type compiles sqlite3.c without any -O flag)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(SYNQL_BUILD_DASHBOARD   "Build the web dashboard (downloads cpp-httplib)" ON)
option(SYNQL_BUILD_TESTS       "Build the test suite (run it with ctest)"        ON)
option(SYNQL_BUILD_EXPERIMENTS "Build experiments/ and tools/"                   ON)

# Silence the CMP0135 warning for URL downloads on CMake >= 3.24
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

include(FetchContent)

# ---------------------------------------------------------------- dependencies
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(
    sqlite3
    URL https://www.sqlite.org/2024/sqlite-amalgamation-3450200.zip
)
FetchContent_MakeAvailable(sqlite3)

add_library(sqlite3_lib STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
target_include_directories(sqlite3_lib PUBLIC ${sqlite3_SOURCE_DIR})
if(UNIX AND NOT APPLE)
    target_link_libraries(sqlite3_lib PUBLIC pthread dl)
endif()

# ---------------------------------------------------------------- core library
add_library(synql
    src/schema.cpp
    src/replica.cpp
    src/scenarios.cpp
    src/workload.cpp
)
target_include_directories(synql PUBLIC include)
target_link_libraries(synql PUBLIC sqlite3_lib nlohmann_json::nlohmann_json)

# ---------------------------------------------------------------- examples
add_executable(synql_demo examples/demo.cpp)
target_link_libraries(synql_demo PRIVATE synql)

add_executable(custom_sql examples/custom_sql.cpp)
target_link_libraries(custom_sql PRIVATE synql)

# ---------------------------------------------------------------- dashboard
# The logic (DashboardState) is a separate library so the tests can use it without an HTTP server.
add_library(synql_dashboard_core STATIC dashboard/dashboard_state.cpp)
target_include_directories(synql_dashboard_core PUBLIC dashboard)
target_link_libraries(synql_dashboard_core PUBLIC synql)

if(SYNQL_BUILD_DASHBOARD)
    # Keep optional TLS/compression backends out, so the build is the same on every machine
    set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_ZLIB_IF_AVAILABLE    OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_BROTLI_IF_AVAILABLE  OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        httplib
        URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.18.3.tar.gz
    )
    FetchContent_MakeAvailable(httplib)

    add_executable(dashboard dashboard/main.cpp)
    target_link_libraries(dashboard PRIVATE synql_dashboard_core httplib::httplib)
    # so ./build/dashboard finds the web files whatever the current directory is
    target_compile_definitions(dashboard PRIVATE SYNQL_WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/dashboard/web")
endif()

# ---------------------------------------------------------------- experiments and tools
if(SYNQL_BUILD_EXPERIMENTS)
    add_executable(txn_atomicity experiments/txn_atomicity.cpp)
    target_link_libraries(txn_atomicity PRIVATE synql)

    # replays a JSON script of operations (used by tools/parity/compare.py to diff against the Python reference)
    add_executable(synql_replay tools/replay.cpp)
    target_link_libraries(synql_replay PRIVATE synql)
endif()

# ---------------------------------------------------------------- tests
if(SYNQL_BUILD_TESTS)
    enable_testing()
    add_executable(synql_tests
        tests/test_main.cpp
        tests/test_synql.cpp
        tests/test_sql_layer.cpp
        tests/test_transactions.cpp
        tests/test_repo_parity.cpp
        tests/test_dashboard.cpp
    )
    target_include_directories(synql_tests PRIVATE tests)
    target_link_libraries(synql_tests PRIVATE synql synql_dashboard_core)
    add_test(NAME synql_tests COMMAND synql_tests)
endif()
