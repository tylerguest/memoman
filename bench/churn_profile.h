/* SPDX-License-Identifier: MIT */
#ifndef BENCH_CHURN_PROFILE_H
#define BENCH_CHURN_PROFILE_H

#include <stddef.h>

void churn_profile_compare_alignment_choices(void);
void churn_profile_begin(void);
void churn_profile_replay_begin(void);
void churn_profile_end(void* state);
void churn_profile_print(size_t align, size_t min, size_t max);

#endif
