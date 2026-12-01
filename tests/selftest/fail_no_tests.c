/* SPDX-License-Identifier: MIT */
/* Framework self-test: a suite that runs no tests must fail. Expected exit status: nonzero. */
#include "../test_framework.h"

int main(void) {
  TEST_SUITE_BEGIN("selftest: empty suite");
  TEST_SUITE_END();
  TEST_MAIN_END();
}
