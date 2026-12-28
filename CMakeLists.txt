cmake_minimum_required(VERSION 3.16)
project(StockMarketOrderBook LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Options (CI turns most of them on; see .github/workflows/ci.yml).
option(ORDERBOOK_WERROR
       "Treat compiler warnings as errors (-Werror, /WX)" OFF)
option(ORDERBOOK_CHECK_INVARIANTS
       "Re-verify both books (checkInvariants) after every mutating call; for debug and fuzz builds" OFF)
set(ORDERBOOK_SANITIZE "" CACHE STRING
    "GCC/Clang sanitizers for every target, as passed to -fsanitize= (e.g. address,undefined or thread); ignored on MSVC")
option(ORDERBOOK_BENCH
       "Build the benchmark and register its checksum smoke test" ON)
set(ORDERBOOK_DIFF_ARGS "" CACHE STRING
    "Arguments for the differential_test CTest run, e.g. \"--seeds 60 --ops 1000\" for slow (Debug, debug-mode) builds; empty runs every profile at its CI size")

# Warnings, as an INTERFACE target that every target links privately.
# -Wno-missing-field-initializers (Clang only): Clang 18 reports fields left
# out of a C++20 designated initializer, which the code does on purpose to
# keep default member initializers; GCC never warns about that.
add_library(orderbook_warnings INTERFACE)
if(MSVC)
    target_compile_options(orderbook_warnings INTERFACE /W4 /permissive-)
    if(ORDERBOOK_WERROR)
        target_compile_options(orderbook_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(orderbook_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast
        $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-missing-field-initializers>)
    if(ORDERBOOK_WERROR)
        target_compile_options(orderbook_warnings INTERFACE -Werror)
    endif()
endif()

# Sanitizers apply to every target below, so they are set before any target
# is created.
if(ORDERBOOK_SANITIZE AND NOT MSVC)
    add_compile_options(-fsanitize=${ORDERBOOK_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${ORDERBOOK_SANITIZE})
endif()

# The two matching engines.
add_library(orderbook
    src/order_book.cpp
    src/fast_order_book.cpp
)
target_include_directories(orderbook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(orderbook PRIVATE orderbook_warnings)
if(ORDERBOOK_CHECK_INVARIANTS)
    target_compile_definitions(orderbook PUBLIC ORDERBOOK_CHECK_INVARIANTS)
endif()

# Interactive terminal front-end.
add_executable(orderbook_cli apps/orderbook_cli.cpp)
target_link_libraries(orderbook_cli PRIVATE orderbook orderbook_warnings)

# Benchmark (not a test; run it by hand: benchmark [workload|all] [reps] [opsScale] [opts]).
if(ORDERBOOK_BENCH)
    add_executable(benchmark bench/benchmark.cpp)
    target_link_libraries(benchmark PRIVATE orderbook orderbook_warnings)
endif()

# Tests. Every executable here is also built and run by the Makefile
# ('make' / 'make test').
include(CTest)
if(BUILD_TESTING)
    add_executable(unit_tests tests/unit_tests.cpp)
    target_link_libraries(unit_tests PRIVATE orderbook orderbook_warnings)
    add_test(NAME unit_tests COMMAND unit_tests)

    # tests/fuzz_core.h is included from tests/differential_test.cpp's own directory.
    # Without arguments it runs every profile at its CI size (about a minute
    # in Release); ORDERBOOK_DIFF_ARGS shrinks it for unoptimized builds, and
    # the nightly CI job runs it far longer (see .github/workflows/ci.yml).
    add_executable(differential_test tests/differential_test.cpp)
    target_link_libraries(differential_test PRIVATE orderbook orderbook_warnings)
    separate_arguments(ORDERBOOK_DIFF_ARGV UNIX_COMMAND "${ORDERBOOK_DIFF_ARGS}")
    add_test(NAME differential_test COMMAND differential_test ${ORDERBOOK_DIFF_ARGV})
    set_tests_properties(differential_test PROPERTIES TIMEOUT 3600)

    # Replaces the global operator new to fail every allocation of scripted
    # calls in turn: exception safety, and allocation-free cancel/reduce.
    add_executable(alloc_failure_test tests/alloc_failure_test.cpp)
    target_link_libraries(alloc_failure_test PRIVATE orderbook orderbook_warnings)
    add_test(NAME alloc_failure_test COMMAND alloc_failure_test)
    set_tests_properties(alloc_failure_test PROPERTIES TIMEOUT 300)

    # A reader thread must never see a torn (crossed or never-existing)
    # published touch. Also meant to run under ThreadSanitizer.
    find_package(Threads REQUIRED)
    add_executable(torn_touch_test tests/torn_touch_test.cpp)
    target_link_libraries(torn_touch_test PRIVATE orderbook orderbook_warnings Threads::Threads)
    add_test(NAME torn_touch COMMAND torn_touch_test)
    set_tests_properties(torn_touch PROPERTIES TIMEOUT 300)

    # Timing regression test for the empty-side bitmap rescan: optimized
    # (Release) builds only, label "perf", and not with per-call invariant
    # checks or sanitizers. The executable is always built.
    add_executable(perf_one_sided tests/perf_one_sided.cpp)
    target_link_libraries(perf_one_sided PRIVATE orderbook orderbook_warnings)
    if(NOT ORDERBOOK_CHECK_INVARIANTS AND NOT ORDERBOOK_SANITIZE)
        get_property(ORDERBOOK_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
        if(ORDERBOOK_MULTI_CONFIG)
            add_test(NAME perf_one_sided COMMAND perf_one_sided CONFIGURATIONS Release)
            set_tests_properties(perf_one_sided PROPERTIES LABELS perf)
        elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
            add_test(NAME perf_one_sided COMMAND perf_one_sided)
            set_tests_properties(perf_one_sided PROPERTIES LABELS perf)
        endif()
    endif()

    # CLI golden transcripts: one test per tests/cli/<case>.in. Each feeds the
    # case's input to orderbook_cli (NO_COLOR=1) and compares exit code,
    # stderr and stdout with the checked-in expected files; see
    # tests/cli/README.md. 'make check-cli' runs the same cases.
    file(GLOB ORDERBOOK_CLI_CASES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/*.in")
    foreach(case_input IN LISTS ORDERBOOK_CLI_CASES)
        get_filename_component(case_name "${case_input}" NAME_WE)
        add_test(NAME cli_${case_name}
                 COMMAND ${CMAKE_COMMAND}
                         "-DEXE=$<TARGET_FILE:orderbook_cli>"
                         "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/${case_name}"
                         "-DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_actual"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/run_cli_test.cmake")
        set_tests_properties(cli_${case_name} PROPERTIES LABELS cli TIMEOUT 120)
    endforeach()

    # Short benchmark run: timing is not asserted, but it exits non-zero if
    # the two engines' result checksums disagree on any workload. Skipped when
    # every call re-verifies the whole book: the benchmark's books hold tens of
    # thousands of orders, which makes that build quadratic.
    if(ORDERBOOK_BENCH AND NOT ORDERBOOK_CHECK_INVARIANTS)
        add_test(NAME benchmark_smoke COMMAND benchmark all 1 0.05 nolat)
        set_tests_properties(benchmark_smoke PROPERTIES LABELS bench TIMEOUT 600)
        # The workload names the results print are accepted on the command line.
        add_test(NAME benchmark_alias COMMAND benchmark sparse-wide 1 0.01 nolat)
        set_tests_properties(benchmark_alias PROPERTIES LABELS bench TIMEOUT 600)
    endif()
endif()
