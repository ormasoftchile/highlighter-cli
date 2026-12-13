cmake_minimum_required(VERSION 3.25)

project(highlight-cli
    VERSION 0.1.0
    DESCRIPTION "Scriptable highlight overlay for arbitrary Windows windows"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Toolchain pin (see README.md):
#   MSVC 19.44.x  (Visual Studio 2022 17.14, v143 toolset 14.44)
#   CMake >= 3.25 (developed against 3.30)
# ---------------------------------------------------------------------------
if(NOT MSVC)
    message(FATAL_ERROR "highlight-cli is Windows-only and builds with MSVC only (see README.md).")
endif()
if(MSVC_VERSION LESS 1944)
    message(FATAL_ERROR
        "highlight-cli is pinned to MSVC 19.44+ (VS 2022 17.14 / toolset 14.44). "
        "Found MSVC_VERSION=${MSVC_VERSION}. See README.md 'Toolchain'.")
endif()

# C++ standard: the pinned MSVC has no /std:c++26 switch — /std:c++latest is
# its C++26 draft mode (passed below). CMake's CXX26 dialect is not mappable to
# an MSVC flag in 3.30, and this design only needs C++23 library facilities
# (std::expected / std::print / ranges), so the declared floor is C++23 and the
# C++26 mode is enabled explicitly. See README "Toolchain".
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Core library: everything except the CLI entry point. Reused by the tests so
# they can drive the same parser/renderer the CLI uses where useful.
add_library(hl_core STATIC
    src/common.cpp
    src/selector.cpp
    src/locator.cpp
    src/render.cpp
    src/overlay.cpp)

target_include_directories(hl_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(hl_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS)
# /std:c++latest is C++26 ("latest") on the pinned MSVC; the code only relies on
# C++23 library facilities (std::expected / std::print / ranges) — see README.
target_compile_options(hl_core PUBLIC /std:c++latest /permissive- /W4 /EHsc /utf-8)
target_link_libraries(hl_core PUBLIC
    uiautomationcore
    d2d1
    dwrite
    dwmapi
    ole32
    oleaut32
    shcore
    gdi32
    user32
    advapi32)

add_executable(highlight-cli src/main.cpp)
target_link_libraries(highlight-cli PRIVATE hl_core)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
enable_testing()

# Parser/selector unit tests: no desktop required.
add_executable(selector_tests tests/selector_tests.cpp)
target_link_libraries(selector_tests PRIVATE hl_core)
add_test(NAME selector_tests COMMAND selector_tests)

# CLI contract tests: pin the argv surface and exit codes that an external
# consumer builds against (see tests/contract_tests.cpp).
add_executable(contract_tests tests/contract_tests.cpp)
target_link_libraries(contract_tests PRIVATE hl_core)
add_test(NAME contract_tests COMMAND contract_tests $<TARGET_FILE:highlight-cli>)
set_tests_properties(contract_tests PROPERTIES TIMEOUT 300)

# Acceptance tests (criteria 1-10): need a desktop session. Each criterion
# skips (rather than fails) when the environment cannot exercise it.
add_executable(acceptance_tests tests/acceptance_tests.cpp)
target_link_libraries(acceptance_tests PRIVATE hl_core)
target_compile_definitions(acceptance_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
add_test(NAME acceptance_tests
    COMMAND acceptance_tests $<TARGET_FILE:highlight-cli>)
set_tests_properties(acceptance_tests PROPERTIES TIMEOUT 900)
