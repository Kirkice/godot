"""Run with Blender -b --factory-startup --python-exit-code 1 -P compare_m0.py -- cpu.exr metal.exr."""
import sys
from pathlib import Path

import bpy
import numpy as np


def quad(name, color, points):
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(points, [], [(0, 1, 2), (0, 2, 3)])
    obj = bpy.data.objects.new(name, mesh)
    scene.collection.objects.link(obj)
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    graph = material.node_tree
    graph.nodes.clear()
    diffuse = graph.nodes.new('ShaderNodeBsdfDiffuse')
    diffuse.inputs['Color'].default_value = (*color, 1)
    diffuse.inputs['Roughness'].default_value = 0
    output = graph.nodes.new('ShaderNodeOutputMaterial')
    graph.links.new(diffuse.outputs[0], output.inputs['Surface'])
    mesh.materials.append(material)


def pixels(path):
    image = bpy.data.images.load(str(path), check_existing=False)
    if tuple(image.size) != (128, 128) or not image.is_float:
        raise ValueError(f'Expected 128x128 float EXR: {path}')
    data = np.empty(128 * 128 * 4, dtype=np.float32)
    image.pixels.foreach_get(data)
    rgb = data.reshape(128, 128, 4)[:, :, :3]
    if not np.isfinite(rgb).all() or not np.allclose(data[3::4], 1, atol=1e-4):
        raise ValueError(f'Invalid color or coverage: {path}')
    return rgb


cpu, metal = map(Path, sys.argv[sys.argv.index('--') + 1:])
reference = cpu.with_name('blender-reference.exr')
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.render.engine = 'CYCLES'
scene.cycles.device = 'CPU'
scene.cycles.samples = 128
scene.cycles.use_denoising = False
scene.cycles.use_adaptive_sampling = False
scene.cycles.max_bounces = 4
scene.render.resolution_x = scene.render.resolution_y = 128
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = 'OPEN_EXR'
scene.render.image_settings.color_depth = '32'
scene.render.image_settings.color_mode = 'RGBA'
scene.render.filepath = str(reference.resolve())
scene.world = bpy.data.worlds.new('White')
scene.world.use_nodes = True
sky = next(n for n in scene.world.node_tree.nodes if n.type == 'BACKGROUND')
sky.inputs['Color'].default_value = (1, 1, 1, 1)
sky.inputs['Strength'].default_value = 1
camera = bpy.data.cameras.new('Camera')
camera.sensor_width = camera.lens = 36
scene.camera = bpy.data.objects.new('Camera', camera)
scene.collection.objects.link(scene.camera)
scene.camera.location = (0, 0, 4)
quad('Receiver', (0.6, 0.6, 0.6), [(-3, -3, 0), (3, -3, 0), (3, 3, 0), (-3, 3, 0)])
quad('Card', (0.8, 0.1, 0.05), [(-1, -0.4, 0.25), (0.4, -0.4, 0.25), (0.4, 0.8, 1), (-1, 0.8, 1)])
bpy.ops.render.render(write_still=True)
expected = pixels(reference)
if expected[75, 50, 0] - expected[75, 50, 1] < 0.5:
    raise ValueError('Missing red card in reference image')
for path in (cpu, metal):
    actual = pixels(path)
    error = np.abs(actual - expected)
    relative_mae = error.mean() / expected.mean()
    print(f'{path.name} vs Blender: normalized MAE={relative_mae:.4%}, p99={np.percentile(error, 99):.5f}')
    if relative_mae >= 0.02:
        raise ValueError(f'Linear RGB mean absolute error exceeds 2% of reference mean: {path}')
