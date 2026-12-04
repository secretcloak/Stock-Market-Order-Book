# Simple alternative to CMake for g++/clang++ (Linux, macOS, MSYS2/MinGW).
#   make            build everything into build/
#   make test       build and run the unit + differential tests
#   make run        start the interactive CLI
#   make clean
CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic
CPPFLAGS += -Iinclude

BUILD := build
EXE   := $(if $(filter Windows_NT,$(OS)),.exe,)

LIB_SRC := src/order_book.cpp src/fast_order_book.cpp
LIB_OBJ := $(LIB_SRC:%.cpp=$(BUILD)/%.o)
HEADERS := $(wildcard include/orderbook/*.h)

CLI   := $(BUILD)/orderbook_cli$(EXE)
UNIT  := $(BUILD)/unit_tests$(EXE)
DIFF  := $(BUILD)/differential_test$(EXE)

.PHONY: all test run clean

all: $(CLI) $(UNIT) $(DIFF)

$(BUILD)/%.o: %.cpp $(HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(CLI): $(BUILD)/apps/orderbook_cli.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(UNIT): $(BUILD)/tests/unit_tests.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(DIFF): $(BUILD)/tests/differential_test.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

test: $(UNIT) $(DIFF)
	$(UNIT)
	$(DIFF)

run: $(CLI)
	$(CLI)

clean:
	rm -rf $(BUILD)
