CC = gcc
CARGO ?= $(shell command -v cargo 2>/dev/null || { test -x "$$HOME/.cargo/bin/cargo" && printf '%s' "$$HOME/.cargo/bin/cargo"; })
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
PATH_EDGES_BIN = $(EXTRAS_BIN_DIR)/memoman_path_edges
PATH_COMPARE_BIN = $(EXTRAS_BIN_DIR)/tlsf_path_compare
PATH_COMPARE_ROUNDS ?= 20
PATH_COMPARE_ROUNDS_STAMP = $(BIN_DIR)/.path-compare-rounds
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

.PHONY: all clean debug test-opt run check check-wasm lib install raylib-bench raylib-windowed-bench raylib-simple-particles-bench raylib-arena-game memoman-lab memoman-lab-build memoman-lab-campaign memoman-lab-frame memoman-lab-frame-campaign memoman-lab-mcu-queue memoman-lab-mcu-queue-campaign memoman-lab-scene-stream memoman-lab-scene-campaign memoman-lab-doc-store memoman-lab-doc-store-campaign raylib-room-stream-bench scene-stream-bench
.PHONY: extras bench bench-compare
.PHONY: wcet wcet-compare tlsf-path-bench tlsf-bench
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
	rm -rf $(BIN_DIR) $(EXTRAS_BIN_DIR) $(EXAMPLES_BIN_DIR) build \
	  bench/build-paired-ab bench/build-paired-ab-compact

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

test-opt: CFLAGS = $(BASE_FLAGS) -O3 -DNDEBUG
test-opt: $(TEST_BINS)
	@echo "Built optimized unit test binaries"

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

