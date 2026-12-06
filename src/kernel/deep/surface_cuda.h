/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once
#include "kernel/deep/camera_depth.h"
#include "kernel/deep/surface_boundary.h"
#include "kernel/deep/types.h"
#include "kernel/deep/volume.h"

CCL_NAMESPACE_BEGIN

ccl_device bool deep_diagnostic_hit(ccl_global KernelDeepHit *hits,
                                    const int stride,
                                    const KernelDeepHit hit)
{
  if (!hits) {
    return true;
  }
  if (hits[0].stage + 1 >= int(DEEP_DIAGNOSTIC_RECORDS)) {
    return false;
  }
  hits[++hits[0].stage * stride] = hit;
  return true;
}

/* Called only immediately after camera initialization, before beauty work.
 * The allowlist excludes AOVs, ray tracing and other side-effecting shaders. */
ccl_device KernelDeepResult deep_surface_cuda(KernelGlobals kg,
                                              IntegratorState state,
                                              ccl_global KernelDeepEvent *events,
                                              const int event_stride,
                                              const int max_events,
                                              ccl_global KernelDeepHit *hits,
                                              ccl_private KernelDeepWriteState *write = nullptr)
{
  if (INTEGRATOR_STATE(state, path, queued_kernel) != DEVICE_KERNEL_INTEGRATOR_INTERSECT_CLOSEST ||
      INTEGRATOR_STATE(state, path, bounce) != 0 ||
      !(INTEGRATOR_STATE(state, path, visibility) & PATH_RAY_VISIBILITY_CAMERA))
  {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
  }
  Ray ray;
  integrator_state_read_ray(state, &ray);
  ray.self.object = OBJECT_NONE;
  ray.self.prim = PRIM_NONE;
  ray.self.light_object = OBJECT_NONE;
  ray.self.light_prim = PRIM_NONE;
  int count = 0;
  Intersection previous;
  bool previous_backfacing = false;
  for (;;) {
    Intersection isect;
    isect.object = OBJECT_NONE;
    isect.prim = PRIM_NONE;
    if (!scene_intersect(kg, &ray, PATH_RAY_VISIBILITY_CAMERA, &isect)) {
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    /* Static or motion (deforming / motion-blurred) triangles and curves. */
    if (!deep_surface_primitive(isect.type)) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_PRIMITIVE};
    }
    const float depth = deep_camera_depth_hit(
        kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D, isect.t);
    if (!isfinite(depth) || depth <= 0) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_DEPTH};
    }
    ShaderDataTinyStorage storage{};
    ShaderData &sd = *AS_SHADER_DATA(&storage);
    shader_setup_from_ray(kg, &sd, &ray, &isect);
    const bool backfacing = (sd.runtime_flag & SR_BACKFACING) != 0;
    const KernelDeepHit raw{0,
                            isect.type,
                            isect.prim,
                            PRIMITIVE_UNPACK_SEGMENT(isect.type),
                            isect.object,
                            isect.u,
                            isect.v,
                            isect.t,
                            backfacing ? -1.0f : 1.0f,
                            0,
                            0};
    if (!deep_diagnostic_hit(hits, event_stride, raw)) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_DIAGNOSTIC_CAPACITY};
    }
    if (!max_events) {
      deep_write_event(events,
                       nullptr,
                       0,
                       {deep_event_pack(DEEP_EVENT_SURFACE, isect.object),
                        depth,
                        depth,
                        1,
                        backfacing ? -1.0f : 1.0f},
                       nullptr,
                       write);
      KernelDeepHit accepted = raw;
      accepted.stage = 1;
      accepted.depth = depth;
      accepted.alpha = 1;
      if (!deep_diagnostic_hit(hits, event_stride, accepted)) {
        return {DEEP_STATUS_FAILED, 1, DEEP_ERROR_DIAGNOSTIC_CAPACITY};
      }
      return {DEEP_STATUS_COMPLETE, 1, DEEP_ERROR_NONE};
    }
    /* Same triangle type, static or motion: the test reads only tri_vindex and u/v. */
    if (count && previous.type == isect.type &&
        (isect.type & ~PRIMITIVE_MOTION) == PRIMITIVE_TRIANGLE &&
        deep_same_surface_boundary(kg, previous, isect, previous_backfacing, backfacing))
    {
      ray.tmin = intersection_t_offset(isect.t);
      ray.self.object = isect.object;
      ray.self.prim = isect.prim;
      continue;
    }
    if (count == max_events) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_CAPACITY};
    }
    previous = isect;
    previous_backfacing = backfacing;
    /* Transparency is accumulated independently of closures. Keep camera
     * visibility and flags unchanged while omitting unused BSDF storage. */
    surface_shader_eval<KERNEL_FEATURE_NODE_MASK_SURFACE & ~KERNEL_FEATURE_NODE_RAYTRACE, false>(
        kg,
        state,
        &sd,
        nullptr,
        INTEGRATOR_STATE(state, path, visibility),
        INTEGRATOR_STATE(state, path, flag));
    if (sd.runtime_flag & SR_CACHE_MISS) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_CACHE_MISS};
    }
    const float3 transparency = spectrum_to_rgb(surface_shader_transparency(&sd));
    if (!isfinite(transparency.x) || !isfinite(transparency.y) || !isfinite(transparency.z) ||
        transparency.x < 0 || transparency.x > 1 || transparency.y != transparency.x ||
        transparency.z != transparency.x)
    {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_EXTINCTION};
    }
    deep_write_event(events,
                     nullptr,
                     count * event_stride,
                     {deep_event_pack(DEEP_EVENT_SURFACE, isect.object),
                      depth,
                      depth,
                      1 - transparency.x,
                      backfacing ? -1.0f : 1.0f},
                     nullptr,
                     write);
    KernelDeepHit accepted = raw;
    accepted.stage = 1;
    accepted.depth = depth;
    accepted.alpha = 1 - transparency.x;
    if (!deep_diagnostic_hit(hits, event_stride, accepted)) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_DIAGNOSTIC_CAPACITY};
    }
    ++count;
    if (transparency.x == 0) {
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    const float next = intersection_t_offset(isect.t);
    if (!(next > ray.tmin)) {
      return {DEEP_STATUS_FAILED, unsigned(count), DEEP_ERROR_PROGRESS};
    }
    ray.tmin = next;
    ray.self.object = isect.object;
    ray.self.prim = isect.prim;
    INTEGRATOR_STATE_WRITE(state, path, transparent_bounce)++;
    INTEGRATOR_STATE_WRITE(state, path, flag) |= PATH_RAY_TRANSPARENT;
    INTEGRATOR_STATE_WRITE(state, path, rng_offset) += PRNG_BOUNCE_NUM;
  }
}

