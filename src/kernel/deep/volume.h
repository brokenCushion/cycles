/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once
#include "kernel/deep/write.h"
#include "kernel/deep/camera_depth.h"
#include "kernel/deep/volume_boundary.h"
#include "kernel/deep/volume_native.h"
#include "kernel/deep/shader_eval.h"
#ifdef __KERNEL_OPTIX__
#  include "kernel/deep/volume_optix.h"
#endif
#ifndef __KERNEL_METAL__
#  include <cfloat>
#endif

CCL_NAMESPACE_BEGIN

#ifdef __VOLUME__
/* Midpoint shader error is stated, not proven. Host supplies E/2 in pad2,
 * separately from the proven E/2 for representation/fitting/publication.
 * Split stepping E/2 into E/4 accumulated optical-depth indicators and E/4
 * local variation. For N media, telescope products and allocate each object
 * E/(4N) for each. An accepted half emits at most one record: charge endpoint
 * error per occupied half to E/(4N*capacity), so the sum cannot exceed E/4.
 * Only one interval per object is active at any queried depth, so local
 * indicators use E/(4N) without accumulating across depths. Nonnegative
 * extinction gives |T exp(-u)-T exp(-v)| <= T |u-v|. Prefix attenuation uses
 * exp(-tau+accumulated_indicator+roundoff), clamped to 1, not optimistic T.
 * These are error estimators, not a proof about unsampled shader values:
 * features narrower than the finest evaluated step can be missed.
 * Coarse midpoint versus two half midpoints controls integration error.
 * The local variation check also refines linear density: endpoint step
 * doubling alone cannot detect within-interval depth-cut error for a line.
 * Emit the two positive half integrals, reusing them as child midpoints if
 * refinement is needed. Fixed-size DFS, 24 levels, 65535 evaluations and the
 * event capacity bound the work; no RNG or heap. Without write->fallback they
 * fail explicitly. Camera capture instead coarsens, as native Cycles does when
 * a ray needs more than Max Steps: more than 16384 steps (or more than the
 * remaining evaluations allow at the minimum cost per step) use fewer, longer
 * steps; an interval whose refinement would leave too few evaluations for the
 * rest of the ray, or that reaches level 24, is accepted unrefined. The stated
 * stepping error does not hold for such a sample, which is flagged
 * (DEEP_FALLBACK_COARSENED). Rays within the limits are unchanged: a ray that
 * completes today always passes these reservations. */
ccl_device_inline KernelDeepError
deep_shader_sigma_checked(KernelGlobals kg,
                          IntegratorState state,
                          const Ray &ray,
                          const VolumeStack &entry,
                          const double t,
                          ccl_private KernelDeepWriteState *write,
                          float *value)
{
  if (write->shader_evaluations == 65535) {
    return DEEP_ERROR_GRID_STEPS;
  }
  ++write->shader_evaluations;
  bool miss = false;
  const float3 sigma = deep_volume_sigma(kg, state, ray, entry, t, &miss);
  if (miss) {
    return DEEP_ERROR_CACHE_MISS;
  }
  if (!isfinite(sigma.x) || sigma.x < 0 || sigma.x != sigma.y || sigma.x != sigma.z) {
    return DEEP_ERROR_EXTINCTION;
  }
  *value = sigma.x;
  return DEEP_ERROR_NONE;
}

