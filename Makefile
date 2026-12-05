# Simple alternative to CMake for g++/clang++ (Linux, macOS, MSYS2/MinGW).
#   make            build everything into build/
#   make test       build and run every test (unit, differential, allocation
#                   failure, torn published touch, one-sided perf regression,
#                   CLI golden transcripts) and a short benchmark smoke run
#                   (cross-engine checksums)
#   make check-cli  only the CLI golden-transcript tests (tests/cli/)
#   make bench      build and run the full benchmark (BENCH_ARGS to override)
#   make run        start the interactive CLI
#   make clean
#
#   make CHECK_INVARIANTS=1   re-verify both books after every mutating call
#   make BUILD=build-dbg CXXFLAGS="..."   separate build dir / flags
CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CPPFLAGS += -Iinclude
THREAD_LIBS ?= -pthread
ifneq ($(CHECK_INVARIANTS),)
CPPFLAGS += -DORDERBOOK_CHECK_INVARIANTS
endif

BUILD := build
EXE   := $(if $(filter Windows_NT,$(OS)),.exe,)

LIB_SRC := src/order_book.cpp src/fast_order_book.cpp
LIB_OBJ := $(LIB_SRC:%.cpp=$(BUILD)/%.o)
HEADERS := $(wildcard include/orderbook/*.h) $(wildcard apps/*.h)

CLI   := $(BUILD)/orderbook_cli$(EXE)
UNIT  := $(BUILD)/unit_tests$(EXE)
DIFF  := $(BUILD)/differential_test$(EXE)
ALLOC := $(BUILD)/alloc_failure_test$(EXE)
TORN  := $(BUILD)/torn_touch_test$(EXE)
PERF  := $(BUILD)/perf_one_sided$(EXE)
BENCH := $(BUILD)/benchmark$(EXE)
TESTS := $(UNIT) $(DIFF) $(ALLOC) $(TORN) $(PERF)

BENCH_ARGS       ?= all 5 1
BENCH_SMOKE_ARGS := all 1 0.05 nolat

.PHONY: all test check-cli bench run clean

all: $(CLI) $(TESTS) $(BENCH)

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

$(ALLOC): $(BUILD)/tests/alloc_failure_test.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(TORN): $(BUILD)/tests/torn_touch_test.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(THREAD_LIBS)

$(PERF): $(BUILD)/tests/perf_one_sided.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BENCH): $(BUILD)/bench/benchmark.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

test: $(TESTS) $(BENCH) $(CLI)
	$(UNIT)
	$(DIFF)
	$(ALLOC)
	$(TORN)
	$(PERF)
ifeq ($(CHECK_INVARIANTS),)
	$(BENCH) $(BENCH_SMOKE_ARGS)
endif
	bash tests/cli/run_cli_tests.sh $(CLI) tests/cli

# Golden transcripts: tests/cli/<case>.in on stdin, output compared with the
# checked-in expected files (see tests/cli/README.md).
check-cli: $(CLI)
	bash tests/cli/run_cli_tests.sh $(CLI) tests/cli

bench: $(BENCH)
	$(BENCH) $(BENCH_ARGS)

run: $(CLI)
	$(CLI)

clean:
	rm -rf $(BUILD)
