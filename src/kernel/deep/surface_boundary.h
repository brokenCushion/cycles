/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once
#include "kernel/globals.h"
#ifndef __KERNEL_METAL__
#  include <cfloat>
#endif

CCL_NAMESPACE_BEGIN

/* Robust triangle tests can accept both sides of a shared edge. A straight
 * visibility traversal must count that boundary once. This is not depth-only
 * merging: disconnected layers and opposite-facing entry/exit hits survive. */
ccl_device_inline bool deep_same_surface_boundary(KernelGlobals kg,
                                                  const Intersection &previous,
                                                  const Intersection &current,
                                                  const bool previous_backfacing,
                                                  const bool current_backfacing)
{
  if (previous.object != current.object || previous.prim == current.prim ||
      previous_backfacing != current_backfacing ||
      fabsf(current.t - previous.t) > 8.0f * FLT_EPSILON * max(current.t, previous.t))
  {
    return false;
  }
  const uint3 a = kernel_data_fetch(tri_vindex, previous.prim);
  const uint3 b = kernel_data_fetch(tri_vindex, current.prim);
  const uint av[3] = {a.x, a.y, a.z};
  const uint bv[3] = {b.x, b.y, b.z};
  const float aw[3] = {1.0f - previous.u - previous.v, previous.u, previous.v};
  const float bw[3] = {1.0f - current.u - current.v, current.u, current.v};
  int shared = 0;
  for (int i = 0; i < 3; ++i) {
    bool match = false;
    for (int j = 0; j < 3; ++j) {
      match |= av[i] == bv[j];
    }
    shared += match;
    if (!match && fabsf(aw[i]) > 8.0f * FLT_EPSILON) {
      return false;
    }
  }
  if (shared != 2) {
    return false;
  }
  for (int j = 0; j < 3; ++j) {
    if (bv[j] != av[0] && bv[j] != av[1] && bv[j] != av[2] && fabsf(bw[j]) > 8.0f * FLT_EPSILON) {
      return false;
    }
  }
  return true;
}

/* Any Cycles curve shape (Ribbon, round Catmull-Rom, round linear), static or
 * moving. Packed segment bits above PRIMITIVE_ALL are ignored. */
ccl_device_inline bool deep_curve_primitive(const int type)
{
  const int base = type & PRIMITIVE_ALL & ~PRIMITIVE_MOTION;
  return base == PRIMITIVE_CURVE_RIBBON || base == PRIMITIVE_CURVE_THICK ||
         base == PRIMITIVE_CURVE_THICK_LINEAR;
}

/* Static or motion triangles and all curve shapes emit deep surface events. */
ccl_device_inline bool deep_surface_primitive(const int type)
{
  return (type & ~PRIMITIVE_MOTION) == PRIMITIVE_TRIANGLE || deep_curve_primitive(type);
}

CCL_NAMESPACE_END