ccl_device KernelDeepResult deep_volume_shader(KernelGlobals kg,
                                               IntegratorState state,
                                               const Ray &ray,
                                               const VolumeStack &entry,
                                               const double start,
                                               const double end,
                                               const float step,
                                               ccl_global KernelDeepEvent *events,
                                               ccl_global KernelDeepDensity *density,
                                               const int stride,
                                               const int capacity,
                                               int count,
                                               const double eps_ray,
                                               ccl_private KernelDeepVolumeCompression *stream,
                                               ccl_private KernelDeepWriteState *write)
{
#  if defined(WITH_NANOVDB) && (!defined(__KERNEL_GPU__) || defined(__KERNEL_CUDA__))
  const double physical_length = double(len(ray.D));
  double dt = double(step) / physical_length;
  double required = ::ceil((end - start) / dt);
  const bool valid = step > 0 && dt > 0 && required >= 1 && density && eps_ray > 0;
  /* Minimum evaluations per step: the midpoint, plus both halves when adaptive. */
  const int per_step = kernel_data.pad3 == 1 ? 1 : 3;
  if (valid && write && write->fallback) {
    const double budget = ::floor(double(65535 - int(write->shader_evaluations)) / per_step);
    const double limit = budget < 16384 ? budget : 16384;
    if (required > limit && limit >= 1) {
      required = limit;
      dt = (end - start) / required;
      write->fallbacks |= DEEP_FALLBACK_COARSENED;
    }
  }
  if (!(valid && dt > 0 && required <= 16384)) {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_GRID_STEPS};
  }
  const float4 camera_z = deep_camera_depth_row(
      kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D);
  const double depth_origin = double(camera_z.x) * double(ray.P.x) +
                              double(camera_z.y) * double(ray.P.y) +
                              double(camera_z.z) * double(ray.P.z) + double(camera_z.w);
  const double depth_per_t = double(camera_z.x) * double(ray.D.x) +
                             double(camera_z.y) * double(ray.D.y) +
                             double(camera_z.z) * double(ray.D.z);
  KernelDeepWriteState local{};
  if (!write) {
    write = &local;
  }
  const double stepping = double(__int_as_float(kernel_data.pad2));
  const int objects = kernel_data.film.pad1;
  if (!(stepping > 0 && objects > 0 && objects <= DEEP_MAX_MEDIA)) {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
  }
  const double local_allowance = .5 * stepping / objects;
  const double per_record_allowance = local_allowance / capacity;
  for (int i = 0; i < int(required); ++i) {
    const double front = start + double(i) * dt;
    const double back = i + 1 == int(required) ? end : start + double(i + 1) * dt;
    if (!(back > front && back <= end)) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PROGRESS};
    }
    float middle = 0;
    auto error = deep_shader_sigma_checked(
        kg, state, ray, entry, (front + back) * .5, write, &middle);
    if (error != DEEP_ERROR_NONE) {
      return {DEEP_STATUS_FAILED, 0, error};
    }
    if (kernel_data.pad3 == 1) { /* Diagnostic fixed-step comparison/reference. */
      if (middle == 0) {
        continue;
      }
      error = deep_volume_constant(depth_origin + front * depth_per_t,
                                   depth_origin + back * depth_per_t,
                                   double(middle) * (back - front) * physical_length,
                                   .25 * eps_ray / capacity,
                                   events,
                                   density,
                                   stride,
                                   capacity,
                                   &count,
                                   entry.object,
                                   write);
      if (error != DEEP_ERROR_NONE) {
        return {DEEP_STATUS_FAILED, 0, error};
      }
      continue;
    }
    struct Interval {
      double front, back;
      float sigma;
      int level;
    };
    Interval pending[24];
    int size = 0;
    Interval interval{front, back, middle, 0};
    while (true) {
      const double mid = (interval.front + interval.back) * .5;
      if (!(mid > interval.front && interval.back > mid)) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PROGRESS};
      }
      float left = 0, right = 0;
      error = deep_shader_sigma_checked(
          kg, state, ray, entry, (interval.front + mid) * .5, write, &left);
      if (error == DEEP_ERROR_NONE) {
        error = deep_shader_sigma_checked(
            kg, state, ray, entry, (mid + interval.back) * .5, write, &right);
      }
      if (error != DEEP_ERROR_NONE) {
        return {DEEP_STATUS_FAILED, 0, error};
      }
      const double length = (interval.back - interval.front) * physical_length;
      const double tau = .5 * length * (double(left) + double(right));
      const double difference = ::fabs(length * double(interval.sigma) - tau);
      const double prefix = ::fmin(1.0, ::exp(-stream->tau + stream->prefix_error));
      const int occupied = int(left > 0) + int(right > 0);
      bool accept = prefix * difference <= occupied * per_record_allowance &&
                    prefix * .25 * length * ::fabs(double(left) - double(right)) <=
                        local_allowance;
      /* Refining needs both children (2 evaluations each) plus every pending
       * interval (2 each) and every later step (per_step each). */
      if (!accept && write->fallback &&
          (interval.level == 24 || size == 24 ||
           double(write->shader_evaluations) + 4 + 2 * size +
                   double(per_step) * (required - 1 - i) >
               65535))
      {
        accept = true;
        write->fallbacks |= DEEP_FALLBACK_COARSENED;
      }
      if (accept) {
        const float values[2] = {left, right};
        const double positions[3] = {interval.front, mid, interval.back};
        for (int half = 0; half < 2; ++half) {
          if (values[half] == 0) {
            continue;
          }
          error = deep_volume_constant(
              depth_origin + positions[half] * depth_per_t,
              depth_origin + positions[half + 1] * depth_per_t,
              double(values[half]) * (positions[half + 1] - positions[half]) * physical_length,
              .25 * eps_ray / capacity,
              events,
              density,
              stride,
              capacity,
              &count,
              entry.object,
              write);
          if (error != DEEP_ERROR_NONE) {
            return {DEEP_STATUS_FAILED, 0, error};
          }
        }
        stream->tau += tau;
        stream->prefix_error += difference + 64 * 2.2204460492503131e-16 * (1 + stream->tau + tau);
        if (!size) {
          break;
        }
        interval = pending[--size];
      }
      else {
        if (interval.level == 24 || size == 24) {
          return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_GRID_STEPS};
        }
        pending[size++] = {mid, interval.back, right, interval.level + 1};
        interval = {interval.front, mid, left, interval.level + 1};
      }
    }
  }
  return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
#  else
  return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
#  endif
}

