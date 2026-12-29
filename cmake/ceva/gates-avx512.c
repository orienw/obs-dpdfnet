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
