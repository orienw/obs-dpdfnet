// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <dpdfnet.h>

#ifdef __cplusplus
extern "C" {
#endif
// Creates a context with the matching, embedded upstream weights.
dpdfnet_model *dpdfnet_ceva_create(dpdfnet_model_id id);
#ifdef __cplusplus
}
#endif
