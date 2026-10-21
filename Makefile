CXX      ?= clang++
CXXFLAGS ?= -std=c++20 -O3 -march=native -Wall -Wextra -Wpedantic
override CXXFLAGS += -Iinclude
SAN      := -std=c++20 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude
TSAN     := -std=c++20 -O1 -g -fsanitize=thread -Iinclude

# GoogleTest: Homebrew on macOS, the system package elsewhere.
GTEST_PREFIX := $(shell brew --prefix googletest 2>/dev/null)
GTEST    := $(if $(GTEST_PREFIX),-I$(GTEST_PREFIX)/include -L$(GTEST_PREFIX)/lib) -lgtest_main -lgtest -lpthread

.PHONY: all test sanitize bench replay clean
all: build/tests build/bench_book build/bench_pipeline build/bench_replay build/itch_extract

build/bench_%: bench/bench_%.cpp bench/common.h include/ob/*.h | build
	$(CXX) $(CXXFLAGS) $< -o $@ -lpthread
build/itch_extract: tools/itch_extract.cpp bench/replay.h | build
	$(CXX) $(CXXFLAGS) $< -o $@
build/tests: tests/order_book_test.cpp include/ob/*.h | build
	$(CXX) $(CXXFLAGS) $< -o $@ $(GTEST)

build:
	mkdir -p build

test: build/tests
	./build/tests

# AddressSanitizer + UBSan, then ThreadSanitizer. On Linux, TSan needs address
# randomization off (newer kernels randomize more than it can map).
NOASLR   := $(if $(filter Linux,$(shell uname)),setarch $(shell uname -m) -R)
sanitize: | build
	$(CXX) $(SAN) tests/order_book_test.cpp -o build/tests_asan $(GTEST) && ./build/tests_asan
	$(CXX) $(TSAN) tests/order_book_test.cpp -o build/tests_tsan $(GTEST) && $(NOASLR) ./build/tests_tsan

bench: build/bench_book build/bench_pipeline
	./build/bench_book
	./build/bench_pipeline

# Replay a recorded NASDAQ ITCH 5.0 feed and fail if p99 regresses past the
# stored baseline (see scripts/fetch_itch.sh).
replay: build/bench_replay build/itch_extract
	scripts/fetch_itch.sh
	./build/bench_replay data/replay.bin --baseline results/replay_baseline.txt

clean:
	rm -rf build
