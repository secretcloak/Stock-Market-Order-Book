# Simple alternative to CMake for g++/clang++ (Linux, macOS, MSYS2/MinGW).
#   make            build everything into build/
#   make test       build and run every test (unit, differential, allocation
#                   failure, torn published touch, one-sided perf regression,
#                   CLI golden transcripts) and a short benchmark smoke run
#                   (cross-engine checksums)
#   make check-cli  only the CLI golden-transcript tests (tests/cli/)
#   make bench      build and run the full benchmark (BENCH_ARGS to override)
#   make run        start the interactive CLI
#   make clean      remove the build directory ($(BUILD), default build/)
#
#   make check-ubsan  build into build-ubsan with UBSan in trap mode,
#                   _GLIBCXX_ASSERTIONS and per-call invariant checks, then
#                   run the tests there (works on MinGW, which has no ASan)
#
#   make CHECK_INVARIANTS=1   re-verify both books after every mutating call
#   make WERROR=1             treat warnings as errors (as CI does)
#   make BUILD=build-dbg CXXFLAGS="..."   separate build dir / flags
#   make test DIFF_ARGS="--seeds 500 --ops 800"   smaller differential run
CXX      ?= g++
# The same warning set as the CMake target orderbook_warnings.
# Clang 18 also reports fields left out of designated initializers, which the
# code does on purpose (they keep their default member initializers).
WARNINGS ?= -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast
ifneq ($(findstring clang,$(shell $(CXX) --version 2>/dev/null)),)
WARNINGS += -Wno-missing-field-initializers
endif
CXXFLAGS ?= -std=c++20 -O2 $(WARNINGS)
CPPFLAGS += -Iinclude
THREAD_LIBS ?= -pthread
ifneq ($(CHECK_INVARIANTS),)
CPPFLAGS += -DORDERBOOK_CHECK_INVARIANTS
endif
ifneq ($(WERROR),)
override CXXFLAGS += -Werror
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

DIFF_ARGS        ?=
UBSAN_CXXFLAGS   := -std=c++20 -O1 -g -fsanitize=undefined -fsanitize-undefined-trap-on-error -D_GLIBCXX_ASSERTIONS $(WARNINGS)

.PHONY: all test check-cli check-ubsan bench run clean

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
	$(DIFF) $(DIFF_ARGS)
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

# UBSan in trap mode needs no runtime library, so it also works with MinGW:
# any undefined behaviour stops the program with an illegal instruction.
check-ubsan:
	$(MAKE) BUILD=build-ubsan CHECK_INVARIANTS=1 CXXFLAGS="$(UBSAN_CXXFLAGS)" test

bench: $(BENCH)
	$(BENCH) $(BENCH_ARGS)

run: $(CLI)
	$(CLI)

clean:
	rm -rf $(BUILD)
