# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Bind local SCY regions to evaluated skin triangles in a reference pose."""

import bpy
import numpy as np
from mathutils import Matrix, Vector
from mathutils.bvhtree import BVHTree

from . import weave_field as f, weave_recipe as r


def normal(v):
    length = np.linalg.norm(v)
    if length < 1.e-12 or not np.isfinite(length):
        raise ValueError("无法确定织向，请检查法线和 UV")
    return v / length


def surface(context, obj, control=False):
    ev = obj.evaluated_get(context.evaluated_depsgraph_get())
    mesh = obj.data if control else ev.data
    mesh.calc_loop_triangles()
    world = np.array(ev.matrix_world)
    points = f.array(mesh.vertices, "co", 3).astype('d') @ world[:3, :3].T + world[:3, 3]
    normals = f.normalize(f.array(mesh.vertices, "normal", 3) @ np.linalg.inv(world[:3, :3]))
    faces = f.array(mesh.loop_triangles, 'vertices', 3, 'i')
    if not len(faces):
        raise ValueError(obj.name + " 没有可用三角面")
    return mesh, points, normals, faces


def marker(context, obj, uv_name, group, cursor):
    mesh, xyz, normals, tri = surface(context, obj, control=bool(f.modifier(obj)))
    uv = mesh.uv_layers.get(uv_name) if uv_name else mesh.uv_layers.active
    if not uv and not cursor:
        raise ValueError(obj.name + " 缺少所选 UV")
    if cursor:
        return np.asarray(context.scene.cursor.location), None
    indices = np.arange(len(tri))
    if group:
        mask = np.array([any(w.group == group.index and w.weight > 0 for w in v.groups)
                         for v in mesh.vertices])
        indices = indices[mask[tri].all(axis=1)]
        if not len(indices):
            raise ValueError(group.name + " 至少要包含一个完整三角形")
    loops = f.array(mesh.loop_triangles, "loops", 3, "i")[indices]
    tex = f.array(uv.uv, 'vector', 2).astype('d')[loops]
    faces = tri[indices]
    edges = tex[:, 1:] - tex[:, :1]
    valid = np.flatnonzero(np.abs(np.linalg.det(edges)) > 1.e-14)
    if not len(valid):
        raise ValueError("分区的 UV 退化")
    # Choose a real triangle near the region center. Never average positions across UV islands.
    center = (tex.max((0, 1)) + tex.min((0, 1))) * .5
    i = valid[np.argmin(np.linalg.norm(tex[valid].mean(1)-center, axis=1))]
    xyz = xyz[faces[i]]
    deriv = np.linalg.solve(edges[i], xyz[1:] - xyz[:1])
    weights = np.linalg.solve(edges[i].T, center-tex[i, 0])
    point = xyz[0] + weights @ (xyz[1:]-xyz[:1]) if (
        min(weights) >= 0 and sum(weights) <= 1) else xyz.mean(0)
    return point, deriv


