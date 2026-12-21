# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Stocking Studio graph operations. No area, editor, or scene-name dependencies."""

import json
import math

import bpy
from . import weave_field as field
from .weave_studio import _node, _input, bindings

REFINE = "引导点拟合"
SHELL = "仅显示袜壳"
LIGHT = "纱线预览"
VIEWS = ("SHELL", "YARN", "FULL")
LAYERS = {
    "fiber": ("color", "dye", "rough", "ior", "deluster", "diameter", "core"),
    "yarn": ("wraps", "gap", "spread", "reverse", "preserve"),
    "weave": ("pitch", "spacing"),
}
DEFAULT = dict(color=[.14, .135, .155], dye=1., rough=.17, ior=1.5, deluster=0.,
               diameter=16.31, core=48.56, gap=1.4, wraps=1200., spread=1.06,
               reverse=True, preserve=True, pitch=365., spacing=365.)
BUILTINS = {
    "黑丝": DEFAULT,
    "白丝": dict(DEFAULT, color=[.992]*3, deluster=.25),
    "肤色": dict(DEFAULT, color=[.78, .645, .58], dye=.72),
}
YARN_SOCKETS = {"diameter": "Diameter (µm)", "core": "Core Diameter (µm)", "gap": "Gap (µm)",
                "wraps": "Wraps per Meter", "spread": "Bundle Spread", "reverse": "Reverse Wrap",
                "preserve": "Preserve Core Volume"}
WEAVE_SOCKETS = {"pitch": "Warp Spacing (µm)", "spacing": "Weft Spacing (µm)"}
FIBER_SOCKETS = {"color": "Dye Color", "dye": "Dye Strength", "rough": "Roughness",
                 "ior": "IOR", "deluster": "Deluster"}
PREFIX = "Stocking Studio · "


def get(mod, key):
    return field.control(mod, key).value


def put(mod, key, value):
    field.control(mod, key).value = value
    mod.id_data.update_tag()


def values(mod):
    inputs = mod.properties.inputs
    return {i.identifier: getattr(inputs, i.identifier).value for i in mod.node_group.interface.items_tree
            if i.item_type == 'SOCKET' and i.in_out == 'INPUT' and
            hasattr(getattr(inputs, i.identifier, None), "value")}


def install(mod, group, saved):
    mod.node_group = group
    for key, value in saved.items():
        getattr(mod.properties.inputs, key).value = value
    mod.id_data.update_tag()


def view(mod):
    if SHELL not in mod.node_group.interface.items_tree:
        return "FULL"
    return "SHELL" if get(mod, SHELL) else ("YARN" if get(mod, LIGHT) else "FULL")


def set_view(mod, mode):
    if mode not in VIEWS:
        raise ValueError("未知的预览模式")
    put(mod, SHELL, mode == "SHELL")
    put(mod, LIGHT, mode == "YARN")


def add(group, kind, label, x, y):
    n = group.nodes.new(kind)
    n.name = n.label = label
    n.location = (x, y)
    n.select = False
    return n


def expose(group, name, default, hide=False):
    item = group.interface.new_socket(name=name, in_out='INPUT', socket_type='NodeSocketBool')
    item.force_non_field = True
    item.default_value = default
    item.hide_in_modifier = hide
    return next(n for n in group.nodes if n.type == 'GROUP_INPUT').outputs[name]


def units(scene):
    u = scene.unit_settings
    return 1.e6 * (u.scale_length if u.system != 'NONE' else 1.)


def update_proxy(mod, scene):
    group = mod.node_group
    yarn = _node(group, "GeometryNodeYarnGeometry")
    weave = _node(group, "GeometryNodeWeaveGeometry")
    dia = _input(mod, yarn, "Core Diameter (µm)") + 2 * (
        _input(mod, yarn, "Diameter (µm)") + _input(mod, yarn, "Gap (µm)"))
    group.nodes["Studio profile"].inputs["Radius"].default_value = .5 * dia / units(scene)
    group.nodes["Studio sample"].inputs["Count"].default_value = 16 * max(_input(mod, weave, "Columns"), _input(mod, weave, "Rows")) + 1
    group.nodes["Studio color"].inputs["Material"].default_value = bindings(mod)[1]
    from . import weave_thread
    if weave_thread.MODE in group.interface.items_tree:
        weave_thread.update_envelope(mod, scene)


