cmake_minimum_required(VERSION 3.16)
project(StockMarketOrderBook LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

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

# Interactive terminal front-end.
add_executable(orderbook_cli apps/orderbook_cli.cpp)
target_link_libraries(orderbook_cli PRIVATE orderbook)
target_compile_options(orderbook_cli PRIVATE ${ORDERBOOK_WARNINGS})

# Tests.
include(CTest)
if(BUILD_TESTING)
    add_executable(unit_tests tests/unit_tests.cpp)
    target_link_libraries(unit_tests PRIVATE orderbook)
    target_compile_options(unit_tests PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME unit_tests COMMAND unit_tests)

    add_executable(differential_test tests/differential_test.cpp)
    target_link_libraries(differential_test PRIVATE orderbook)
    target_compile_options(differential_test PRIVATE ${ORDERBOOK_WARNINGS})
    add_test(NAME differential_test COMMAND differential_test)
endif()
