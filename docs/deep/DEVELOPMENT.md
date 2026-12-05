# Developer verification

Cycles Deep captures camera visibility into bounded records, reconstructs
transmittance on the host, and publishes deep alpha separately from native beauty.
Start with the [project overview](../../README.md), [architecture](ARCHITECTURE.md)
and [support matrix](SUPPORT.md). SVM means Cycles' built-in shader virtual machine;
OSL means Open Shading Language.

## 1. Inspect the accepted output

Download the [production EXRs and checksums](https://github.com/brokenCushion/cycles/releases/tag/deep-output-evidence-2026-10-10).
Start with the smaller `landscape-deep-64.exr`. It has the same channels and
metadata contract as the all-samples file. Both files are unchanged production
outputs, not synthetic examples.

Verify each downloaded file against `SHA256SUMS.txt`. For example, in PowerShell:

```powershell
Get-FileHash ./landscape-deep-64.exr -Algorithm SHA256
```

With Python's OpenEXR binding (the snippet was checked with 3.5.2), inspect the
header without loading millions of samples into memory:

```python
import OpenEXR
import json

image = OpenEXR.File("landscape-deep-64.exr", header_only=True)
header = image.header()
assert header["type"] == OpenEXR.deepscanline
assert {channel.name for channel in header["channels"]} == {"A", "Z", "ZBack", "id"}
assert header["cycles:depthConvention"] == "positive_axial_camera_z"
assert header["cycles:deepSamples"] == 64
assert header["cycles:deepIDHash"] == "MurmurHash3_32_seed0"
assert json.loads(header["cycles:deepIDManifest"])
print(header["dataWindow"])
print(header["cycles:maxTransmittanceError"])
print(header["cycles:deepIDManifest"])
```

Use a deep-capable viewer for samples, flattened alpha and depth cuts.
[Gaffer integration](../../src/deep/gaffer/README.md) adds the point-cloud node;
install its Python package and startup registration in your own Gaffer setup.
Keep the original EXRs intact. Gaffer FLOAT conversion can lose UINT ID precision;
select IDs as UINT before conversion, as described in the deep output guide.

**deepID** records an object's name hash per deep sample in the UINT `id`
channel; `cycles:deepIDManifest` maps hashes back to names. Enable it with
`--deep-ids` and numeric deep error; strict + IDs is rejected. Both published
production EXRs include deepID. The
[usage guide](../../src/deep/README.md#deepid-and-holdouts) describes overlap and
holdout handling; `tools/deep/compare_deep_ids.py` compares or isolates IDs natively
before a reader converts them to FLOAT.

These checks establish file identity and readable structure. Reproducing the
independent physical oracle also requires the matching scene, grids and captured
camera samples; an EXR alone cannot reproduce that proof. Accepted numerical
results, build identity and original scene attribution are in the
[evidence page](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/evidence/README.md).

## 2. Run core tests from a clone

The completed feature lives on the default branch, `deep-output`. Clone it with:

```text
git clone --branch deep-output https://github.com/brokenCushion/cycles.git cycles-deep
cd cycles-deep
```

From the repository root, with CMake and a C++17 compiler:

```text
cmake -S src/deep -B build/deep-reference -DBUILD_TESTING=ON
cmake --build build/deep-reference --config Release
ctest --test-dir build/deep-reference -C Release --output-on-failure
```

This standalone CMake project defines four tests: reconstruction, capture,
analytic density cells and mesh topology. It needs neither Blender nor CUDA/OptiX. The optional
EXR tests additionally require OpenEXR and TBB. A full renderer build enables
the remaining integration tests; see [building](../../BUILDING.md).

This route was smoke-tested on Windows with CMake 3.31.2 and MSVC 19.44:
3/3 passed, with 14.15 seconds of test time. It checks the source-only reference
project, not the production renderer or a new reference baseline.

GitHub Actions runs these tests on Linux and Windows, plus a CPU-only standalone
renderer build with the deep CTests and a small deep render check; see
[release build and continuous integration](RELEASE.md).

## 3. Reproduce full qualification

The [regression guide](../../src/deep/README.md#regression-command) explains the
single command, dependencies and configuration. It is currently a Windows
qualification harness with D:-drive storage and machine-local paths, not a
zero-setup test for a fresh clone. Supply your own qualified-build configuration;
do not assume the historical installs in the example configuration still exist.

The ordinary replay and accepted-sample CSVs use the default build. For
validation-only diagnostics such as capture-only rendering, fixed-step
volume references, or the CPU shader oracle, configure a separate build
with `WITH_CYCLES_DEEP_VALIDATION=ON`. When using
`tools/deep/build_release.py configure`, pass `--validation-hooks`.

Full replay needs the matching Blender/Cycles builds, scene and VDB assets,
fixture definitions, accepted golden EXRs, resource baseline and beauty-build
registry. Large local assets and golden archives are not included in Git.
The [asset inventory](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/test-assets/ASSET_INVENTORY.md) records the supplied
scenes; [build provenance](BUILD_BASELINE.md) records source pins. The accepted
production executable/toolchain and output checksums are in the evidence page.

The landscape source assets are available separately:

- [Original Blender 3.3 splash scene (.blend)](https://www.blender.org/download/demo/splash/blender-3.3-splash.blend)
- [Cloud Pack VDB (.zip)](https://www.mediafire.com/file/879onggscuon7ew/CloudPackVDB.zip/file)

Restore the scene's external asset paths before rendering. The accepted scene is
a path-repaired copy; downloading these sources alone does not reproduce its
recorded checksum or supply the golden references required for full qualification.

Use the [final validation policy](VALIDATION.md) unchanged: independent oracles,
same-build/backend identity, exact CPU beauty, calibrated GPU beauty and
source/resource proofs. Cross-backend curve identity is not promised.

For a contribution, report the build/toolchain, affected backends, fixture,
command, result and retained evidence. Small core-test success does not establish
GPU beauty isolation or full production qualification.

## 4. Machine-local folders outside the repository

On the main development machine, large tools, references and build outputs live
next to the repository, not in it. That keeps them safe from `git clean`, keeps
Git and editor indexing fast, and lets every worktree share them. Recorded
configurations and evidence use these absolute paths. Do not move them into the
repository, and do not rewrite paths in historical evidence records.

| Folder | Holds | Used by |
| --- | --- | --- |
| `D:\CyclesDeepArchive` | Accepted golden deep references (`deep-references/`) and archived release and landscape validation outputs (`builds/validation/`). | `golden` in [tools/deep_regression_config.json](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/tools/deep_regression_config.json); [tools/archive_deep_samples.py](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/tools/archive_deep_samples.py). Losing it breaks regression replay. |
| `D:\CyclesDeepScratch` | OptiX 8.0/9.0 SDKs, `regression-tools`, optimization-phase and C API build roots, and published release/evidence packages. Treat it as read-only: use its toolchain, but write new outputs elsewhere. | Build scripts and CMake caches under `D:\temp`; C API records in [builds/validation/c-api](https://github.com/brokenCushion/cycles/tree/archive/pre-release-2026-11/builds/validation/c-api). |
| `D:\temp\<project>` | Temporary per-task builds, renders and logs (for example `cycles_deep_multilayer`, `cycles_deep_release`, `cycles_c_api`). | New work. Contents can be regenerated, but some reports cite files here as evidence. |

None of these exist on a fresh clone; see section 3 for what full replay needs.
