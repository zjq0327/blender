# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Per-patch look editing. The paint image and live stretch stay on the modifier."""

import math
import bpy
from bpy.props import (BoolProperty, EnumProperty, FloatProperty, FloatVectorProperty, IntProperty,
                       PointerProperty, StringProperty)
from bpy.types import Menu, Operator, PropertyGroup

from . import knit_recipe as r

LOOK = ("color", "dye", "rough", "deluster")
LEVELS = {"LOW": .75, "MID": .875, "HIGH": 1.125}
LABELS = {"LOW": "低", "MID": "中", "HIGH": "高"}
# The tighter pitch needs more lateral separation at inter-row crossings.
HIGH_LOBE = 1.09
HIGH_ROW_SCALE = 1.075
LOBE_SOCKET = "Loop Lobe Scale"
# The first row spans a complete loop. Each additional row adds one course.
EXTRA = 580 / 380 - 1


def mark_edited(opt, context):
    opt.edited = True


class KnitDailyOptions(PropertyGroup):
    columns: IntProperty(default=0)
    rows: IntProperty()
    pitch: FloatProperty()
    spacing: FloatProperty()
    original_lobe: FloatProperty(default=1.)
    applied: StringProperty(default="HIGH")
    edited: BoolProperty(default=False)
    density: EnumProperty(name="编织密度", default="HIGH", items=tuple(
        (key, LABELS[key], "保持绑定区域，调整针数和行数" if key != "HIGH" else "加密线圈并调整侧弯，保持布片范围和丝径")
        for key in LEVELS))
    color: FloatVectorProperty(name="染色", subtype='COLOR', size=3, min=0, max=1, update=mark_edited)
    dye: FloatProperty(name="染色浓度", min=0., soft_max=4., update=mark_edited)
    rough: FloatProperty(name="粗糙度", min=0., max=1., update=mark_edited)
    deluster: FloatProperty(name="消光", min=0., max=1., update=mark_edited)


def register():
    bpy.types.Object.knit_daily = PointerProperty(type=KnitDailyOptions)


def unregister():
    del bpy.types.Object.knit_daily


def grid(opt, level):
    # Always use the original dimensions, even after a save/reopen or repeated edits.
    scale = LEVELS[level]
    cols = max(1, round(opt.columns * scale))
    # Limit course compression on short patches during bending. Always round
    # from the stored rest grid so that edits and reloads cannot compound.
    row_scale = HIGH_ROW_SCALE if level == 'HIGH' else scale
    rows = max(1, round((opt.rows + EXTRA) * row_scale - EXTRA))
    return cols, rows, opt.pitch * opt.columns / cols, opt.spacing * (opt.rows + EXTRA) / (rows + EXTRA)


def reference(opt):
    return opt.columns, opt.rows, opt.pitch, opt.spacing


def current(mod):
    node = r._node(mod.node_group, "GeometryNodeKnitGeometry")
    values = tuple(r._input(mod, node, k) for k in ("Columns", "Rows", *r.KNIT_SOCKETS.values()))
    if any(v is None or v <= 0 for v in values):
        raise ValueError("请检查布片的针织输入")
    return values


def matches(a, b):
    return all(math.isclose(x, y, rel_tol=1.e-6) for x, y in zip(a, b))


def set_grid(mod, values):
    cols = values[0]
    knit = r._node(mod.node_group, "GeometryNodeKnitGeometry")
    yarn = r._node(mod.node_group, "GeometryNodeYarnGeometry")
    segments = r._input(mod, knit, "Segments")
    if not segments or segments * cols > 16384:
        raise ValueError("纱线采样数超出范围")
    for key, value in zip(("Columns", "Rows", *r.KNIT_SOCKETS.values()), values):
        r.assign(mod, knit, key, value)
    r.assign(mod, yarn, "Segments", segments * cols)
    opt = mod.id_data.knit_daily
    if opt.columns:
        high = matches(values, grid(opt, 'HIGH')) and not matches(values, reference(opt))
        bend = HIGH_LOBE if values[1] > opt.rows else 1.065
        lobe = opt.original_lobe * (bend if high else 1.)
        if not .85 <= lobe <= 1.15:
            raise ValueError("线圈侧弯超出范围，请检查原始布片")
        r.assign(mod, knit, LOBE_SOCKET, lobe)
    if not matches(current(mod), values) or r._input(mod, yarn, "Segments") != segments * cols:
        raise ValueError("密度超出了此布片的节点范围")


def read(obj):
    mod, opt = r.field.modifier(obj), obj.knit_daily
    data, live = r.read_recipe(mod), current(mod)
    if not opt.columns or not matches(live, grid(opt, opt.applied)):
        knit = r._node(mod.node_group, "GeometryNodeKnitGeometry")
        opt.original_lobe = r._input(mod, knit, LOBE_SOCKET)
        opt.columns, opt.rows, opt.pitch, opt.spacing = live
        opt.applied = "HIGH"
    opt.density = opt.applied
    for key in LOOK:
        setattr(opt, key, data[key])
    opt.edited = False


def staged(opt, mod):
    # A v0.8.4 patch at HIGH still contains the original layout until explicit Apply.
    live = current(mod)
    if not opt.columns or not (matches(live, grid(opt, opt.applied)) or matches(live, reference(opt))):
        raise ValueError("布片尺寸已变更，请先读取布片")
    data = r.read_recipe(mod)
    changes = dict(color=list(opt.color), dye=opt.dye, rough=opt.rough, deluster=opt.deluster)
    layout = grid(opt, opt.density)
    if matches(layout, reference(opt)):
        raise ValueError("布片针数太少，请扩大布片或选用原始密度")
    return r.checked(dict(data, **changes)), layout, any(changes[k] != data[k] for k in LOOK)


