"""Blender -b --factory-startup --python-exit-code 1 -P compare_m3.py -- cpu.exr metal.exr

Render m3_cards.tscn as opaque Combined, 320x180, 128 samples, 4 bounces,
noise threshold 0, no denoising. Compare scene-linear EXRs before display transforms.
"""
import math
import sys
from pathlib import Path

import bpy
import numpy as np

WIDTH, HEIGHT = 320, 180


def card(name, x, y, width, height, srgb):
    mesh = bpy.data.meshes.new(name)
    a, b = width / 2, height / 2
    mesh.from_pydata([(-a, -b, 0), (a, -b, 0), (a, b, 0), (-a, b, 0)], [], [(0, 1, 2, 3)])
    obj = bpy.data.objects.new(name, mesh)
    scene.collection.objects.link(obj)
    obj.location = (x, y, 0)
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    bsdf = next(n for n in material.node_tree.nodes if n.type == 'BSDF_PRINCIPLED')
    # Godot stores StandardMaterial3D albedo in sRGB, Blender sockets are linear.
    linear = [c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4 for c in srgb]
    bsdf.inputs['Base Color'].default_value = (*linear, 1)
    bsdf.inputs['Specular IOR Level'].default_value = 0
    bsdf.inputs['Roughness'].default_value = 0.8
    mesh.materials.append(material)


def pixels(path):
    image = bpy.data.images.load(str(path), check_existing=False)
    if tuple(image.size) != (WIDTH, HEIGHT) or not image.is_float or image.file_format != 'OPEN_EXR':
        raise ValueError(f'Expected {WIDTH}x{HEIGHT} float EXR: {path}')
    data = np.empty(WIDTH * HEIGHT * 4, dtype=np.float32)
    image.pixels.foreach_get(data)
    if not np.isfinite(data).all() or not np.allclose(data[3::4], 1, atol=1e-4):
        raise ValueError(f'Invalid color or coverage: {path}')
    return data.reshape(HEIGHT, WIDTH, 4)[:, :, :3]


def edges(profile):
    # Interpolate the half-height crossings between pixel centers on either side.
    half = profile.max() / 2
    inside = np.flatnonzero(profile > half)
    if not inside.size or inside[0] == 0 or inside[-1] == len(profile) - 1 or np.any(np.diff(inside) != 1):
        raise ValueError('Expected one complete card silhouette')
    left, right = inside[0], inside[-1]
    return [left - 0.5 + (half - profile[left - 1]) / (profile[left] - profile[left - 1]),
            right + 0.5 + (profile[right] - half) / (profile[right] - profile[right + 1])]


def corners(rgb):
    # Opposite chroma signs isolate the cards from each other and the white world.
    # Average along each hard edge before measuring its subpixel location.
    chroma = rgb[:, :, 0] - rgb[:, :, 2]
    points = []
    for signal in (chroma, -chroma):
        mask = np.maximum(signal, 0)
        xs = edges(mask.mean(axis=0))
        ys = edges(mask.mean(axis=1))
        points.extend((x, y) for x in xs for y in ys)
    return np.array(points)


cpu, metal = map(Path, sys.argv[sys.argv.index('--') + 1:])
reference = cpu.with_name('blender-m3-reference.exr')
if len({path.resolve() for path in (cpu, metal, reference)}) != 3:
    raise ValueError('CPU, Metal and Blender reference paths must be distinct')
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.render.engine = 'CYCLES'
scene.cycles.device = 'CPU'
scene.cycles.samples = 128
scene.cycles.use_denoising = False
scene.cycles.use_adaptive_sampling = False
scene.cycles.adaptive_threshold = 0
scene.cycles.max_bounces = 4
scene.render.resolution_x = WIDTH
scene.render.resolution_y = HEIGHT
scene.render.resolution_percentage = 100
scene.render.film_transparent = False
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
# KEEP_HEIGHT fixes the vertical field of view independently of output aspect.
camera.sensor_fit = 'VERTICAL'
camera.lens = camera.sensor_height / (2 * math.tan(math.radians(60) / 2))
scene.camera = bpy.data.objects.new('Camera', camera)
scene.collection.objects.link(scene.camera)
scene.camera.location = (0, 0, 4)
card('Coral', -2.05, 0.28, 3.1, 3.2, (0.92, 0.38, 0.21))
card('Blue', 1.96, -0.48, 3.4, 2.7, (0.22, 0.61, 0.95))
bpy.ops.render.render(write_still=True)
expected = pixels(reference)
expected_corners = corners(expected)
# Also check material coverage alone so the bright white world cannot dilute errors.
foreground = np.abs(expected[:, :, 0] - expected[:, :, 2]) > 0.35
failed = []
for path in (cpu, metal):
    actual = pixels(path)
    projection = np.linalg.norm(corners(actual) - expected_corners, axis=1).max()
    error = np.abs(actual - expected)
    relative_mae = error.mean() / expected.mean()
    card_mae = error[foreground].mean() / expected[foreground].mean()
    print(f'{path.name} vs Blender: max corner displacement={projection:.4f}px, '
          f'normalized linear MAE={relative_mae:.4%}, cards={card_mae:.4%}')
    if not (projection < 1 and relative_mae < 0.02 and card_mae < 0.02):
        failed.append(path.name)
if failed:
    raise ValueError(f'Expected projection <1px and normalized linear MAE <2%: {failed}')
