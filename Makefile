CC = gcc
BASE_FLAGS = -Wall -Wextra -std=c99 -Isrc
CFLAGS = $(BASE_FLAGS) -g
SRC = src/memoman.c
# Every binary builds memoman.c (tests include it), so a change to it or its header rebuilds everything.
LIB_HEADERS = $(wildcard src/*.h)
TEST_DIR = tests
BIN_DIR = tests/bin
EXTRAS_DIR = extras
EXTRAS_BIN_DIR = $(EXTRAS_DIR)/bin
HIST_BIN = $(EXTRAS_BIN_DIR)/latency_histogram
WCET_BIN = $(EXTRAS_BIN_DIR)/wcet_benchmark
BENCH_BIN = $(EXTRAS_BIN_DIR)/benchmark_suite
EXAMPLES_BIN_DIR = examples/bin
# Baseline workloads (one JSON result line each); run them with scripts/run_examples.sh.
BASELINE_EXAMPLES = multi_heap frame_loop mcu_queue doc_store
DEMO_EXAMPLES = realtime_loop particle_demo
EXAMPLE_BINS = $(addprefix $(EXAMPLES_BIN_DIR)/,$(BASELINE_EXAMPLES) $(DEMO_EXAMPLES))

# Heavy/long-running tests should not run under `make run` by default.
TEST_SRCS = $(filter-out $(TEST_DIR)/test_soak.c,$(wildcard $(TEST_DIR)/*.c))
TEST_BINS = $(patsubst $(TEST_DIR)/%.c, $(BIN_DIR)/%, $(TEST_SRCS))
SOAK_BIN = $(BIN_DIR)/test_soak
# Records the compiler + flags the test binaries were built with; rewritten only when they change,
# so switching between run/debug/benchmark/soak flavours forces a rebuild.
FLAGS_STAMP = $(BIN_DIR)/.cflags
# -MMD covers each test's own headers (test_framework.h).
DEP_FLAGS = -MMD -MP -MT $@ -MF $@.d

.PHONY: all clean debug benchmark run check check-wasm lib install raylib-bench raylib-windowed-bench raylib-simple-particles-bench raylib-arena-game raylib-room-stream-bench scene-stream-bench
.PHONY: extras bench bench-compare
.PHONY: wcet
.PHONY: examples $(BASELINE_EXAMPLES) $(DEMO_EXAMPLES)
.PHONY: soak soak_debug
.PHONY: soak_30
.PHONY: soak_rt_30
.PHONY: FORCE

all: $(TEST_BINS)

$(FLAGS_STAMP): FORCE
	@mkdir -p $(BIN_DIR)
	@echo '$(CC) $(CFLAGS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS)' > $@

FORCE:

# Tests include memoman.c themselves (tests/test_framework.h).
$(BIN_DIR)/%: $(TEST_DIR)/%.c $(SRC) $(LIB_HEADERS) $(FLAGS_STAMP)
	$(CC) $(CFLAGS) $(DEP_FLAGS) -o $@ $<

$(SOAK_BIN): $(TEST_DIR)/test_soak.c $(SRC) $(LIB_HEADERS) $(FLAGS_STAMP)
	$(CC) $(CFLAGS) $(DEP_FLAGS) -o $@ $<

-include $(wildcard $(BIN_DIR)/*.d)

clean:
	rm -rf $(BIN_DIR) $(EXTRAS_BIN_DIR) $(EXAMPLES_BIN_DIR) build

# Static library and install (#10); layout options go in LIB_CFLAGS, e.g.
#   make install PREFIX=$$HOME/.local LIB_CFLAGS="-O2 -DNDEBUG -DMEMOMAN_MAX_BLOCK_LOG2=16"
# memoman is one file, so adding src/memoman.c to your own build works too.
PREFIX ?= /usr/local
LIB_CFLAGS ?= -O2 -DNDEBUG
LIB = build/lib/libmemoman.a
VERSION = $(shell sed -n 's/^\#define MEMOMAN_VERSION "\(.*\)"/\1/p' src/memoman.h)

lib: $(LIB)

$(LIB): $(SRC) $(LIB_HEADERS) FORCE
	@mkdir -p build/lib
	$(CC) $(BASE_FLAGS) $(LIB_CFLAGS) -c $(SRC) -o build/lib/memoman.o
	$(AR) rcs $@ build/lib/memoman.o

install: $(LIB)
	install -d $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m 644 src/memoman.h $(DESTDIR)$(PREFIX)/include/
	install -m 644 $(LIB) $(DESTDIR)$(PREFIX)/lib/
	printf 'prefix=%s\nName: memoman\nDescription: TLSF allocator over caller-provided memory\nVersion: %s\nCflags: -I$${prefix}/include\nLibs: -L$${prefix}/lib -lmemoman\n' \
	  '$(PREFIX)' '$(VERSION)' > $(DESTDIR)$(PREFIX)/lib/pkgconfig/memoman.pc

# Pre-push gate: all optimization levels, sanitizers, fuzzing, examples. See scripts/check.sh.
check:
	@scripts/check.sh

# The unit tests and fuzzer as 32-bit wasm32 under wasmtime (tools fetched into toolchains/ on first use).
check-wasm:
	@scripts/wasm.sh

debug: CFLAGS = $(BASE_FLAGS) -g
debug: $(TEST_BINS)
	@echo "Built with debug symbols"

benchmark: CFLAGS = $(BASE_FLAGS) -O3 -DNDEBUG
benchmark: $(TEST_BINS)
	@echo "Built with optimizations for benchmarking"

extras: $(HIST_BIN) $(WCET_BIN) $(BENCH_BIN)

bench: $(BENCH_BIN)

# Comparison with Conte TLSF, rlsf, o1heap, umm_malloc, dlmalloc and glibc (downloaded at build time);
# writes docs/bench/*.json and the README charts docs/bench/*.svg. See bench/run.sh.
bench-compare:
	@bench/run.sh

$(BENCH_BIN): $(EXTRAS_DIR)/benchmark_suite.c $(SRC) $(LIB_HEADERS)
	@mkdir -p $(EXTRAS_BIN_DIR)
	$(CC) $(BASE_FLAGS) -O3 -flto -DNDEBUG -o $(BENCH_BIN) $(EXTRAS_DIR)/benchmark_suite.c $(SRC)

wcet: $(WCET_BIN)

$(WCET_BIN): $(EXTRAS_DIR)/wcet_benchmark.c $(SRC) $(LIB_HEADERS)
	@mkdir -p $(EXTRAS_BIN_DIR)
	$(CC) $(BASE_FLAGS) -O3 -flto -DNDEBUG -o $(WCET_BIN) $(EXTRAS_DIR)/wcet_benchmark.c

examples: $(EXAMPLE_BINS)

# Raylib integration benchmark; expects a source checkout in ../raylib by default.
raylib-bench:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" scripts/run_raylib_benchmark.sh

# Opens a desktop window; FRAMES defaults to 900. See docs/raylib-test-plan.md.
raylib-windowed-bench:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" FRAMES="$${FRAMES:-900}" scripts/run_raylib_windowed_benchmark.sh

# Render the upstream shapes_simple_particles scenario with both allocators.
raylib-simple-particles-bench:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" FRAMES="$${FRAMES:-3000}" RUNS="$${RUNS:-1}" scripts/run_raylib_simple_particles_benchmark.sh

# Play the small Raylib arena demo; set ALLOCATOR=system for the libc backend.
raylib-arena-game:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" ALLOCATOR="$${ALLOCATOR:-memoman}" scripts/run_raylib_arena_game.sh

# Deterministic room/resource streaming pairs; output is suitable for the dashboard.
raylib-room-stream-bench:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" RUNS="$${RUNS:-5}" scripts/run_raylib_room_stream_benchmark.sh

# Bounded-memory scene transitions, compared against pinned Conte TLSF.
scene-stream-bench:
	@RUNS="$${RUNS:-1}" RESULT_FILE="$${RESULT_FILE:-build/scene-stream/latest.jsonl}" scripts/run_scene_stream_benchmark.sh

$(BASELINE_EXAMPLES) $(DEMO_EXAMPLES): %: $(EXAMPLES_BIN_DIR)/%

# mcu_queue models a 64 KiB microcontroller heap, so it uses the small layout (see src/memoman.c).
$(EXAMPLES_BIN_DIR)/mcu_queue: LAYOUT = -DMEMOMAN_MAX_BLOCK_LOG2=16 -DMEMOMAN_SL_LOG2=4

$(EXAMPLES_BIN_DIR)/%: examples/%.c examples/ex_common.h $(SRC) $(LIB_HEADERS)
	@mkdir -p $(EXAMPLES_BIN_DIR)
	$(CC) $(BASE_FLAGS) -O2 -DNDEBUG -pthread $(LAYOUT) -o $@ $< $(SRC)

$(HIST_BIN): $(EXTRAS_DIR)/latency_histogram.c $(SRC) $(LIB_HEADERS)
	@mkdir -p $(EXTRAS_BIN_DIR)
	$(CC) $(BASE_FLAGS) -O3 -flto -DNDEBUG -o $(HIST_BIN) $(EXTRAS_DIR)/latency_histogram.c $(SRC)

soak: CFLAGS = $(BASE_FLAGS) -O2 -DNDEBUG
soak: $(SOAK_BIN)
	./$(SOAK_BIN)

soak_debug: CFLAGS = $(BASE_FLAGS) -g
soak_debug: $(SOAK_BIN)
	./$(SOAK_BIN)

soak_30: CFLAGS = $(BASE_FLAGS) -O2 -DNDEBUG
soak_30: $(SOAK_BIN)
	MM_SOAK_SECONDS=30 ./$(SOAK_BIN)

soak_rt_30: CFLAGS = $(BASE_FLAGS) -O2 -DNDEBUG
soak_rt_30: $(SOAK_BIN)
	MM_SOAK_SECONDS=30 MM_SOAK_RT=1 MM_SOAK_REPORT_MS=250 ./$(SOAK_BIN)

run: $(TEST_BINS)
	@echo "=== Running All Tests ==="
	@failed=0; \
	for test in $(TEST_BINS); do \
		name=$$(basename $$test); \
		if [ "$(TIMING)" = "1" ]; then start=$$(date +%s%N); fi; \
		if [ "$(DEBUG)" = "1" ]; then \
			./$$test; \
			exit_code=$$?; \
		else \
			output=$$(./$$test 2>&1); \
			exit_code=$$?; \
		fi; \
		if [ "$(TIMING)" = "1" ]; then end=$$(date +%s%N); elapsed_ms=$$((($$end - $$start)/1000000)); fi; \
		if [ $$exit_code -eq 0 ]; then \
			if [ "$(TIMING)" = "1" ]; then \
				echo "PASSED: $$name ($${elapsed_ms}ms)"; \
			else \
				echo "PASSED: $$name"; \
			fi; \
		else \
			if [ "$(TIMING)" = "1" ]; then \
				echo "FAILED: $$name (Exit code: $$exit_code, $${elapsed_ms}ms)"; \
			else \
				echo "FAILED: $$name (Exit code: $$exit_code)"; \
			fi; \
			if [ "$(DEBUG)" != "1" ]; then \
				echo "$$output" | sed 's/^/  /'; \
			fi; \
			failed=$$((failed + 1)); \
		fi; \
	done; \
	echo "==================="; \
	if [ $$failed -gt 0 ]; then \
		echo "$$failed test(s) failed"; \
		exit 1; \
	fi

# GCC branch coverage of the allocator across the unit tests.
.PHONY: coverage
coverage:
	+@bash scripts/coverage.sh
