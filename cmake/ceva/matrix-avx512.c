// SPDX-License-Identifier: GPL-2.0-or-later

#include "matrix-avx512.h"

#include <immintrin.h>
#include <string.h>

// The recurrent step uses 12 accumulators for all 192 outputs. In a batch,
// eight input rows share the weights of two 16-column tiles.
static inline __attribute__((always_inline)) void
tile64(const int8_t *packed, const int32_t *sum, const float *weight_scale,
       const int8_t *x, const float *bias, float *y, const float *scales,
       const int *zp, int rows, int tiles) {
  for (int c = 0; c < 192; c += tiles * 16) {
    __m512i sums[16] = {0};
#pragma GCC unroll 2
    for (int j = 0; j < 64; j += 4) {
      __m512i input[8];
      for (int r = 0; r < rows; ++r) {
        int32_t bytes;
        memcpy(&bytes, x + r * 64 + j, 4);
        input[r] = _mm512_set1_epi32(bytes);
      }
      for (int t = 0; t < tiles; ++t) {
        const int8_t *w = packed + (c + t * 16) * 64 + j * 16;
        const __m512i weights = _mm512_loadu_si512(w);
        for (int r = 0; r < rows; ++r) {
          const int i = t * rows + r;
          sums[i] = _mm512_dpbusd_epi32(sums[i], input[r], weights);
        }
      }
    }
    for (int t = 0; t < tiles; ++t) {
      const int col = c + t * 16;
      const __m512i total = _mm512_loadu_si512(sum + col);
      const __m512 scale = _mm512_loadu_ps(weight_scale + col);
      const __m512 offset = _mm512_loadu_ps(bias + col);
      for (int r = 0; r < rows; ++r) {
        const __m512i correction =
            _mm512_mullo_epi32(total, _mm512_set1_epi32(zp[r]));
        const __m512i dot = _mm512_sub_epi32(sums[t * rows + r], correction);
        const __m512 factor = _mm512_mul_ps(_mm512_set1_ps(scales[r]), scale);
        _mm512_storeu_ps(
            y + r * 192 + col,
            _mm512_fmadd_ps(_mm512_cvtepi32_ps(dot), factor, offset));
      }
    }
  }
}

void dpdfnet_project64_avx512(const int8_t *packed, const int32_t *sum,
                              const float *weight_scale, const int8_t *x,
                              const float *bias, float *y, const float *scales,
                              const int *zp, int rows) {
  int r = 0;
  for (; r + 8 <= rows; r += 8)
    tile64(packed, sum, weight_scale, x + r * 64, bias, y + r * 192, scales + r,
           zp + r, 8, 2);
  for (; r < rows; ++r)
    tile64(packed, sum, weight_scale, x + r * 64, bias, y + r * 192, scales + r,
           zp + r, 1, 12);
}