/* Capture one exact interval without changing beauty state. */
ccl_device KernelDeepResult deep_volume_interval(KernelGlobals kg,
                                                 IntegratorState state,
                                                 ShaderData *sd,
                                                 const Ray &ray,
                                                 const int object,
                                                 const double start,
                                                 const double end,
                                                 ccl_global KernelDeepEvent *events,
                                                 ccl_global KernelDeepDensity *density,
                                                 const int stride,
                                                 const int capacity,
                                                 int count,
                                                 const double eps_ray,
                                                 ccl_private KernelDeepVolumeCompression *object_stream,
                                                 ccl_private KernelDeepWriteState *write = nullptr)
{
  const VolumeStack entry = {sd->object, sd->shader};
  const float grid_scale = kernel_data_fetch(shaders, sd->shader & SHADER_MASK).deep_density_scale;
  if (grid_scale == -2) {
    return deep_volume_shader(
        kg,
        state,
        ray,
        entry,
        start,
        end,
        -kernel_data_fetch(shaders, entry.shader & SHADER_MASK).deep_homogeneous_extinction,
        events,
        density,
        stride,
        capacity,
        count,
        eps_ray,
        object_stream,
        write);
  }
  /* A zero multiplier may eliminate the density attribute during native shader
   * compilation. It contributes no extinction and needs no voxel lookup. */
  if (grid_scale == 0) {
    return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
  }
  shader_setup_from_volume(sd, &ray, object);
  /* Native closures multiply density by the object-space volume scale (1 for
   * meshes and world-space volumes). Shader-evaluated paths already include it
   * through the same closures; per-shader host constants do not. */
  const float object_density = object_volume_density(kg, object);
  if (grid_scale >= 0) {
    sd->shader = entry.shader;
    sd->shader_flag = kernel_data_fetch(shaders, entry.shader & SHADER_MASK).flags;
    sd->object_flag = kernel_data_fetch(object_flag, object);
    const KernelDeepResult captured = deep_volume_native(kg,
                                                         sd,
                                                         &ray,
                                                         start,
                                                         end,
                                                         grid_scale * object_density,
                                                         events,
                                                         density,
                                                         stride,
                                                         capacity,
                                                         count,
                                                         eps_ray,
                                                         object_stream,
                                                         write);
    if (captured.status != DEEP_STATUS_COMPLETE) {
      return captured;
    }
    count = int(captured.count);
  }
  else {
    const float constant_sigma =
        kernel_data_fetch(shaders, entry.shader & SHADER_MASK).deep_homogeneous_extinction;
    float3 sigma = make_float3(constant_sigma * object_density);
    if (constant_sigma < 0) {
      sd->num_closure = 0;
      sd->num_closure_left = 0;
      sd->runtime_flag = SR_IS_VOLUME_SHADER_EVAL;
      volume_shader_eval_entry<false, KERNEL_FEATURE_NODE_MASK_VOLUME>(
          kg,
          state,
          sd,
          entry,
          PATH_RAY_VISIBILITY_CAMERA,
          INTEGRATOR_STATE(state, path, flag) | PATH_RAY_EXTINCTION);
      if (sd->runtime_flag & SR_CACHE_MISS) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CACHE_MISS};
      }
      sigma = spectrum_to_rgb((sd->runtime_flag & SR_EXTINCTION) ?
                                  sd->closure_transparent_extinction :
                                  zero_spectrum());
    }
    if (!isfinite(sigma.x) || sigma.x < 0 || sigma.x != sigma.y || sigma.x != sigma.z) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
    }
    if (sigma.x > 0) {
      const KernelDeepError reserved = deep_event_reserve(
          events, density, stride, capacity, &count, write);
      if (reserved != DEEP_ERROR_NONE) {
        return {DEEP_STATUS_FAILED, 0, reserved};
      }
      const float4 camera_z = deep_camera_depth_row(
          kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D);
      const double depth_origin = double(camera_z.x) * double(ray.P.x) +
                                  double(camera_z.y) * double(ray.P.y) +
                                  double(camera_z.z) * double(ray.P.z) + double(camera_z.w);
      const double depth_per_t = double(camera_z.x) * double(ray.D.x) +
                                 double(camera_z.y) * double(ray.D.y) +
                                 double(camera_z.z) * double(ray.D.z);
#  if defined(WITH_NANOVDB) && (!defined(__KERNEL_GPU__) || defined(__KERNEL_CUDA__))
      if (eps_ray > 0 && density) {
        const double front = depth_origin + start * depth_per_t;
        const double allowance = .75 * eps_ray / kernel_data.film.pad1;
        if (::exp(-object_stream->tau + object_stream->prefix_error) <= allowance) {
          float z = float(front);
          if (double(z) < front) {
            z = nextafterf(z, FLT_MAX);
          }
          deep_write_event(events,
                           density,
                           count * stride,
                           {deep_event_pack(DEEP_EVENT_SURFACE, object), z, z, 1, 0},
                           nullptr,
                           write);
          object_stream->terminated = true;
          object_stream->cutoff = double(z);
          return {DEEP_STATUS_COMPLETE, unsigned(count + 1), DEEP_ERROR_NONE};
        }
        const double tau = double(sigma.x) * (end - start) * double(len(ray.D));
        const auto error = deep_volume_constant(depth_origin + start * depth_per_t,
                                                depth_origin + end * depth_per_t,
                                                tau,
                                                .25 * eps_ray / capacity,
                                                events,
                                                density,
                                                stride,
                                                capacity,
                                                &count,
                                                object,
                                                write);
        object_stream->tau += tau;
        object_stream->prefix_error += 64 * 2.2204460492503131e-16 *
                                       (1 + object_stream->tau + tau);
        return error == DEEP_ERROR_NONE ? KernelDeepResult{DEEP_STATUS_COMPLETE, unsigned(count), error} :
                                          KernelDeepResult{DEEP_STATUS_FAILED, 0, error};
      }
#  endif
      const float front = float(depth_origin + start * depth_per_t);
      const float rear = float(depth_origin + end * depth_per_t);
      if (!(rear > front) || !(front > 0)) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_DEPTH};
      }
      deep_write_event(events,
                       density,
                       count * stride,
                       {deep_event_pack(DEEP_EVENT_VOLUME, object),
                        front,
                        rear,
                        0,
                        float(double(sigma.x) * (end - start) * double(len(ray.D)))},
                       nullptr,
                       write);
      ++count;
    }
  }
  return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
}

ccl_device_inline void deep_volume_candidate(KernelGlobals kg,
                                             const int object,
                                             const int prim,
                                             const double origin[3],
                                             const double direction[3],
                                             const double cursor,
                                             const int cursor_prim,
                                             double &nearest,
                                             double &near_u,
                                             double &near_v,
                                             int &near_prim,
                                             bool &back,
                                             const float time)
{
  float3 vertices[3];
  /* A deforming boundary is taken at this ray's shutter time, from the same
   * motion vertex steps as native motion-triangle intersection and shading. */
  if ((kernel_data_fetch(object_flag, object) & SD_OBJECT_HAS_VERTEX_MOTION) &&
      kernel_data.cam.shuttertime != -1.0f)
  {
    motion_triangle_vertices(kg, object, prim, time, vertices);
  }
  else {
    triangle_vertices(kg, object, prim, vertices);
  }
  const double points[3][3] = {
      {double(vertices[0].x), double(vertices[0].y), double(vertices[0].z)},
      {double(vertices[1].x), double(vertices[1].y), double(vertices[1].z)},
      {double(vertices[2].x), double(vertices[2].y), double(vertices[2].z)}};
  double t, u, v;
  bool candidate_back;
  if (!deep_volume_triangle(origin, direction, points, t, u, v, candidate_back) || t < cursor ||
      (t == cursor && prim <= cursor_prim) || t > nearest ||
      (t == nearest && near_prim >= 0 && prim > near_prim))
  {
    return;
  }
  nearest = t;
  near_u = u;
  near_v = v;
  near_prim = prim;
  back = candidate_back;
}

