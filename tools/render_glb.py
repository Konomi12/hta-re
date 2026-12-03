# blender -b -P render_glb.py -- in.glb out.png
import bpy, sys, math, mathutils
a = sys.argv[sys.argv.index("--") + 1:]
bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=a[0])
objs = [o for o in bpy.context.scene.objects if o.type == 'MESH']
pts = [o.matrix_world @ mathutils.Vector(c) for o in objs for c in o.bound_box]
mn = mathutils.Vector([min(p[i] for p in pts) for i in range(3)]); mx = mathutils.Vector([max(p[i] for p in pts) for i in range(3)])
c = (mn + mx) / 2; r = max((mx - mn).length / 2, 0.1)
cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam")); bpy.context.scene.collection.objects.link(cam)
d = mathutils.Vector((1.0, -1.3, 0.8)).normalized() * r * 2.6
cam.location = c + d; cam.rotation_euler = (c - cam.location).to_track_quat('-Z', 'Y').to_euler()
bpy.context.scene.camera = cam
s = bpy.context.scene; s.render.engine = 'BLENDER_WORKBENCH'; s.display.shading.light = 'STUDIO'
s.display.shading.color_type = 'TEXTURE' if len(a) > 2 else 'MATERIAL'
s.render.resolution_x = 800; s.render.resolution_y = 600; s.render.filepath = a[1]
bpy.ops.render.render(write_still=True)
