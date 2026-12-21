# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Stocking Studio. Keep authored values on the modifier and read the weave solver on demand."""

import bpy
from bpy.props import StringProperty
from bpy.types import Menu, Operator, Panel

from . import weave_paint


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
    skin = _node(group, 'GeometryNodeWeaveSkinBinding')
    source = skin.inputs["Skin"].links if skin else ()
    body = _input(mod, source[0].from_node, "Object") if source else None
    yarn = _node(group, 'GeometryNodeYarnGeometry')
    return body, _input(mod, yarn, "Material"), _input(mod, yarn, "Core Material")


class OBJECT_OT_weave_select(Operator):
    bl_idname = "object.weave_select"
    bl_label = "选择机织布片"
    bl_description = "切换到布片所在场景并选中布片，保留各自的绘制数据"

    scene_name: StringProperty()
    object_name: StringProperty()

    def execute(self, context):
        from . import weave_field as field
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


class VIEW3D_MT_weave_patches(Menu):
    bl_label = "选择布片"

    def draw(self, context):
        from . import weave_field as field
        found = False
        for scene in [context.scene, *(s for s in bpy.data.scenes if s != context.scene)]:
            objects = [o for o in scene.objects if field.modifier(o)]
            if not objects:
                continue
            found = True
            self.layout.label(text=scene.name, icon='SCENE_DATA')
            for obj in sorted(objects, key=lambda o: o.name):
                active = obj == context.object and scene == context.scene
                op = self.layout.operator("object.weave_select", text=obj.name,
                                          icon='CHECKMARK' if active else 'MESH_GRID')
                op.scene_name, op.object_name = scene.name, obj.name
        if not found:
            self.layout.label(text="尚无 Weave Surface Geometry 布片")


class OBJECT_OT_weave_reset(Operator):
    bl_idname = "object.weave_reset"
    bl_label = "重置方向"
    bl_description = "仅将当前布片恢复为横向，保留强度、拉伸上限和其他布片"
    bl_options = {'UNDO'}

    @classmethod
    def poll(cls, context):
        return bool(weave_paint.supported(context) and context.object.is_editable)

    def execute(self, context):
        from . import weave_field as field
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
            from .weave_recipe import commit_paint
            commit_paint(context, obj, pixels)
        except (KeyError, ValueError, RuntimeError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


def measure(context, obj):
    """Evaluate only the surface guides on an ephemeral copy. Never rewire the artist's tree."""
    import numpy as np
    from . import weave_field as field
    mod = field.modifier(obj)
    if not mod or not mod.show_viewport:
        raise ValueError("请启用布片修改器的视口显示")
    if mod.node_warnings:
        raise ValueError(mod.node_warnings[0].message)
    probe = obj.copy()
    group = None
    try:
        group = mod.node_group.copy()
        surface = _node(group, 'GeometryNodeWeaveSurfaceGeometry')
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
            attr = mesh.attributes.get("weave_" + name)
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
    from . import weave_field as field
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


class OBJECT_OT_weave_measure(Operator):
    bl_idname = "object.weave_measure"
    bl_label = "检查拉伸"
    bl_description = "按当前机织引导点统计沿绘制方向的布面伸长，中心取最靠近 UV 中心的点"

    @classmethod
    def poll(cls, context):
        return bool(weave_paint.supported(context))

    def execute(self, context):
        global _snapshot
        from . import weave_field as field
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


class VIEW3D_PT_weave_paint(Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'Weave'
    bl_label = "日常制作   ·   Stocking Studio"

    @classmethod
    def poll(cls, context):
        # Avoid scanning large scenes on each redraw. A project has a native weave node tree.
        return context.mode == 'OBJECT' and (weave_paint.supported(context) or
               any(g.bl_idname == 'GeometryNodeTree' and _node(g, 'GeometryNodeWeaveSurfaceGeometry')
                   for g in bpy.data.node_groups))

    def draw(self, context):
        from . import weave_field as field
        mod = field.modifier(context.object)
        layout = self.layout
        layout.menu("VIEW3D_MT_weave_patches", text=context.object.name if mod else "选择布片",
                    icon='MESH_GRID')
        if not mod:
            return
        group = mod.node_group
        items = group.interface.items_tree
        surface = _node(group, 'GeometryNodeWeaveSurfaceGeometry')
        free = surface.inputs["Free Sheet"].default_value
        if not context.object.is_editable:
            layout.label(text="只读布片", icon='LOCKED')
            return
        if not all(k in items for k in (field.MAP, field.PREVIEW, field.LIMIT)) or (
                not free and field.APPLY not in items):
            layout.operator("object.weave_prepare", text="启用布片控制", icon='MODIFIER')
            return

        from .weave_workflow import draw_views
        draw_views(layout, mod)
        from . import weave_daily
        weave_daily.draw(layout, mod)
        limit = field.control(mod, field.LIMIT)
        image = field.control(mod, field.MAP).value
        active = free or field.control(mod, field.APPLY).value
        stretch = layout.box().column(align=True)
        if not free:
            stretch.prop(field.control(mod, field.APPLY), "value", text="局部拉伸")
        stretch.prop(limit, "value", text="拉伸上限 %", slider=True)
        if mod.node_warnings:
            layout.label(text=mod.node_warnings[0].message, icon='ERROR')
        if not active or not limit.value:
            layout.label(text="笔触已保留，局部拉伸未生效", icon='INFO')
        skin = _node(group, 'GeometryNodeWeaveSkinBinding')
        if skin and not skin.inputs["Span U"].is_linked:
            layout.label(text="固定绑定范围，未联动布宽", icon='INFO')

        wm = context.window_manager
        brush = stretch.row(align=True)
        brush.prop(wm, "weave_radius")
        brush.prop(wm, "weave_strength", slider=True)
        row = stretch.row(align=True)
        row.operator("object.weave_paint", text="画强度", icon='BRUSH_DATA').mode = 'STRENGTH'
        row.operator("object.weave_paint", text="画方向", icon='ORIENTATION_LOCAL').mode = 'DIRECTION'
        row = stretch.row(align=True)
        row.operator("object.weave_paint", text="擦方向").mode = 'ERASE'
        reset = row.row(align=True)
        reset.enabled = image is not None
        reset.operator("object.weave_reset", text="重置方向")
        stretch.label(text="Enter 确认    Esc 取消    F12 渲染")

        box = layout.box()
        box.operator("object.weave_measure", text="检查拉伸", icon='DRIVER_DISTANCE')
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
    OBJECT_OT_weave_select,
    VIEW3D_MT_weave_patches,
    OBJECT_OT_weave_reset,
    OBJECT_OT_weave_measure,
    VIEW3D_PT_weave_paint,
)
