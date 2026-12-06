# Try Cycles Deep

To inspect an existing render, download `landscape-deep-64.exr` and its checksum,
then skip to step 4. The smaller file contains the same channels as the
all-samples version. [Sample deep EXRs](https://github.com/brokenCushion/cycles/releases/tag/deep-output-evidence-2026-10-10)

## 1. Get Blender

Download `cycles-deep-blender-5.3-alpha-windows-x64.zip`, verify the release's
`SHA256SUMS.txt`, and extract the whole ZIP. Launch its `blender.exe` with the
bundled DLLs, Python and kernels in place. [Windows download and checksums](https://github.com/brokenCushion/cycles/releases/tag/cycles-deep-blender-2026-10-17)

The published package was checked on Windows x64 with an RTX 3080 and targets
NVIDIA `sm_86` for CUDA. The repository guide also covers newer controls available
when you build from source. [Support matrix](SUPPORT.md) · [Build instructions](../../BUILDING.md)

## 2. Set up a small scene

1. Open a copy of a simple scene with a camera. Choose **Cycles**, one device,
   and one view layer for this first render.
2. In **View Layer > Passes > Deep**, turn on **Deep Alpha**. Keep the scene small
   and start with a few render samples.
3. Set the regular output path to a new directory and choose RGBA OpenEXR for
   the beauty. Leave **Output Properties > Output > Deep > Path Override** blank to save the deep
   EXR beside it.

The current source supports separate deep outputs per layer. See the Blender
guide for path templates, volumes, and sample caps. [Blender settings](BLENDER.md)

## 3. Render one frame

Save the scene copy and run a background render. Substitute your executable
and scene paths.

```powershell
& 'D:/Tools/cycles-deep-blender/blender.exe' --background 'D:/Scenes/deep-test.blend' --render-frame 1
```

The render writes a flat beauty EXR and a `.deep.exr` with depth and opacity.
Background rendering is the qualified path. Interactive F12 deep rendering
is experimental.

## 4. Inspect the depth samples

In Gaffer, connect an **ImageReader** to **DeepSlice** and then **DeepToFlat**.
View the alpha channel, then enable and adjust the far clip to see which samples lie in
front of the cut. Open the beauty separately to see the original colour.
For a point-cloud view, connect the unflattened image to **DeepToPointCloud**.
[Gaffer point-cloud adapter](../../src/deep/gaffer/README.md)

In Nuke, use **DeepRead** and **DeepToImage** to inspect flattened alpha.
[Foundry's DeepToImage reference](https://learn.foundry.com/nuke/content/reference_guide/deep_nodes/deeptoimage.html)

## 5. Recolour from beauty

Use the beauty from the same layer and frame. Deep EXRs store depth, alpha,
and optional object IDs. The flat beauty supplies RGB. Follow the recolour
setup for your compositor to avoid bright speckles at soft volume edges.
[Recolour guidance](BLENDER.md)
