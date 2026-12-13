"""Executed by Blender after -f 1, including on hosts without a writable host mount."""
import bpy

path = bpy.context.scene.render.frame_path(frame=1)
image = bpy.data.images.load(path, check_existing=False)
if image.file_format != "PNG" or tuple(image.size) != (96, 64):
    raise RuntimeError(f"Expected a 96x64 PNG, got {image.file_format} {tuple(image.size)}")
center = (32 * 96 + 48) * image.channels
if list(image.pixels[:3]) == list(image.pixels[center:center + 3]):
    raise RuntimeError("Center tile does not differ from the background")
print("BLENDER_FRAME_OK 96x64", flush=True)
