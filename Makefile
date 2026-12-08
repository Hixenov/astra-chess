CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O3 -DNDEBUG -Wall -Wextra -pedantic
LDFLAGS  ?= -pthread
ifeq ($(OS),Windows_NT)
TARGET   = astra.exe
else
TARGET   = astra
endif

# x86-64 builds use AVX2 (Haswell / 2013 or newer) for the NNUE inference. Override with
# `make ARCHFLAGS=` for an SSE2-only binary (slower), or `make native` for this machine.
UNAME_M := $(shell uname -m 2>/dev/null)
ifneq ($(filter x86_64 amd64 AMD64,$(UNAME_M)),)
ARCHFLAGS ?= -mavx2 -mbmi -mpopcnt
else
ARCHFLAGS ?=
endif

SRC      = $(wildcard src/*.cpp)
OBJ      = $(SRC:src/%.cpp=build/%.o)

.PHONY: all clean test native static
all: $(TARGET)

$(TARGET): $(OBJ)
	$(CXX) $(CXXFLAGS) $(ARCHFLAGS) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.cpp $(wildcard src/*.h) | build
	$(CXX) $(CXXFLAGS) $(ARCHFLAGS) -c -o $@ $<

build:
	mkdir -p build

# Faster binary for your own machine (not portable): make native
# (clean and the rebuild run as ordered sub-makes; as plain prerequisites `make -j` ran them in parallel)
native:
	$(MAKE) clean
	$(MAKE) $(TARGET) ARCHFLAGS=-march=native

# Fully static binary (Linux / MinGW): runs on machines without matching runtime libraries
static:
	$(MAKE) clean
	$(MAKE) $(TARGET) LDFLAGS="$(LDFLAGS) -static"

test: $(TARGET)
	./$(TARGET) --selftest
	./tests/uci_test.sh

clean:
	rm -rf build astra astra.exe
