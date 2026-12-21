# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Stocking Studio controls for the native weave, yarn and filament nodes."""

import bpy
from bpy.props import (BoolProperty, EnumProperty, FloatProperty, FloatVectorProperty,
                       IntProperty, PointerProperty, StringProperty)
from bpy.types import Menu, Operator, Panel, PropertyGroup

from . import weave_paint


def mesh_poll(self, ob):
    return ob.type == 'MESH'


class WeaveStudioOptions(PropertyGroup):
    label: StringProperty(name="预设名称", default="我的七丝")
    scope: EnumProperty(name="层", items=(('all', "全部", ""), ('fiber', "单丝", ""),
                                        ('yarn', "纱线", ""), ('weave', "机织", "")))
    color: FloatVectorProperty(name="染色", subtype='COLOR', size=3, min=0, max=1, default=(.14, .135, .155))
    dye: FloatProperty(name="浓度", default=1., min=0., soft_max=4.)
    rough: FloatProperty(name="粗糙度", default=.17, min=0, max=1)
    ior: FloatProperty(name="折射率", default=1.5, min=1., soft_max=2.)
    deluster: FloatProperty(name="消光", default=0., min=0., max=1.)
    diameter: FloatProperty(name="尼龙直径 (µm)", default=16.31, min=.1)
    core: FloatProperty(name="芯径 (µm)", default=48.56, min=.1)
    gap: FloatProperty(name="间隙 (µm)", default=1.4, min=.001)
    wraps: FloatProperty(name="包覆圈 / 米", default=1200., min=.001)
    spread: FloatProperty(name="展宽", default=1.06, min=.001)
    reverse: BoolProperty(name="反向包覆", default=True)
    preserve: BoolProperty(name="芯丝等体积缩径", default=True)
    pitch: FloatProperty(name="经纱间距 (µm)", default=365., min=.1)
    spacing: FloatProperty(name="纬纱间距 (µm)", default=365., min=.1)
    body: PointerProperty(name="皮肤", type=bpy.types.Object, poll=mesh_poll)
    shell: PointerProperty(name="定位网格", type=bpy.types.Object, poll=mesh_poll)
    region: EnumProperty(name="定位", items=(('UV', "袜壳 UV 中心", "根据 UV 中心和局部织向定位"),
                                          ('GROUP', "指定顶点组", "以组内完整面片的 UV 中心定位"),
                                          ('BATCH', "多分区", "按顶点组前缀批量绑定"),
                                          ('SELECTED', "选中网格", "每个选中网格绑定一片"),
                                          ('CURSOR', "3D 游标", "以离游标最近的皮肤位置为中心")))
    uv: StringProperty(name="UV 图", description="留空使用当前活动 UV")
    group: StringProperty(name="顶点组")
    prefix: StringProperty(name="组名前缀", default="Weave.")
    columns: IntProperty(name="经纱根数", default=16, min=2, max=32)
    rows: IntProperty(name="纬纱根数", default=10, min=2, max=32)
    offset: FloatProperty(name="离肤距离 (µm)", default=280., min=0.)
    limit: FloatProperty(name="初始拉伸 %", default=15., min=0, max=30)


def register():
    bpy.types.Scene.weave_studio = PointerProperty(type=WeaveStudioOptions)


def unregister():
    del bpy.types.Scene.weave_studio


def parameters(options):
    from . import weave_recipe as r
    data = {key: getattr(options, key) for key in r.DEFAULT}
    data['color'] = list(data['color'])
    return r.checked(data)


def fill(options, data, scope='all'):
    from . import weave_recipe as r
    for key, value in r.layer(r.checked(data), scope).items():
        setattr(options, key, value)


def selected(context):
    from . import weave_field as field
    objects = [o for o in context.selected_objects if field.modifier(o)]
    if not objects:
        raise ValueError("请先选择要处理的布片")
    return objects


