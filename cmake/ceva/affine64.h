// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifdef DPDF_HAS_AVX512_VNNI
#include "matrix-avx512.h"
#endif

// Included by Ceva's AVX2 and AVX-VNNI kernels. Keep eight accumulators live
// through zero-point correction and scaling, with no intermediate sum buffer.
static inline __attribute__((always_inline)) void
tile64(const dpdf_qmatrix *q, const int8_t *x, const float *bias, float *y,
       const float *scales, const int *zp, int rows, int tiles) {
  for (int c = 0; c < 192; c += tiles * 8) {
    __m256i sums[8] = {0};
    // Use the extra NEON registers for four steps. GCC spills at four on AVX2.
#ifdef __aarch64__
#pragma GCC unroll 4
#else
#pragma GCC unroll 2
#endif
    for (int j = 0; j < 64; j += 4) {
      __m256i input[4];
      for (int r = 0; r < rows; ++r) {
        int32_t bytes;
        memcpy(&bytes, x + r * 64 + j, 4);
        input[r] = _mm256_set1_epi32(bytes);
      }
      for (int t = 0; t < tiles; ++t) {
        const int8_t *w = q->packed + (c + t * 8) * 64 + j * 8;
        const __m256i weights = _mm256_loadu_si256((const __m256i *)w);
        for (int r = 0; r < rows; ++r) {
          const int i = t * rows + r;
          sums[i] = DPDF_DOT4(sums[i], input[r], weights);
        }
      }
    }
    for (int t = 0; t < tiles; ++t) {
      const int col = c + t * 8;
      const __m256i total = _mm256_loadu_si256((const __m256i *)(q->sum + col));
      const __m256 scale = _mm256_loadu_ps(q->scale + col);
      const __m256 offset = _mm256_loadu_ps(bias + col);
      for (int r = 0; r < rows; ++r) {
        const __m256i correction =
            _mm256_mullo_epi32(total, _mm256_set1_epi32(zp[r]));
        const __m256i dot = _mm256_sub_epi32(sums[t * rows + r], correction);
        const __m256 factor = _mm256_mul_ps(_mm256_set1_ps(scales[r]), scale);
        _mm256_storeu_ps(
            y + r * 192 + col,
            _mm256_fmadd_ps(_mm256_cvtepi32_ps(dot), factor, offset));
      }
    }
  }
}

static void project64(const dpdf_qmatrix *q, const int8_t *x, const float *bias,
                      float *y, const float *scales, const int *zp, int rows) {
#ifdef DPDF_HAS_AVX512_VNNI
  if (q->avx512_vnni) {
    dpdfnet_project64_avx512(q->packed, q->sum, q->scale, x, bias, y, scales,
                             zp, rows);
    return;
  }
#endif
  int r = 0;
  for (; r + 4 <= rows; r += 4)
    tile64(q, x + r * 64, bias, y + r * 192, scales + r, zp + r, 4, 2);
  for (; r < rows; ++r)
    tile64(q, x + r * 64, bias, y + r * 192, scales + r, zp + r, 1, 8);
}

// Both directions of the frequency GRU consume the same quantized input.
// Ceva passes at most 48 rows and may reuse the input as output.
static void affine64(const dpdf_qmatrix *q, const dpdf_qmatrix *other,
                     const float *x, const float *bias, const float *other_bias,
                     float *y, float *other_y, int rows) {
  int8_t activation[48 * 64];
  float scales[48];
  int zp[48];
  int r = 0;
  for (; r + 4 <= rows; r += 4)
    quantize4_64(x + r * 64, activation + r * 64, scales + r, zp + r);
  for (; r < rows; ++r)
    quantize64(x + r * 64, activation + r * 64, scales + r, zp + r);

  project64(q, activation, bias, y, scales, zp, rows);
  if (other)
    project64(other, activation, other_bias, other_y, scales, zp, rows);
}
