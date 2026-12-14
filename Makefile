CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Wpedantic -pthread -Iinclude
LDFLAGS ?= -pthread

CORE_SRC := src/cache.cpp src/snapshot.cpp src/protocol.cpp src/server.cpp
CORE_OBJ := $(CORE_SRC:.cpp=.o)

ifeq ($(SAN),1)
CXXFLAGS += -g -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
endif

all: cacheforge cacheforge-bench cacheforge-tests

cacheforge: src/main.o $(CORE_OBJ)
	$(CXX) $(LDFLAGS) $^ -o $@

cacheforge-bench: src/bench.o src/cache.o
	$(CXX) $(LDFLAGS) $^ -o $@

cacheforge-tests: tests/test_cache.o $(CORE_OBJ)
	$(CXX) $(LDFLAGS) $^ -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

test: cacheforge-tests
	./cacheforge-tests

bench: cacheforge-bench
	./cacheforge-bench

clean:
	rm -f $(CORE_OBJ) src/main.o src/bench.o tests/test_cache.o \
	      cacheforge cacheforge-bench cacheforge-tests

.PHONY: all test bench clean