def auto_bind(context, opt):
    from . import weave_bind
    obj = opt.shell
    if opt.body is None or opt.body.name not in context.scene.objects:
        raise ValueError("请指定当前场景中的皮肤网格")
    if opt.region == 'CURSOR':
        regions = [(opt.body, None)]
    elif opt.region == 'SELECTED':
        regions = [(o, None) for o in context.selected_objects if o.type == 'MESH' and o != opt.body]
    elif obj is None or obj.name not in context.scene.objects:
        raise ValueError("请选择当前场景的定位网格")
    elif opt.region == 'GROUP':
        if opt.group not in obj.vertex_groups:
            raise ValueError("请选择有效顶点组")
        regions = [(obj, obj.vertex_groups[opt.group])]
    elif opt.region == 'BATCH':
        if not opt.prefix:
            raise ValueError("请输入分区顶点组前缀")
        regions = [(obj, group) for group in obj.vertex_groups if group.name.startswith(opt.prefix)]
    else:
        regions = [(obj, None)]
    patches = weave_bind.bind(context, opt.body, regions, parameters(opt), opt.columns, opt.rows,
                             opt.offset, opt.limit, opt.uv, opt.region == 'CURSOR')
    from . import weave_daily
    for patch in patches:
        weave_daily.read(patch)
    for item in context.selected_objects:
        item.select_set(False)
    for item in patches:
        item.select_set(True)
    context.view_layer.objects.active = patches[0]
    return patches


class OBJECT_OT_weave_workflow(Operator):
    bl_idname = 'object.weave_workflow'
    bl_label = "机织制作"
    bl_options = {'UNDO'}

    action: EnumProperty(items=tuple((key, label, "") for key, label in (
        ("ENABLE", "启用制作工具",), ("VIEW", "切换编辑预览"), ("CAPTURE", "从当前布片读取"),
        ("APPLY", "应用到布片"), ("MULTI", "应用到选中布片"), ("REBUILD", "批量重建"),
        ("SAVE", "保存预设"), ("LOAD", "载入预设"), ("BIND", "新建绑定布片"),
        ("RESET", "清除拉伸图"))))
    key: StringProperty()

    @classmethod
    def description(cls, context, properties):
        return {"VIEW": "只切换视口几何，F12 使用当前布片的渲染设置",
                "BIND": "在参考帧生成局部真实布片，保留原始定位网格",
                "RESET": "清除当前布片的强度和方向图，恢复全强度横向",
                "SAVE": "将编辑区全部参数作为新的独立预设保存在本文件",
                "LOAD": "载入所选层到编辑区，点击应用后才修改布片",
                "CAPTURE": "载入当前布片的三层参数，保留布片绘制图",
                "REBUILD": "重新生成选中布片的修改器并检查完整单丝",
                "MULTI": "将当前层应用到所有选中的布片，失败时整批回退",
                }.get(properties.action, "操作当前布片，不修改共用预设")

    @classmethod
    def poll(cls, context):
        return context.mode == 'OBJECT'

    def execute(self, context):
        from . import weave_field as field, weave_recipe as r
        opt = context.scene.weave_studio
        obj = context.object
        mod = field.modifier(obj)
        act = self.action
        try:
            if act == 'BIND':
                count = len(auto_bind(context, opt))
                self.report({'INFO'}, f"已绑定 {count} 个局部布片")
            elif act == 'LOAD':
                data = r.BUILTINS.get(self.key)
                if data is None:
                    data = r.load_recipe(bpy.data.texts[self.key])
                fill(opt, data, opt.scope)
            elif act == 'SAVE':
                doc = r.save_recipe(opt.label, parameters(opt))
                self.report({'INFO'}, doc.name)
            elif act in {'MULTI', 'REBUILD', 'APPLY'}:
                targets = [obj] if act == 'APPLY' else selected(context)
                count = r.rebuild(context, targets, None if act == 'REBUILD' else parameters(opt), opt.scope)
                if act != 'REBUILD':
                    from . import weave_daily
                    for target in targets:
                        if target.weave_daily.columns:
                            weave_daily.read(target)
                self.report({'INFO'}, f"已检查 {count} 个布片的完整单丝")
            elif mod is None or not obj.is_editable:
                raise ValueError("请选择可编辑的机织布片")
            elif act == 'CAPTURE':
                fill(opt, r.read_recipe(mod))
            elif act == 'ENABLE':
                r.enable(obj, context.scene)
                fill(opt, r.read_recipe(mod))
                from . import weave_daily
                weave_daily.read(obj)
            elif act == 'VIEW':
                r.set_view(mod, self.key)
            elif act == 'RESET':
                r.put(mod, field.MAP, None)
        except (ValueError, KeyError, RuntimeError, TypeError, AttributeError, IndexError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}



def button(layout, label, action, key="", **kwargs):
    op = layout.operator("object.weave_workflow", text=label, **kwargs)
    op.action, op.key = action, key