class Skin:
    def __init__(self, context, obj, offset):
        _, self.xyz, self.normals, self.faces = surface(context, obj)
        self.unit = r.units(context.scene)
        self.offset = offset
        self.body = obj
        self.tree = BVHTree.FromPolygons(self.xyz, self.faces, all_triangles=True)
        self.outer = self.xyz + self.normals * (offset / self.unit)
        self.cage = BVHTree.FromPolygons(self.outer, self.faces, all_triangles=True)

    def grid(self, label, point, axes, columns, rows, data):
        hit, _, idx, distance = self.tree.find_nearest(point)
        if hit is None:
            raise ValueError("未命中所选皮肤")
        n = normal(self.normals[self.faces[idx]].mean(0))
        if axes is None:
            u = np.eye(3)[np.argmin(np.abs(n))]
        else:
            u = axes[0]
        u = normal(u - np.dot(u, n)*n)
        v = normal(np.cross(n, u))
        if axes is not None and np.dot(v, axes[1]) < 0:
            # A reversed U axis leaves the weave direction unchanged modulo 180°.
            u, v = -u, -v
        basis = np.column_stack((u, v, n))
        origin = np.asarray(hit) + n * (self.offset / self.unit)
        width = columns * data['pitch'] * 1.3
        height = rows * data['spacing']
        w, h = 2*columns+1, 2*rows+1
        st = np.stack(np.meshgrid(np.linspace(0, 1, w), np.linspace(0, 1, h)), -1).reshape(-1, 2)
        ids, weights = [], []
        depth = max(width, height) / self.unit
        for x, y in (st-.5) * [width/self.unit, height/self.unit]:
            at = origin + u*x + v*y
            # Nearest intersection on this normal, not the frontmost surface of another limb.
            hits = [self.cage.ray_cast(at, axis, depth) for axis in (n, -n)]
            good = [a for a in hits if a[0] is not None]
            if not good:
                raise ValueError(label + " 超出皮肤，请缩小布片或移动分区")
            pos, _, k, _ = min(good, key=lambda a: a[3])
            face = self.faces[k]
            if np.dot(self.normals[face].mean(0), n) < .4:
                raise ValueError(label + " 曲率过大或投到了皮肤背面")
            a, b, c = self.outer[face]
            i, j = np.linalg.lstsq(np.column_stack((b-a, c-a)), np.array(pos)-a, rcond=None)[0]
            weight = np.clip([1.-i-j, i, j], 0., 1.)
            ids.append(face)
            weights.append(weight/weight.sum())
        ids, weights = np.asarray(ids, 'i'), np.asarray(weights)
        coords = np.einsum("ni,nij->nj", weights, self.xyz[ids]-origin) @ basis
        normals = f.normalize(np.einsum("ni,nij->nj", weights, self.normals[ids]) @ basis)
        start = np.arange((h-1)*w).reshape(-1, w)[:, :-1].ravel()
        faces = np.array([start, start+1, start+w+1, start+w]).T
        grid = bpy.data.meshes.new(label)
        grid.from_pydata(coords.tolist(), [], faces.tolist())
        grid.update()
        grid.uv_layers.new(name="UVMap").uv.foreach_set("vector", np.ascontiguousarray(st[faces], 'f').ravel())
        for key, item in zip("abc", ids.T):
            grid.attributes.new("weave_skin_"+key, 'INT', 'POINT').data.foreach_set(
                "value", np.ascontiguousarray(item, 'i'))
        for key, item in (("weights", weights), ("normal", normals)):
            grid.attributes.new("weave_skin_"+key, 'FLOAT_VECTOR', 'POINT').data.foreach_set(
                "vector", np.ascontiguousarray(item, 'f').ravel())
        transform = Matrix(basis.tolist()).to_4x4()
        transform.translation = Vector(origin)
        return grid, transform, w


def refit(context, obj, data):
    """Regenerate a patch at the new yarn spacing in the original object frame."""
    if context.scene.frame_current != obj.get("weave_ref_frame", context.scene.frame_start):
        raise ValueError("请切换到绑定参考帧后再改经纱间距或纬纱间距")
    mod = f.modifier(obj)
    tree = mod.node_group
    weave = r._node(tree, "GeometryNodeWeaveGeometry")
    bind = r._node(tree, "GeometryNodeWeaveSkinBinding")
    if not bind or not bind.inputs["Span U"].is_linked or not bind.inputs["Span V"].is_linked:
        raise ValueError("请先建立可调尺寸的皮肤分区绑定")
    body = r.bindings(mod)[0]
    point, axes = marker(context, obj, "UVMap", None, False)
    skin = Skin(context, body, bind.inputs["Offset (µm)"].default_value)
    grid, matrix, stride = skin.grid(obj.name, point, axes, weave.inputs["Columns"].default_value,
                                     weave.inputs["Rows"].default_value, data)
    diff = obj.matrix_world.inverted() @ matrix
    grid.transform(diff)
    normals = grid.attributes["weave_skin_normal"].data
    vec = f.normalize(f.array(normals, "vector", 3) @ np.array(diff.to_3x3().inverted()))
    normals.foreach_set("vector", np.ascontiguousarray(vec, 'f').ravel())
    for mat in obj.data.materials:
        grid.materials.append(mat)
    bind.inputs["Grid Stride"].default_value = stride
    grid.update()
    return grid