#  if defined(__KERNEL_CUDA__) && !defined(__KERNEL_OPTIX__)
/* Reuse the native BVH2 object root and leaf mapping, without FLOAT triangle
 * filtering. Non-aligned nodes are visited conservatively. No hit array or
 * candidate limit: refine every visited triangle; stack overflow fails. */
ccl_device_inline bool deep_volume_nearest_bvh(KernelGlobals kg,
                                               const int object,
                                               const double origin[3],
                                               const double direction[3],
                                               const double cursor,
                                               const int cursor_prim,
                                               double &nearest,
                                               double &near_u,
                                               double &near_v,
                                               int &near_prim,
                                               bool &back,
                                               const float time)
{
  int stack[BVH_STACK_SIZE];
  int pending = 0, node = kernel_data_fetch(object_node, object);
  if (node == 0) {
    node = kernel_data.bvh.root;
  }
  const bool instance = !(kernel_data_fetch(object_flag, object) & SD_OBJECT_TRANSFORM_APPLIED);
  while (true) {
    if (node >= 0) {
      const float4 links = kernel_data_fetch(bvh_nodes, node);
      int mask = 3;
      if (!(__float_as_uint(links.x) & PATH_RAY_VISIBILITY_NODE_UNALIGNED)) {
        const float4 x = kernel_data_fetch(bvh_nodes, node + 1);
        const float4 y = kernel_data_fetch(bvh_nodes, node + 2);
        const float4 z = kernel_data_fetch(bvh_nodes, node + 3);
        const double lo[2][3] = {{x.x, y.x, z.x}, {x.y, y.y, z.y}};
        const double hi[2][3] = {{x.z, y.z, z.z}, {x.w, y.w, z.w}};
        mask = int(deep_volume_bounds(origin, direction, lo[0], hi[0], cursor, nearest)) |
               (int(deep_volume_bounds(origin, direction, lo[1], hi[1], cursor, nearest)) << 1);
      }
      if (mask) {
        if (mask == 3) {
          if (pending == BVH_STACK_SIZE) {
            return false;
          }
          stack[pending++] = __float_as_int(links.w);
        }
        node = __float_as_int((mask & 1) ? links.z : links.w);
        continue;
      }
    }
    else {
      const float4 leaf = kernel_data_fetch(bvh_leaf_nodes, -node - 1);
      const int first = __float_as_int(leaf.x), end = __float_as_int(leaf.y);
      /* BVH2 node bounds enclose every motion step of motion triangles. */
      if (first >= 0 &&
          (__float_as_uint(leaf.w) & PRIMITIVE_ALL & ~PRIMITIVE_MOTION) == PRIMITIVE_TRIANGLE)
      {
        for (int i = first; i < end; ++i) {
          if (!instance && kernel_data_fetch(prim_object, i) != object) {
            continue;
          }
          deep_volume_candidate(kg,
                                object,
                                kernel_data_fetch(prim_index, i),
                                origin,
                                direction,
                                cursor,
                                cursor_prim,
                                nearest,
                                near_u,
                                near_v,
                                near_prim,
                                back,
                                time);
        }
      }
      /* Other instance leaves cannot contain this object: its own root is used
       * when transforms are unapplied, as in the native local traversal. */
    }
    if (!pending) {
      return true;
    }
    node = stack[--pending];
  }
}
#  endif

#  if !defined(__KERNEL_CUDA__) || defined(__KERNEL_OPTIX__)
/* CPU and OptiX have no BVH2 nodes. Large deep volume boundaries get a small
 * host-built tree (ObjectManager::device_update_deep_volume_trees): node boxes
 * enclose every motion step of their triangles, and every visited triangle is
 * refined exactly as in the reference scan. The nearest crossing is the
 * smallest (depth, primitive) pair after the cursor, so visiting order and
 * conservative box culling cannot change it. Without a tree (small or
 * unflagged boundaries) the scan below is used. Nodes are two float4 (lower
 * bounds + left child or -leaf size, upper bounds + right child); a leaf's
 * primitives follow in one float4. */
constexpr int DEEP_VOLUME_TREE_STACK = 64;

ccl_device_inline int deep_volume_tree_root(KernelGlobals kg, const int object)
{
  return __float_as_int(kernel_data_fetch(deep_volume_bvh, object).x);
}

ccl_device_inline bool deep_volume_tree_hit(KernelGlobals kg,
                                            const int node,
                                            const double origin[3],
                                            const double direction[3],
                                            const double cursor,
                                            const double nearest,
                                            ccl_private double &entry)
{
  const float4 a = kernel_data_fetch(deep_volume_bvh, node);
  const float4 b = kernel_data_fetch(deep_volume_bvh, node + 1);
  const double lower[3] = {double(a.x), double(a.y), double(a.z)};
  const double upper[3] = {double(b.x), double(b.y), double(b.z)};
  return deep_volume_bounds_entry(origin, direction, lower, upper, cursor, nearest, entry);
}

