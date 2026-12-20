# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Stocking Studio. Keep authored values on the modifier and read the knit solver on demand."""

import bpy
from bpy.props import StringProperty
from bpy.types import Menu, Operator, Panel

from . import knit_paint


def _node(group, kind):
    return next((n for n in group.nodes if n.bl_idname == kind), None)


def _input(mod, node, name):
    if node is None or name not in node.inputs:
        return None
    socket = node.inputs[name]
    if not socket.is_linked:
        return socket.default_value
    link = socket.links[0]
    if link.from_node.type == 'GROUP_INPUT':
        return getattr(getattr(mod.properties.inputs, link.from_socket.identifier, None), "value", None)
    return None


def bindings(mod):
    group = mod.node_group
    skin = _node(group, 'GeometryNodeKnitSkinBinding')
    source = skin.inputs["Skin"].links if skin else ()
    body = _input(mod, source[0].from_node, "Object") if source else None
    yarn = _node(group, 'GeometryNodeYarnGeometry')
    return body, _input(mod, yarn, "Material"), _input(mod, yarn, "Core Material")


class OBJECT_OT_knit_select(Operator):
    bl_idname = "object.knit_select"
    bl_label = "选择针织布片"
    bl_description = "切换到布片所在场景并选中布片，保留各自的绘制数据"

    scene_name: StringProperty()
    object_name: StringProperty()

    def execute(self, context):
        from . import knit_field as field
        scene = bpy.data.scenes.get(self.scene_name)
        obj = scene.objects.get(self.object_name) if scene else None
        if context.mode != 'OBJECT' or not field.modifier(obj) or obj.hide_select:
            self.report({'WARNING'}, "布片不可选，请检查物体模式和选择限制")
            return {'CANCELLED'}
        win = context.window
        previous = win.scene
        if previous != scene:
            win.scene = scene
        layer = win.view_layer
        if obj.name not in layer.objects or not obj.visible_get(view_layer=layer):
            win.scene = previous
            self.report({'WARNING'}, "请先在目标视图层显示该布片")
            return {'CANCELLED'}
        for other in context.selected_objects:
            other.select_set(False, view_layer=layer)
        obj.select_set(True, view_layer=layer)
        layer.objects.active = obj
        return {'FINISHED'}


class VIEW3D_MT_knit_patches(Menu):
    bl_label = "选择布片"

    def draw(self, context):
        from . import knit_field as field
        found = False
        for scene in [context.scene, *(s for s in bpy.data.scenes if s != context.scene)]:
            objects = [o for o in scene.objects if field.modifier(o)]
            if not objects:
                continue
            found = True
            self.layout.label(text=scene.name, icon='SCENE_DATA')
            for obj in sorted(objects, key=lambda o: o.name):
                active = obj == context.object and scene == context.scene
                op = self.layout.operator("object.knit_select", text=obj.name,
                                          icon='CHECKMARK' if active else 'MESH_GRID')
                op.scene_name, op.object_name = scene.name, obj.name
        if not found:
            self.layout.label(text="尚无 Knit Surface Geometry 布片")


