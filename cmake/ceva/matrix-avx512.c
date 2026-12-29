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

// For 64 × 64 pointwise convolutions the channels are already contiguous
// across frequency. Keep one frequency bin per lane from input to output.
void dpdfnet_cm64_avx512(const int8_t *packed, const int32_t *sum,
                         const float *weight_scale, const float *x,
                         const float *bias, float *y, int rows) {
  for (int f = 0; f < rows; f += 16) {
    // Ceva checks that rows is a multiple of eight before calling us.
    const __mmask16 mask = rows - f >= 16 ? 0xffff : 0xff;
    const __m512 zero = _mm512_setzero_ps();
    const __m512 one = _mm512_set1_ps(1.0f);
    const __m512i max_byte = _mm512_set1_epi32(254);
    __m512 low[8], high[8];
    // Preserve Ceva's min/max reduction order and zero-range handling.
    for (int c = 0; c < 8; ++c) {
      __m512 lo = zero, hi = zero;
      for (int j = c; j < 64; j += 8) {
        const __m512 v = _mm512_maskz_loadu_ps(mask, x + j * rows + f);
        lo = _mm512_min_ps(lo, v);
        hi = _mm512_max_ps(hi, v);
      }
      low[c] = _mm512_min_ps(lo, zero);
      high[c] = _mm512_max_ps(hi, zero);
    }
    for (int step = 4; step; step /= 2) {
      for (int c = 0; c < step; ++c) {
        low[c] = _mm512_min_ps(low[c], low[c + step]);
        high[c] = _mm512_max_ps(high[c], high[c + step]);
      }
    }
    const __mmask16 empty = _mm512_cmp_ps_mask(low[0], high[0], _CMP_EQ_OQ);
    const __m512 range = _mm512_sub_ps(high[0], low[0]);
    const __m512 scale =
        _mm512_mask_div_ps(one, ~empty, range, _mm512_set1_ps(254.0f));
    const __m512 inv = _mm512_div_ps(one, scale);
    const __m512 neg_low = _mm512_sub_ps(zero, low[0]);
    __m512i zp = _mm512_cvtps_epi32(_mm512_div_ps(neg_low, scale));
    zp = _mm512_min_epi32(max_byte,
                          _mm512_max_epi32(zp, _mm512_setzero_si512()));
    const __m512 z = _mm512_cvtepi32_ps(zp);

    // Pack four unsigned activations per lane for each dot product.
    __m512i input[16];
    for (int j = 0; j < 16; ++j) {
      __m512i bytes = _mm512_setzero_si512();
#pragma GCC unroll 4
      for (int k = 0; k < 4; ++k) {
        const float *p = x + (4 * j + k) * rows + f;
        const __m512 v = _mm512_maskz_loadu_ps(mask, p);
        const __m512 q = _mm512_add_ps(_mm512_mul_ps(v, inv), z);
        __m512i b = _mm512_maskz_cvtps_epi32(~empty, q);
        b = _mm512_min_epi32(max_byte,
                             _mm512_max_epi32(b, _mm512_setzero_si512()));
        bytes = _mm512_or_si512(bytes, _mm512_slli_epi32(b, 8 * k));
      }
      input[j] = bytes;
    }
    for (int c = 0; c < 64; c += 16) {
      __m512i sums[16] = {0};
#pragma GCC unroll 2
      for (int j = 0; j < 16; ++j) {
        // The 64-output matrices retain Ceva's eight-column weight tiles.
#pragma GCC unroll 16
        for (int i = 0; i < 16; ++i) {
          const int8_t *w = packed + (c + i) / 8 * 512 + j * 32 + (i % 8) * 4;
          int32_t bytes;
          memcpy(&bytes, w, sizeof(bytes));
          sums[i] =
              _mm512_dpbusd_epi32(sums[i], input[j], _mm512_set1_epi32(bytes));
        }
      }
#pragma GCC unroll 16
      for (int i = 0; i < 16; ++i) {
        const __m512i correction =
            _mm512_mullo_epi32(zp, _mm512_set1_epi32(sum[c + i]));
        const __m512i dot = _mm512_sub_epi32(sums[i], correction);
        const __m512 factor =
            _mm512_mul_ps(scale, _mm512_set1_ps(weight_scale[c + i]));
        const __m512 value = _mm512_fmadd_ps(_mm512_cvtepi32_ps(dot), factor,
                                             _mm512_set1_ps(bias[c + i]));
        _mm512_mask_storeu_ps(y + (c + i) * rows + f, mask, value);
      }
    }
  }
}