ccl_device_inline bool deep_volume_nearest_tree(KernelGlobals kg,
                                                const int root,
                                                const int object,
                                                const double origin[3],
                                                const double direction[3],
                                                const double cursor,
                                                const int cursor_prim,
                                                double &nearest,
                                                double &near_u,
                                                double &near_v,
                                                int &near_prim,
                                                bool &back,
                                                const float time)
{
  int stack[DEEP_VOLUME_TREE_STACK];
  int pending = 0, node = root;
  double entry;
  if (!deep_volume_tree_hit(kg, node, origin, direction, cursor, nearest, entry)) {
    return true;
  }
  while (true) {
    const int left = __float_as_int(kernel_data_fetch(deep_volume_bvh, node).w);
    if (left > 0) {
      const int right = __float_as_int(kernel_data_fetch(deep_volume_bvh, node + 1).w);
      double near_left = 0, near_right = 0;
      const bool hit_left = deep_volume_tree_hit(
          kg, left, origin, direction, cursor, nearest, near_left);
      const bool hit_right = deep_volume_tree_hit(
          kg, right, origin, direction, cursor, nearest, near_right);
      if (hit_left && hit_right) {
        if (pending == DEEP_VOLUME_TREE_STACK) {
          return false;
        }
        const bool left_first = near_left <= near_right;
        stack[pending++] = left_first ? right : left;
        node = left_first ? left : right;
        continue;
      }
      if (hit_left || hit_right) {
        node = hit_left ? left : right;
        continue;
      }
    }
    else {
      const float4 packed = kernel_data_fetch(deep_volume_bvh, node + 2);
      const int prims[4] = {__float_as_int(packed.x),
                            __float_as_int(packed.y),
                            __float_as_int(packed.z),
                            __float_as_int(packed.w)};
      for (int i = 0; i < -left && i < 4; ++i) {
        deep_volume_candidate(kg,
                              object,
                              prims[i],
                              origin,
                              direction,
                              cursor,
                              cursor_prim,
                              nearest,
                              near_u,
                              near_v,
                              near_prim,
                              back,
                              time);
      }
    }
    /* Revisit deferred subtrees only if they can still hold a nearer crossing. */
    do {
      if (!pending) {
        return true;
      }
      node = stack[--pending];
    } while (!deep_volume_tree_hit(kg, node, origin, direction, cursor, nearest, entry));
  }
}
#  endif

/* The opaque event depth is rounded upward, so this clip cannot discard any
 * visible portion before the depth whose remaining transmittance was bounded. */
ccl_device void deep_volume_clamp(KernelGlobals kg,
                                  const Ray &ray,
                                  const double depth,
                                  double &clip_end)
{
  const float4 z = deep_camera_depth_row(
      kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D);
  const double origin = double(z.x) * double(ray.P.x) + double(z.y) * double(ray.P.y) +
                        double(z.z) * double(ray.P.z) + double(z.w);
  const double direction = double(z.x) * double(ray.D.x) + double(z.y) * double(ray.D.y) +
                           double(z.z) * double(ray.D.z);
  const double end = (depth - origin) / direction;
  clip_end = clip_end < end ? clip_end : end;
}

/* The BVH discovers objects. Pair their actual triangle crossings in double:
 * FLOAT all-hit queries may omit a grazing exit or include a false edge hit.
 * Nearest-hit queries use bounded scratch, including for nonconvex VDB
 * boundary meshes; no per-thread allocation or fixed face-count truncation. */
