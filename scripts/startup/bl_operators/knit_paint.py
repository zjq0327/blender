# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""3D paint controls for Knit Surface Geometry. Load NumPy/GPU only when required."""

import bpy
from bpy.props import EnumProperty, FloatProperty, IntProperty
from bpy.types import Operator, Panel, SpaceView3D, WindowManager

MODES = (('STRENGTH', "画强度", "Paint the fraction of global stretch"),
         ('DIRECTION', "画方向", "Drag along the desired stretch axis"),
         ('ERASE', "擦除方向", "Return to horizontal without changing strength"))


def register():
    WindowManager.knit_radius = IntProperty(name="半径 (px)", default=44, min=3, max=350)
    WindowManager.knit_strength = FloatProperty(name="强度", default=.5, min=0., max=1., subtype='FACTOR')


def unregister():
    del WindowManager.knit_radius
    del WindowManager.knit_strength


def supported(context):
    ob = context.object
    return (context.mode == 'OBJECT' and ob and ob.type == 'MESH' and
            any(mod.type == 'NODES' and mod.node_group and
                any(node.bl_idname == 'GeometryNodeKnitSurfaceGeometry' for node in mod.node_group.nodes)
                for mod in ob.modifiers))


class OBJECT_OT_knit_prepare(Operator):
    bl_idname = "object.knit_prepare"
    bl_label = "启用拉伸绘制"
    bl_options = {'UNDO'}

    @classmethod
    def poll(cls, context):
        return bool(supported(context))

    def execute(self, context):
        from . import knit_field as field
        try:
            field.prepare(context.object)
        except (ValueError, RuntimeError, KeyError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


class VIEW3D_PT_knit_paint(Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'Knit'
    bl_label = "袜壳拉伸  |  Stretch"

    @classmethod
    def poll(cls, context):
        return bool(supported(context))

    def draw(self, context):
        from . import knit_field as field
        layout = self.layout
        mod = field.modifier(context.object)
        if field.PREVIEW not in mod.node_group.interface.items_tree:
            layout.operator("object.knit_prepare")
            return
        if "布料拉伸 %" in mod.node_group.interface.items_tree:
            layout.prop(field.control(mod, "布料拉伸 %"), "value", text="布料拉伸 %", slider=True)
        if "应用局部拉伸" in mod.node_group.interface.items_tree:
            layout.prop(field.control(mod, "应用局部拉伸"), "value", text="应用局部拉伸")
        elif any(n.bl_idname == 'GeometryNodeKnitSurfaceGeometry' and
                 n.inputs["Free Sheet"].default_value for n in mod.node_group.nodes):
            layout.label(text="自由平片 · 无固定周长")
        layout.label(text="默认横向 · 沿针织横列")
        layout.prop(context.window_manager, "knit_radius")
        layout.prop(context.window_manager, "knit_strength", slider=True)
        col = layout.column(align=True)
        for number, (mode, label, _) in enumerate(MODES, 1):
            col.operator("object.knit_paint", text=str(number)+"   "+label).mode = mode
        layout.label(text="灰度表示强度，短线表示方向")
        layout.label(text="Enter 确认    Esc 取消")
        layout.label(text="确认后更新几何，F12 渲染")


class OBJECT_OT_knit_paint(Operator):
    bl_idname = "object.knit_paint"
    bl_label = "绘制拉伸"
    bl_options = {'UNDO', 'BLOCKING'}

    mode: EnumProperty(items=MODES, default='STRENGTH')

    @classmethod
    def poll(cls, context):
        return bool(context.area and context.area.type == 'VIEW_3D' and supported(context))

    def update_view(self):
        from . import knit_field as field
        region = self.region
        mat = self.area.spaces.active.region_3d.perspective_matrix
        key = (tuple(tuple(r) for r in mat), region.width, region.height)
        if self.key != key:
            self.painter.end()
            self.view = field.View(self.painter.shell, mat, region.width, region.height)
            self.key = key
            self.preview = None

    def invoke(self, context, event):
        from . import knit_field as field
        self.obj = context.object
        mod = field.modifier(self.obj)
        if field.PREVIEW not in mod.node_group.interface.items_tree:
            self.report({'ERROR'}, "Enable Knit painting first")
            return {'CANCELLED'}
        self.area = context.area
        self.region = next(r for r in self.area.regions if r.type == 'WINDOW')
        self.handlers = []
        self.key = self.texture = self.batch = None
        self.pos = (-1000, -1000)
        self.frame = context.scene.frame_current
        self.wm = context.window_manager
        self.shading = self.area.spaces.active.shading.type
        try:
            self.original = field.read_map(field.control(mod, field.MAP).value)
            field.canvas(self.obj, True, context)
            shell = field.Shell.evaluated(self.obj, context, self.original)
            self.painter = field.Painter(shell, self.original.copy())
            self.area.spaces.active.shading.type = 'SOLID'
            self.update_view()
            for callback, stage in ((self.draw_mask, 'POST_VIEW'), (self.draw_axes, 'POST_PIXEL')):
                self.handlers.append(SpaceView3D.draw_handler_add(callback, (), 'WINDOW', stage))
            self.wm.modal_handler_add(self)
            self.status()
        except Exception as ex:
            self.cancel(context)
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'RUNNING_MODAL'}

    def status(self):
        label = next(label for key, label, _ in MODES if self.mode == key)
        self.area.header_text_set(
            f"{label}   {self.wm.knit_radius}px   强度 {self.wm.knit_strength:.2f}    "
            "1 强度   2 方向   3 擦方向   R 全部恢复横向   [ ] 半径   Shift 滚轮 强度   "
            "Ctrl Z 撤销   Ctrl Shift Z 重做   Enter 确认   Esc 取消")
        self.area.tag_redraw()

    def draw_mask(self):
        if bpy.context.region != self.region:
            return
        import gpu
        import numpy as np
        from gpu_extras.batch import batch_for_shader
        self.update_view()
        p = self.painter
        if self.batch is None:
            shell = p.shell
            self.image_shader = gpu.shader.from_builtin('IMAGE')
            pos = shell.xyz + shell.normal[:, None, :]*self.view.span*1.e-5
            self.batch = batch_for_shader(self.image_shader, 'TRIS', {
                "pos": pos.reshape(-1, 3).astype('f'), "texCoord": shell.uv.reshape(-1, 2).astype('f')})
        if self.texture is None or self.texture_revision != p.revision:
            rgba = np.empty_like(p.pixels)
            rgba[:, :, :3] = p.pixels[:, :, :1]
            rgba[:, :, 3] = 1
            h, w = rgba.shape[:2]
            buffer = gpu.types.Buffer('FLOAT', rgba.size, rgba.ravel())
            self.texture = gpu.types.GPUTexture((w, h), format='RGBA32F', data=buffer)
            self.texture_revision = p.revision
        depth = gpu.state.depth_test_get()
        try:
            gpu.state.depth_test_set('LESS_EQUAL')
            self.image_shader.bind()
            self.image_shader.uniform_sampler("image", self.texture)
            self.batch.draw(self.image_shader)
        finally:
            gpu.state.depth_test_set(depth)

    def draw_axes(self):
        if bpy.context.region != self.region:
            return
        import gpu
        import numpy as np
        from gpu_extras.batch import batch_for_shader
        self.update_view()
        p = self.painter
        shader = gpu.shader.from_builtin('UNIFORM_COLOR')
        if self.preview is None or self.preview_revision != p.revision:
            lines = self.view.axes(p.pixels).reshape(-1, 2).astype('f')
            self.preview = batch_for_shader(shader, 'LINES', {"pos": lines}) if len(lines) else None
            self.preview_revision = p.revision
        angle = np.linspace(0, 2*np.pi, 81)
        circle = self.pos + self.wm.knit_radius*np.column_stack((np.cos(angle), np.sin(angle)))
        ring = batch_for_shader(shader, 'LINE_STRIP', {"pos": circle.astype('f')})
        old = gpu.state.line_width_get()
        try:
            shader.bind()
            for width, color in ((4, (.02, .035, .06, 1)), (2, (1, .68, .045, 1))):
                gpu.state.line_width_set(width)
                shader.uniform_float("color", color)
                if self.preview:
                    self.preview.draw(shader)
                ring.draw(shader)
        finally:
            gpu.state.line_width_set(old)

    def cancel(self, context):
        from . import knit_field as field
        for handle in self.handlers:
            SpaceView3D.draw_handler_remove(handle, 'WINDOW')
        self.handlers.clear()
        self.area.header_text_set(None)
        self.area.spaces.active.shading.type = self.shading
        self.area.tag_redraw()
        field.canvas(self.obj, False, context)

    def modal(self, context, event):
        from . import knit_field as field
        try:
            if (event.type == 'ESC' or context.object != self.obj or
                    context.scene.frame_current != self.frame or context.area != self.area):
                self.cancel(context)
                return {'CANCELLED'}
            p = self.painter
            self.update_view()
            self.pos = (event.mouse_x-self.region.x, event.mouse_y-self.region.y)
            if event.type in {'RET', 'NUMPAD_ENTER', 'RIGHTMOUSE'} and event.value == 'PRESS':
                p.end()
                if not (p.pixels == self.original).all():
                    field.commit(self.obj, p.pixels)
                self.cancel(context)
                return {'FINISHED'}
            if event.type == 'LEFTMOUSE':
                if event.value == 'PRESS' and 0 <= self.pos[0] < self.region.width and 0 <= self.pos[1] < self.region.height:
                    p.begin(self.view, self.pos, self.mode, self.wm.knit_radius, self.wm.knit_strength)
                elif event.value == 'RELEASE':
                    p.move(self.pos)
                    p.end()
            elif event.type == 'MOUSEMOVE':
                p.move(self.pos)
                self.area.tag_redraw()
                if p.before is None:
                    return {'PASS_THROUGH'}
            elif event.type == 'MIDDLEMOUSE' or (event.type in {'WHEELUPMOUSE', 'WHEELDOWNMOUSE'} and not event.shift):
                p.end()
                return {'PASS_THROUGH'}
            elif event.value == 'PRESS':
                p.end()
                if event.type in {'ONE', 'TWO', 'THREE'}:
                    self.mode = MODES[('ONE', 'TWO', 'THREE').index(event.type)][0]
                elif event.type == 'R':
                    p.reset_axes()
                elif event.type == 'Z' and event.ctrl:
                    p.undo(event.shift)
                elif event.type in {'LEFT_BRACKET', 'RIGHT_BRACKET'}:
                    self.wm.knit_radius += 4 if event.type == 'RIGHT_BRACKET' else -4
                elif event.type in {'WHEELUPMOUSE', 'WHEELDOWNMOUSE'} and event.shift:
                    self.wm.knit_strength += .05 if event.type == 'WHEELUPMOUSE' else -.05
            self.status()
            return {'RUNNING_MODAL'}
        except Exception as ex:
            self.cancel(context)
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}


classes = (OBJECT_OT_knit_prepare, OBJECT_OT_knit_paint, VIEW3D_PT_knit_paint)
