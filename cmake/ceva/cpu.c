// SPDX-License-Identifier: GPL-2.0-or-later

#include "dpdfnet-ceva.h"

#ifdef DPDF_HAS_AVX512F
#include "gates-avx512.h"
#endif
#ifdef DPDF_HAS_AVX512_VNNI
#include "matrix-avx512.h"
#endif

#if defined(__x86_64__)
// Both models use the same build flags and Ceva's matrix dispatch probe.
int dpdfnet2_private_has_avx_vnni(void);
#endif

const char *dpdfnet_ceva_cpu_optimizations(void) {
  if (!dpdfnet_cpu_supported())
    return NULL;
#if defined(__aarch64__)
  return "NEON dot product";
#else
  const int vnni = dpdfnet2_private_has_avx_vnni();
#ifdef DPDF_HAS_AVX512_VNNI
  if (dpdfnet_use_avx512_vnni()) {
#ifdef DPDF_HAS_AVX512F
    if (dpdfnet_use_avx512f())
      return vnni ? "AVX2, FMA, AVX-VNNI, AVX-512F, AVX-512 VNNI"
                  : "AVX2, FMA, AVX-512F, AVX-512 VNNI";
#endif
    return vnni ? "AVX2, FMA, AVX-VNNI, AVX-512 VNNI"
                : "AVX2, FMA, AVX-512 VNNI";
  }
#endif
#ifdef DPDF_HAS_AVX512F
  if (dpdfnet_use_avx512f())
    return vnni ? "AVX2, FMA, AVX-VNNI, AVX-512F" : "AVX2, FMA, AVX-512F";
#endif
  return vnni ? "AVX2, FMA, AVX-VNNI" : "AVX2, FMA";
#endif
}