def build_graph(context, obj, skin, stride, columns, rows, recipe, limit):
    group = bpy.data.node_groups.new(obj.name, 'GeometryNodeTree')
    group.is_modifier = True
    mod = obj.modifiers.new("Stocking Studio", 'NODES')
    mod.node_group = group
    for io in ("INPUT", "OUTPUT"):
        group.interface.new_socket(name="Geometry", in_out=io, socket_type='NodeSocketGeometry')
    link = group.links.new
    gi = r.add(group, "NodeGroupInput", "Group Input", -1360, 0)
    go = r.add(group, "NodeGroupOutput", "Group Output", 1760, 0)
    info = r.add(group, "GeometryNodeObjectInfo", "Skin", -1200, -280)
    info.transform_space = 'RELATIVE'
    info.inputs["Object"].default_value = skin.body
    bind = r.add(group, "GeometryNodeWeaveSkinBinding", "Weave Skin Binding", -340, -150)
    bind.inputs["Skin Vertices"].default_value = len(skin.xyz)
    bind.inputs["Grid Stride"].default_value = stride
    bind.inputs["Offset (µm)"].default_value = skin.offset
    link(gi.outputs[0], bind.inputs["Shell"])
    link(info.outputs["Geometry"], bind.inputs["Skin"])
    weave = r.add(group, "GeometryNodeWeaveGeometry", "Weave Geometry", -950, 530)
    for key, v in (("Columns", columns), ("Rows", rows), ("Segments", 40),
                   ("Stretch", limit), ("Require Clear Preview", False)):
        weave.inputs[key].default_value = v
    span = r.add(group, "ShaderNodeMath", "Fit width", -620, -130)
    span.operation = 'DIVIDE'
    span.inputs[1].default_value = 1.30
    link(weave.outputs["Fit U"], span.inputs[0])
    link(span.outputs[0], bind.inputs["Span U"])
    link(weave.outputs["Fit V"], bind.inputs["Span V"])
    surface = r.add(group, "GeometryNodeWeaveSurfaceGeometry", "Weave Surface Geometry", -50, 255)
    link(weave.outputs["Curve"], surface.inputs["Curve"])
    for key in ("Surface", "Pose"):
        link(bind.outputs[key], surface.inputs[key])
    yarn = r.add(group, "GeometryNodeYarnGeometry", "Yarn Geometry", 220, 240)
    yarn.mode = 'SCY'
    yarn.inputs["Use Material Diameter"].default_value = False
    yarn.inputs["Segments"].default_value = max(columns, rows) * 40
    yarn.inputs["Stretch"].default_value = 0.
    for index, key in enumerate(("Material", "Core Material")):
        mat = r.make_material(("Core · " if index else "7F · ")+obj.name, index == 1)
        obj.data.materials.append(mat)
        yarn.inputs[key].default_value = mat
    link(surface.outputs["Curve"], yarn.inputs["Curve"])
    filament = r.add(group, "GeometryNodeFilamentGeometry", "Filament Geometry", 920, 215)
    filament.inputs["Sides"].default_value = 12
    link(yarn.outputs["Curves"], filament.inputs["Curves"])
    link(filament.outputs["Mesh"], go.inputs[0])
    r.configure(mod, recipe, "all")
    r.enable(obj, context.scene)
    if not group.users:
        bpy.data.node_groups.remove(group)
    r.set_view(mod, "FULL")
    r.validate(context, obj)
    r.set_view(mod, "YARN")
    r.validate(context, obj)


def bind(context, body, regions, recipe, columns, rows, offset, limit, uv_name="", cursor=False):
    """Create a batch as one operation. Reject a bad region without keeping a partial batch."""
    if body is None or body.type != 'MESH' or not regions:
        raise ValueError("请选择皮肤和至少一个分区")
    r.checked(recipe)
    skin = Skin(context, body, offset)
    objects, pending = [], []
    try:
        for obj, group in regions:
            label = "SCY · " + (group.name if group else obj.name)
            point, axes = marker(context, obj, uv_name, group, cursor)
            grid, matrix, stride = skin.grid(label, point, axes, columns, rows, recipe)
            pending.append((obj, group, grid, matrix, stride))
        for src, group, grid, matrix, stride in pending:
            patch = bpy.data.objects.new(grid.name, grid)
            objects.append(patch)
            context.scene.collection.objects.link(patch)
            patch.matrix_world = matrix
            patch["weave_source"] = src
            patch["weave_region"] = group.name if group else ""
            patch["weave_ref_frame"] = context.scene.frame_current
            patch["weave_uv"] = uv_name
            patch["weave_ref_pitch"] = recipe['pitch']
            patch["weave_ref_spacing"] = recipe['spacing']
            build_graph(context, patch, skin, stride, columns, rows, recipe, limit)
    except Exception:
        groups = [m.node_group for obj in objects for m in obj.modifiers
                  if m.type == 'NODES' and m.node_group]
        materials = [mat for obj in objects for mat in obj.data.materials if mat]
        for obj in objects:
            bpy.data.objects.remove(obj, do_unlink=True)
        for tree in groups:
            if not tree.users:
                bpy.data.node_groups.remove(tree)
        for _, _, mesh, _, _ in pending:
            if not mesh.users:
                bpy.data.meshes.remove(mesh)
        for mat in materials:
            if not mat.users:
                bpy.data.materials.remove(mat)
        raise
    return objects