# Run Memoman-only internal paths, matched Memoman-vs-Conte API paths, optional
# Memoman-vs-rlsf controls, and separate instrumented Memoman churn attribution.
tlsf-path-bench: wcet $(PATH_EDGES_BIN) $(PATH_COMPARE_BIN) build/churn-profile
	@mkdir -p build/tlsf-path-bench
	@if [ -n "$(CPU)" ] && ! command -v taskset >/dev/null 2>&1; then echo "CPU pinning requested but taskset is unavailable" >&2; exit 2; fi
	@{ printf 'commit='; git rev-parse HEAD; printf 'working_tree='; if [ -z "$$(git status --porcelain)" ]; then echo clean; else echo dirty; fi; printf 'compiler='; $(CC) --version | head -n 1; printf 'wcet_flags=$(BASE_FLAGS) -O3 -flto -DNDEBUG\n'; printf 'path_edge_flags=$(BASE_FLAGS) -O3 -DNDEBUG -DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4\n'; printf 'path_compare_flags=-std=c11 -O3 -DNDEBUG -Wall -Wextra -Werror -DPATH_ROUNDS=$(PATH_COMPARE_ROUNDS)\n'; printf 'churn_flags=$(BASE_FLAGS) -O2 -DNDEBUG -DBENCH_CHURN_PROFILE -DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4\n'; printf 'scene_stream_flags=-O3 -DNDEBUG -DMEMOMAN_MAX_BLOCK_LOG2=20 -DMEMOMAN_SL_LOG2=4\n'; uname -a; sha256sum src/memoman.c extras/wcet_benchmark.c extras/memoman_path_edges.c extras/tlsf_path_compare.c bench/stress.c bench/churn_profile.c bench/scene_stream.c bench/third_party/tlsf/tlsf.c; } > build/tlsf-path-bench/metadata.txt
	@if [ -n "$(CPU)" ]; then taskset -c "$(CPU)" env WCET_JSONL_PATH=build/tlsf-path-bench/memoman-paths.jsonl MEMOMAN_BENCH_RUN_ID="$$(date -u +%Y%m%dT%H%M%SZ)" MEMOMAN_BENCH_METADATA_FILE=build/tlsf-path-bench/metadata.txt ./$(WCET_BIN) > build/tlsf-path-bench/memoman-paths.txt; else WCET_JSONL_PATH=build/tlsf-path-bench/memoman-paths.jsonl MEMOMAN_BENCH_RUN_ID="$$(date -u +%Y%m%dT%H%M%SZ)" MEMOMAN_BENCH_METADATA_FILE=build/tlsf-path-bench/metadata.txt ./$(WCET_BIN) > build/tlsf-path-bench/memoman-paths.txt; fi
	@if [ -n "$(CPU)" ]; then taskset -c "$(CPU)" ./$(PATH_EDGES_BIN) > build/tlsf-path-bench/memoman-path-edges.jsonl; else ./$(PATH_EDGES_BIN) > build/tlsf-path-bench/memoman-path-edges.jsonl; fi
	@if [ -n "$(CPU)" ]; then taskset -c "$(CPU)" ./$(PATH_COMPARE_BIN) > build/tlsf-path-bench/memoman-vs-conte-paths.jsonl; else ./$(PATH_COMPARE_BIN) > build/tlsf-path-bench/memoman-vs-conte-paths.jsonl; fi
	@if command -v "$(CARGO)" >/dev/null 2>&1; then \
	  $(MAKE) wcet-compare >/dev/null && \
	  if [ -n "$(CPU)" ]; then taskset -c "$(CPU)" ./build/wcet/compare > build/tlsf-path-bench/memoman-vs-rlsf.txt; else ./build/wcet/compare > build/tlsf-path-bench/memoman-vs-rlsf.txt; fi; \
	else echo "Skipped optional Memoman-vs-rlsf run: $(CARGO) not found" > build/tlsf-path-bench/memoman-vs-rlsf.txt; fi
	@if [ -n "$(CPU)" ]; then taskset -c "$(CPU)" env MEMOMAN_PROFILE_RUN_ID="$$(date -u +%Y%m%dT%H%M%SZ)" ./build/churn-profile churn > build/tlsf-path-bench/memoman-churn-profile.jsonl; else MEMOMAN_PROFILE_RUN_ID="$$(date -u +%Y%m%dT%H%M%SZ)" ./build/churn-profile churn > build/tlsf-path-bench/memoman-churn-profile.jsonl; fi
	@echo "Wrote focused benchmark results to build/tlsf-path-bench/"

$(PATH_EDGES_BIN): extras/memoman_path_edges.c $(SRC) $(LIB_HEADERS)
	@mkdir -p $(EXTRAS_BIN_DIR)
	$(CC) $(BASE_FLAGS) -O3 -DNDEBUG -DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -o $@ $<

$(PATH_COMPARE_ROUNDS_STAMP): FORCE
	@mkdir -p $(BIN_DIR)
	@echo '$(PATH_COMPARE_ROUNDS)' | cmp -s - $@ || echo '$(PATH_COMPARE_ROUNDS)' > $@

$(PATH_COMPARE_BIN): extras/tlsf_path_compare.c $(SRC) $(PATH_COMPARE_ROUNDS_STAMP)
	@mkdir -p $(EXTRAS_BIN_DIR)
	@bench/fetch.sh tlsf
	$(CC) -std=c11 -O3 -DNDEBUG -Wall -Wextra -Werror -DPATH_ROUNDS=$(PATH_COMPARE_ROUNDS) -DMEMOMAN_MAX_BLOCK_LOG2=20 -DMEMOMAN_SL_LOG2=4 -o $@ extras/tlsf_path_compare.c $(SRC) bench/third_party/tlsf/tlsf.c

# The full local benchmark pass combines controlled paths and attribution with
# the application-style Memoman-vs-Conte-TLSF scene lifecycle workload.
tlsf-bench:
	$(MAKE) tlsf-path-bench CPU="$(CPU)"
	$(MAKE) scene-stream-bench RUNS="$${RUNS:-5}"
	@echo "Benchmark pass complete: build/tlsf-path-bench/ and build/scene-stream/latest.jsonl"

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

