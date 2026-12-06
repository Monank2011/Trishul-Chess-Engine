# Trishul HCE native C++20 build.
# Run from this directory (or use the top-level build/test scripts).

CXX ?= g++
PYTHON ?= python3
ARCHFLAGS ?= -march=native
CXXFLAGS ?= -O3 -DNDEBUG -std=c++20 $(ARCHFLAGS) -Wall -Wextra -Wpedantic -Wno-unused-parameter
LDFLAGS ?= -pthread
BUILD_DIR ?= build

ifeq ($(OS),Windows_NT)
ENGINE_BIN := trishul.exe
PERFT_BIN := perft_test.exe
ENGINE_RUN := ./trishul.exe
else
ENGINE_BIN := trishul
PERFT_BIN := perft_test
ENGINE_RUN := ./trishul
endif

ENGINE_SRCS := attacks.cpp bitboard.cpp board.cpp eval.cpp magic_classic.cpp \
    movegen.cpp openingbook.cpp search.cpp see.cpp threads.cpp tt.cpp \
    uci.cpp zobrist.cpp

ifeq ($(GUI),1)
MAIN_SRC := guimain.cpp
else
MAIN_SRC := main.cpp
endif
MAIN_OBJ := $(MAIN_SRC:.cpp=.o)
ENGINE_OBJS := $(ENGINE_SRCS:.cpp=.o)

.PHONY: all clean perft uci-test see-test test
all: $(ENGINE_BIN)

$(ENGINE_BIN): $(ENGINE_OBJS) $(MAIN_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# perft_test has its own main; it links the engine move-generation sources.
perft: perft_test.cpp $(filter-out main.o guimain.o,$(ENGINE_OBJS))
	$(CXX) $(CXXFLAGS) $(filter-out main.o guimain.o,$(ENGINE_OBJS)) perft_test.cpp -o $(PERFT_BIN) $(LDFLAGS)
	@./$(PERFT_BIN) 5

uci-test: $(ENGINE_BIN)
	$(PYTHON) tests/uci_smoke.py $(ENGINE_RUN)
	$(PYTHON) tests/uci_qol_smoke.py $(ENGINE_RUN)
	$(PYTHON) tests/uci_batch2_smoke.py $(ENGINE_RUN)

see-test: $(filter-out main.o guimain.o,$(ENGINE_OBJS)) see_regression_test.cpp
	$(CXX) $(CXXFLAGS) $(filter-out main.o guimain.o,$(ENGINE_OBJS)) see_regression_test.cpp -o see_regression_test $(LDFLAGS)
	./see_regression_test

test: uci-test perft see-test

clean:
	rm -f $(ENGINE_OBJS) main.o guimain.o trishul trishul.exe perft_test perft_test.exe see_regression_test
	rm -rf $(BUILD_DIR)
