# How Cycles Deep works

Cycles Deep records camera visibility alongside Cycles' normal beauty render.
A deep OpenEXR stores sample depths and opacity as `Z`, `ZBack` and `A`, with
optional object IDs. Colour comes from the separate beauty image.
[Blender and compositing guide](BLENDER.md)

```mermaid
flowchart LR
    Camera["Accepted camera samples"] --> Beauty["Native Cycles beauty"]
    Camera --> Capture["Deep surface and volume capture"]
    Capture --> Storage["Bounded buffers and host spill"]
    Storage --> Curves["Per-pixel transmittance curves"]
    Curves --> EXR["Deep OpenEXR with Z, ZBack, A and optional ID"]
```

## Why this design

- **Keep the beauty render independent.** Deep capture uses accepted camera
  samples with their original lens, time and depth conventions. Beauty keeps
  its sampling settings and random number sequence. The deep sample cap
  limits camera samples in the visibility output.
- **Capture on the device and reconstruct on the host.** CPU, CUDA and OptiX
  record surface opacity and volume extinction. The host manages bounded
  buffers and spill storage, checks sample completion, and publishes the
  finished EXR atomically. Completed misses contribute to normalization.
- **Average transmittance at each depth.** The host combines the opacity along
  each camera ray first. It averages the resulting transmittance curves to
  determine the alpha of the output intervals. This retains how nearer
  surfaces or volumes attenuate the visibility of farther ones.
- **Integrate volumes according to their representation.** Supported native
  VDB density grids integrate analytically within each trilinear cell.
  Shader-evaluated volumes use adaptive stepping with an estimated error
  allowance. Thin features can fall between evaluated steps.
  [Supported scenes and limits](SUPPORT.md)

## Where to look in the code

| Area | Entry point |
| --- | --- |
| Scene and material checks | [Deep session settings](../../src/session/deep.cpp) |
| Capture scheduling and readback | [Path trace](../../src/integrator/path_trace.cpp) |
| Shared kernel records and their sizes | [Kernel types](../../src/kernel/deep/types.h) |
| Host storage, reconstruction and output | [Capture](../../src/deep/capture.cpp), [EXR writer](../../src/deep/exr_writer.cpp), [atomic file publishing](../../src/deep/atomic_file_publish.cpp) |
| Host integration | [Output driver](../../src/session/output_driver.h), [Blender adapter](../../tools/deep/prepare_blender_deep.py) |

The standalone renderer can write deep EXRs directly. Blender supplies scene
setup and a render interface. Gaffer can inspect the resulting files.
[Validation](VALIDATION.md)
