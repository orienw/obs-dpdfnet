// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#define SIMDE_ENABLE_NATIVE_ALIASES
#include <simde/x86/avx2.h>
#include <simde/x86/fma.h>

// SIMDe 0.7 lacks this native alias.
#ifndef _MM_FROUND_NO_EXC
#define _MM_FROUND_NO_EXC SIMDE_MM_FROUND_NO_EXC
#endif

#ifdef __ARM_FEATURE_DOTPROD
// Keep Ceva's eight-output weight tiles. Each NEON accumulator computes
// four output channels from the same four activation bytes.
static inline __m256i dpdf_sdot8(__m256i sum, __m256i activation,
                                 __m256i weights) {
  simde__m256i_private s = simde__m256i_to_private(sum);
  const simde__m256i_private a = simde__m256i_to_private(activation);
  const simde__m256i_private w = simde__m256i_to_private(weights);
  for (int half = 0; half < 2; ++half)
    s.m128i_private[half].neon_i32 =
        vdotq_s32(s.m128i_private[half].neon_i32, w.m128i_private[half].neon_i8,
                  a.m128i_private[half].neon_i8);
  return simde__m256i_from_private(s);
}

// (u - 128) - (zp - 128) is the original activation. Shift the zero point
// here so Ceva's existing weight-sum correction also applies to signed SDOT.
static inline void dpdf_center_activation(int8_t *row, int k, int *zero_point) {
  for (int i = 0; i < k; i += 8)
    vst1_s8(row + i, veor_s8(vld1_s8(row + i), vdup_n_s8(INT8_MIN)));
  *zero_point -= 128;
}

// AArch64 converts four floats to nearest-even integers in one FCVTNS.
static inline __m256i dpdf_nearest_i32(__m256 input) {
  const simde__m256_private v = simde__m256_to_private(input);
  simde__m256i_private result;
  for (int half = 0; half < 2; ++half)
    result.m128i_private[half].neon_i32 =
        vcvtnq_s32_f32(v.m128_private[half].neon_f32);
  return simde__m256i_from_private(result);
}
#undef _mm256_cvtps_epi32
#define _mm256_cvtps_epi32 dpdf_nearest_i32
#endif
