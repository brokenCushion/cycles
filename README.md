# Cycles Deep

Render depth and opacity through overlapping surfaces and volumes in Cycles.
Export deep OpenEXR beside the beauty image for depth cuts, point-cloud review,
and object selection.

![Gaffer showing the Scanlands beauty, deep point cloud and connected review graph](docs/images/gaffer-review.png)

[Windows Blender download](https://github.com/brokenCushion/cycles/releases/tag/cycles-deep-blender-2026-10-17) · [Sample deep EXRs](https://github.com/brokenCushion/cycles/releases/tag/deep-output-evidence-2026-10-10) · [Build from source](BUILDING.md)

## Try it

1. Extract the deep-enabled Blender package and run its `blender.exe`.
2. Open a copy of a simple scene and select **Cycles** and a single device.
3. Enable **View Layer > Passes > Deep > Deep Alpha** and set a fresh output path.
4. Render one small frame in the background to get the beauty and `.deep.exr`.
5. Open the deep EXR in Gaffer or Nuke and inspect its alpha across depths.

The [quickstart](docs/deep/QUICKSTART.md) covers the download, render command, and viewing setup.

## Devices

| Device | Native Cycles shaders | OSL deep capture |
| --- | --- | --- |
| CPU | Surfaces and volumes | Qualified surface and volume shaders |
| CUDA | Surfaces and volumes | Unsupported |
| OptiX | Surfaces and volumes | Qualified surface and volume shaders |

The published Windows package includes `sm_86` CUDA kernels and was tested
on an RTX 3080. Check scene and shader requirements before rendering. [Support matrix](docs/deep/SUPPORT.md)

## What the file contains

Each sample stores `Z`, `ZBack`, and alpha `A`, with an optional UINT object ID.
Beauty RGB is rendered separately. Deep RGB is future work. Recolouring can use
flat beauty RGB for review, while colour contributions at individual depths
remain unavailable. Shader-evaluated volumes use a stated stepping error
estimate and can miss detail narrower than the finest step. [Blender and compositing guide](docs/deep/BLENDER.md)

## Measured cost

Scanlands on OptiX at 1175 × 500, with up to 1024 adaptive beauty samples,
GPU denoising, deep IDs, and a `1e-3` transmittance error setting.

| | All deep camera samples | First 64 deep camera samples |
| --- | ---: | ---: |
| Render and capture | 67.91 min | 17.44 min |
| Deep export | 28.44 min | 3.01 min |
| Total | **96.35 min** | **20.45 min** |
| Deep EXR | 1.99 GB | 705 MB |

The cap reduces deep capture and export work. Beauty keeps its own sampling
settings. These timings compare two deep-enabled runs of this scene.
[Render evidence and Scanlands attribution](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/evidence/README.md)

## How this was built

Cycles Deep is based on [Cycles](https://www.cycles-renderer.org) and uses AI-assisted
development. The project maintainers are responsible for the implementation,
review, and validation. We check exact same-device render comparisons, numerical
visibility bounds, and renderer tests on CPU and GPU. [Architecture](docs/deep/ARCHITECTURE.md) · [Validation and archived results](docs/deep/VALIDATION.md) · [Developer guides](docs/development/README.md)

The software is licensed under [Apache 2.0](LICENSE).

## Showcase credits

The screenshot shows Scanlands. [Scene and image terms](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/evidence/README.md#scene-attribution-and-image-license)

- **The Junk Shop** by Alex Treviño, original concept by Anaïs Maamar. The Blender 2.81 splash scene is licensed under [CC BY](https://creativecommons.org/licenses/by/4.0/). For this showcase, we added JangaFX’s Grenade Dust Impact VDB and changed the render settings.
- **Scanlands** by Piotr Krynski. The Blender 3.3 splash scene is licensed under [CC BY-SA](https://creativecommons.org/licenses/by-sa/4.0/).
- VDBs courtesy of JangaFX (CC0). **Cloud Pack** provides the landscape clouds and **Grenade Dust Impact** provides the Junk Shop dust. [Free VDB assets](https://jangafx.com/software/embergen/download/free-vdb-animations) · [CC0 licence](https://creativecommons.org/publicdomain/zero/1.0/)
