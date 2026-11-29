# SPDX-License-Identifier: Apache-2.0
"""Blender --background --factory-startup --python TOOL -- OUTPUT.blend

Small release smoke fixture: an opaque sphere behind a half-transparent plane
that covers only part of the frame, on a transparent film. Pixels therefore
have zero, one or two deep samples and flattened alpha between 0 and 1.
The plane mixes Emission with Transparent: with a Diffuse/Transparent mix the
beauty alpha is a stochastic estimate and is not a valid exact reference.
"""
import math
from pathlib import Path
import sys

import bpy

bpy.ops.object.select_all(action='SELECT')
bpy.ops.object.delete(use_global=False)
scene = bpy.context.scene
bpy.ops.mesh.primitive_uv_sphere_add(radius=1.5, location=(0, 0, 0))
bpy.ops.mesh.primitive_plane_add(size=3, location=(1.2, 0, 2.5))
plane = bpy.context.object
material = bpy.data.materials.new('HalfTransparent')
material.use_nodes = True
nodes = material.node_tree.nodes
output = nodes['Material Output']
mix = nodes.new('ShaderNodeMixShader')
mix.inputs['Fac'].default_value = 0.5
emission = nodes.new('ShaderNodeEmission')
clear = nodes.new('ShaderNodeBsdfTransparent')
links = material.node_tree.links
links.new(emission.outputs[0], mix.inputs[1])
links.new(clear.outputs[0], mix.inputs[2])
links.new(mix.outputs[0], output.inputs['Surface'])
plane.data.materials.append(material)
bpy.ops.object.light_add(type='SUN', rotation=(math.radians(30), 0, 0))
bpy.ops.object.camera_add(location=(0, 0, 10))
scene.camera = bpy.context.object
scene.render.engine = 'CYCLES'
scene.render.resolution_x = 64
scene.render.resolution_y = 48
scene.render.resolution_percentage = 100
scene.render.film_transparent = True
scene.cycles.samples = 16
scene.cycles.use_adaptive_sampling = False
scene.cycles.use_denoising = False
path = Path(sys.argv[sys.argv.index('--') + 1]).resolve()
path.parent.mkdir(parents=True, exist_ok=True)
bpy.ops.wm.save_as_mainfile(filepath=str(path))