ccl_device KernelDeepResult deep_volume_object(KernelGlobals kg,
                                               IntegratorState state,
                                               ShaderData *sd,
                                               const Ray &ray,
                                               const int object,
                                               const double clip_start,
                                               double &clip_end,
                                               ccl_global KernelDeepEvent *events,
                                               ccl_global KernelDeepDensity *density,
                                               const int stride,
                                               const int capacity,
                                               int count,
                                               const double eps_ray,
                                               const bool initially_inside = false,
                                               ccl_private KernelDeepWriteState *write = nullptr)
{
  double origin[3] = {double(ray.P.x), double(ray.P.y), double(ray.P.z)};
  double direction[3] = {double(ray.D.x), double(ray.D.y), double(ray.D.z)};
  if (!(kernel_data_fetch(object_flag, object) & SD_OBJECT_TRANSFORM_APPLIED)) {
    /* The object's inverse at this ray's shutter time, as native shading and
     * BVH2 instance traversal compute it; static objects keep the stored inverse.
     * Boundary vertices are object-space, deforming ones at the ray time. */
    Transform tfm;
    object_fetch_transform_motion_test(kg, object, ray.time, &tfm);
    const float4 rows[3] = {tfm.x, tfm.y, tfm.z};
    double p[3], d[3];
    for (int axis = 0; axis < 3; ++axis) {
      const float4 r = rows[axis];
      p[axis] = double(r.x) * origin[0] + double(r.y) * origin[1] + double(r.z) * origin[2] +
                double(r.w);
      d[axis] = double(r.x) * direction[0] + double(r.y) * direction[1] +
                double(r.z) * direction[2];
    }
    for (int axis = 0; axis < 3; ++axis) {
      origin[axis] = p[axis];
      direction[axis] = d[axis];
    }
  }
  const int first = kernel_data_fetch(object_prim_offset, object);
  const int size = kernel_data_fetch(objects, object).numprims;
  KernelDeepVolumeCompression object_stream{};
  object_stream.object = object;
  const int shader = sd->shader;
  double cursor = clip_start, start = initially_inside ? clip_start : -1;
  int cursor_prim = -1;
  Intersection previous;
  bool previous_back = false, has_previous = false;
  const bool folded = (kernel_data_fetch(object_flag, object) &
                       SD_OBJECT_DEEP_VOLUME_SELF_INTERSECTS) != 0;
  /* Find the near clip's winding by summing oriented crossings beyond it,
   * including beyond the far clip. On replay from near to far, transitions
   * into or out of positive winding define the union boundary. */
  bool count_winding = folded;
  int winding = 0;
#  if !defined(__KERNEL_CUDA__) || defined(__KERNEL_OPTIX__)
  const int tree = size > 32 ? deep_volume_tree_root(kg, object) : -1;
#  endif
  for (int step = 0; step < (density ? 16384 : 128); ++step) {
    double nearest = double(FLT_MAX), near_u = 0, near_v = 0;
    int near_prim = -1;
    bool back = false;
#  if defined(__KERNEL_CUDA__) && !defined(__KERNEL_OPTIX__)
    if (size > 32) {
      if (!deep_volume_nearest_bvh(kg,
                                   object,
                                   origin,
                                   direction,
                                   cursor,
                                   cursor_prim,
                                   nearest,
                                   near_u,
                                   near_v,
                                   near_prim,
                                   back,
                                   ray.time))
      {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
      }
    }
    else
#  else
    if (tree > 0) {
      if (!deep_volume_nearest_tree(kg,
                                    tree,
                                    object,
                                    origin,
                                    direction,
                                    cursor,
                                    cursor_prim,
                                    nearest,
                                    near_u,
                                    near_v,
                                    near_prim,
                                    back,
                                    ray.time))
      {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
      }
    }
    else
#  endif
    {
      /* Small or untreed bounds retain the exact reference scan. RT cores
       * discover objects, while refinement preserves grazing double-precision
       * crossings without FLOAT filtering. */
      for (int i = 0; i < size; ++i) {
        deep_volume_candidate(kg,
                              object,
                              first + i,
                              origin,
                              direction,
                              cursor,
                              cursor_prim,
                              nearest,
                              near_u,
                              near_v,
                              near_prim,
                              back,
                              ray.time);
      }
    }
    if (near_prim < 0 || (!count_winding && nearest >= clip_end)) {
      if (count_winding) {
        count_winding = false;
        cursor = clip_start;
        cursor_prim = -1;
        has_previous = false;
        start = winding > 0 ? clip_start : -1;
        step = -1;
        continue;
      }
      if (start >= 0 && clip_end > start) {
        sd->shader = shader;
        const auto result = deep_volume_interval(kg,
                                                 state,
                                                 sd,
                                                 ray,
                                                 object,
                                                 start,
                                                 clip_end,
                                                 events,
                                                 density,
                                                 stride,
                                                 capacity,
                                                 count,
                                                 eps_ray,
                                                 &object_stream,
                                                 write);
        if (object_stream.terminated) {
          deep_volume_clamp(kg, ray, object_stream.cutoff, clip_end);
        }
        return result;
      }
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    cursor = nearest;
    cursor_prim = near_prim;
    Intersection hit;
    hit.object = object;
    hit.prim = near_prim;
    hit.type = PRIMITIVE_TRIANGLE;
    hit.t = float(nearest);
    hit.u = float(near_u);
    hit.v = float(near_v);
    if (has_previous && deep_same_surface_boundary(kg, previous, hit, previous_back, back)) {
      continue;
    }
    previous = hit;
    previous_back = back;
    has_previous = true;
    if (count_winding) {
      winding += back ? 1 : -1;
      continue;
    }
    if (folded) {
      const bool was_inside = winding > 0;
      winding += back ? -1 : 1;
      if (was_inside == (winding > 0)) {
        continue;
      }
    }
    if (!back) {
      /* Native stack entry ignores another front face of an active object. */
      if (start < 0) {
        start = nearest;
      }
    }
    else {
      if (start < 0) {
        continue;
      }
      const double end = nearest < clip_end ? nearest : clip_end;
      if (end > start) {
        sd->shader = shader;
        const KernelDeepResult result = deep_volume_interval(kg,
                                                             state,
                                                             sd,
                                                             ray,
                                                             object,
                                                             start,
                                                             end,
                                                             events,
                                                             density,
                                                             stride,
                                                             capacity,
                                                             count,
                                                             eps_ray,
                                                             &object_stream,
                                                             write);
        if (result.status != DEEP_STATUS_COMPLETE) {
          return result;
        }
        count = int(result.count);
        if (object_stream.terminated) {
          deep_volume_clamp(kg, ray, object_stream.cutoff, clip_end);
          return result;
        }
      }
      start = -1;
    }
  }
  return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
}

#endif

/* The all-hit media boundary batches skip curves, which emit surface events.
 * Follow native closest-hit transparent traversal from the near clip to the
 * first opaque surface or the far clip. Record only curve hits. An opaque curve
 * becomes the far clip for media and later surfaces. The boundary traversal
 * records opaque triangles. */
ccl_device KernelDeepResult deep_volume_curves(KernelGlobals kg,
                                               IntegratorState state,
                                               Ray ray,
                                               ccl_private double &clip_end,
                                               ccl_global KernelDeepEvent *events,
                                               ccl_global KernelDeepDensity *density,
                                               const int stride,
                                               const int capacity,
                                               int count,
                                               ccl_private KernelDeepWriteState *write)
{
  for (int step = 0; step < 16384; ++step) {
    Intersection isect;
    isect.object = OBJECT_NONE;
    isect.prim = PRIM_NONE;
    if (!scene_intersect(kg, &ray, PATH_RAY_VISIBILITY_CAMERA, &isect)) {
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    if (!deep_surface_primitive(isect.type)) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PRIMITIVE};
    }
    const bool curve = deep_curve_primitive(isect.type);
    ShaderDataTinyStorage storage{};
    ShaderData &sd = *AS_SHADER_DATA(&storage);
    shader_setup_from_ray(kg, &sd, &ray, &isect);
    float transparency = 1.0f;
    if (!(sd.shader_flag & SD_HAS_ONLY_VOLUME)) {
      surface_shader_eval<KERNEL_FEATURE_NODE_MASK_SURFACE & ~KERNEL_FEATURE_NODE_RAYTRACE, false>(
          kg,
          state,
          &sd,
          nullptr,
          INTEGRATOR_STATE(state, path, visibility),
          INTEGRATOR_STATE(state, path, flag));
      if (sd.runtime_flag & SR_CACHE_MISS) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CACHE_MISS};
      }
      const float3 t = spectrum_to_rgb(surface_shader_transparency(&sd));
      if (!isfinite(t.x) || t.x < 0 || t.x > 1 || t.x != t.y || t.x != t.z) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
      }
      transparency = t.x;
    }
    if (curve && transparency < 1) {
      const KernelDeepError reserved = deep_event_reserve(
          events, density, stride, capacity, &count, write);
      if (reserved != DEEP_ERROR_NONE) {
        return {DEEP_STATUS_FAILED, 0, reserved};
      }
      const float z = deep_camera_depth_hit(
          kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D, isect.t);
      if (!isfinite(z) || z <= 0) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_DEPTH};
      }
      deep_write_event(events,
                       density,
                       count * stride,
                       {deep_event_pack(DEEP_EVENT_SURFACE, isect.object),
                        z,
                        z,
                        1 - transparency,
                        (sd.runtime_flag & SR_BACKFACING) ? -1.0f : 1.0f},
                       nullptr,
                       write);
      ++count;
    }
    if (transparency == 0) {
      if (curve && double(isect.t) < clip_end) {
        clip_end = double(isect.t);
      }
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    const float next = intersection_t_offset(isect.t);
    if (!(next > ray.tmin)) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PROGRESS};
    }
    ray.tmin = next;
    ray.self.object = isect.object;
    ray.self.prim = isect.prim;
  }
  return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
}

