"""Render a small stack of tiles in Blender 4.3, using only Cycles on the CPU."""
import sys

import bpy
from mathutils import Vector


def tile(name, position, size, color, bevel=0.1):
    bpy.ops.mesh.primitive_cube_add(size=1, location=position)
    obj = bpy.context.object
    obj.name = name
    obj.dimensions = size
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    edges = obj.modifiers.new("Rounded edges", "BEVEL")
    edges.width = bevel
    edges.segments = 8
    mat = bpy.data.materials.new(name)
    mat.diffuse_color = (*color, 1)
    mat.roughness = 0.3
    obj.data.materials.append(mat)


def aim(obj, target):
    obj.rotation_euler = (Vector(target) - obj.location).to_track_quat("-Z", "Y").to_euler()


bpy.ops.object.select_all(action="SELECT")
bpy.ops.object.delete()
scene = bpy.context.scene
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.view_settings.look = "AgX - Medium High Contrast"
scene.cycles.max_bounces = 3
small = "--small" in sys.argv
scene.cycles.use_denoising = not small
scene.cycles.samples = 2 if small else 24
scene.render.resolution_x = 96 if small else 600
scene.render.resolution_y = 64 if small else 400
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"

tile("Floor", (0, 0, -0.15), (60, 60, 0.3), (0.73, 0.81, 0.95))
for i, color in enumerate([(0.018, 0.035, 0.14), (0.035, 0.22, 0.78), (0.01, 0.63, 0.53)]):
    tile(f"Layer {i}", (0, 0, 0.23 + i * 0.71), (3, 3, 0.46), color, bevel=0.17)

bpy.ops.object.text_add(location=(0, 0, 1.89))
mark = bpy.context.object.data
mark.body = "V"
mark.align_x = "CENTER"
mark.align_y = "CENTER"
mark.size = 2.6
mark.extrude = 0.08
mark.bevel_depth = 0.04

bpy.ops.object.camera_add(location=(4, -7, 6.7))
scene.camera = bpy.context.object
scene.camera.data.type = "ORTHO"
scene.camera.data.ortho_scale = 6.5
aim(scene.camera, (0, 0, 1))
for location, energy in [((-3, -4, 7), 800), ((4, 2, 5), 450)]:
    bpy.ops.object.light_add(type="AREA", location=location)
    light = bpy.context.object
    light.data.energy = energy
    light.data.size = 5
    aim(light, (0, 0, 0))