# Build the visual lab, its headless diagnostics and the cross-backend game-frame trace.
memoman-lab-build:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" scripts/build_memoman_lab.sh

# Native visual stress lab; runs the actual C allocator in a Raylib window.
memoman-lab:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" scripts/run_memoman_lab.sh

# Repeatable headless diagnostic runs (binary is built by `make memoman-lab`).
memoman-lab-campaign: memoman-lab-build
	@scripts/run_memoman_lab_campaign.py \
	  --profiles "$${PROFILES:-0,1,2,3}" \
	  --seeds "$${SEEDS:-0x4d454d4f,0x12345678,0x9e3779b9,0xc001d00d}" \
	  --runs "$${RUNS:-5}" --warmups "$${WARMUPS:-1}" --steps "$${STEPS:-5000}" \
	  --output "$${OUTPUT:-build/memoman-lab-campaign.jsonl}"

# Replays a deterministic game-frame workload against all four allocators.
memoman-lab-frame: memoman-lab-build
	@build/memoman-lab/memoman_lab_frame_workload --seed "$${SEED:-0x2545F4914F6CDD1D}" \
	  --backend-order "$${BACKEND_ORDER:-0}"

# Repeats the deterministic game-frame trace and retains raw results for analysis.
memoman-lab-frame-campaign: memoman-lab-build
	@scripts/run_memoman_lab_frame_campaign.py \
	  --seeds "$${SEEDS:-0x2545f4914f6cdd1d,0x0123456789abcdef,0x9e3779b97f4a7c15}" \
	  --runs "$${RUNS:-10}" --warmups "$${WARMUPS:-1}" \
	  --output "$${FRAME_OUTPUT:-build/memoman-lab-frame-campaign.jsonl}"

# Small fixed-budget FIFO queue workload for embedded-style packet lifetimes.
memoman-lab-mcu-queue: memoman-lab-build
	@build/memoman-lab/memoman_lab_mcu_queue_workload --seed "$${SEED:-0xd1b54a32d192ed03}"

memoman-lab-mcu-queue-campaign: memoman-lab-build
	@scripts/run_memoman_lab_mcu_queue_campaign.py \
	  --seeds "$${SEEDS:-0xd1b54a32d192ed03,0x123456789abcdef,0x9e3779b97f4a7c15}" \
	  --runs "$${RUNS:-5}" --warmups "$${WARMUPS:-1}" \
	  --output "$${QUEUE_OUTPUT:-build/memoman-lab-mcu-queue-campaign.jsonl}"

memoman-lab-scene-stream: memoman-lab-build
	@build/memoman-lab/memoman_lab_scene_stream_workload \
	  --seed "$${SEED:-0x2545f4914f6cdd1d}" --backend-order "$${BACKEND_ORDER:-0}"

memoman-lab-scene-campaign: memoman-lab-build
	@scripts/run_memoman_lab_scene_campaign.py \
	  --seeds "$${SEEDS:-0x2545f4914f6cdd1d,0x123456789abcdef,0x9e3779b97f4a7c15}" \
	  --runs "$${RUNS:-5}" --warmups "$${WARMUPS:-1}" \
	  --output "$${SCENE_OUTPUT:-build/memoman-lab-scene-campaign.jsonl}"

memoman-lab-doc-store: memoman-lab-build
	@build/memoman-lab/memoman_lab_doc_store_workload \
	  --seed "$${SEED:-0xa0761d6478bd642f}" --backend-order "$${BACKEND_ORDER:-0}"

memoman-lab-doc-store-campaign: memoman-lab-build
	@scripts/run_memoman_lab_doc_store_campaign.py \
	  --seeds "$${SEEDS:-0xa0761d6478bd642f,0x123456789abcdef,0x9e3779b97f4a7c15}" \
	  --runs "$${RUNS:-5}" --warmups "$${WARMUPS:-1}" \
	  --output "$${DOC_STORE_OUTPUT:-build/memoman-lab-doc-store-campaign.jsonl}"

