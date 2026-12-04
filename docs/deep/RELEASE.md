# Release build and continuous integration

## Continuous integration

GitHub Actions runs two workflows on pushes and pull requests to `deep-output`.
Hosted runners have no GPU, so both are CPU only.

`.github/workflows/deep.yaml` (skipped for documentation-only changes):

- **Python tests (no Blender)**: the self-contained Python checks
  (`tools/deep/tests/test_beauty_build_identity.py`, `tools/deep/tests/test_deep_batch_schedule.py`,
  `tools/deep/tests/test_deep_identity.py`, `tools/deep/tests/test_deep_regression_resume.py`,
  `tools/deep/tests/test_cuda_beauty_gate.py`). Tests that import `bpy`, Gaffer or
  OpenEXR, such as [`tools/test_scan_blender_deep_scene.py`](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/tools/test_scan_blender_deep_scene.py), need Blender or a
  local tool installation and are not run here.
- **Deep reference tests** on Linux and Windows: the source-only `src/deep`
  CMake project and its four CTests. No precompiled libraries are needed.
- **Standalone Cycles CPU build** on Linux: downloads the precompiled libraries
  with `src/cmake/make_update.py` (cached like upstream Cycles' own CI), builds
  with CUDA, OptiX, HIP, USD and Hydra off and deep capture on, runs the deep
  CTests (`ctest -R "cycles_deep|cycles_version"`) and renders
  `tools/deep/support/deep_alpha_scene.xml` on the CPU. `tools/deep/check_deep_alpha.py` then
  checks that the deep EXR is valid and that its flattened alpha matches the
  beauty alpha. The render files are uploaded as the `deep-render-check` artifact.
  ccache keeps rebuilds short.

`.github/workflows/deep-docs.yaml` checks local Markdown links and headings
with `tools/deep/check_markdown_links.py` when Markdown files change.

The upstream `.github/workflows/ci.yaml` is unchanged; it only runs when the
`CI_ENABLE` secret is set.

GPU rendering, the Blender adapter and the full qualification still run
locally; see [developer verification](DEVELOPMENT.md) and the
[validation policy](VALIDATION.md).

## Windows release of Blender with deep output

`tools/deep/build_release.py` builds the release the same way as the development
builds: a clean pinned Blender checkout, the deep overlay from
`tools/deep/prepare_blender_deep.py`, the `tools/deep/support/blender_deep_build.cmake` options,
clang-cl, Ninja, CUDA 12.8 (cubins for `sm_86`) and OptiX 8.0 (PTX).
All output goes under `--out`; the existing Blender checkout is only read
(it is cloned with `git clone --shared`).

The commands used for the November 2026 release, from the repository root in
PowerShell (the toolchain paths are this machine's; substitute your own):

```powershell
$T = 'D:/CyclesDeepScratch/optimization-phase8a/clangcl'
$common = @('--out', 'D:/temp/cycles_deep_bounded/releaseci',
  '--blender-git', 'D:/Projects/cycles_deep/builds/blender/source',
  '--libdir', 'D:/Projects/cycles_deep/lib/windows_x64',
  '--cmake', 'C:/Users/jun/Tools/CMake/cmake-3.31.2-windows-x86_64/bin/cmake.exe',
  '--ninja', "$T/ninja/ninja.exe", '--clang-cl', "$T/llvm-20.1.8/bin/clang-cl.exe",
  '--cuda', "$T/cuda-12.8.0", '--optix', 'D:/CyclesDeepScratch/optix-dev-8.0',
  '--cuda-host', 'C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe')
python tools/deep/build_release.py source configure build @common --jobs 16
python tools/deep/build_release.py package smoke @common
```

The steps:

1. **source**: clone the Blender checkout at
   `749518deb2f0735a22361a07488b35f7ea5c2fdf` into `<out>/blender-src` and apply
   the deep overlay. The step refuses to run if that folder already exists.
2. **configure** and **build**: Release build in `<out>/build-release`,
   installed to `<out>/install-release`. Logs are in `<out>/logs`.
   A clean build takes a few hours; most of it is the CUDA and OptiX kernels.
3. **package**: `<out>/dist/<name>.zip` with `README.txt` (from
   `docs/deep/RELEASE_README.txt`) and `SHA256SUMS.txt`. Debug symbols (`.pdb`)
   and Python caches are left out, as in earlier packages.
4. **smoke**: builds a small fixture with `tools/deep/support/make_deep_alpha_fixture.py`
   (an opaque sphere behind a half-transparent plane on a transparent film),
   renders it headless with `tools/deep/render_blender_deep_scene.py` on the CPU and
   then on OptiX, one after the other, and runs `tools/deep/check_deep_alpha.py` with
   Blender's bundled Python. Each run must write a valid deep EXR whose flattened
   alpha matches the beauty alpha within twice the file's transmittance error
   bound. Use `--smoke-devices CPU` on a machine without an NVIDIA GPU.

The package is unsigned, Windows x64 only, and its CUDA kernels target `sm_86`
(RTX 30 series). See [supported features](SUPPORT.md) for what is qualified.
