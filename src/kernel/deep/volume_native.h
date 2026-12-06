/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once
#include "kernel/deep/camera_depth.h"
#if defined(WITH_NANOVDB) && (!defined(__KERNEL_GPU__) || defined(__KERNEL_CUDA__))
#  include "kernel/deep/volume_grid.h"
#endif

CCL_NAMESPACE_BEGIN

/* Resolve the same density attribute and texture transforms as native volume
 * shading. Host preflight supplies a validated scalar extinction multiplier.
 * Camera and object transforms are those of this ray's shutter time. */
ccl_device KernelDeepResult deep_volume_native(KernelGlobals kg,
                                               ccl_private ShaderData *sd,
                                               const ccl_private Ray *ray,
                                               const double start,
                                               const double end,
                                               const float scale,
                                               ccl_global KernelDeepEvent *events,
                                               ccl_global KernelDeepDensity *density,
                                               const int stride,
                                               const int capacity,
                                               const int first,
                                               const double eps_ray,
                                               ccl_private KernelDeepVolumeCompression *object_stream,
                                               ccl_private KernelDeepWriteState *write = nullptr)
{
#if defined(WITH_NANOVDB) && (!defined(__KERNEL_GPU__) || defined(__KERNEL_CUDA__))
  /* Transform motion is evaluated at the ray time below. Velocity-grid motion
   * (advection during the shutter) is not captured; preflight rejects it. */
  if ((sd->shader_flag & SD_VOLUME_CUBIC) ||
      ((sd->object_flag & SD_OBJECT_HAS_VOLUME_MOTION) && kernel_data.cam.shuttertime != -1.0f))
  {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
  }
  const AttributeDescriptor desc = find_attribute(kg, sd, ATTR_STD_VOLUME_DENSITY);
  if (!is_attribute_found(desc) || desc.element != ATTR_ELEMENT_VOXEL ||
      desc.type != NODE_ATTR_FLOAT)
  {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
  }
  const ccl_global KernelImageTexture &texture = kernel_data_fetch(image_textures, desc.offset);
  const ccl_global KernelImageInfo &info = kernel_data_fetch(image_info, texture.image_info_id);
  if (info.interpolation != INTERPOLATION_LINEAR) {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
  }
  if (info.data_type == IMAGE_DATA_TYPE_NANOVDB_EMPTY) {
    return {DEEP_STATUS_COMPLETE, unsigned(first), DEEP_ERROR_NONE};
  }
  if ((info.data_type != IMAGE_DATA_TYPE_NANOVDB_FLOAT &&
       info.data_type != IMAGE_DATA_TYPE_NANOVDB_FP16) ||
      !info.data)
  {
    return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_EXTINCTION};
  }

  double origin[3] = {double(ray->P.x), double(ray->P.y), double(ray->P.z)};
  double direction[3] = {double(ray->D.x), double(ray->D.y), double(ray->D.z)};
  const double physical_length = sqrt(direction[0] * direction[0] + direction[1] * direction[1] +
                                      direction[2] * direction[2]);
  Transform object_inverse;
  object_fetch_transform_motion_test(kg, sd->object, ray->time, &object_inverse);
  /* Evaluate the native FLOAT transform coefficients in double, avoiding an
   * intermediate FLOAT position subtraction for long/translated grid rays. */
  for (int transform = 0; transform < (texture.use_transform_3d ? 2 : 1); ++transform) {
    const Transform tfm = transform == 0 ? object_inverse : texture.transform_3d;
    const float4 rows[3] = {tfm.x, tfm.y, tfm.z};
    double p[3], d[3];
    for (int axis = 0; axis < 3; ++axis) {
      const float4 row = rows[axis];
      p[axis] = double(row.x) * origin[0] + double(row.y) * origin[1] + double(row.z) * origin[2] +
                double(row.w);
      d[axis] = double(row.x) * direction[0] + double(row.y) * direction[1] +
                double(row.z) * direction[2];
    }
    for (int axis = 0; axis < 3; ++axis) {
      origin[axis] = p[axis];
      direction[axis] = d[axis];
    }
  }
  const float4 camera_z = deep_camera_depth_row(
      kernel_data.cam, kernel_data_array(camera_motion), ray->time, ray->P, ray->D);
  const double depth_origin = double(camera_z.x) * double(ray->P.x) +
                              double(camera_z.y) * double(ray->P.y) +
                              double(camera_z.z) * double(ray->P.z) + double(camera_z.w);
  const double depth_per_t = double(camera_z.x) * double(ray->D.x) +
                             double(camera_z.y) * double(ray->D.y) +
                             double(camera_z.z) * double(ray->D.z);
  if (info.data_type == IMAGE_DATA_TYPE_NANOVDB_FP16) {
    const auto *grid = (ccl_global nanovdb::NanoGrid<nanovdb::Fp16> *)info.data;
    const nanovdb::CachedReadAccessor<nanovdb::Fp16> accessor(grid->tree().root());
    return deep_volume_grid_capture(accessor,
                                    origin,
                                    direction,
                                    start,
                                    end,
                                    double(scale),
                                    physical_length,
                                    depth_origin,
                                    depth_per_t,
                                    events,
                                    density,
                                    stride,
                                    capacity,
                                    first,
                                    16384,
                                    eps_ray,
                                    kernel_data.film.pad1,
                                    object_stream,
                                    sd->object,
                                    write);
  }
  const auto *grid = (ccl_global nanovdb::NanoGrid<float> *)info.data;
  const nanovdb::CachedReadAccessor<float> accessor(grid->tree().root());
  return deep_volume_grid_capture(accessor,
                                  origin,
                                  direction,
                                  start,
                                  end,
                                  double(scale),
                                  physical_length,
                                  depth_origin,
                                  depth_per_t,
                                  events,
                                  density,
                                  stride,
                                  capacity,
                                  first,
                                  16384,
                                  eps_ray,
                                  kernel_data.film.pad1,
                                  object_stream,
                                  sd->object,
                                  write);
#else
  return {DEEP_STATUS_FAILED, 0, DEEP_ERROR_STATE};
#endif
}

CCL_NAMESPACE_END
