# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""One Cycles curve per deformed yarn. Keep the 7F graph for editing and reference renders."""

import bpy
from bpy.props import EnumProperty, StringProperty
from bpy.types import Menu, Operator, Panel

from . import weave_recipe as r

MODE = "Thread F12"
RADIUS = "Thread Radius (µm)"
REFERENCE_RADIUS = 38.631744604316545
REFERENCE_ENVELOPE = 41.99
TAG = "weave_thread"
LABELS = {'BLACK': "黑丝", 'WHITE': "白丝", 'SKIN': "肤色"}
PARAMETERS = ("Dye Color", "Dye Strength", "Diameter (µm)", "IOR",
              "Longitudinal Roughness", "Azimuthal Roughness", "R0", "R1", "R2")
# These are effective thread coefficients fitted to SCY renders. Their transmittances
# are independent of the reference filament dyes, including for nominally black yarn.
PRESETS = {
    'BLACK': {
        "Dye Color": (0.9819084313590638, 0.9738741279516279, 0.9999000049998333, 1),
        "Dye Strength": 1,
        "Diameter (µm)": 16.31,
        "IOR": 1.5,
        "R0": (0.22689655938279632, -0.37893053557351897, 0.18946526778675948),
        "R1": 0.1532619988177086,
        "R2": (0.21935033291722034, 1.2186129606512242, -0.6775104038159896),
        "Longitudinal Roughness": (0.39010257533848935, 0.055, 0.055),
        "Azimuthal Roughness": (0.8286559845286231, 0.21303856812649202, 0.98),
    },
    'WHITE': {
        "Dye Color": (0.9999000049998333, 0.9999000049998333, 0.9999000049998333, 1),
        "Dye Strength": 1,
        "Diameter (µm)": 16.31,
        "IOR": 1.5,
        "R0": (0.2703682724798505, -0.4698756162763679, 0.3261935802979418),
        "R1": 0.3368902010491574,
        "R2": (0.10553847308417433, 0.5863248504676352, -1.1921714211259253),
        "Longitudinal Roughness": (0.34236853582011645, 0.055, 0.9333706065806712),
        "Azimuthal Roughness": (0.6326818182514983, 0.33217508806518464, 0.98),
    },
    'SKIN': {
        "Dye Color": (0.9998611207557263, 0.7410037761892172, 0.6340908310466358, 1),
        "Dye Strength": 0.72,
        "Diameter (µm)": 16.31,
        "IOR": 1.5,
        "R0": (-0.12355997123753096, 0.061749386928791894, 0.16608944423201052),
        "R1": 0.4364244314533835,
        "R2": (12.106505133083239, 1.1502677280251064, -0.036348170206592235),
        "Longitudinal Roughness": (0.3321093270426601, 0.055, 0.37576976422192493),
        "Azimuthal Roughness": (0.98, 0.3478163117398372, 0.8889787118552901),
    },
}


# Separate calibration on a woven swatch. Keep the three straight-yarn fits for comparison.
WHITE_WOVEN = {
    **PRESETS['WHITE'],
    "R0": (0.18302965071132635, -0.3180889870546558, 0.22082138750455166),
    "R1": 0.3216148258068999,
    "R2": (0.1737693534189628, 0.9653852967720155, -0.724062954512266),
}


def companion(patch):
    return next((o for o in patch.children if o.type == 'CURVES' and o.get(TAG)), None)


def mode(patch):
    mod = r.field.modifier(patch)
    if mod and MODE in mod.node_group.interface.items_tree and r.get(mod, MODE):
        return 'THREAD'
    return '7F'


def material(patch):
    obj = companion(patch)
    if obj is None or not obj.data.materials:
        raise ValueError("请先启用 Thread 纱线")
    return obj.data.materials[0]


def _shader(mat):
    nodes = [n for n in mat.node_tree.nodes if n.bl_idname == 'ShaderNodeBsdfThread' and not n.mute]
    if len(nodes) != 1:
        raise ValueError("材质需要一个启用的 Thread BSDF")
    return nodes[0]


def shader(patch):
    return _shader(material(patch))


def _assign(node, values):
    if any(node.inputs[name].is_linked for name in values):
        raise ValueError("预设会覆盖自定义输入连线，请直接编辑材质")
    for name, value in values.items():
        node.inputs[name].default_value = value


def make_material(label, preset='BLACK'):
    mat = bpy.data.materials.new(label)
    try:
        tree = mat.node_tree
        tree.nodes.clear()
        node = r.add(tree, 'ShaderNodeBsdfThread', "Thread BSDF", -320, 120)
        output = r.add(tree, 'ShaderNodeOutputMaterial', "Material Output", 80, 120)
        tree.links.new(node.outputs['BSDF'], output.inputs['Surface'])
        _assign(node, PRESETS[preset])
        return mat
    except Exception:
        bpy.data.materials.remove(mat)
        raise