class OBJECT_OT_knit_reset(Operator):
    bl_idname = "object.knit_reset"
    bl_label = "重置方向"
    bl_description = "仅将当前布片恢复为横向，保留强度、拉伸上限和其他布片"
    bl_options = {'UNDO'}

    @classmethod
    def poll(cls, context):
        return bool(knit_paint.supported(context) and context.object.is_editable)

    def execute(self, context):
        from . import knit_field as field
        obj = context.object
        try:
            image = field.control(field.modifier(obj), field.MAP).value
            if image is None:
                return {'CANCELLED'}
            pixels = field.read_map(image)
            if (pixels[:, :, 1:3] == (1., .5)).all():
                self.report({'INFO'}, "已是默认横向")
                return {'CANCELLED'}
            pixels[:, :, 1:3] = (1., .5)
            from .knit_recipe import commit_paint
            commit_paint(context, obj, pixels)
        except (KeyError, ValueError, RuntimeError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


def measure(context, obj):
    """Evaluate only the surface guides on an ephemeral copy. Never rewire the artist's tree."""
    import numpy as np
    from . import knit_field as field
    mod = field.modifier(obj)
    if not mod or not mod.show_viewport:
        raise ValueError("请启用布片修改器的视口显示")
    if mod.node_warnings:
        raise ValueError(mod.node_warnings[0].message)
    probe = obj.copy()
    group = None
    try:
        group = mod.node_group.copy()
        surface = _node(group, 'GeometryNodeKnitSurfaceGeometry')
        output = next(n for n in group.nodes if n.type == 'GROUP_OUTPUT' and n.is_active_output)
        points = group.nodes.new('GeometryNodeCurveToPoints')
        points.mode = 'EVALUATED'
        verts = group.nodes.new('GeometryNodePointsToVertices')
        group.links.new(surface.outputs["Curve"], points.inputs["Curve"])
        group.links.new(points.outputs["Points"], verts.inputs["Points"])
        group.links.new(verts.outputs["Mesh"], output.inputs[0])
        # Keep the upstream modifier stack, but skip any downstream mesh processing.
        while probe.modifiers[-1].name != mod.name:
            probe.modifiers.remove(probe.modifiers[-1])
        probe_mod = probe.modifiers[-1]
        probe_mod.node_group = group
        for item in group.interface.items_tree:
            if item.item_type == 'SOCKET' and item.in_out == 'INPUT':
                src = getattr(mod.properties.inputs, item.identifier, None)
                if hasattr(src, "value"):
                    getattr(probe_mod.properties.inputs, item.identifier).value = src.value
        probe.hide_render = True
        context.scene.collection.objects.link(probe)
        context.view_layer.update()
        mesh = probe.evaluated_get(context.evaluated_depsgraph_get()).data
        if probe_mod.node_warnings:
            raise ValueError(probe_mod.node_warnings[0].message)

        def read(name, size=1):
            attr = mesh.attributes.get("knit_" + name)
            if not attr or attr.domain != 'POINT' or not len(attr.data):
                raise ValueError("未获得布片求解数据，请检查绑定和节点版本")
            values = field.array(attr.data, 'value' if size == 1 else 'vector', size)
            if not np.isfinite(values).all():
                raise ValueError("布片求解数据无效")
            return values.ravel() if size == 1 else values

        target, actual = read("target_percent"), read("actual_percent")
        error = np.abs(actual - target)
        uv = read("uv", 2)
        center = int(np.argmin(np.sum((uv - .5)**2, axis=1)))
        return dict(count=len(target), center_target=float(target[center]), center_actual=float(actual[center]),
                    target=float(target.mean()), actual=float(actual.mean()), mae=float(error.mean()),
                    maximum=float(error.max()))
    finally:
        bpy.data.objects.remove(probe, do_unlink=True)
        if group:
            bpy.data.node_groups.remove(group)


# One session-local snapshot. Do not persist diagnostic results in the blend or share them across patches.
_snapshot = None


def _key(context, mod):
    from . import knit_field as field
    group = mod.node_group
    image = field.control(mod, field.MAP).value
    return (context.scene.session_uid, context.scene.frame_current_final, mod.id_data.session_uid,
            group.session_uid, mod.name, image.session_uid if image else None,
            field.control(mod, field.LIMIT).value,
            field.control(mod, field.APPLY).value if field.APPLY in group.interface.items_tree else None,
            field.control(mod, "引导点拟合").value if "引导点拟合" in group.interface.items_tree else None)


def result(context, mod):
    if _snapshot and _snapshot[0] == _key(context, mod):
        return _snapshot[1]
    return None


class OBJECT_OT_knit_measure(Operator):
    bl_idname = "object.knit_measure"
    bl_label = "检查拉伸"
    bl_description = "按当前针织引导点统计沿绘制方向的布面伸长，中心取最靠近 UV 中心的点"

    @classmethod
    def poll(cls, context):
        return bool(knit_paint.supported(context))

    def execute(self, context):
        global _snapshot
        from . import knit_field as field
        _snapshot = None
        try:
            mod = field.modifier(context.object)
            key = _key(context, mod)
            report = measure(context, context.object)
            _snapshot = key, report
        except (KeyError, RuntimeError, ValueError, AttributeError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        if context.area:
            context.area.tag_redraw()
        return {'FINISHED'}


class VIEW3D_PT_knit_paint(Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'Knit'
    bl_label = "Stocking Studio"

    @classmethod
    def poll(cls, context):
        # Avoid scanning large scenes on each redraw. A project has a native knit node tree.
        return context.mode == 'OBJECT' and (knit_paint.supported(context) or
               any(g.bl_idname == 'GeometryNodeTree' and _node(g, 'GeometryNodeKnitSurfaceGeometry')
                   for g in bpy.data.node_groups))

    def draw(self, context):
        from . import knit_field as field
        mod = field.modifier(context.object)
        layout = self.layout
        layout.menu("VIEW3D_MT_knit_patches", text=context.object.name if mod else "选择布片",
                    icon='MESH_GRID')
        if not mod:
            return
        info = layout.box().column(align=True)
        for label, data, icon in zip(("皮肤", "纱线", "芯丝"), bindings(mod),
                                     ('OUTLINER_OB_MESH', 'MATERIAL', 'MATERIAL')):
            if data or label != "芯丝":
                info.label(text=label + "   " + (data.name if data else "未直接绑定"), icon=icon)

        group = mod.node_group
        items = group.interface.items_tree
        surface = _node(group, 'GeometryNodeKnitSurfaceGeometry')
        free = surface.inputs["Free Sheet"].default_value
        if not context.object.is_editable:
            layout.label(text="只读布片", icon='LOCKED')
            return
        if not all(k in items for k in (field.MAP, field.PREVIEW, field.LIMIT)) or (
                not free and field.APPLY not in items):
            layout.operator("object.knit_prepare", text="启用布片控制", icon='MODIFIER')
            return

        from .knit_workflow import draw_views
        draw_views(layout, mod)
        limit = field.control(mod, field.LIMIT)
        image = field.control(mod, field.MAP).value
        active = free or field.control(mod, field.APPLY).value
        layout.prop(limit, "value", text="拉伸上限 %", slider=True)
        if not free:
            layout.prop(field.control(mod, field.APPLY), "value", text="应用局部拉伸")
        if mod.node_warnings:
            layout.label(text=mod.node_warnings[0].message, icon='ERROR')
        if not active or not limit.value:
            layout.label(text="笔触已保留，局部拉伸未生效", icon='INFO')
        skin = _node(group, 'GeometryNodeKnitSkinBinding')
        if skin and not skin.inputs["Span U"].is_linked:
            layout.label(text="固定绑定范围，未联动布宽", icon='INFO')

        wm = context.window_manager
        brush = layout.column(align=True)
        brush.prop(wm, "knit_radius")
        brush.prop(wm, "knit_strength", slider=True)
        brush.label(text=f"笔心目标   {limit.value * wm.knit_strength:.2f}%   ·   默认横向")
        row = layout.row(align=True)
        row.operator("object.knit_paint", text="画强度", icon='BRUSH_DATA').mode = 'STRENGTH'
        row.operator("object.knit_paint", text="画方向", icon='ORIENTATION_LOCAL').mode = 'DIRECTION'
        row = layout.row(align=True)
        row.operator("object.knit_paint", text="擦方向").mode = 'ERASE'
        reset = row.row(align=True)
        reset.enabled = image is not None
        reset.operator("object.knit_reset", text="重置方向")
        hints = layout.column(align=True)
        hints.label(text="Enter 确认    Esc 取消    F12 渲染")
        if image:
            hints.label(text=image.name, icon='PACKAGE' if image.packed_file else 'IMAGE_DATA')
        else:
            hints.label(text="无绘制图 · 全强度横向", icon='IMAGE_DATA')

        box = layout.box()
        box.operator("object.knit_measure", text="检查拉伸", icon='DRIVER_DISTANCE')
        stats = result(context, mod)
        if stats:
            col = box.column(align=True)
            col.label(text=f"上次检查   ·   {stats['count']:,} 个引导点")
            row = col.row()
            for name in ("范围", "目标", "求解"):
                row.label(text=name)
            for label, prefix in (("中心", "center_"), ("平均", "")):
                row = col.row()
                row.label(text=label)
                for key in ("target", "actual"):
                    row.label(text=f"{stats[prefix+key]:.2f}%")
            col.label(text=f"平均绝对偏差   {stats['mae']:.2f} 个百分点")
            col.label(text=f"最大绝对偏差   {stats['maximum']:.2f} 个百分点")


classes = (
    OBJECT_OT_knit_select,
    VIEW3D_MT_knit_patches,
    OBJECT_OT_knit_reset,
    OBJECT_OT_knit_measure,
    VIEW3D_PT_knit_paint,
)
