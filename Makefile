# Simple alternative to CMake for g++/clang++ (Linux, macOS, MSYS2/MinGW).
#   make            build everything into build/
#   make test       build and run the unit + differential tests and a short
#                   benchmark smoke run (cross-engine checksums)
#   make bench      build and run the full benchmark (BENCH_ARGS to override)
#   make run        start the interactive CLI
#   make clean
#
#   make CHECK_INVARIANTS=1   re-verify both books after every mutating call
#   make BUILD=build-dbg CXXFLAGS="..."   separate build dir / flags
CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CPPFLAGS += -Iinclude
ifneq ($(CHECK_INVARIANTS),)
CPPFLAGS += -DORDERBOOK_CHECK_INVARIANTS
endif

BUILD := build
EXE   := $(if $(filter Windows_NT,$(OS)),.exe,)

LIB_SRC := src/order_book.cpp src/fast_order_book.cpp
LIB_OBJ := $(LIB_SRC:%.cpp=$(BUILD)/%.o)
HEADERS := $(wildcard include/orderbook/*.h)

CLI   := $(BUILD)/orderbook_cli$(EXE)
UNIT  := $(BUILD)/unit_tests$(EXE)
DIFF  := $(BUILD)/differential_test$(EXE)
BENCH := $(BUILD)/benchmark$(EXE)

BENCH_ARGS       ?= all 5 1
BENCH_SMOKE_ARGS := all 1 0.05 nolat

.PHONY: all test bench run clean

all: $(CLI) $(UNIT) $(DIFF) $(BENCH)

$(BUILD)/%.o: %.cpp $(HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/tests/differential_test.o: tests/fuzz_core.h

$(CLI): $(BUILD)/apps/orderbook_cli.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(UNIT): $(BUILD)/tests/unit_tests.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(DIFF): $(BUILD)/tests/differential_test.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BENCH): $(BUILD)/bench/benchmark.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

test: $(UNIT) $(DIFF) $(BENCH)
	$(UNIT)
	$(DIFF)
ifeq ($(CHECK_INVARIANTS),)
	$(BENCH) $(BENCH_SMOKE_ARGS)
endif

bench: $(BENCH)
	$(BENCH) $(BENCH_ARGS)

run: $(CLI)
	$(CLI)

clean:
	rm -rf $(BUILD)
