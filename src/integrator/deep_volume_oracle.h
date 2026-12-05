/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "util/defines.h"

struct KernelDeepEvent;
struct KernelDeepDensity;

CCL_NAMESPACE_BEGIN

class CPUKernels;
struct ThreadKernelGlobalsCPU;
struct IntegratorStateCPU;
struct KernelWorkTile;

/* Write the reference integration and accepted ray for a selected camera sample. */
void write_deep_volume_oracle(const CPUKernels &kernels,
                              const ThreadKernelGlobalsCPU *kernel_globals,
                              const IntegratorStateCPU *state,
                              const KernelWorkTile &work_tile,
                              const KernelDeepEvent *events,
                              const KernelDeepDensity *density,
                              unsigned int event_count);

CCL_NAMESPACE_END
