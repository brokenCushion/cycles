# Blender deep output

Use the [custom Windows Blender build](QUICKSTART.md) or follow the
[Windows Blender build guide](../development/RELEASE.md#windows-release-of-blender-with-deep-output).
Deep output requires a build of this fork. [Supported features and limits](SUPPORT.md)

## Setup and render

1. Choose **Cycles** and one **CPU**, **CUDA**, or **OptiX** device.
2. Enable **View Layer > Passes > Deep > Deep Alpha** on each layer you want
   to export. Set the layer's **Volume** to **On** if it contains a volume,
   or use the scene setting.
3. Save the flat beauty as an RGBA OpenEXR. For multiple deep layers, set
   **Output > Output > Deep > Path Override** to a path containing
   `{view_layer}`, such as `//renders/{blend_name}_{view_layer}_####`.
4. Render in the background. Interactive F12 deep export is experimental.

```powershell
& "C:\path\to\custom-blender\blender.exe" --background "shot.blend" --render-frame 1
```

Run the executable from the custom build. Use `--render-anim` for the scene's
frame range. A blank Deep path uses the beauty frame path with the extension
changed to `.deep.exr`. Blender's normal path and frame rules apply. The
`{view_layer}` token works only in the Deep override. Separate beauty File
Output nodes can use `{node_name}` if those nodes are named for their layers.

## Host contract and limits

| Control | What it changes |
| --- | --- |
| **Deep Samples** | Default `0` uses all accepted camera samples. A positive value uses the first N. Beauty keeps its original sample count. |
| **Deep Transmittance Error** | Default `0.001`. Zero selects Strict. Numeric values must exceed `1e-6` and may be at most `0.01`. |
| **Deep ID** | Adds a UINT object `id` and a name manifest. Requires numeric Deep Error. Select IDs as UINT before your reader converts them to FLOAT. [Exact ID selection](../../src/deep/README.md#deepid-and-holdouts) |
| **Surface Depth Tolerance** | Merges nearby hits from the same object. The numeric default is `0.0001`. Choose Custom `0` for hair. Strict uses `0`. |
| **Events Per Sample** | Defaults to the scene setting. Surface layers accept up to 64. Native grid and shader-evaluated volume capture can use up to 8192. Use a layer override if the scene budget exceeds a surface layer's limit. |
| **Deep Size** | **Exact** writes FLOAT channels. **Compact** simplifies volume curves and merges surface samples within the configured error. It stores alpha as HALF when the error budget permits. |
| **Deep Working Memory MiB** | Defaults to 512 MiB for deep working storage. Scene and beauty memory are separate. Use **Spill Directory** to put temporary capture files on a drive with room. |

Volume, depth tolerance, and event capacity have per-layer overrides. Error,
sample cap, IDs, and working memory are scene settings. Shader-evaluated volumes
require numeric Deep Error. Set a positive **Deep Volume Step** for procedural
volumes without a grid. A grid can derive its step from voxel size when the
setting is zero. [Volume and spill limits](SUPPORT.md)

Each deep layer publishes a separate file with a unique path. Stereo views add
a view suffix such as `_L` or `_R`. Deep paths are checked across all enabled deep
layers, including layers skipped for the current render. Deep output is written
directly to disk. Ordinary compositor File Output nodes write flat images.

## Render and review

Deep EXRs store alpha and depth (`A`, `Z`, `ZBack`), plus optional object IDs.
The separate flat beauty supplies the RGB. Use deep opacity for depth cuts and
holdouts, and keep matching beauty and deep layers aligned by frame and view.
[Gaffer point-cloud review](../../src/deep/gaffer/README.md)

### Recolouring deep layers

Near soft volume edges, beauty alpha can be close to zero while flattened deep
alpha is appreciably higher. Dividing by the tiny beauty alpha can amplify RGB
into white speckles. Recolour each matching depth and beauty layer before
merging the deep layers.

- **Nuke:** Connect the flat beauty to `color` and the deep EXR to `depth` on
  **DeepRecolor**. Feed straight RGB into `color`. Insert **Unpremult** first
  if the beauty is premultiplied. Enable **target input alpha** so the node distributes beauty alpha across the deep
  samples and the flattened opacity follows the beauty.
  [Foundry DeepRecolor reference](https://learn.foundry.com/nuke/content/reference_guide/deep_nodes/deeprecolor.html)
- **Gaffer:** Use the [guarded recolour graph](../../examples/gaffer/guarded_deep_recolor.gfr)
  to preserve deep opacity. Set **ReadDeep** and **ReadBeauty** to the matching
  files. The beauty branch expects linear premultiplied RGBA. For a multilayer
  beauty, insert a **Shuffle** after **ReadBeauty** and feed its RGBA into
  the beauty inputs of **MaxBeautyAndDeepAlpha** and **GuardBeautyAlpha**.
  The graph divides beauty RGB by `max(beauty A, flattened deep A)` before
  assigning colour to each deep sample. Keep **Use Color Source Alpha** off.
  Connect **GuardedDeepRecolor** to the deep comp and use **Preview** to
  inspect the flattened result.

To build the Gaffer guard by hand, use **Shuffle** to expose the selected beauty
layer's Combined RGBA as plain RGBA if needed. Use **DeepToFlat** on the deep input
and a **Merge** set to **Max** to take the larger alpha at each pixel. Use
**CopyChannels** to copy only that `A` channel onto the beauty. Feed this guarded
beauty into **DeepRecolor**'s `colorSource` and connect the original deep image to
`in`. Leave **Use Color Source Alpha** off. The original deep samples retain
their alpha and depth. [Gaffer DeepRecolor reference](https://www.gafferhq.org/documentation/1.4.15.0/Reference/NodeReference/GafferImage/DeepRecolor.html)

## Read-only scene scanner

Run the scanner from the checkout before a long render.

```powershell
& "C:\path\to\custom-blender\blender.exe" --background --disable-autoexec "shot.blend" --python tools/deep/scan_blender_deep_scene.py -- --frame 1 --device OPTIX --report "scan.json"
```

The scanner reports likely blockers and path collisions without rendering or
saving the scene. Omit `--frame` to inspect the current frame. Use `--layer`
to limit the geometry check. Exit codes are 0 for no blockers, 2 for blockers,
and 1 for tool errors. Render-time preflight makes the final determination,
including checks that require compiled shaders.

See the [archived Blender guide](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/BLENDER.md)
for the original build, scanner, and multilayer production evidence.