def apply_preset(patch, key):
    if key == 'WHITE_WOVEN':
        values = WHITE_WOVEN
    elif key in PRESETS:
        values = PRESETS[key]
    else:
        src = _shader(bpy.data.materials[key])
        values = {k: src.inputs[k].default_value for k in PARAMETERS}
    _assign(shader(patch), values)


def curve_output(group, curve_socket, mat, radius_bu):
    """Use the same curve construction for the studio and standalone flat swatches."""
    link = group.links.new
    radius = r.add(group, 'GeometryNodeSetCurveRadius', 'Thread radius', 0, 150)
    link(curve_socket, radius.inputs['Curve'])
    if isinstance(radius_bu, bpy.types.NodeSocket):
        link(radius_bu, radius.inputs['Radius'])
    else:
        radius.inputs['Radius'].default_value = radius_bu
    assign = r.add(group, 'GeometryNodeSetMaterial', 'Thread material', 220, 150)
    link(radius.outputs['Curve'], assign.inputs['Geometry'])
    assign.inputs['Material'].default_value = mat
    return assign.outputs['Geometry']


def update_envelope(mod, scene):
    """Scale the volume-preserving core radii by the calibrated projected width."""
    group = mod.node_group
    yarn = r._node(group, 'GeometryNodeYarnGeometry')
    wrap = sum(r._input(mod, yarn, name) for name in ("Diameter (µm)", "Gap (µm)"))
    group.nodes["Thread envelope"].inputs[1].default_value = wrap / r.units(scene)


def _branch(group):
    # The SCY solver already resamples in s0_um and conserves core volume along each yarn.
    # Request its independent axis output. F12 skips both the wraps and their tube meshes.
    out = next(n for n in group.nodes if n.type == 'GROUP_OUTPUT' and n.is_active_output)
    original = out.inputs[0].links[0].from_socket
    yarn = r._node(group, 'GeometryNodeYarnGeometry')
    link = group.links.new
    opt = r.expose(group, MODE, False, True)
    radius = r.add(group, 'GeometryNodeInputRadius', 'SCY core radius', 1320, 1260)
    envelope = r.add(group, 'ShaderNodeMath', 'Thread envelope', 1540, 1260)
    envelope.operation = 'ADD'
    link(radius.outputs[0], envelope.inputs[0])
    axes = r.add(group, 'GeometryNodeSetCurveRadius', 'Thread axes', 1760, 1500)
    link(yarn.outputs['Thread Axes'], axes.inputs['Curve'])
    link(envelope.outputs[0], axes.inputs['Radius'])
    viewport = r.add(group, 'GeometryNodeSwitch', 'Thread editor', 2140, 350)
    viewport.input_type = 'GEOMETRY'
    link(group.nodes["Studio viewport"].outputs[0], viewport.inputs["Switch"])
    link(original, viewport.inputs["True"])
    join = r.add(group, 'GeometryNodeJoinGeometry', 'Thread guides', 2350, 350)
    link(viewport.outputs[0], join.inputs[0])
    link(axes.outputs['Curve'], join.inputs[0])
    switch = r.add(group, 'GeometryNodeSwitch', 'Thread or SCY', 2570, 350)
    switch.input_type = 'GEOMETRY'
    link(opt, switch.inputs['Switch'])
    link(original, switch.inputs['False'])
    link(join.outputs[0], switch.inputs['True'])
    link(switch.outputs[0], out.inputs[0])
    out.location = (2780, 350)