class OBJECT_OT_knit_daily(Operator):
    bl_idname = 'object.knit_daily'
    bl_label = "日常制作"
    bl_options = {'UNDO'}

    action: EnumProperty(items=(('READ', "读取布片", ""), ('LOAD', "选择外观", ""),
                                ('SAVE', "保存预设", ""), ('APPLY', "应用外观与密度", "")))
    key: StringProperty(name="名称", default="我的外观", maxlen=36)

    @classmethod
    def poll(cls, context):
        return bool(context.mode == 'OBJECT' and context.object and context.object.is_editable)

    @classmethod
    def description(cls, context, properties):
        return {"READ": "从当前布片重新读取外观和密度，撤回尚未应用的修改",
                "LOAD": "载入外观。内置颜色保留当前密度，自定义日常预设同时恢复密度",
                "APPLY": "应用到当前布片，保留绘制图和拉伸。完整单丝检查失败时还原",
                "SAVE": "在此文件中保存当前外观与密度，不含局部笔触"}[properties.action]

    def invoke(self, context, event):
        if self.action == 'SAVE':
            return context.window_manager.invoke_props_dialog(self, width=300, title="保存日常预设")
        return self.execute(context)

    def draw(self, context):
        self.layout.prop(self, "key")

    def execute(self, context):
        obj = context.object
        opt, mod = obj.knit_daily, r.field.modifier(obj)
        try:
            if not mod or r.REFINE not in mod.node_group.interface.items_tree:
                raise ValueError("请先启用布片控制")
            if self.action == 'READ':
                read(obj)
            elif self.action == 'LOAD':
                data = r.BUILTINS.get(self.key)
                if data is None:
                    doc = bpy.data.texts[self.key]
                    data = r.load_recipe(doc)
                    opt.density = doc.get("knit_density", opt.density)
                for key in LOOK:
                    setattr(opt, key, data[key])
            else:
                data, layout, changed = staged(opt, mod)
                if self.action == 'SAVE':
                    doc = r.save_recipe(self.key, dict(data, pitch=layout[2], spacing=layout[3]))
                    doc["knit_density"] = opt.density
                    self.report({'INFO'}, doc.name)
                else:
                    density = layout if not matches(current(mod), layout) else None
                    if density is not None or changed:
                        r.rebuild(context, [obj], data if changed else None, 'fiber', density=density)
                    else:
                        # Changes to stretch alone can still make the full yarn invalid.
                        preview = r.view(mod)
                        try:
                            r.set_view(mod, "FULL")
                            r.validate(context, obj)
                        finally:
                            r.set_view(mod, preview)
                            context.view_layer.update()
                    opt.applied = opt.density
                    opt.edited = False
                    self.report({'INFO'}, f"已检查完整单丝 · {layout[0]} 列 × {layout[1]} 行")
        except (ValueError, KeyError, RuntimeError, TypeError, AttributeError, IndexError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


def button(row, title, action, key=None, **args):
    op = row.operator("object.knit_daily", text=title, **args)
    op.action = action
    if key is not None:
        op.key = key


class VIEW3D_MT_knit_daily(Menu):
    bl_label = "我的预设"

    def draw(self, context):
        for doc in bpy.data.texts:
            if doc.name.startswith(r.PREFIX):
                button(self.layout, doc.name[len(r.PREFIX):], 'LOAD', doc.name, icon='MATERIAL')
        self.layout.separator()
        button(self.layout, "保存当前预设", 'SAVE', icon='ADD')


def draw(layout, mod):
    if r.REFINE not in mod.node_group.interface.items_tree:
        return
    opt = mod.id_data.knit_daily
    if not opt.columns:
        button(layout, "读取当前布片的外观与密度", 'READ', icon='EYEDROPPER')
        return
    box = layout.box().column(align=True)
    row = box.row(align=True)
    for label in r.BUILTINS:
        button(row, label, 'LOAD', label)
    row.menu("VIEW3D_MT_knit_daily", text="", icon='PRESET')
    button(row, "", 'SAVE', icon='ADD')
    row = box.row()
    row.label(text="染色")
    row.prop(opt, "color", text="")
    box.prop(opt, "dye", slider=True)
    box.prop(opt, "rough", slider=True)
    box.prop(opt, "deluster", slider=True)
    box.separator(factor=.5)
    cols, rows, _, _ = grid(opt, opt.density)
    row = box.row()
    row.label(text="编织密度")
    row.label(text=f"{cols} 列 × {rows} 行")
    box.row(align=True).prop(opt, "density", expand=True)
    try:
        live = current(mod)
    except ValueError:
        live = None
    if live is None:
        box.label(text="请检查针织输入", icon='ERROR')
    elif matches(live, reference(opt)):
        box.label(text=f"待应用    ·    原始 {opt.columns} 列 × {opt.rows} 行", icon='INFO')
    elif opt.density != opt.applied or opt.edited:
        box.label(text=f"待应用    ·    当前为{LABELS[opt.applied]}密度", icon='INFO')
    row = box.row(align=True)
    row.scale_y = 1.15
    button(row, "应用外观与密度", 'APPLY', icon='CHECKMARK')
    button(row, "重读布片", 'READ', icon='FILE_REFRESH')


classes = (KnitDailyOptions, OBJECT_OT_knit_daily, VIEW3D_MT_knit_daily)