# Deterministic room/resource streaming pairs; output is suitable for the dashboard.
raylib-room-stream-bench:
	@RAYLIB_DIR="$${RAYLIB_DIR:-../raylib}" RUNS="$${RUNS:-5}" scripts/run_raylib_room_stream_benchmark.sh

# Bounded-memory scene transitions, compared against pinned Conte TLSF.
scene-stream-bench:
	@RUNS="$${RUNS:-5}" RESULT_FILE="$${RESULT_FILE:-build/scene-stream/latest.jsonl}" scripts/run_scene_stream_benchmark.sh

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

.PHONY: churn-profile
churn-profile: build/churn-profile
	./build/churn-profile churn

build/churn-profile: bench/stress.c bench/churn_profile.c bench/churn_profile.h bench/alloc_api.h $(SRC) $(LIB_HEADERS)
	@mkdir -p build
	$(CC) $(BASE_FLAGS) -O2 -DNDEBUG -DBENCH_CHURN_PROFILE -DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 \
	  -o $@ bench/stress.c bench/churn_profile.c

.PHONY: wcet-compare
wcet-compare:
	$(CARGO) build --quiet --release --locked --manifest-path bench/rlsf_ffi/Cargo.toml --target-dir build/wcet/cargo
	$(CC) $(BASE_FLAGS) -O3 -DNDEBUG -DBENCH_MEMOMAN_VERSION='"comparison"' -DWCET_COMPARE_RLSF \
	  -DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DWCET_POOL_BYTES=71680u \
	  -DWCET_SAMPLES=4000u -DWCET_WARMUP=100u \
	  -o build/wcet/compare extras/wcet_benchmark.c bench/adapters/memoman.c bench/adapters/rlsf.c \
	  build/wcet/cargo/release/librlsf_ffi.a -lpthread -ldl

.PHONY: allocation-tail-profile
allocation-tail-profile: build/churn-profile
	@for run in 1 2 3; do \
	  MEMOMAN_PROFILE_RUN_ID="tail-$$run" $(if $(CPU),taskset -c "$(CPU)") ./build/churn-profile allocation-tail || exit; \
	done

.PHONY: alignment-experiments
alignment-experiments: build/churn-profile $(PATH_EDGES_BIN)
	@mkdir -p build/tlsf-path-bench
	@$(MAKE) --no-print-directory allocation-tail-profile CPU="$(CPU)" > build/tlsf-path-bench/allocation-tail.jsonl
	@for run in 1 2 3; do \
	  $(if $(CPU),taskset -c "$(CPU)") ./$(PATH_EDGES_BIN) --alignment-matrix || exit; \
	done > build/tlsf-path-bench/alignment-matrix.txt
	@echo "Alignment experiment results are in build/tlsf-path-bench/"

.PHONY: footprint-compare
footprint-compare:
	@SIZE_ONLY=1 OUT="$(CURDIR)/build/footprint-compare/speed" \
	  BUILD_DIR="$(CURDIR)/build/footprint-compare/build-speed" bench/run.sh
	@SIZE_ONLY=1 BENCH_OPT="-Oz -flto" CARGO_PROFILE_RELEASE_OPT_LEVEL=z \
	  OUT="$(CURDIR)/build/footprint-compare/size" \
	  BUILD_DIR="$(CURDIR)/build/footprint-compare/build-size" bench/run.sh

