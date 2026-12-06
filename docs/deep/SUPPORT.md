# Supported features and limits

Deep output records scalar camera opacity for surfaces and volumes. Files
contain `Z`, `ZBack`, and `A`, with optional object IDs. The flat beauty is
separate. Deep RGB and subpixel masks are future work.
[Blender setup and recolouring](BLENDER.md)

## Device and scene support

| Feature | Supported scope |
| --- | --- |
| Devices | One CPU, CUDA, or OptiX device. SVM works on all three. Qualified OSL surface and volume shaders work on CPU and OptiX. |
| Surfaces | Polygon meshes and instances with supported scalar-opacity shaders. Native holdouts retain camera opacity. |
| Volumes | Homogeneous volumes and native VDB grids. Shader-evaluated scalar extinction works with explicit SVM opt-in or automatically with supported OSL volume shaders. Open volume meshes can leave intervals open to the clip end. |
| Hair | SVM curves and hair, including moving and deforming hair. Set the layer's **Surface Depth Tolerance** to Custom `0`. Strands and volumes can share a deep layer. |
| Cameras | Perspective, orthographic, and built-in panoramic projections, with depth of field, rigid camera motion, and stereo views. Perspective and orthographic files use planar camera-space depth. Panoramas use distance along the ray. |
| Motion | Supported camera and object motion, deforming meshes and volume boundaries. VDB velocity motion blur uses shader evaluation and requires numeric Deep Error. |
| Sampling and denoising | Fixed or native adaptive sampling and native-resolution OIDN, including GPU OIDN in qualified cases. The deep sample cap leaves beauty sampling intact. |
| IDs | Optional per-sample UINT object `id` and name manifest. Numeric Deep Error is required. |

Preflight checks geometry and shaders visible to camera rays in the deep layer.
Indirect-only objects can still contribute to lighting. Holdouts retain deep
opacity, so merging them with a separate render of the same objects can double
the occlusion.

## OSL limits

- Deep capture does not support the OSL attribute `geom:normal_map_normal` or
  OSL on hair. Use SVM for deep hair. CUDA does not support OSL.
- OSL preflight rejects `trace`, `@ao`, `@bevel`, unsafe ray and path queries,
  unknown attribute queries, dynamic textures, and shader graphs whose closure
  capacity cannot be determined. Deep capture also rejects coloured or invalid
  extinction.
- The first OptiX render with OSL volumes can spend several minutes compiling
  shader code. Subsequent renders with the same cache can reuse the compiled
  modules. CPU or SVM usually starts faster.

## Render limits

- Use background rendering for the qualified workflow. F12 deep export is
  experimental. Deep capture requires full resolution sampling (pixel size 1)
  and supports 1–4096 samples. Multi-device rendering, automatic tiling,
  sample subsets, time limits, render borders, and denoiser upscaling are
  unsupported.
- Deep capture rejects point clouds, render-time subdivision, shadow
  catchers, and caustics. Hair Info and hair materials with a Volume output
  are unsupported. Reflected or degenerate object motion is outside scope.
- Camera motion must stay rigid throughout the shutter. Animated field of
  view, OSL camera scripts, rolling shutter, and nonuniform shutter curves are
  unsupported. Deep Volume requires a positive near clip. Fisheye and
  mirror-ball cameras need adaptive sampling off. When rendering a volume,
  keep the image circle covering the rendered frame.
- Shader-evaluated volumes need numeric Deep Error above `2e-6`. Half the error
  budget covers reconstruction and publication. The other half is a stepping
  estimate. Features narrower than the finest evaluated step can be missed.
  Compare against a finer-step reference for critical volumes. A non-grid
  volume needs a positive **Deep Volume Step**. Event or step limits can
  trigger logged merges or coarsening. For coarsened rays the stepping estimate
  no longer applies.

## Files, memory, and parity

- **Strict** selects the legacy strict representation, forces surface depth
  tolerance to zero, and requires IDs off. Numeric mode controls transmittance
  approximation, independently of the number of captured camera samples.
  **Compact** can simplify curves or use HALF alpha within its error budget.
- **Spill Directory** defaults to the system temporary folder. **Spill
  Compression Level** defaults to `1`, and `0` stores raw records. **Spill Quota
  MiB** defaults to `0` for no quota. Capture stops when free space or remaining
  quota falls below 256 MiB. Publication replaces each completed EXR atomically
  on local storage.
- Byte identity compares the same build, backend, scene and settings. Native
  intersection and shader texture differences can change results across
  devices, especially at ribbon hair edges and in OSL texture-driven opacity.
  [Validation summary](VALIDATION.md)

See the [archived support matrix](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/SUPPORT.md)
for detailed node qualification, numerical limits, and fixture evidence.
