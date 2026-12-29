// SPDX-License-Identifier: Apache-2.0
// Adapted by obs-dpdfnet from Ceva's optimized_inference/src/common/avx2.c.
// Process 16 channels at a time and scale the polynomial with VSCALEFPS.

#include "gates-avx512.h"

#include <immintrin.h>

// Keep Ceva's range reduction, coefficients and FMA order. The clamped
// input gives an integral n in [-126, 126], so scaling by 2^n is exact.
static inline __m512 exp16(__m512 x) {
  x = _mm512_max_ps(_mm512_set1_ps(-87.0f), x);
  const __m512 n = _mm512_roundscale_ps(
      _mm512_mul_ps(x, _mm512_set1_ps(1.4426950408889634f)),
      _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
  __m512 r = _mm512_fnmadd_ps(n, _mm512_set1_ps(0.693145751953125f), x);
  r = _mm512_fnmadd_ps(n, _mm512_set1_ps(1.428606765330187e-6f), r);
  __m512 p = _mm512_set1_ps(0x1.123d82p-7f);
  p = _mm512_fmadd_ps(p, r, _mm512_set1_ps(0x1.576362p-5f));
  p = _mm512_fmadd_ps(p, r, _mm512_set1_ps(0x1.55547cp-3f));
  p = _mm512_fmadd_ps(p, r, _mm512_set1_ps(0x1.fffd0ap-2f));
  p = _mm512_fmadd_ps(p, r, _mm512_set1_ps(1.0f));
  p = _mm512_fmadd_ps(p, r, _mm512_set1_ps(0x1.000002p+0f));
  return _mm512_scalef_ps(p, n);
}

static inline __m512 sigmoid16(__m512 x) {
  const __m512 one = _mm512_set1_ps(1.0f);
  const __m512 neg = _mm512_sub_ps(_mm512_setzero_ps(), x);
  const __m512 e = exp16(_mm512_min_ps(_mm512_set1_ps(87.0f), neg));
  return _mm512_div_ps(one, _mm512_add_ps(one, e));
}

static inline __m512 tanh16(__m512 x) {
  // Integer bit operations keep this kernel independent of AVX-512DQ.
  const __m512i sign_bit = _mm512_castps_si512(_mm512_set1_ps(-0.0f));
  const __m512i bits = _mm512_castps_si512(x);
  const __m512i sign = _mm512_and_si512(bits, sign_bit);
  const __m512 abs_x = _mm512_castsi512_ps(_mm512_andnot_si512(sign_bit, bits));
  const __m512 e = exp16(_mm512_mul_ps(_mm512_set1_ps(-2.0f), abs_x));
  const __m512 one = _mm512_set1_ps(1.0f);
  const __m512 y = _mm512_div_ps(_mm512_sub_ps(one, e), _mm512_add_ps(one, e));
  return _mm512_castsi512_ps(_mm512_xor_si512(sign, _mm512_castps_si512(y)));
}

void dpdfnet_gates_avx512(const float *a, const float *b, const float *old,
                          float *out, int rows) {
  for (int r = 0; r < rows; ++r) {
    // Reset and update are adjacent in both projections.
    float gates[128];
    for (int c = 0; c < 128; c += 16) {
      const __m512 sum = _mm512_add_ps(_mm512_loadu_ps(a + r * 192 + c),
                                       _mm512_loadu_ps(b + r * 192 + c));
      _mm512_storeu_ps(gates + c, sigmoid16(sum));
    }
    for (int c = 0; c < 64; c += 16) {
      const __m512 reset = _mm512_loadu_ps(gates + c);
      const __m512 update = _mm512_loadu_ps(gates + 64 + c);
      const int k = r * 192 + 128 + c;
      const __m512 candidate = tanh16(_mm512_fmadd_ps(
          reset, _mm512_loadu_ps(b + k), _mm512_loadu_ps(a + k)));
      const __m512 delta =
          _mm512_sub_ps(_mm512_loadu_ps(old + r * 64 + c), candidate);
      _mm512_storeu_ps(out + r * 64 + c,
                       _mm512_fmadd_ps(update, delta, candidate));
    }
  }
}

// Gather four consecutive channels from eight independent rows. The mean
// and variance must accumulate in double precision in the original order.
static inline void channels4(const float *x, __m512d values[4]) {
  __m128 a = _mm_loadu_ps(x), b = _mm_loadu_ps(x + 64);
  __m128 c = _mm_loadu_ps(x + 128), d = _mm_loadu_ps(x + 192);
  __m128 e = _mm_loadu_ps(x + 256), f = _mm_loadu_ps(x + 320);
  __m128 g = _mm_loadu_ps(x + 384), h = _mm_loadu_ps(x + 448);
  _MM_TRANSPOSE4_PS(a, b, c, d);
  _MM_TRANSPOSE4_PS(e, f, g, h);
  values[0] = _mm512_cvtps_pd(_mm256_set_m128(e, a));
  values[1] = _mm512_cvtps_pd(_mm256_set_m128(f, b));
  values[2] = _mm512_cvtps_pd(_mm256_set_m128(g, c));
  values[3] = _mm512_cvtps_pd(_mm256_set_m128(h, d));
}

void dpdfnet_norm_avx512(float *out, const float *x, const float *skip,
                         const float *scale, const float *bias, float eps,
                         int rows) {
  // Each DPRNN block has 40 or 48 frequency bins and 64 channels.
  const __m512d reciprocal = _mm512_set1_pd(1.0 / 64);
  for (int r = 0; r < rows; r += 8) {
    __m512d mean = _mm512_setzero_pd(), variance = _mm512_setzero_pd();
    __m512d v[4];
    for (int c = 0; c < 64; c += 4) {
      channels4(x + r * 64 + c, v);
      for (int i = 0; i < 4; ++i)
        mean = _mm512_add_pd(mean, v[i]);
    }
    mean = _mm512_mul_pd(mean, reciprocal);
    for (int c = 0; c < 64; c += 4) {
      channels4(x + r * 64 + c, v);
      for (int i = 0; i < 4; ++i) {
        const __m512d d = _mm512_sub_pd(v[i], mean);
        variance = _mm512_add_pd(variance, _mm512_mul_pd(d, d));
      }
    }
    variance =
        _mm512_add_pd(_mm512_mul_pd(variance, reciprocal), _mm512_set1_pd(eps));
    const __m512d inv =
        _mm512_div_pd(_mm512_set1_pd(1), _mm512_sqrt_pd(variance));
    float means[8], invs[8];
    _mm256_storeu_ps(means, _mm512_cvtpd_ps(mean));
    _mm256_storeu_ps(invs, _mm512_cvtpd_ps(inv));
    for (int t = 0; t < 8; ++t) {
      for (int c = 0; c < 64; c += 16) {
        const int off = (r + t) * 64 + c;
        __m512 y =
            _mm512_sub_ps(_mm512_loadu_ps(x + off), _mm512_set1_ps(means[t]));
        y = _mm512_mul_ps(y, _mm512_set1_ps(invs[t]));
        y = _mm512_mul_ps(y, _mm512_loadu_ps(scale + c));
        y = _mm512_add_ps(y, _mm512_loadu_ps(bias + c));
        _mm512_storeu_ps(out + off,
                         _mm512_add_ps(y, _mm512_loadu_ps(skip + off)));
      }
    }
  }
}
