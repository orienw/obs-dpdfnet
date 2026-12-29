// SPDX-License-Identifier: GPL-2.0-or-later

#include "gates-avx512.h"
#include "internal.h"

#include <stdio.h>
#include <string.h>
#include <xmmintrin.h>

static uint32_t seed = 42;

static float sample(void) {
  seed = seed * 1664525u + 1013904223u;
  return (float)(int32_t)seed * 0x1p-29f;
}

static int compare(int rows, int in_place) {
  // Leave a one-float offset and check the unused output for overruns.
  float a[48 * 192 + 1], b[48 * 192 + 1], old[48 * 64 + 2];
  float expected[48 * 64 + 2], actual[48 * 64 + 2];
  const float edge[] = {0.0f,   -0.0f,  0x1p-149f, -0x1p-149f,  87.0f,
                        -87.0f, 100.0f, -100.0f,   0.34657359f, -0.34657359f};
  for (int i = 1; i <= rows * 192; ++i) {
    a[i] = sample();
    b[i] = sample();
  }
  for (size_t i = 0; i < sizeof(edge) / sizeof(edge[0]); ++i) {
    a[1 + i] = a[129 + i] = edge[i];
    b[1 + i] = b[129 + i] = 0.0f;
  }
  for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); ++i)
    old[i] = sample();
  memcpy(expected, old, sizeof(old));
  memcpy(actual, old, sizeof(old));
  dpdf_gates_avx2(a + 1, b + 1, old + 1, expected + 1, rows);
  dpdfnet_gates_avx512(a + 1, b + 1, (in_place ? actual : old) + 1, actual + 1,
                       rows);
  return memcmp(expected, actual, sizeof(actual)) == 0;
}

static int compare_norm(int rows) {
  float x[48 * 64 + 1], skip[48 * 64 + 1], scale[64], bias[64];
  float expected[48 * 64 + 2] = {0}, actual[48 * 64 + 2] = {0};
  for (int i = 0; i < 64; ++i) {
    scale[i] = sample();
    bias[i] = sample();
  }
  for (int i = 1; i <= rows * 64; ++i) {
    // Include a constant row (zero variance) and a near-silent row.
    x[i] = i <= 64 ? 1.0f : i <= 128 ? sample() * 1e-38f : sample();
    skip[i] = sample();
  }
  dpdf_norm_residual_avx2(expected + 1, x + 1, skip + 1, scale, bias, 1e-5f,
                          rows);
  dpdfnet_norm_avx512(actual + 1, x + 1, skip + 1, scale, bias, 1e-5f, rows);
  return memcmp(expected, actual, sizeof(actual)) == 0;
}

int main(void) {
  if (!dpdf_has_avx2() || !dpdfnet_use_avx512f())
    return 77;

  const unsigned saved = _mm_getcsr();
  for (unsigned mode = 0; mode < 16; ++mode) {
    // All four rounding modes, with flush-to-zero and denormals-are-zero
    // independently on or off.
    _mm_setcsr((saved & ~0xe040u) | ((mode & 7) << 13) |
               ((mode & 8) ? 0x40u : 0));
    if (!compare(1, 1) || !compare(40, 0) || !compare(48, 0)) {
      _mm_setcsr(saved);
      fprintf(stderr, "AVX-512F and AVX2 gates differ in mode %u\n", mode);
      return 1;
    }
    if (!compare_norm(40) || !compare_norm(48)) {
      _mm_setcsr(saved);
      fprintf(stderr, "AVX-512F and AVX2 normalization differ in mode %u\n",
              mode);
      return 1;
    }
  }
  _mm_setcsr(saved);
  return 0;
}