/* Independent visibility chain for the restricted homogeneous CPU/CUDA contract.
 * Trace past the far clip to find exits of media containing the near clip.
 * Only in-clip intervals/surfaces are recorded. No beauty state or RNG mutation.
 * Initial media use native world-Z-up classification, including open boundaries.
 * An entered open medium persists until an exit or the camera far clip. */
ccl_device KernelDeepResult deep_volume(KernelGlobals kg,
                                        IntegratorState state,
                                        ccl_global KernelDeepEvent *events,
                                        ccl_global KernelDeepMedium *media,
                                        const int stride,
                                        const int capacity,
                                        ccl_global KernelDeepDensity *density = nullptr,
                                        const double eps_ray = 0,
                                        ccl_private KernelDeepWriteState *write = nullptr,
                                        const int media_stride = 0,
                                        const int media_limit = DEEP_MAX_MEDIA)
{
#ifdef __VOLUME__
  if (write) {
    write->volume_companions = density && eps_ray > 0;
  }
  const int medium_stride = media_stride ? media_stride : stride;
  Ray ray;
  integrator_state_read_ray(state, &ray);
  const float clip_start = ray.tmin;
  double clip_end = double(ray.tmax);
  ray.self.object = ray.self.light_object = OBJECT_NONE;
  ray.self.prim = ray.self.light_prim = PRIM_NONE;
  int object_count = 0, count = 0;
  if (kernel_data.bvh.have_curves) {
    /* Before media: an opaque curve clips their intervals. */
    const KernelDeepResult curves = deep_volume_curves(
        kg, state, ray, clip_end, events, density, stride, capacity, count, write);
    if (curves.status != DEEP_STATUS_COMPLETE) {
      return curves;
    }
    count = int(curves.count);
  }
  ray.tmax = FLT_MAX;
  Intersection previous;
  bool previous_back = false, has_previous = false;
  /* Collect a bounded nearest batch before advancing the ray. Closest-hit-only
   * traversal loses another object's crossing at an identical FLOAT distance.
   * Fixed scratch has no per-thread heap allocation; the extra element is the
   * existing BVH all-hit traversal's sentinel slot. */
  constexpr int boundary_capacity = 2 * DEEP_MAX_MEDIA;
  Intersection boundaries[boundary_capacity + 1];
  bool boundary_back[boundary_capacity];
  /* Match native camera volume-stack initialization without touching the live
   * beauty stack. This also discovers media with no crossing in the camera
   * direction, which matters for open water boundaries and clipped cameras. */
  Ray initial_ray = ray;
  initial_ray.D = make_float3(0, 0, 1);
  initial_ray.tmin = 0;
  const uint initial_count = scene_intersect_volume(
      kg, &initial_ray, boundaries, boundary_capacity, PATH_RAY_VISIBILITY_CAMERA);
  if (initial_count >= boundary_capacity) {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_BOUNDARY_CAPACITY};
  }
  for (uint i = 1; i < initial_count; ++i) {
    const Intersection value = boundaries[i];
    uint j = i;
    while (j && boundaries[j - 1].t > value.t) {
      boundaries[j] = boundaries[j - 1];
      --j;
    }
    boundaries[j] = value;
  }
  int initial_objects[DEEP_MAX_MEDIA], initial_objects_count = 0;
  for (uint i = 0; i < initial_count; ++i) {
    const Intersection hit = boundaries[i];
    int seen = 0;
    while (seen < initial_objects_count && initial_objects[seen] != hit.object) {
      ++seen;
    }
    if (seen < initial_objects_count) {
      continue;
    }
    if (initial_objects_count == DEEP_MAX_MEDIA) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_MEDIA_CAPACITY};
    }
    initial_objects[initial_objects_count++] = hit.object;
    ShaderDataTinyStorage storage{};
    ShaderData &sd = *AS_SHADER_DATA(&storage);
    shader_setup_from_ray(kg, &sd, &initial_ray, &hit);
    if (!(sd.runtime_flag & SR_BACKFACING) &&
        !(kernel_data_fetch(object_flag, hit.object) & SD_OBJECT_DEEP_VOLUME_SELF_INTERSECTS))
    {
      continue;
    }
    if (object_count == media_limit) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_MEDIA_CAPACITY};
    }
    media[object_count * medium_stride] = {hit.object, -1.0f};
    ++object_count;
    const KernelDeepResult result = deep_volume_object(kg,
                                                       state,
                                                       &sd,
                                                       ray,
                                                       hit.object,
                                                       double(clip_start),
                                                       clip_end,
                                                       events,
                                                       density,
                                                       stride,
                                                       capacity,
                                                       count,
                                                       eps_ray,
                                                       true,
                                                       write);
    if (result.status != DEEP_STATUS_COMPLETE) {
      return result;
    }
    count = int(result.count);
  }
  int steps = 0;
  while (steps < (density ? 16384 : 128)) {
    if (eps_ray > 0 && double(ray.tmin) >= clip_end) {
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    uint boundary_count = scene_intersect_volume(
        kg, &ray, boundaries, boundary_capacity, PATH_RAY_VISIBILITY_CAMERA, false);
    if (boundary_count == 0) {
      return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
    }
    /* Insertion sort is cheap for the usual one/two crossings and bounded for
     * coincident layers. Sorting preserves genuine thin intervals. */
    for (uint i = 1; i < boundary_count; ++i) {
      const Intersection value = boundaries[i];
      uint j = i;
      while (j && (boundaries[j - 1].t > value.t ||
                   (boundaries[j - 1].t == value.t && boundaries[j - 1].object > value.object)))
      {
        boundaries[j] = boundaries[j - 1];
        --j;
      }
      boundaries[j] = value;
    }
    if (boundary_count == boundary_capacity) {
      /* An unrecorded crossing may tie the farthest retained hit. Leave that
       * entire depth for the next query instead of silently skipping a layer. */
      const float last = boundaries[boundary_count - 1].t;
      while (boundary_count && boundaries[boundary_count - 1].t == last) {
        --boundary_count;
      }
      if (!boundary_count) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_BOUNDARY_CAPACITY};
      }
    }
    for (uint boundary = 0; boundary < boundary_count; ++boundary) {
      if (++steps > (density ? 16384 : 128)) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
      }
      const Intersection hit = boundaries[boundary];
      if (eps_ray > 0 && double(hit.t) > clip_end) {
        return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
      }
      /* Curves were recorded by deep_volume_curves; they bound no medium. */
      boundary_back[boundary] = false;
      if (deep_curve_primitive(hit.type)) {
        continue;
      }
      /* Static or motion (deforming) triangles. Shading, surface depth and a
       * deforming medium's boundary (deep_volume_object) use the ray time. */
      if ((hit.type & ~PRIMITIVE_MOTION) != PRIMITIVE_TRIANGLE) {
        return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PRIMITIVE};
      }
      ShaderDataTinyStorage storage{};
      ShaderData &sd = *AS_SHADER_DATA(&storage);
      shader_setup_from_ray(kg, &sd, &ray, &hit);
      const bool back = (sd.runtime_flag & SR_BACKFACING) != 0;
      boundary_back[boundary] = back;
      bool duplicate = has_previous &&
                       deep_same_surface_boundary(kg, previous, hit, previous_back, back);
      for (uint i = 0; !duplicate && i < boundary; ++i) {
        if (boundaries[i].object == hit.object) {
          duplicate = deep_same_surface_boundary(kg, boundaries[i], hit, boundary_back[i], back);
        }
      }
      if (!duplicate) {
        previous = hit;
        previous_back = back;
        has_previous = true;
        const bool has_surface = (sd.shader_flag & SD_HAS_ONLY_VOLUME) == 0;
        if (sd.shader_flag & SD_HAS_VOLUME) {
          int index = 0;
          while (index < object_count && media[index * medium_stride].object != hit.object) {
            ++index;
          }
          if (index == object_count) {
            if (object_count == media_limit) {
              return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_MEDIA_CAPACITY};
            }
            media[index * medium_stride] = {hit.object, -1.0f};
            ++object_count;
            const KernelDeepResult result = deep_volume_object(kg,
                                                               state,
                                                               &sd,
                                                               ray,
                                                               hit.object,
                                                               double(clip_start),
                                                               clip_end,
                                                               events,
                                                               density,
                                                               stride,
                                                               capacity,
                                                               count,
                                                               eps_ray,
                                                               false,
                                                               write);
            if (result.status != DEEP_STATUS_COMPLETE) {
              return result;
            }
            count = int(result.count);
          }
        }
        if (has_surface && double(hit.t) <= clip_end) {
          /* Volume integration reuses sd. Restore this boundary's native
           * surface state before capturing a material with both outputs. */
          shader_setup_from_ray(kg, &sd, &ray, &hit);
          /* Allowlisted shaders use ShaderData and accepted path identity.
           * Keep live beauty ray/intersection/volume-stack state untouched. */
          surface_shader_eval<KERNEL_FEATURE_NODE_MASK_SURFACE & ~KERNEL_FEATURE_NODE_RAYTRACE,
                              false>(kg,
                                     state,
                                     &sd,
                                     nullptr,
                                     INTEGRATOR_STATE(state, path, visibility),
                                     INTEGRATOR_STATE(state, path, flag));
          const float3 t = spectrum_to_rgb(surface_shader_transparency(&sd));
          if (sd.runtime_flag & SR_CACHE_MISS) {
            return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CACHE_MISS};
          }
          if (!isfinite(t.x) || t.x < 0 || t.x > 1 || t.x != t.y || t.x != t.z) {
            return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
          }
          if (t.x < 1) {
            const KernelDeepError reserved = deep_event_reserve(
                events, density, stride, capacity, &count, write);
            if (reserved != DEEP_ERROR_NONE) {
              return {DEEP_STATUS_FAILED, 0, reserved};
            }
            const float z = deep_camera_depth_hit(
                kernel_data.cam, kernel_data_array(camera_motion), ray.time, ray.P, ray.D, hit.t);
            deep_write_event(
                events,
                density,
                count * stride,
                {deep_event_pack(DEEP_EVENT_SURFACE, hit.object), z, z, 1 - t.x, back ? -1.0f : 1.0f},
                nullptr,
                write);
            ++count;
            /* Exact opacity makes every later depth query zero. Stop visibility
             * traversal without an opacity threshold or changes to beauty. */
            if (t.x == 0) {
              return {DEEP_STATUS_COMPLETE, unsigned(count), DEEP_ERROR_NONE};
            }
          }
        }
      }
    }
    const float next = intersection_t_offset(boundaries[boundary_count - 1].t);
    if (!(next > ray.tmin)) {
      return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_PROGRESS};
    }
    ray.tmin = next;
    ray.self.object = OBJECT_NONE;
    ray.self.prim = PRIM_NONE;
  }
#endif
  return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_CAPACITY};
}
CCL_NAMESPACE_END
