// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

// AVX-512 VNNI is a separate CPU feature from both AVX-VNNI and AVX-512F.
static inline int dpdfnet_use_avx512_vnni(void) {
  __builtin_cpu_init();
  return !!__builtin_cpu_supports("avx512vnni");
}

void dpdfnet_project64_avx512(const int8_t *packed, const int32_t *sum,
                              const float *weight_scale, const int8_t *x,
                              const float *bias, float *y, const float *scales,
                              const int *zp, int rows);

void dpdfnet_cm64_avx512(const int8_t *packed, const int32_t *sum,
                         const float *weight_scale, const float *x,
                         const float *bias, float *y, int rows);