def _create(context, patch, recipe, allocated):
    def own(collection, block):
        allocated.append((collection, block))
        return block

    label = "Thread · " + patch.name
    key = min(PRESETS, key=lambda k: sum((a-b)**2 for a, b in
              zip(recipe["color"], r.BUILTINS[LABELS[k]]["color"])))
    mat = own(bpy.data.materials, make_material(label, key))
    hair = own(bpy.data.hair_curves, bpy.data.hair_curves.new(label))
    hair.materials.append(mat)
    group = own(bpy.data.node_groups, bpy.data.node_groups.new(label, 'GeometryNodeTree'))
    group.is_modifier = True
    group.interface.new_socket(name="Geometry", in_out='OUTPUT', socket_type='NodeSocketGeometry')
    radius = group.interface.new_socket(name=RADIUS, in_out='INPUT', socket_type='NodeSocketFloat')
    radius.force_non_field = True
    radius.min_value, radius.max_value = .01, 1000.
    radius.default_value = REFERENCE_RADIUS
    gi = r.add(group, 'NodeGroupInput', 'Group Input', -710, -230)
    scale = r.add(group, 'ShaderNodeMath', 'Thread width ratio', -480, -230)
    scale.operation = 'DIVIDE'
    scale.inputs[1].default_value = REFERENCE_ENVELOPE
    group.links.new(gi.outputs[RADIUS], scale.inputs[0])
    envelope = r.add(group, 'GeometryNodeInputRadius', 'SCY envelope', -480, -100)
    multiply = r.add(group, 'ShaderNodeMath', 'Effective radius', -250, -100)
    multiply.operation = 'MULTIPLY'
    group.links.new(envelope.outputs[0], multiply.inputs[0])
    group.links.new(scale.outputs[0], multiply.inputs[1])
    info = r.add(group, 'GeometryNodeObjectInfo', 'Weave patch', -480, 150)
    info.transform_space = 'RELATIVE'
    info.inputs['Object'].default_value = patch
    separate = r.add(group, 'GeometryNodeSeparateComponents', 'Deformed yarns', -250, 150)
    group.links.new(info.outputs['Geometry'], separate.inputs[0])
    output = r.add(group, 'NodeGroupOutput', 'Group Output', 450, 150)
    result = curve_output(group, separate.outputs['Curve'], mat, multiply.outputs[0])
    group.links.new(result, output.inputs[0])

    obj = own(bpy.data.objects, bpy.data.objects.new(label, hair))
    obj.parent = patch
    obj[TAG] = True
    obj.hide_render = True
    obj.modifiers.new("Weave Thread", 'NODES').node_group = group
    for collection in patch.users_collection:
        collection.objects.link(obj)
    # The patch provides the editing preview. The child only needs to be visible to F12.
    obj.hide_set(True, view_layer=context.view_layer)
    return obj


def set_mode(context, patch, mode):
    """Switch one editable Studio patch. Return its native Curves object in Thread mode."""
    from .weave_daily import current
    mod = r.field.modifier(patch)
    if (mode not in {'THREAD', '7F'} or not mod or not patch.is_editable or
            r.REFINE not in mod.node_group.interface.items_tree):
        raise ValueError("请选择启用制作工具的机织布片并指定 THREAD 或 7F")
    old = mod.node_group
    active = MODE in old.interface.items_tree and r.get(mod, MODE)
    enabled = mode == 'THREAD'
    if not enabled and not active:
        return None
    obj = companion(patch)
    saved, hidden, allocated = r.values(mod), patch.hide_render, []
    child_hidden = obj.hide_render if obj else False
    try:
        if MODE not in old.interface.items_tree:
            group = old.copy()
            allocated.append((bpy.data.node_groups, group))
            _branch(group)
            r.install(mod, group, saved)
            update_envelope(mod, context.scene)
        if enabled and obj is None:
            obj = _create(context, patch, r.read_recipe(mod), allocated)
        r.put(mod, MODE, enabled)
        if enabled:
            if not active:
                obj.hide_render = hidden
            patch.hide_render = True
        else:
            patch.hide_render = child_hidden
            if obj:
                obj.hide_render = True
        context.view_layer.update()
        if enabled:
            geo = obj.evaluated_get(context.evaluated_depsgraph_get()).data
            if len(geo.curves) != sum(current(mod)[:2]) or not len(geo.points):
                raise ValueError("Thread 曲线数与经纬纱数量不一致，请检查绑定及可见性")
            shader(patch)
            return obj
    except Exception:
        patch.hide_render = hidden
        if obj:
            obj.hide_render = child_hidden
        r.install(mod, old, saved)
        for collection, item in reversed(allocated):
            if isinstance(item, bpy.types.Object) or not item.users:
                collection.remove(item)
        raise