ccl_device void deep_surface_kernel(const int index,
                                    const ccl_global KernelWorkTile *tiles,
                                    const int tile_index,
                                    const int offset,
                                    const int count,
                                    const int max_events,
                                    const int event_stride,
                                    ccl_global float *render_buffer,
                                    ccl_global KernelDeepRecord *records,
                                    ccl_global KernelDeepEvent *events,
                                    ccl_global KernelDeepMedium *media,
                                    ccl_global KernelDeepDensity *density,
                                    const float eps_ray,
                                    const ccl_global KernelDeepRange *ranges,
                                    const int tile_count,
                                    const int media_count,
                                    const int sample_limit,
                                    ccl_global KernelDeepHit *hits)
{
  if (index >= count) {
    return;
  }
  int selected_tile = tile_index;
  int work = ranges ? int(ranges[index].work) : offset + index;
  if (tile_index < 0) {
    selected_tile = 0;
    while (selected_tile < tile_count && work >= tiles[selected_tile].work_size) {
      work -= tiles[selected_tile++].work_size;
    }
    if (selected_tile == tile_count) {
      return;
    }
  }
  const ccl_global KernelWorkTile *tile = &tiles[selected_tile];
  const int state = tile->path_index_offset + work;
  ccl_global KernelDeepRecord *record = &records[index];
  if (hits) {
    hits[index].stage = 0;
  }
  uint x, y, scheduled;
  get_work_pixel(tile, work, &x, &y, &scheduled);
  record->x = x;
  record->y = y;
  record->payload_counts = 0;
  record->population = 0;
  record->sample = 0;
  record->result = {DEEP_STATUS_ACTIVE, 0, DEEP_ERROR_NONE};
  if (kernel_data.film.pass_adaptive_aux_buffer != PASS_UNUSED) {
    if (kernel_data.film.pass_sample_count == PASS_UNUSED) {
      record->result = {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
      return;
    }
    const ccl_global float *pixel = film_pass_pixel_render_buffer(nullptr, state, render_buffer);
    record->population = min(__float_as_uint(pixel[kernel_data.film.pass_sample_count]),
                             uint(sample_limit));
    /* Camera initialization has finished for this entire batch. The convergence
     * flag has not changed since initialization, so it identifies rejected lanes
     * without inspecting their uninitialized sample/ray fields. A skipped lane
     * is not a completed camera miss. */
    if (!film_need_sample_pixel(nullptr, state, render_buffer)) {
      record->sample = 0;
      record->result = {DEEP_STATUS_SKIPPED, 0, DEEP_ERROR_NONE};
      return;
    }
  }
  /* A camera sample with zero weight (outside a fisheye or mirror-ball image
   * circle) has no ray: beauty counts it and writes nothing. Without a
   * sample-count pass its sample index is the scheduled one. */
  if (INTEGRATOR_STATE(state, path, queued_kernel) == 0) {
    if (kernel_data.film.pass_sample_count != PASS_UNUSED) {
      record->result = {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
      return;
    }
    record->sample = scheduled;
    record->result = record->sample >= uint(sample_limit) ?
                         KernelDeepResult{DEEP_STATUS_SKIPPED, 0, DEEP_ERROR_NONE} :
                         KernelDeepResult{DEEP_STATUS_COMPLETE, 0, DEEP_ERROR_NONE};
    return;
  }
  record->sample = INTEGRATOR_STATE(state, path, sample);
  if (record->sample >= uint(sample_limit)) {
    record->result = {DEEP_STATUS_SKIPPED, 0, DEEP_ERROR_NONE};
    return;
  }
  const auto flag = INTEGRATOR_STATE(state, path, flag);
  const auto rng_offset = INTEGRATOR_STATE(state, path, rng_offset);
  const auto transparent_bounce = INTEGRATOR_STATE(state, path, transparent_bounce);
  KernelDeepWriteState write;
  write.count_only = !events;
  write.limit = ranges ? ranges[index].count : unsigned(max(1, max_events) * event_stride);
  write.compact_density = ranges != nullptr;
  write.density_limit = ranges ? ranges[index].density_count : ~0u;
  /* Volume camera capture merges/coarsens at capacity instead of failing. */
  write.fallback = media != nullptr;
  write.defer_merge = media && density && eps_ray > 0 &&
                      (!events || (ranges && ranges[index].count > unsigned(max_events)));
  const unsigned event_offset = ranges ? ranges[index].offset : unsigned(index);
  ccl_global KernelDeepEvent *lane_events = events ? events + event_offset : nullptr;
  ccl_global KernelDeepDensity *lane_density =
      density ? density + (ranges ? ranges[index].density_offset : event_offset) : nullptr;
  /* Event planes: neighboring lanes write neighboring events at each crossing.
   * The host allocates only the configured number of planes. */
  if (media) {
    const int next = INTEGRATOR_STATE(state, path, queued_kernel);
    if ((next != DEVICE_KERNEL_INTEGRATOR_INTERSECT_CLOSEST &&
         next != DEVICE_KERNEL_INTEGRATOR_INTERSECT_VOLUME_STACK) ||
        INTEGRATOR_STATE(state, path, bounce) != 0 ||
        !(INTEGRATOR_STATE(state, path, visibility) & PATH_RAY_VISIBILITY_CAMERA))
    {
      record->result = {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
    }
    else {
      record->result = deep_volume(nullptr,
                                   state,
                                   lane_events,
                                   media + (ranges || !events ? index * media_count : index),
                                   event_stride,
                                   max_events,
                                   lane_density,
                                   eps_ray,
                                   &write,
                                   ranges || !events ? 1 : event_stride,
                                   media_count);
    }
  }
  else {
    record->result = deep_surface_cuda(nullptr,
                                       state,
                                       lane_events,
                                       event_stride,
                                       max_events,
                                       hits ? hits + index : nullptr,
                                       &write);
  }
  record->payload_counts = (write.events & DEEP_PAYLOAD_COUNT_MASK) |
                           ((write.companions & DEEP_PAYLOAD_COUNT_MASK) << 16) |
                           ((write.fallbacks & DEEP_FALLBACK_MERGED) ? DEEP_PAYLOAD_MERGED : 0u) |
                           ((write.fallbacks & DEEP_FALLBACK_COARSENED) ? DEEP_PAYLOAD_COARSENED :
                                                                          0u);
  record->population |= write.shader_evaluations << 16;
  if (write.fallbacks & DEEP_FALLBACK_GRID_EXTENDED) {
    record->population |= DEEP_POPULATION_GRID_EXTENDED;
  }
  if (write.failed) {
    record->result = {DEEP_STATUS_FAILED, record->result.count, DEEP_ERROR_EVENT_CAPACITY};
  }
  /* Restore every field modified by visibility traversal, including failure.
   * Ray, intersection, throughput, queue counters and beauty buffers are untouched. */
  INTEGRATOR_STATE_WRITE(state, path, flag) = flag;
  INTEGRATOR_STATE_WRITE(state, path, rng_offset) = rng_offset;
  INTEGRATOR_STATE_WRITE(state, path, transparent_bounce) = transparent_bounce;
}
#ifndef __KERNEL_OPTIX__
ccl_gpu_kernel(GPU_KERNEL_BLOCK_NUM_THREADS, GPU_KERNEL_MAX_REGISTERS)
    ccl_gpu_kernel_signature(deep_surface,
                             const ccl_global KernelWorkTile *tiles,
                             const int tile_index,
                             const int offset,
                             const int count,
                             const int max_events,
                             const int event_stride,
                             ccl_global float *render_buffer,
                             ccl_global KernelDeepRecord *records,
                             ccl_global KernelDeepEvent *events,
                             ccl_global KernelDeepMedium *media,
                             ccl_global KernelDeepDensity *density,
                             const float eps_ray,
                             const ccl_global KernelDeepRange *ranges,
                             const int tile_count,
                             const int media_count,
                             const int sample_limit,
                             ccl_global KernelDeepHit *hits)
{
  deep_surface_kernel(ccl_gpu_global_id_x(),
                      tiles,
                      tile_index,
                      offset,
                      count,
                      max_events,
                      event_stride,
                      render_buffer,
                      records,
                      events,
                      media,
                      density,
                      eps_ray,
                      ranges,
                      tile_count,
                      media_count,
                      sample_limit,
                      hits);
}
ccl_gpu_kernel_postfix
#endif

CCL_NAMESPACE_END
