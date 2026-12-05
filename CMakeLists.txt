cmake_minimum_required(VERSION 3.16)
project(StockMarketOrderBook LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(ORDERBOOK_CHECK_INVARIANTS
       "Re-verify both books (checkInvariants) after every mutating call; for debug and fuzz builds" OFF)

if(MSVC)
    set(ORDERBOOK_WARNINGS /W4 /permissive-)
else()
    set(ORDERBOOK_WARNINGS -Wall -Wextra -Wpedantic)
endif()

# The two matching engines.
add_library(orderbook
    src/order_book.cpp
    src/fast_order_book.cpp
)
target_include_directories(orderbook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(orderbook PRIVATE ${ORDERBOOK_WARNINGS})
if(ORDERBOOK_CHECK_INVARIANTS)
    target_compile_definitions(orderbook PUBLIC ORDERBOOK_CHECK_INVARIANTS)
endif()

# Interactive terminal front-end.
add_executable(orderbook_cli apps/orderbook_cli.cpp)
target_link_libraries(orderbook_cli PRIVATE orderbook)
target_compile_options(orderbook_cli PRIVATE ${ORDERBOOK_WARNINGS})

# Benchmark (not a test; run it by hand: benchmark [workload|all] [reps] [opsScale] [opts]).
add_executable(benchmark bench/benchmark.cpp)
target_link_libraries(benchmark PRIVATE orderbook)
target_compile_options(benchmark PRIVATE ${ORDERBOOK_WARNINGS})

# Tests.
include(CTest)
if(BUILD_TESTING)
    add_executable(unit_tests tests/unit_tests.cpp)
    target_link_libraries(unit_tests PRIVATE orderbook)
    target_compile_options(unit_tests PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME unit_tests COMMAND unit_tests)

    # tests/fuzz_core.h is included from tests/differential_test.cpp's own directory.
    add_executable(differential_test tests/differential_test.cpp)
    target_link_libraries(differential_test PRIVATE orderbook)
    target_compile_options(differential_test PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME differential_test COMMAND differential_test)

    # Replaces the global operator new to fail every allocation of scripted
    # calls in turn: exception safety, and allocation-free cancel/reduce.
    add_executable(alloc_failure_test tests/alloc_failure_test.cpp)
    target_link_libraries(alloc_failure_test PRIVATE orderbook)
    target_compile_options(alloc_failure_test PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME alloc_failure_test COMMAND alloc_failure_test)

    # A reader thread must never see a torn (crossed or never-existing)
    # published touch. Also meant to run under ThreadSanitizer.
    find_package(Threads REQUIRED)
    add_executable(torn_touch_test tests/torn_touch_test.cpp)
    target_link_libraries(torn_touch_test PRIVATE orderbook Threads::Threads)
    target_compile_options(torn_touch_test PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME torn_touch COMMAND torn_touch_test)
    set_tests_properties(torn_touch PROPERTIES TIMEOUT 300)

    # Timing regression test for the empty-side bitmap rescan: optimized
    # (Release) builds only, label "perf", and not with per-call invariant
    # checks. The executable is always built.
    add_executable(perf_one_sided tests/perf_one_sided.cpp)
    target_link_libraries(perf_one_sided PRIVATE orderbook)
    target_compile_options(perf_one_sided PRIVATE ${ORDERBOOK_WARNINGS})
    if(NOT ORDERBOOK_CHECK_INVARIANTS)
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
    if(NOT ORDERBOOK_CHECK_INVARIANTS)
        add_test(NAME benchmark_smoke COMMAND benchmark all 1 0.05 nolat)
    endif()
endif()