def add_views(group):
    """Use lazy geometry switches so F12 never traces an editing proxy."""
    link = group.links.new
    surface = _node(group, 'GeometryNodeWeaveSurfaceGeometry')
    switch = group.nodes.get("Paint or render")
    if not switch or switch.type != 'SWITCH' or not switch.inputs["False"].is_linked:
        raise ValueError("找不到原生画布分支")
    if surface.inputs["Refine Paint"].is_linked:
        raise ValueError("拟合开关已有外部驱动")
    before = switch.inputs["False"].links[0].from_socket
    link(expose(group, REFINE, True), surface.inputs["Refine Paint"])
    shell = expose(group, SHELL, False, True)
    light = expose(group, LIGHT, True, True)
    viewport = add(group, "GeometryNodeIsViewport", "Studio viewport", 460, 1200)
    painting = switch.inputs["Switch"].links[0].from_socket
    show_shell = add(group, "FunctionNodeBooleanMath", "Studio shell", 1210, -430)
    show_shell.operation = 'OR'
    link(painting, show_shell.inputs[0])
    link(shell, show_shell.inputs[1])
    show_yarn = add(group, "GeometryNodeSwitch", "Studio guide tubes", 1440, 870)
    show_yarn.input_type = 'GEOMETRY'
    link(light, show_yarn.inputs["Switch"])
    link(before, show_yarn.inputs["False"])
    sample = add(group, "GeometryNodeResampleCurve", "Studio sample", 440, 870)
    sample.inputs["Mode"].default_value = 'Count'
    link(surface.outputs["Curve"], sample.inputs["Curve"])
    profile = add(group, "GeometryNodeCurvePrimitiveCircle", "Studio profile", 670, 615)
    profile.mode = 'RADIUS'
    profile.inputs["Resolution"].default_value = 6
    sweep = add(group, "GeometryNodeCurveToMesh", "Studio yarn", 900, 820)
    sweep.inputs["Fill Caps"].default_value = True
    link(sample.outputs["Curve"], sweep.inputs["Curve"])
    link(profile.outputs["Curve"], sweep.inputs["Profile Curve"])
    color = add(group, "GeometryNodeSetMaterial", "Studio color", 1140, 820)
    link(sweep.outputs["Mesh"], color.inputs["Geometry"])
    link(color.outputs["Geometry"], show_yarn.inputs["True"])
    link(show_shell.outputs[0], switch.inputs["Switch"])
    link(show_yarn.outputs["Output"], switch.inputs["False"])
    output = next(n for n in group.nodes if n.type == 'GROUP_OUTPUT' and n.is_active_output)
    render = add(group, "GeometryNodeSwitch", "Studio final", 1900, 350)
    render.input_type = 'GEOMETRY'
    link(viewport.outputs[0], render.inputs["Switch"])
    link(before, render.inputs["False"])
    link(switch.outputs["Output"], render.inputs["True"])
    link(render.outputs["Output"], output.inputs[0])
    output.location = 2150, 350


def enable(obj, scene):
    mod = field.modifier(obj)
    if not mod or not obj.is_editable:
        raise ValueError("请选择可编辑的机织布片")
    original = mod.node_group
    if REFINE in original.interface.items_tree:
        return mod
    yarn = _node(original, 'GeometryNodeYarnGeometry')
    if not yarn or yarn.mode != 'SCY':
        raise ValueError("请选用 Single Cover (7F) 的机织布片")
    saved, group, prepared = values(mod), None, None
    try:
        field.prepare(obj, studio=True)
        prepared = mod.node_group
        current = values(mod)
        group = prepared.copy()
        add_views(group)
        install(mod, group, current)
        update_proxy(mod, scene)
        put(mod, REFINE, True)
        set_view(mod, "YARN")
    except Exception:
        install(mod, original, saved)
        if group:
            bpy.data.node_groups.remove(group)
        raise
    finally:
        if prepared and prepared != original and not prepared.users:
            bpy.data.node_groups.remove(prepared)
    return mod


def filament(material):
    if material and material.node_tree:
        nodes = [n for n in material.node_tree.nodes if n.bl_idname == 'ShaderNodeBsdfFilament' and not n.mute]
        if len(nodes) == 1:
            return nodes[0]
    raise ValueError("每个材质应有一个启用的 Filament BSDF")


