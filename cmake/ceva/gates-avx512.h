// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Called from baseline code when Ceva sets up each recurrent block.
static inline int dpdfnet_use_avx512f(void) {
  __builtin_cpu_init();
  return !!__builtin_cpu_supports("avx512f");
}

void dpdfnet_gates_avx512(const float *a, const float *b, const float *old,
                          float *out, int rows);
