/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "util/defines.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

CCL_NAMESPACE_BEGIN

/* Rendering settings only. Output paths and compression belong to the host driver. */
struct DeepSettings {
  bool enabled = false;
  bool transparent = false;
  bool volume = false;
  /* Derived by scene preflight; not a host-facing rendering mode. */
  bool volume_grid = false;
  bool volume_shader_eval = false; /* Explicit SVM opt-in; OSL volumes select it automatically. */
  float volume_step = 0;           /* World units; 0 requires a grid-derived step. */
  bool volume_shader_evaluation = false; /* Derived, affects only deep capture. */
  bool volume_shader_fixed_step = false; /* Diagnostic reference only. */
  float volume_step_min = 0, volume_step_max = 0;
  float error = 1e-3f;       /* 0 = strict, preserving legacy payload and headers. */
  float z_tolerance = 1e-4f; /* Relative surface depth span; strict forces zero. */
  std::vector<std::pair<uint32_t, std::string>> object_manifest;
  std::vector<std::pair<uint32_t, std::string>> holdout_manifest;
  bool ids = false; /* Optional per-sample object identity; never a flat pass. */
  int samples = 0;  /* 0 = all accepted beauty samples; otherwise their first N. */
  int max_events = 16;
  size_t memory_bytes = size_t(64) * 1024 * 1024;
  /* Capture spill directory (temporary delete-on-close files); empty uses
   * CYCLES_DEEP_SPILL_DIR, then the system temp directory. */
  std::string spill_dir;
  /* Compact output size (opt-in): surface groups as points, bounded volume
   * curve simplification and HALF alpha, all within the existing error
   * bound. False writes the exact files. */
  bool compact = false;
};

class Scene;
class SessionParams;
void validate_deep_scene(Scene *scene, SessionParams &params);
void validate_deep_osl(Scene *scene);

CCL_NAMESPACE_END