class OBJECT_OT_weave_thread(Operator):
    bl_idname = "object.weave_thread"
    bl_label = "机织渲染"
    bl_options = {'UNDO'}

    action: EnumProperty(items=(('7F', "逐丝", ""), ('THREAD', "整根纱线", ""),
                                ('LOAD', "应用预设", ""), ('SAVE', "保存预设", "")))
    key: StringProperty(name="名称", default="我的纱线", maxlen=48)

    @classmethod
    def description(cls, context, properties):
        if properties.action == 'LOAD' and properties.key == 'WHITE_WOVEN':
            return "在高密度、15% 拉伸的平纹白丝上重新标定三项强度，保留直纱的粗糙度与染色"
        return {'7F': "F12 渲染七根包覆单丝和氨纶芯，保留 Thread 材质",
                'THREAD': "F12 按整根纱线渲染，首次切换时匹配最接近的七丝染色预设",
                'LOAD': "立即应用独立的 Thread 散射参数，保留七丝染色、密度和拉伸",
                'SAVE': "将当前 Thread 材质另存为独立预设，保留在此工程中"}[properties.action]

    @classmethod
    def poll(cls, context):
        return (context.mode == 'OBJECT' and context.object and context.object.is_editable and
                r.field.modifier(context.object) is not None)

    def invoke(self, context, event):
        if self.action == 'SAVE':
            return context.window_manager.invoke_props_dialog(self, width=300, title="保存 Thread 材质")
        return self.execute(context)

    def draw(self, context):
        self.layout.prop(self, "key")

    def execute(self, context):
        patch = context.object
        try:
            if self.action == 'SAVE':
                if not self.key.strip() or self.key.strip() in (*PRESETS, 'WHITE_WOVEN'):
                    raise ValueError("请使用新的材质预设名称")
                if any(shader(patch).inputs[name].is_linked for name in PARAMETERS):
                    raise ValueError("只支持保存未连接外部节点的 Thread 参数")
                preset = material(patch).copy()
                preset.name = self.key.strip()
                preset["weave_thread_preset"] = True
                preset.use_fake_user = True
                self.report({'INFO'}, preset.name)
            elif self.action == 'LOAD':
                apply_preset(patch, self.key)
            else:
                set_mode(context, patch, self.action)
        except (ValueError, KeyError, RuntimeError, TypeError, AttributeError, IndexError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


def button(layout, label, action, key=None, **kwargs):
    op = layout.operator("object.weave_thread", text=label, **kwargs)
    op.action = action
    if key is not None:
        op.key = key


class VIEW3D_MT_weave_thread(Menu):
    bl_label = "Thread 材质预设"

    def draw(self, context):
        for mat in bpy.data.materials:
            if mat.get("weave_thread_preset"):
                button(self.layout, mat.name, 'LOAD', mat.name, icon='MATERIAL')
        self.layout.separator()
        button(self.layout, "保存当前材质", 'SAVE', icon='ADD')


def reference_matches(patch):
    """Density and stretch may change independently of the calibrated filament recipe."""
    recipe = r.read_recipe(r.field.modifier(patch))
    keys = (*r.YARN_SOCKETS, *r.FIBER_SOCKETS)
    for label in LABELS.values():
        target = r.BUILTINS[label]
        if all(abs(recipe[k] - target[k]) < 1e-4 for k in keys if k != "color"):
            if all(abs(a - b) < 1e-4 for a, b in zip(recipe["color"], target["color"])):
                return True
    return False


def draw_mode(layout, patch):
    active = mode(patch)
    row = layout.row(align=True)
    row.label(text="F12 渲染")
    button(row, "七丝 + 芯", '7F', depress=active == '7F')
    button(row, "Thread", 'THREAD', depress=active == 'THREAD')
    if active == 'THREAD':
        box = layout.box().column(align=True)
        row = box.row(align=True)
        for key, label in LABELS.items():
            button(row, label, 'LOAD', key)
        row.menu("VIEW3D_MT_weave_thread", text="", icon='PRESET')
        button(row, "", 'SAVE', icon='ADD')
        button(box, "白丝 · 平纹布片标定", 'LOAD', 'WHITE_WOVEN')
        try:
            node = shader(patch)
            radius = r.field.control(companion(patch).modifiers[0], RADIUS)
            box.prop(node.inputs["Dye Color"], "default_value", text="有效透射色")
            box.prop(node.inputs["Dye Strength"], "default_value", text="染色浓度")
            box.prop(radius, "value", text="参考半径 (µm)")
            box.label(text="材质即时生效，视口保留编辑预览")
            if not reference_matches(patch):
                box.label(text="七丝配方超出标定范围，请复核整纱参数", icon='INFO')
        except (ValueError, KeyError, AttributeError, IndexError):
            box.label(text="请重新启用 Thread 或检查材质", icon='ERROR')


class VIEW3D_PT_weave_thread(Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'Weave'
    bl_label = "高级 · Thread BSDF"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.mode == 'OBJECT' and mode(context.object) == 'THREAD'

    def draw(self, context):
        layout = self.layout
        try:
            node = shader(context.object)
        except (ValueError, AttributeError):
            layout.label(text="请检查 Thread 材质", icon='ERROR')
            return
        layout.label(text=material(context.object).name, icon='MATERIAL')
        layout.prop(node.inputs['Diameter (µm)'], 'default_value', text="单丝直径 (µm)")
        layout.prop(node.inputs['IOR'], 'default_value', text="折射率")
        for key, name in (("Longitudinal Roughness", "纵向粗糙度"), ("Azimuthal Roughness", "方位粗糙度"),
                          ("R0", "R0  ·  二次多项式"), ("R2", "R2  ·  有理函数")):
            col = layout.column(align=True)
            col.label(text=name)
            labels = ("R", "TT", "TRT") if "Roughness" in key else ("X", "Y", "Z")
            for i, label in enumerate(labels):
                col.prop(node.inputs[key], 'default_value', index=i, text=label)
            if key == "R0":
                layout.prop(node.inputs["R1"], 'default_value', text="R1  ·  前向散射")


classes = (OBJECT_OT_weave_thread, VIEW3D_MT_weave_thread, VIEW3D_PT_weave_thread)

