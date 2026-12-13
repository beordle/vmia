"""Animate the tiles after loading scene.py. Render frames 1–48 for a seamless loop."""
from math import cos, pi, sin

import bpy

scene = bpy.context.scene
scene.render.resolution_x = 384
scene.render.resolution_y = 256
scene.render.fps = 12
scene.cycles.samples = 6
scene.frame_start = 1
scene.frame_end = 48

layers = [scene.objects[f"Layer {i}"] for i in range(3)]
letter = next(obj for obj in scene.objects if obj.type == "FONT")
camera = scene.camera
start = camera.location.copy()
camera.data.ortho_scale = 7.8

# The letter rides on the lid. Track the stack's midpoint as the layers separate.
for frame in range(1, scene.frame_end + 1):
    phase = 2 * pi * (frame - 1) / scene.frame_end
    lift = 0.34 * (1 - cos(phase))
    twist = 0.30 * sin(phase)
    for obj, level in zip([*layers, letter], [0, 1, 2, 2]):
        obj.location.z += level * lift
        obj.rotation_euler.z = (level - 1) * twist
        obj.keyframe_insert(data_path="location", frame=frame)
        obj.keyframe_insert(data_path="rotation_euler", frame=frame)
        obj.location.z -= level * lift
    camera.location.z = start.z + lift
    camera.keyframe_insert(data_path="location", frame=frame)
