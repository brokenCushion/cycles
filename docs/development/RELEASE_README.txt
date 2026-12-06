Blender 5.3 alpha with Cycles deep output (Windows x64)
=======================================================

What this is
------------
A Release build of Blender at {blender}
with the Cycles deep EXR output from https://github.com/brokenCushion/cycles
(commit {commit}). It writes deep OpenEXR files (Z, ZBack and A per sample)
next to the normal render, for depth-correct compositing in Nuke, Gaffer or Natron.

It is unsigned and not an official Blender release. Extract the whole folder and
run blender.exe; keep the DLLs, Python and GPU kernels beside it.

Render devices: CPU, CUDA ({arch}, RTX 30 series) and OptiX.
Bundled GPU kernels: {kernels}.

How to enable deep output
-------------------------
1. Set the render engine to Cycles.
2. View Layer Properties > Passes > Deep: enable Deep Alpha.
3. Optional: Output Properties > Output > Deep sets a separate path. Left blank,
   the deep file is written beside the beauty frame as .deep.exr.
4. Render. Background renders (blender -b) are the tested route; F12 works but
   is experimental.

Headless example:
  blender.exe -b scene.blend --python-expr "import bpy; bpy.context.view_layer.cycles.use_pass_deep = True" -f 1

Documentation
-------------
Quick start:        {docs}/deep/QUICKSTART.md
Blender settings:   {docs}/deep/BLENDER.md
Supported features: {docs}/deep/SUPPORT.md
How this was built: {docs}/development/RELEASE.md
