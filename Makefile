CXX      ?= c++
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-private-field
CPPFLAGS += -Isrc -Itests

BUILD := build

LIB_SRC  := $(filter-out src/cli/main.cpp,$(shell find src -name '*.cpp'))
LIB_OBJ  := $(LIB_SRC:%.cpp=$(BUILD)/%.o)
MAIN_OBJ := $(BUILD)/src/cli/main.o
TEST_SRC := $(wildcard tests/*.cpp)
TEST_OBJ := $(TEST_SRC:%.cpp=$(BUILD)/%.o)

BENCH_OBJ := $(BUILD)/bench/bench.o

.PHONY: all test bench demo clean

all: $(BUILD)/branchdb

$(BUILD)/branchdb: $(LIB_OBJ) $(MAIN_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/run_tests: $(LIB_OBJ) $(TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/bench_run: $(LIB_OBJ) $(BENCH_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@

# make bench ROWS=10000000
ROWS ?= 1000000
bench: $(BUILD)/bench_run
	$(BUILD)/bench_run $(ROWS)

demo: $(BUILD)/branchdb
	sh demo/run.sh

test: $(BUILD)/run_tests
	$(BUILD)/run_tests

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d) $(BENCH_OBJ:.o=.d)
