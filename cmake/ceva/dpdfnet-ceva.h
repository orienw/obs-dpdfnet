// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <dpdfnet.h>

#ifdef __cplusplus
extern "C" {
#endif
// Creates a context with the matching, embedded upstream weights.
dpdfnet_model *dpdfnet_ceva_create(dpdfnet_model_id id);
// Static string describing the kernels selected by this build on this CPU.
const char *dpdfnet_ceva_cpu_optimizations(void);
#ifdef __cplusplus
}
#endif