def make_material(label, core=False):
    mat = bpy.data.materials.new(label)
    mat.node_tree.nodes.clear()
    node = add(mat.node_tree, 'ShaderNodeBsdfFilament', "Filament BSDF", -320, 120)
    output = add(mat.node_tree, 'ShaderNodeOutputMaterial', "Material Output", 80, 120)
    mat.node_tree.links.new(node.outputs["BSDF"], output.inputs["Surface"])
    mat.node_tree.links.new(node.outputs["Volume"], output.inputs["Volume"])
    if core:
        node.inputs["Dye Color"].default_value = (.78, .78, .78, 1.)
        node.inputs["Roughness"].default_value = .04
        node.inputs["IOR"].default_value = 1.5
        node.diameter_um = DEFAULT["core"]
    return mat


def read_recipe(mod):
    group = mod.node_group
    yarn = _node(group, 'GeometryNodeYarnGeometry')
    weave = _node(group, 'GeometryNodeWeaveGeometry')
    _, outer, core = bindings(mod)
    fiber = filament(outer)
    data = {k: _input(mod, weave, s) for k, s in WEAVE_SOCKETS.items()}
    data.update({k: _input(mod, yarn, s) for k, s in YARN_SOCKETS.items()})
    data.update({k: _input(mod, fiber, s) for k, s in FIBER_SOCKETS.items()})
    if _input(mod, yarn, "Use Material Diameter"):
        data["diameter"] = fiber.diameter_um
    if any(v is None for v in data.values()):
        raise ValueError("不支持读取带自定义驱动的预设输入")
    data["color"] = list(data["color"][:3])
    return data


def layer(data, scope):
    return {k: data[k] for k in (DEFAULT if scope == "all" else LAYERS[scope])}


def checked(data):
    if not isinstance(data, dict) or set(data) != set(DEFAULT):
        raise ValueError("预设字段不完整")
    for k, v in data.items():
        if isinstance(DEFAULT[k], bool):
            if type(v) is not bool:
                raise ValueError(k)
        else:
            vals = v if k == 'color' else [v]
            if len(vals) != (3 if k == 'color' else 1) or not all(
                    type(x) in (int, float) and math.isfinite(x) and x >= 0 for x in vals):
                raise ValueError("无效的材质或几何参数 " + k)
    if (max(data["color"]) > 1 or data["rough"] > 1 or data["deluster"] > 1 or
            data["ior"] < 1 or min(data[k] for k in ("core", "diameter", "pitch", "spacing",
                                                      "gap", "spread", "wraps")) <= 0):
        raise ValueError("参数超出物理范围")
    return data


def save_recipe(label, data):
    label = label.strip()
    if not label or label in BUILTINS:
        raise ValueError("请使用新的预设名称")
    contents = json.dumps(dict(version=1, parameters=checked(data)), indent=2, allow_nan=False)
    doc = bpy.data.texts.new(PREFIX + label)
    doc.use_fake_user = True
    doc.write(contents)
    return doc


def load_recipe(doc):
    data = json.loads(doc.as_string())
    if not isinstance(data, dict) or data.get("version") != 1:
        raise ValueError("预设版本不匹配")
    return checked(data["parameters"])


def assign(mod, node, key, value):
    socket = node.inputs[key]
    if socket.is_linked:
        link = socket.links[0]
        if link.from_node.type != 'GROUP_INPUT':
            raise ValueError(key + " 已有自定义连线")
        put(mod, link.from_socket.name, value)
    else:
        socket.default_value = value


def configure(mod, data, scope):
    group = mod.node_group
    weave = _node(group, 'GeometryNodeWeaveGeometry')
    yarn = _node(group, 'GeometryNodeYarnGeometry')
    requested = layer(checked(data), scope)
    for k, socket in WEAVE_SOCKETS.items():
        if k in requested:
            assign(mod, weave, socket, data[k])
    for k, socket in YARN_SOCKETS.items():
        if k in requested:
            assign(mod, yarn, socket, data[k])
    if 'diameter' in requested:
        _, mat, core = bindings(mod)
        fiber = filament(mat)
        for k, socket in FIBER_SOCKETS.items():
            if fiber.inputs[socket].is_linked:
                raise ValueError(socket + " 已有自定义连线")
            fiber.inputs[socket].default_value = (*data[k], 1.) if k == 'color' else data[k]
        fiber.diameter_um = data["diameter"]
        filament(core).diameter_um = data["core"]
        mat.diffuse_color = (*[max(.012, x**2) for x in data['color']], 1.)


