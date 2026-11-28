/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "kernel/types.h"
#include "util/transform.h"

CCL_NAMESPACE_BEGIN
/* Axial depth in the camera that generated this shutter-time sample. */
ccl_device_inline float deep_camera_depth(const KernelCamera &camera,
                                         const ccl_global DecomposedTransform *motion,
                                         const float time,
                                         const float3 point)
{
  if (camera.num_motion_steps) {
    Transform camera_to_world;
    transform_motion_array_interpolate(&camera_to_world, motion, camera.num_motion_steps, time);
    const Transform world_to_camera = transform_inverse(camera_to_world);
    return transform_point(&world_to_camera, point).z;
  }
  return transform_point(&camera.worldtocamera, point).z;
}

/* Camera Z row (world to camera) at this sample's shutter time: the matrix
 * deep_camera_depth inverts, so volume depth along a ray agrees with surface
 * depth. Depth stays affine in the ray parameter; a static camera returns the
 * unchanged worldtocamera row. */
ccl_device_inline float4 deep_camera_depth_row(const KernelCamera &camera,
                                              const ccl_global DecomposedTransform *motion,
                                              const float time)
{
  if (camera.num_motion_steps) {
    Transform camera_to_world;
    transform_motion_array_interpolate(&camera_to_world, motion, camera.num_motion_steps, time);
    return transform_inverse(camera_to_world).z;
  }
  return camera.worldtocamera.z;
}

/* Deep depth of the hit at ray parameter t. Perspective and orthographic cameras
 * keep planar camera-space Z at the sample's shutter time (unchanged formula).
 * Planar Z is zero or negative 90 degrees or more off axis, so panoramic cameras
 * use the distance from the ray origin along the ray, as Cycles' own Depth pass
 * uses distance for panoramas (camera_z_depth). It is affine and increasing in
 * t, so volume intervals and surfaces stay ordered. With a lens (depth of field)
 * or spherical stereo the origin is the sampled lens or eye point. MoonRay uses
 * planar -t*ray.dir.z for every camera (pbr/core/DeepBuffer.cc:1201). */
ccl_device_inline float deep_camera_depth_hit(const KernelCamera &camera,
                                             const ccl_global DecomposedTransform *motion,
                                             const float time,
                                             const float3 P,
                                             const float3 D,
                                             const float t)
{
  if (camera.type == CAMERA_PANORAMA)
    return t * len(D);
  return deep_camera_depth(camera, motion, time, P + D * t);
}

/* deep_camera_depth_row for one camera ray: a row whose dot with a point on the
 * ray (plus w) gives deep_camera_depth_hit. Panoramic rows are the ray's own
 * unit direction through its origin; other cameras keep the camera Z row. */
ccl_device_inline float4 deep_camera_depth_row(const KernelCamera &camera,
                                              const ccl_global DecomposedTransform *motion,
                                              const float time,
                                              const float3 P,
                                              const float3 D)
{
  if (camera.type == CAMERA_PANORAMA) {
    const float3 n = D / len(D);
    return make_float4(n.x, n.y, n.z, -dot(n, P));
  }
  return deep_camera_depth_row(camera, motion, time);
}
CCL_NAMESPACE_END
