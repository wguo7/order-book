CXX      ?= clang++
CXXFLAGS ?= -std=c++20 -O3 -march=native -Wall -Wextra -Wpedantic -Iinclude
SAN      := -std=c++20 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude
TSAN     := -std=c++20 -O1 -g -fsanitize=thread -Iinclude

.PHONY: all test sanitize bench clean
all: build/tests build/bench_book build/bench_pipeline

build/bench_%: bench/bench_%.cpp bench/common.h include/ob/*.h | build
	$(CXX) $(CXXFLAGS) $< -o $@ -lpthread
build/tests: tests/test_main.cpp include/ob/*.h | build
	$(CXX) $(CXXFLAGS) $< -o $@ -lpthread

build:
	mkdir -p build

test: build/tests
	./build/tests

# AddressSanitizer + UBSan, then ThreadSanitizer for the ring buffer.
sanitize: | build
	$(CXX) $(SAN) tests/test_main.cpp -o build/tests_asan -lpthread && ./build/tests_asan
	$(CXX) $(TSAN) tests/test_main.cpp -o build/tests_tsan -lpthread && ./build/tests_tsan

bench: build/bench_book build/bench_pipeline
	./build/bench_book
	./build/bench_pipeline

clean:
	rm -rf build
