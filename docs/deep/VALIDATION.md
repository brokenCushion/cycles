# Deep output validation

## What passed

| Run | Result |
| --- | --- |
| Original renderer qualification at `8cd794db9` | 81 of 81 strict, 30 of 30 numeric, and 65 of 65 OptiX SVM identity cases passed. The qualification also checked exact CPU beauty and 75 unchanged common CUDA kernel resource records. |
| Release cleanup through Stage 5 at `b7433997a` | All 10 Junkshop and landscape demo crop EXRs and all 255 locked regression EXRs matched their same-device references exactly. The regression set includes 131 Blender cases and 124 cases run with the pinned legacy standalone executable. The rebuilt standalone separately matched all 43 CPU reference cases. |
| Stage 5 build tests | All 23 standalone release, nine validation-enabled, and four independent deep reference tests passed. |

The original results, fixture records and production evidence are preserved at
the [pre-release archive tag](https://github.com/brokenCushion/cycles/tree/archive/pre-release-2026-11).
See the [archived report index](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/ARCHIVED_REPORTS.md)
and the [landscape render measurements](https://github.com/brokenCushion/cycles/blob/archive/pre-release-2026-11/docs/deep/evidence/README.md).

## What the checks mean

- **Deep identity** compares encoded sample counts, pixel channels, and
  deterministic EXR headers. The comparator allows a fixed list of run
  metadata to differ. [Identity checker](../../tools/deep/compare_deep_identity.py)
- **Depth and opacity** checks use independent oracles against the EXR's
  transmittance error bound. Shader-evaluated volumes also use finer-step
  references to check the estimated stepping error.
- **Beauty isolation** uses exact CPU deep-on/off comparisons and source and
  kernel resource checks. GPU-side changes require calibrated comparisons
  from the same backend. Cross-backend checks compare flattened alpha under
  their own gate. [Detailed validation policy](../development/DEEP_VALIDATION_POLICY.md)

## Check your build

Use the [regression guide](../../src/deep/README.md#regression-command) to
register your executable, select qualified fixtures and retain a report.
Compare with the same scene, camera, samples, backend, and deep settings.
For a quick check of two matching deep EXRs, run this from the repository root.

```text
python tools/deep/compare_deep_identity.py reference.deep.exr candidate.deep.exr
```

See [Support](SUPPORT.md) for the qualified features and combinations.
