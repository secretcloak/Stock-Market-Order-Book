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

    # Short benchmark run: timing is not asserted, but it exits non-zero if
    # the two engines' result checksums disagree on any workload. Skipped when
    # every call re-verifies the whole book: the benchmark's books hold tens of
    # thousands of orders, which makes that build quadratic.
    if(NOT ORDERBOOK_CHECK_INVARIANTS)
        add_test(NAME benchmark_smoke COMMAND benchmark all 1 0.05 nolat)
    endif()
endif()