.PHONY: size-build-ab
size-build-ab:
	@CPU="$(or $(CPU),2)" OUT="$(CURDIR)/build/size-build-ab" \
	  MEMOMAN_BASE_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4" \
	  MEMOMAN_NEW_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -Os -flto" \
	  BENCH_AB_EXTRA_MODES="natural tail" bash bench/paired_ab.sh ../src/memoman.c ../src/memoman.c "$(or $(RUNS),12)"
	@CPU= OUT="$(CURDIR)/build/size-build-ab/size-base" \
	  BUILD_DIR="$(CURDIR)/build/size-build-ab/size-base-build" SIZE_ONLY=1 BENCH_OPT="-O2" \
	  MEMOMAN_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4" bench/run.sh
	@CPU= OUT="$(CURDIR)/build/size-build-ab/size-candidate" \
	  BUILD_DIR="$(CURDIR)/build/size-build-ab/size-candidate-build" SIZE_ONLY=1 BENCH_OPT="-Os -flto" \
	  MEMOMAN_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4" bench/run.sh

.PHONY: shared-alloc-ab
shared-alloc-ab:
	@CPU="$(or $(CPU),2)" OUT="$(CURDIR)/build/shared-alloc-ab" \
	  MEMOMAN_BASE_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4" \
	  MEMOMAN_NEW_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DMEMOMAN_EXPERIMENT_SHARED_ALLOC" \
	  BENCH_AB_EXTRA_MODES="natural tail" bash bench/paired_ab.sh ../src/memoman.c ../src/memoman.c "$(or $(RUNS),6)"

.PHONY: align32-profile-bench
align32-profile-bench:
	@CPU="$(or $(CPU),2)" OUT="$(CURDIR)/build/align32-profile-bench" \
	  MEMOMAN_BASE_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4" \
	  MEMOMAN_NEW_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DMEMOMAN_ALIGN=32" \
	  BENCH_AB_EXTRA_MODES="natural tail" bash bench/paired_ab.sh ../src/memoman.c ../src/memoman.c "$(or $(RUNS),12)"
	@build/align32-profile-bench/stress capacity 2000 > build/align32-profile-bench/capacity.json
	@CPU= OUT="$(CURDIR)/build/align32-profile-bench/size" \
	  BUILD_DIR="$(CURDIR)/build/align32-profile-bench/size-build" SIZE_ONLY=1 \
	  MEMOMAN_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DMEMOMAN_ALIGN=32" bench/run.sh
	@CPU= OUT="$(CURDIR)/build/align32-profile-bench/size-oz" \
	  BUILD_DIR="$(CURDIR)/build/align32-profile-bench/size-oz-build" SIZE_ONLY=1 \
	  BENCH_OPT="-Oz -flto" CARGO_PROFILE_RELEASE_OPT_LEVEL=z \
	  MEMOMAN_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DMEMOMAN_ALIGN=32" bench/run.sh

.PHONY: tail-diagnostics
tail-diagnostics:
	@mkdir -p build/tail-diagnostics
	@raw=$$(mktemp -d "$(CURDIR)/build/tail-diagnostics/run.XXXXXX") && \
	  CPU="$(or $(CPU),2)" REPEATS="$(or $(RUNS),7)" TAIL_ONLY=1 \
	  BENCH_EQUAL_TOTAL_BUDGET=1 BENCH_TAIL_HISTOGRAM=1 \
	  OUT="$$raw" RAW_DIR="$$raw" BUILD_DIR="$(CURDIR)/build/tail-diagnostics/bin" bench/run.sh && \
	  python3 bench/report_tail_groups.py "$$raw" > "$$raw/summary.txt" && cat "$$raw/summary.txt"

.PHONY: capacity-diagnostics capacity-diagnostics-align32 footprint-attribution
capacity-diagnostics:
	bash bench/run_capacity_diagnostics.sh

capacity-diagnostics-align32:
	MEMOMAN_CFLAGS="-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4 -DMEMOMAN_ALIGN=32" \
	  OUT="$(CURDIR)/build/capacity-diagnostics-align32" bash bench/run_capacity_diagnostics.sh

footprint-attribution: footprint-compare
	python3 bench/footprint_attribution.py
