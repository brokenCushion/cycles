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

enum class DeepVolumeShaderEvaluation {
  Automatic,
  Requested,
  AutomaticallyActive,
  RequestedActive,
};

/* Rendering settings only. Output paths and compression belong to the host driver. */
struct DeepSettings {
  bool enabled = false;
  bool transparent = false;
  bool volume = false;
  /* Derived by scene preflight; not a host-facing rendering mode. */
  bool volume_grid = false;
  /* Keep the explicit request when preflight resolves a render's active mode. */
  DeepVolumeShaderEvaluation volume_shader_evaluation = DeepVolumeShaderEvaluation::Automatic;
  float volume_step = 0; /* World units; 0 requires a grid-derived step. */
#ifdef WITH_CYCLES_DEEP_VALIDATION
  bool volume_shader_fixed_step = false; /* Diagnostic reference only. */
#endif
  float volume_step_min = 0, volume_step_max = 0;
  float error = 1e-3f;       /* 0 = strict, preserving legacy payload and headers. */
  float z_tolerance = 1e-4f; /* Relative surface depth span; strict forces zero. */
  std::vector<std::pair<uint32_t, std::string>> object_manifest;
  std::vector<std::pair<uint32_t, std::string>> holdout_manifest;
  bool ids = false; /* Optional per-sample object identity; never a flat pass. */
  int samples = 0;  /* 0 = all accepted beauty samples; otherwise their first N. */
  int max_events = 16;
  size_t memory_bytes = size_t(64) * 1024 * 1024;
  /* Capture spill files are temporary. An empty directory uses the system temporary directory. */
  std::string spill_dir;
  uint64_t spill_limit_bytes = 0; /* 0 = no spill quota. */
  int spill_compression_level = 1; /* 0 = uncompressed; 1 = default zstd level. */
  int ingest_threads = -1; /* -1 = automatic, 0 = synchronous. */
  size_t ingest_chunk_bytes = 0; /* 0 = choose a chunk size from the queue budget. */
  /* Compact output size (opt-in): surface groups as points, bounded volume
   * curve simplification and HALF alpha, all within the existing error
   * bound. False writes the exact files. */
  bool compact = false;

  void request_volume_shader_evaluation(const bool requested)
  {
    volume_shader_evaluation = requested ? DeepVolumeShaderEvaluation::Requested :
                                           DeepVolumeShaderEvaluation::Automatic;
  }

  bool volume_shader_evaluation_requested() const
  {
    return volume_shader_evaluation == DeepVolumeShaderEvaluation::Requested ||
           volume_shader_evaluation == DeepVolumeShaderEvaluation::RequestedActive;
  }

  bool uses_volume_shader_evaluation() const
  {
    return volume_shader_evaluation == DeepVolumeShaderEvaluation::AutomaticallyActive ||
           volume_shader_evaluation == DeepVolumeShaderEvaluation::RequestedActive;
  }

  void resolve_volume_shader_evaluation(const bool active)
  {
    if (!active) {
      request_volume_shader_evaluation(volume_shader_evaluation_requested());
      return;
    }
    volume_shader_evaluation = volume_shader_evaluation_requested() ?
                                   DeepVolumeShaderEvaluation::RequestedActive :
                                   DeepVolumeShaderEvaluation::AutomaticallyActive;
  }
};

class Scene;
class SessionParams;
void validate_deep_scene(Scene *scene, SessionParams &params);
void validate_deep_osl(Scene *scene);

CCL_NAMESPACE_END