def draw_views(layout, mod):
    from . import weave_recipe as r
    if r.REFINE not in mod.node_group.interface.items_tree:
        button(layout, "启用预览和拟合", "ENABLE", icon='MODIFIER')
        return
    row = layout.row(align=True)
    mode = r.view(mod)
    for k, label in zip(r.VIEWS, ("袜壳", "纱线", "单丝")):
        button(row, label, "VIEW", k, depress=k == mode)


class VIEW3D_MT_weave_recipes(Menu):
    bl_label = "载入预设"

    def draw(self, context):
        from . import weave_recipe as r
        for key in r.BUILTINS:
            button(self.layout, key, 'LOAD', key, icon='MATERIAL')
        self.layout.separator()
        for doc in bpy.data.texts:
            if doc.name.startswith(r.PREFIX):
                button(self.layout, doc.name[len(r.PREFIX):], 'LOAD', doc.name, icon='TEXT')


class WeavePanel:
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = 'Weave'
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.mode == 'OBJECT' and context.object is not None and context.object.type == 'MESH'


class VIEW3D_PT_weave_recipes(WeavePanel, Panel):
    bl_label = "高级 · 单丝 / 纱线 / 机织"

    def draw(self, context):
        from . import weave_recipe as r
        opt = context.scene.weave_studio
        layout = self.layout
        layout.prop(opt, "scope", expand=True)
        row = layout.row(align=True)
        row.menu("VIEW3D_MT_weave_recipes", text="载入预设")
        sub = row.row(align=True)
        sub.enabled = weave_paint.supported(context)
        button(sub, "读取布片", "CAPTURE")
        for (scope, keys), title in zip(r.LAYERS.items(), ("单丝与染色", "七丝单包覆", "平纹机织")):
            if opt.scope in ('all', scope):
                box = layout.box().column(align=True)
                box.label(text=title)
                for k in keys:
                    box.prop(opt, k)
        row = layout.row(align=True)
        row.prop(opt, "label", text="")
        button(row, "保存预设", "SAVE")
        col = layout.column(align=True)
        col.enabled = weave_paint.supported(context)
        button(col, "应用所选层到当前布片", "APPLY", icon='CHECKMARK')
        button(col, "应用所选层到选中布片", "MULTI")


class VIEW3D_PT_weave_bind(WeavePanel, Panel):
    bl_label = "角色绑定与分区"

    def draw(self, context):
        opt = context.scene.weave_studio
        layout = self.layout
        layout.prop(opt, 'body')
        layout.prop(opt, 'region')
        if opt.region not in ('CURSOR', 'SELECTED'):
            layout.prop(opt, 'shell')
            if opt.shell:
                layout.prop_search(opt, 'uv', opt.shell.data, "uv_layers")
                if opt.region == 'GROUP':
                    layout.prop_search(opt, "group", opt.shell, "vertex_groups")
                elif opt.region == 'BATCH':
                    layout.prop(opt, 'prefix')
        elif opt.region == 'SELECTED':
            layout.prop(opt, 'uv')
        row = layout.row(align=True)
        row.prop(opt, 'columns')
        row.prop(opt, 'rows')
        layout.prop(opt, 'offset')
        layout.prop(opt, 'limit', slider=True)
        layout.label(text=f"参考帧 {context.scene.frame_current}   ·   使用编辑区参数")
        button(layout, "新建局部布片", "BIND", icon='ADD')
        layout.label(text="原网格保留，请检查重叠区域")


class VIEW3D_PT_weave_batch(WeavePanel, Panel):
    bl_label = "绘制图与批量重建"

    def draw(self, context):
        from . import weave_field as f
        layout = self.layout
        mod = f.modifier(context.object)
        if mod and f.MAP in mod.node_group.interface.items_tree:
            from . import weave_recipe as r
            if r.REFINE in mod.node_group.interface.items_tree:
                layout.prop(f.control(mod, r.REFINE), "value", text="拟合绘制方向的伸长")
            for label, data in zip(("皮肤", "纱线", "芯丝"), r.bindings(mod)):
                if data:
                    layout.label(text=label + "   " + data.name)
            layout.prop(f.control(mod, f.MAP), "value", text="绘制图")
            button(layout, "清除强度和方向", "RESET")
        button(layout, "重建并检查选中布片", "REBUILD", icon='FILE_REFRESH')
        layout.label(text="确认笔触后绘制图随工程保存")


classes = (WeaveStudioOptions, OBJECT_OT_weave_workflow, VIEW3D_MT_weave_recipes,
           VIEW3D_PT_weave_recipes, VIEW3D_PT_weave_bind, VIEW3D_PT_weave_batch)