def validate(context, obj):
    obj.update_tag()
    context.view_layer.update()
    mod = field.modifier(obj)
    if not mod or not mod.show_viewport or obj.name not in context.view_layer.objects:
        raise ValueError(obj.name + " 请启用布片修改器并检查当前视图层")
    mesh = obj.evaluated_get(context.evaluated_depsgraph_get()).data
    warnings = [w.message for w in mod.node_warnings]
    if warnings or not len(mesh.vertices):
        raise ValueError(obj.name + " · " + (" / ".join(warnings) or "网格为空，请检查 UV 和绑定"))
    return len(mesh.vertices)


def commit_paint(context, obj, pixels):
    """Validate the complete yarn once at commit, keeping the previous packed image on failure."""
    mod = field.modifier(obj)
    if REFINE not in mod.node_group.interface.items_tree:
        return field.commit(obj, pixels)
    previous, mode, canvas = get(mod, field.MAP), view(mod), get(mod, field.PREVIEW)
    fresh = None
    try:
        fresh = field.commit(obj, pixels)
        put(mod, field.PREVIEW, False)
        set_view(mod, "FULL")
        validate(context, obj)
    except Exception:
        put(mod, field.MAP, previous)
        if fresh and not fresh.users:
            bpy.data.images.remove(fresh)
        raise
    finally:
        set_view(mod, mode)
        put(mod, field.PREVIEW, canvas)
        context.view_layer.update()
    return fresh


def rebuild(context, objects, data=None, scope='all', *, density=None):
    """Transactional copy-on-write. Exercise the full SCY branch before accepting the batch."""
    if density is not None and (len(objects) != 1 or scope != 'fiber'):
        raise ValueError("密度只适用于当前布片")
    state, allocated = [], []
    try:
        for obj in objects:
            mod = field.modifier(obj)
            if not mod or not obj.is_editable or REFINE not in mod.node_group.interface.items_tree:
                raise ValueError(obj.name + " 需要先启用制作工具")
            old, mesh, saved, mode = mod.node_group, obj.data, values(mod), view(mod)
            state.append((obj, old, mesh, saved, mode))
            group = old.copy()
            allocated.append((bpy.data.node_groups, group))
            install(mod, group, saved)
            if density is not None:
                from .weave_daily import set_grid
                set_grid(mod, density)
            if data is not None:
                if scope in ('all', 'weave'):
                    old_recipe = read_recipe(mod)
                    if any(abs(old_recipe[k] - data[k]) > .001 for k in WEAVE_SOCKETS):
                        if obj.get("weave_window"):
                            raise ValueError("此投影开口按原经纱间距和纬纱间距设置，请只应用单丝或纱线层")
                        from .weave_bind import refit
                        grid = refit(context, obj, data)
                        allocated.append((bpy.data.meshes, grid))
                        obj.data = grid
                if scope in ('all', 'fiber'):
                    if obj.data == mesh:
                        obj.data = mesh.copy()
                        allocated.append((bpy.data.meshes, obj.data))
                    fresh = obj.data
                    yarn = _node(group, 'GeometryNodeYarnGeometry')
                    for key, prior in zip(("Material", "Core Material"), bindings(mod)[1:]):
                        current = prior.copy()
                        allocated.append((bpy.data.materials, current))
                        assign(mod, yarn, key, current)
                        for i, mat in enumerate(fresh.materials):
                            if mat == prior:
                                fresh.materials[i] = current
                configure(mod, data, scope)
            update_proxy(mod, context.scene)
            put(mod, field.PREVIEW, False)
            set_view(mod, "FULL")
            validate(context, obj)
            set_view(mod, mode)
            put(mod, field.PREVIEW, saved[group.interface.items_tree[field.PREVIEW].identifier])
            validate(context, obj)
    except Exception:
        for obj, group, mesh, saved, mode in reversed(state):
            obj.data = mesh
            install(field.modifier(obj), group, saved)
        # Clear warnings and cached geometry left by the rejected dependency graph.
        context.view_layer.update()
        for collection, item in allocated:
            if not item.users:
                collection.remove(item)
        raise
    return len(state)
