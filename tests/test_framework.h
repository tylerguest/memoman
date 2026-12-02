#ifndef TEST_FRAMEWORK_H
#define TEST_FRAMEWORK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* The tests compile memoman.c themselves, so they see its internals (layout, constants, static helpers); test
** binaries don't link it separately. */
#include "../src/memoman.c"

/* ANSI Color Codes */
#define COLOR_GREEN   "\033[32m"
#define COLOR_RED     "\033[31m"
#define COLOR_YELLOW  "\033[33m"
#define COLOR_CYAN    "\033[36m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_RESET   "\033[0m"

#define PASS_TAG COLOR_GREEN "[PASS]" COLOR_RESET
#define FAIL_TAG COLOR_RED "[FAIL]" COLOR_RESET

/*
** The shared test heap: a 32 MiB allocator that TEST_SUITE_BEGIN creates. RUN_TEST checks it with mm_validate
** after every test, and mm_reset(test_heap) gives a test an empty heap. Tests that need a particular layout
** create their own instances and validate those themselves.
*/
#define TEST_POOL_SIZE (32 * 1024 * 1024)
static mm_t test_heap = NULL;
static void* test_heap_mem = NULL;

/* One pool, or as many as the configuration's maximum block size (MEMOMAN_MAX_BLOCK_LOG2) needs. */
static inline void test_heap_create(void) {
  const size_t max_pool = BLOCK_SIZE_MAX - BLOCK_HEADER_OVERHEAD + mm_pool_overhead();
  test_heap_mem = malloc(TEST_POOL_SIZE);
  test_heap = test_heap_mem ? mm_create(test_heap_mem) : NULL;
  char* p = (char*)test_heap_mem + mm_size();
  for (size_t left = TEST_POOL_SIZE - mm_size(); test_heap && left; ) {
    const size_t n = left < max_pool ? left : max_pool;
    if (!mm_add_pool(test_heap, p, n)) test_heap = NULL;
    p += n;
    left -= n;
  }
  if (!test_heap) {
    fprintf(stderr, "test framework: creating the %d-byte test heap failed\n", TEST_POOL_SIZE);
    exit(2);
  }
}

static inline void test_heap_free(void) {
  free(test_heap_mem);
  test_heap_mem = NULL;
  test_heap = NULL;
}

/* Test result tracking */
static int _tests_run __attribute__((unused)) = 0;
static int _tests_passed __attribute__((unused)) = 0;
static int _tests_failed __attribute__((unused)) = 0;

/* Assertion macros - return 0 on failure */
#define ASSERT(cond) do { \
  if (!(cond)) { \
    printf(FAIL_TAG " %s (line %d)\n", #cond, __LINE__); \
    return 0; \
  } \
} while (0)

#define ASSERT_EQ(a, b) ASSERT((a) == (b))
#define ASSERT_NE(a, b) ASSERT((a) != (b))
#define ASSERT_NULL(p) ASSERT((p) == NULL)
#define ASSERT_NOT_NULL(p) ASSERT((p) != NULL)
#define ASSERT_GE(a, b) ASSERT((a) >= (b))
#define ASSERT_GT(a, b) ASSERT((a) > (b))
#define ASSERT_LE(a, b) ASSERT((a) <= (b))
#define ASSERT_LT(a, b) ASSERT((a) < (b))

/*
** After a test passes, the shared test heap must still be consistent: every test
** gets an mm_validate check for free, even if it forgot one. Tests that use their
** own allocator instances must validate those themselves.
*/
static inline int _test_heap_ok(const char* name) {
  if (test_heap && !mm_validate(test_heap)) {
    printf(FAIL_TAG " %s: test heap fails mm_validate after the test\n", name);
    return 0;
  }
  return 1;
}

/* Run a single test function */
#define RUN_TEST(fn) do { \
  _tests_run++; \
  if (fn() && _test_heap_ok(#fn)) { \
    _tests_passed++; \
    printf(PASS_TAG " %s\n", #fn); \
  } else { \
    _tests_failed++; \
  } \
} while(0)

/* Common test sizes covering TLSF and large block paths */
static const size_t TEST_SIZES[] = {1, 16, 64, 256, 1024, 4096, 65536};
#define TEST_SIZES_COUNT (sizeof(TEST_SIZES) / sizeof(TEST_SIZES[0]))

/* Large sizes (>= 1 MiB) */
static const size_t TEST_LARGE_SIZES[] = {1024*1024, 2*1024*1024, 4*1024*1024};
#define TEST_LARGE_SIZES_COUNT (sizeof(TEST_LARGE_SIZES) / sizeof(TEST_LARGE_SIZES[0]))

/* Format size nicely for output */
static inline const char* _format_size(size_t size, char* buf, size_t buflen) {
  if (size >= 1024*1024) { snprintf(buf, buflen, "%zuMB", size / (1024*1024)); }
  else if (size >= 1024) { snprintf(buf, buflen, "%zuKB", size / 1024); }
  else { snprintf(buf, buflen, "%zuB", size); }
  return buf;
}

/* Run parameterized test for each size */
#define RUN_PARAMETERIZED(fn, sizes, count) do { \
  char _sizebuf[32]; \
  for (size_t _i = 0; _i < (count); _i++) { \
    _tests_run++; \
    if (fn((sizes)[_i]) && _test_heap_ok(#fn)) { \
      _tests_passed++; \
      printf(PASS_TAG " %s(%s)\n", #fn, _format_size((sizes)[_i], _sizebuf, sizeof(_sizebuf))); \
    } else { \
      _tests_failed++; \
    } \
  } \
} while(0)

/* Seciton header for grouping tests */
#define TEST_SECTION(name) \
  printf("\n" COLOR_CYAN "--- %s ---" COLOR_RESET "\n", name)

/* Test suite lifecycle */
#define TEST_SUITE_BEGIN(name) do { \
  printf("\n" COLOR_BOLD "=== %s ===" COLOR_RESET "\n", name); \
  test_heap_create(); \
} while(0)

#define TEST_SUITE_END() do { \
  test_heap_free(); \
  printf("\n" COLOR_BOLD "=== Results ===" COLOR_RESET "\n"); \
  printf("Passed: " COLOR_GREEN "%d" COLOR_RESET "\n", _tests_passed); \
  printf("Failed: %s%d" COLOR_RESET "\n", _tests_failed > 0 ? COLOR_RED : "", _tests_failed); \
} while(0)

/* Exit code: failure if any test failed or if no test ran at all. */
static inline int _test_exit_code(void) {
  if (_tests_run == 0) {
    printf(FAIL_TAG " no tests ran\n");
    return 1;
  }
  return (_tests_failed == 0) ? 0 : 1;
}

#define TEST_MAIN_END() \
  return _test_exit_code()

#endif  /* TEST_FRAMEWORK */
