# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Material-space weaving controls. No dependence on a viewport or an active area."""

import math

import bpy
import numpy as np
from mathutils.bvhtree import BVHTree

MAP = "Stretch Map"
PREVIEW = "Weave Canvas"
LIMIT = "布料拉伸 %"
APPLY = "应用局部拉伸"
REST = "weave_paint_reference"
SIZE = 512


def modifier(obj):
    if obj and obj.type == 'MESH':
        for mod in obj.modifiers:
            if mod.type == 'NODES' and mod.node_group:
                if any(n.bl_idname == 'GeometryNodeWeaveSurfaceGeometry' for n in mod.node_group.nodes):
                    return mod
    return None


def control(mod, name):
    item = mod.node_group.interface.items_tree[name]
    return getattr(mod.properties.inputs, item.identifier)


def prepare(obj, *, studio=False):
    """Expose the map per modifier. The light editing branch is never selected for renders."""
    mod = modifier(obj)
    if not mod or not obj.is_editable:
        raise ValueError("请选择可编辑的机织布片")
    original = mod.node_group
    items = original.interface.items_tree
    prepared = PREVIEW in items
    binds = [n for n in original.nodes if n.bl_idname == 'GeometryNodeWeaveSurfaceGeometry']
    if len(binds) != 1:
        raise ValueError("每个布片修改器需要一个 Weave Surface Geometry")
    bind = binds[0]
    if not bind.inputs["Surface"].is_linked or not bind.inputs["Curve"].is_linked:
        raise ValueError("请先连接机织曲线和控制袜壳")
    if prepared != (MAP in items) or (not prepared and bind.inputs[MAP].is_linked):
        raise ValueError("当前拉伸图已有自定义连接，请检查节点组")
    weave = bind.inputs["Curve"].links[0].from_node
    extra = []
    if studio:
        if weave.bl_idname != 'GeometryNodeWeaveGeometry':
            raise ValueError("需要由 Weave Geometry 直接提供机织曲线")
        if LIMIT not in items:
            extra.append((LIMIT, "Float", weave, "Stretch", weave.inputs["Stretch"].default_value))
        if APPLY not in items and not bind.inputs["Free Sheet"].default_value:
            extra.append((APPLY, "Bool", bind, "Apply Paint", True))
        if any(node.inputs[key].is_linked for _, _, node, key, _ in extra):
            raise ValueError("拉伸输入已有自定义连接，未改动节点组")
    if prepared and not extra:
        return
    if not any(n.type == 'GROUP_INPUT' for n in original.nodes) or not any(
            n.type == 'GROUP_OUTPUT' and n.is_active_output and n.inputs[0].is_linked
            for n in original.nodes):
        raise ValueError("需连接几何节点组输入和输出")
    group = original.copy()
    group.name = "Weave Paint  |  " + obj.name
    try:
        if not prepared:
            _add_canvas(group, bind.name)
        inputs = next(n for n in group.nodes if n.type == 'GROUP_INPUT')
        for name, kind, node, key, value in extra:
            item = group.interface.new_socket(name=name, in_out='INPUT', socket_type='NodeSocket'+kind)
            item.force_non_field = True
            if name == LIMIT:
                item.min_value, item.max_value = 0.0, 30.0
                item.description = "机织横向拉伸上限，局部目标为上限乘以强度"
            else:
                item.description = "关闭局部变形以对照统一拉伸，保留绘制数据"
            item.default_value = value
            group.links.new(inputs.outputs[name], group.nodes[node.name].inputs[key])
        old = {i.identifier: sock.value for i in items
               if i.item_type == 'SOCKET' and i.in_out == 'INPUT' and
               hasattr(sock := getattr(mod.properties.inputs, i.identifier, None), "value")}
        mod.node_group = group
        for key, value in old.items():
            getattr(mod.properties.inputs, key).value = value
        for name, _, _, _, value in extra:
            control(mod, name).value = value
        if not prepared:
            control(mod, MAP).value = bind.inputs[MAP].default_value
        obj.update_tag()
    except Exception:
        if mod.node_group == group:
            mod.node_group = original
            for key, value in old.items():
                getattr(mod.properties.inputs, key).value = value
        bpy.data.node_groups.remove(group)
        raise


def _add_canvas(group, bind_name):
    nodes = group.nodes
    bind = nodes[bind_name]
    link = group.links.new
    inputs = next(n for n in nodes if n.type == 'GROUP_INPUT')
    output = next(n for n in nodes if n.type == 'GROUP_OUTPUT' and n.is_active_output)
    original_result = output.inputs[0].links[0].from_socket
    surface = bind.inputs["Surface"].links[0].from_socket
    pose = bind.inputs["Pose"].links
    shell = pose[0].from_socket if pose else surface
    for name, kind in ((MAP, "Image"), (PREVIEW, "Bool")):
        item = group.interface.new_socket(name=name, in_out='INPUT', socket_type='NodeSocket'+kind)
        item.force_non_field = True
        item.hide_in_modifier = name == PREVIEW
    link(inputs.outputs[MAP], bind.inputs[MAP])

    def add(kind, name, x, y):
        n = nodes.new(kind)
        n.name = n.label = name
        n.location = (x, y)
        return n

    # Transfer the static vertex positions by index. The pose is allowed to deform or rotate.
    pos = add("GeometryNodeInputPosition", "Static position", 415, -1160)
    index = add("GeometryNodeInputIndex", "Shell index", 415, -1280)
    sample = add("GeometryNodeSampleIndex", "Reference by vertex", 650, -1140)
    sample.data_type = 'FLOAT_VECTOR'
    sample.domain = 'POINT'
    link(surface, sample.inputs['Geometry'])
    link(pos.outputs[0], sample.inputs['Value'])
    link(index.outputs[0], sample.inputs['Index'])
    store = add("GeometryNodeStoreNamedAttribute", "Editing shell", 900, -1120)
    store.domain = 'POINT'
    store.data_type = 'FLOAT_VECTOR'
    store.inputs["Name"].default_value = REST
    link(shell, store.inputs["Geometry"])
    link(sample.outputs['Value'], store.inputs["Value"])
    viewport = add("GeometryNodeIsViewport", "Viewport only", 948, -424)
    enabled = add("FunctionNodeBooleanMath", "Painting", 1200, -400)
    enabled.operation = 'AND'
    link(viewport.outputs[0], enabled.inputs[0])
    link(inputs.outputs[PREVIEW], enabled.inputs[1])
    switch = add("GeometryNodeSwitch", "Paint or render", 1650, 255)
    switch.input_type = 'GEOMETRY'
    link(enabled.outputs[0], switch.inputs[0])
    link(original_result, switch.inputs["False"])
    link(store.outputs[0], switch.inputs["True"])
    link(switch.outputs[0], output.inputs[0])
    output.location = (1900, 255)


def read_map(image):
    if image is None:
        pixels = np.empty((SIZE, SIZE, 4), 'f')
        pixels[:] = (1, 1, .5, 1)
        return pixels
    if not image.colorspace_settings.is_data:
        raise ValueError("Stretch Map requires Non-Color data")
    w, h = image.size
    if not w or not h or len(image.pixels) != w*h*4:
        raise ValueError("Expected a readable RGBA stretch map")
    pixels = np.empty(w*h*4, 'f')
    image.pixels.foreach_get(pixels)
    return pixels.reshape(h, w, 4)


def commit(obj, pixels):
    """Publish an immutable packed image. Never change another modifier's image in place."""
    mod = modifier(obj)
    h, w = pixels.shape[:2]
    image = bpy.data.images.new("Weave Field  |  " + obj.name, width=w, height=h,
                                alpha=True, float_buffer=True)
    image.colorspace_settings.name = 'Non-Color'
    image.alpha_mode = 'CHANNEL_PACKED'
    image.pixels.foreach_set(np.ascontiguousarray(pixels, dtype='f').ravel())
    image.update()
    image.pack()
    if not image.packed_file:
        raise ValueError("Cannot embed the control map")
    control(mod, MAP).value = image
    obj.update_tag()
    return image


def canvas(obj, enabled, context):
    mod = modifier(obj)
    control(mod, PREVIEW).value = enabled
    obj.update_tag()
    context.view_layer.update()


def array(data, key, n, dtype='f'):
    raw = np.empty(len(data)*n, dtype)
    data.foreach_get(key, raw)
    return raw.reshape(-1, n)


def normalize(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1e-15)


def jacobian(tris, uv):
    # Columns of the result are dP/du and dP/dv in the same ordered UV triangle.
    return ((tris[:, 1:] - tris[:, :1]).transpose(0, 2, 1) @
            np.linalg.inv((uv[:, 1:] - uv[:, :1]).transpose(0, 2, 1)))


def rasterize(uv, width, height):
    """Rasterize all UV triangles in batches. A seam may have two UVs for one 3D vertex."""
    p = uv * [width, height] - .5
    lo = np.maximum(0, np.ceil(p.min(axis=1))).astype('i')
    hi = np.minimum([width-1, height-1], np.floor(p.max(axis=1))).astype('i')
    size = np.maximum(hi - lo + 1, 0)
    end = np.cumsum(size[:, 0].astype('int64') * size[:, 1])
    start = np.r_[0, end[:-1]]
    face = np.full(width*height, -1, 'i')
    weights = np.empty((width*height, 2), 'f')
    inv = np.linalg.inv((p[:, 1:] - p[:, :1]).transpose(0, 2, 1))
    for offset in range(0, end[-1], 131072):
        k = np.arange(offset, min(offset+131072, end[-1]))
        f = np.searchsorted(end, k, side='right')
        k -= start[f]
        x = k % size[f, 0] + lo[f, 0]
        y = k // size[f, 0] + lo[f, 1]
        bc = np.einsum("nij,nj->ni", inv[f], np.column_stack((x, y))-p[f, 0])
        valid = (bc.min(axis=1) >= -1.e-7) & (bc.sum(axis=1) <= 1.0000001)
        ids = (y*width+x)[valid]
        face[ids] = f[valid]
        weights[ids] = bc[valid]
    ids = np.flatnonzero(face >= 0)
    return ids, face[ids], weights[ids]


class Shell:
    def __init__(self, xyz, ref, uv, width, height):
        self.xyz, self.uv = xyz, uv
        if not len(uv) or not np.isfinite(uv).all() or uv.min() < 0 or uv.max() > 1:
            raise ValueError("Use a single normalized UV sheet")
        if np.min(np.abs(np.linalg.det(uv[:, 1:] - uv[:, :1]))) < 1e-14:
            raise ValueError("Degenerate UV triangle")
        self.tree = BVHTree.FromPolygons(xyz.reshape(-1, 3).tolist(),
                                         np.arange(uv.size//2).reshape(-1, 3).tolist(),
                                         all_triangles=True)
        rest = jacobian(ref, uv)
        pose = jacobian(xyz, uv)
        u = normalize(rest[:, :, 0])
        v = normalize(rest[:, :, 1] - u * (u * rest[:, :, 1]).sum(1, keepdims=True))
        basis = np.stack((u, v), axis=1)
        self.to_rest = (basis @ rest) @ np.linalg.pinv(pose)
        self.to_world = np.linalg.pinv(self.to_rest)
        self.normal = normalize(np.cross(xyz[:, 1]-xyz[:, 0], xyz[:, 2]-xyz[:, 0]))
        self.ids, self.face, bc = rasterize(uv, width, height)
        b = np.column_stack((1-bc.sum(1), bc))
        self.points = np.einsum("ni,nij->nj", b, xyz[self.face])

    @classmethod
    def evaluated(cls, obj, context, pixels):
        mod = modifier(obj)
        bind = next(n for n in mod.node_group.nodes if n.bl_idname == 'GeometryNodeWeaveSurfaceGeometry')
        ev = obj.evaluated_get(context.evaluated_depsgraph_get())
        m = ev.data
        if REST not in m.attributes:
            raise ValueError("The viewport must show the editing shell")
        layer = m.uv_layers.get(bind.inputs["UV Map"].default_value)
        if not layer:
            raise ValueError("The selected UV map does not exist")
        m.calc_loop_triangles()
        idx = array(m.loop_triangles, 'vertices', 3, 'i')
        loops = array(m.loop_triangles, 'loops', 3, 'i')
        uv = array(layer.uv, 'vector', 2).astype('d')[loops]
        world = np.asarray(ev.matrix_world)
        xyz = array(m.vertices, 'co', 3) @ world[:3, :3].T + world[:3, 3]
        ref = array(m.attributes[REST].data, 'vector', 3).astype('d')
        return cls(xyz[idx], ref[idx], uv, pixels.shape[1], pixels.shape[0])


def axis_mix(old, target, amount):
    """Interpolate line axes in double-angle space. At a tie prefer the previous axis."""
    a = old * 2 - 1
    mixed = a + (target - a) * amount[:, None]
    tie = np.linalg.norm(mixed, axis=1) < 1.e-6
    mixed[tie] = a[tie]
    mixed[np.linalg.norm(mixed, axis=1) < 1.e-6] = (1, 0)
    return .5 + .5 * normalize(mixed)


class View:
    def __init__(self, shell, matrix, width, height):
        self.shell = shell
        self.matrix = np.asarray(matrix, dtype='d')
        self.inverse = np.linalg.inv(self.matrix)
        self.size = np.array((width, height))
        self.screen = self.project(shell.points)
        self.seen = np.full(len(shell.ids), -1, 'i1')
        self.span = np.linalg.norm(np.ptp(shell.xyz.reshape(-1, 3), axis=0)) * 2
        self.grid = None

    def project(self, xyz):
        p = xyz @ self.matrix[:, :3].T + self.matrix[:, 3]
        w = p[..., 3:4]
        return (.5 + .5 * p[..., :2] / np.where(w > 0, w, np.nan)) * self.size

    def unproject(self, xy, z):
        inv = self.inverse
        p = (2 * xy / self.size - 1) @ inv[:, :2].T + z * inv[:, 2] + inv[:, 3]
        return p[..., :3] / p[..., 3:4]

    def hit(self, xy):
        xy = np.asarray(xy)
        start = self.unproject(xy, -1)
        return self.shell.tree.ray_cast(start, self.unproject(xy, .5) - start)

    def candidates(self, xy, radius, other=None):
        # Work in screen space even at seams. Cache first-surface tests until the view changes.
        shell = self.shell
        # Use a capsule for directional strokes. The distance is the same in either order.
        if other is None:
            other = xy
        elif tuple(other) < tuple(xy):
            xy, other = other, xy
        x = self.screen[:, 0]
        sel = np.flatnonzero((x >= xy[0]-radius) & (x <= other[0]+radius))
        offset = self.screen[sel]-xy
        delta = other-xy
        if delta @ delta > 0:
            t = np.clip((offset @ delta)/(delta @ delta), 0, 1)
            offset -= t[:, None]*delta
        dist = np.linalg.norm(offset, axis=1)
        inside = dist < radius
        sel, dist = sel[inside], dist[inside]
        unknown = sel[self.seen[sel] == -1]
        if len(unknown):
            p = shell.points[unknown]
            near = self.unproject(self.screen[unknown], -1)
            delta = p-near
            direction = normalize(delta)
            depth = np.minimum(self.span, np.linalg.norm(delta, axis=1))
            start = p - direction*depth[:, None]
            cast = shell.tree.ray_cast
            for i, origin, ray, d in zip(unknown, start, direction, depth):
                _, _, f, t = cast(origin, ray)
                self.seen[i] = int(f == shell.face[i] or
                                   (t is not None and abs(t-d) < self.span*1.e-6))
        front = self.seen[sel] == 1
        return sel[front], 1-dist[front]/radius

    def axes(self, pixels, spacing=26):
        """Project the local axis back onto the visible pose. Both endpoints are equivalent."""
        if self.grid is None or self.grid[0] != spacing:
            centers, points, faces = [], [], []
            for y in range(spacing//2, self.size[1], spacing):
                for x in range(spacing//2, self.size[0], spacing):
                    p, _, f, _ = self.hit((x, y))
                    if f is not None:
                        centers.append((x, y))
                        points.append(tuple(p))
                        faces.append(f)
            if not faces:
                self.grid = (spacing, None)
                return np.empty((0, 2, 2))
            tris = self.shell.xyz[faces]
            uv = self.shell.uv[faces]
            weights = np.einsum("nij,nj->ni", np.linalg.pinv(
                (tris[:, 1:]-tris[:, :1]).transpose(0, 2, 1)), np.array(points)-tris[:, 0])
            tex = uv[:, 0] + np.einsum("ni,nij->nj", weights, uv[:, 1:]-uv[:, :1])
            limit = np.array(pixels.shape[1::-1])
            indices = np.clip((tex*limit).astype(int), 0, limit-1)
            self.grid = (spacing, (np.array(centers), np.array(points), faces, indices))
        if self.grid[1] is None:
            return np.empty((0, 2, 2))
        centers, xyz, faces, ids = self.grid[1]
        gb = pixels[ids[:, 1], ids[:, 0], 1:3] * 2 - 1
        angle = .5 * np.arctan2(gb[:, 1], gb[:, 0])
        d = np.column_stack((np.cos(angle), np.sin(angle)))
        t = np.einsum("nij,nj->ni", self.shell.to_world[faces], d)
        offset = normalize(self.project(xyz + t*.001)-centers) * spacing*.31
        return np.stack((centers-offset, centers+offset), axis=1)


class Painter:
    def __init__(self, shell, pixels):
        self.shell = shell
        self.pixels = pixels
        self.rgba = pixels.reshape(-1, 4)
        self.history = []
        self.cursor = 0
        self.before = None
        self.revision = 0

    def begin(self, view, xy, mode, radius, strength):
        self.end()
        self.view, self.mode = view, mode
        self.radius, self.strength = max(1, radius), np.clip(strength, 0, 1)
        self.before = self.rgba.copy()
        self.coverage = np.zeros(len(self.rgba), 'd')
        self.priority = np.full(len(self.rgba), np.inf)
        self.last = np.asarray(xy, dtype='d')
        self.anchor = view.hit(self.last)[0]
        if self.anchor is not None and mode != 'DIRECTION':
            self.dab(self.last, None)

    def move(self, xy):
        if self.before is None:
            return
        xy = np.asarray(xy, dtype='d')
        delta = xy-self.last
        length = np.linalg.norm(delta)
        if length < 2 and self.mode == 'DIRECTION':
            return
        steps = max(1, math.ceil(length/max(4, min(12, self.radius*.25))))
        for i in range(1, steps+1):
            pos = self.last + delta*(i/steps)
            hit = self.view.hit(pos)[0]
            if hit is not None:
                if self.mode != 'DIRECTION':
                    self.dab(pos, None)
                elif self.anchor is not None:
                    tangent = np.asarray(hit - self.anchor)
                    if np.linalg.norm(tangent) > 1.e-8:
                        self.dab(pos, tangent, self.last + delta*((i-1)/steps))
            self.anchor = hit
        self.last = xy

    def dab(self, xy, tangent, other=None):
        sel, amount = self.view.candidates(xy, self.radius, other)
        ids = self.shell.ids[sel]
        # Use the closest segment even in the solid inner part of the brush.
        # A deterministic tie break at shared endpoints makes reversing a stroke equivalent.
        rank = 0 if other is None else (xy[0]+other[0])*self.view.size[1]+xy[1]+other[1]
        use = (amount > self.coverage[ids] + 1.e-10) | (
            (abs(amount-self.coverage[ids]) < 1.e-10) & (rank < self.priority[ids]))
        if not use.any():
            return
        ids, amount = ids[use], amount[use]
        self.coverage[ids] = amount
        self.priority[ids] = rank
        amount = np.minimum(1, amount*4)
        if self.mode == 'STRENGTH':
            self.rgba[ids, 0] = self.before[ids, 0]*(1-amount) + self.strength*amount
        else:
            if self.mode == 'ERASE':
                target = np.array([1., 0.])
            else:
                frames = self.shell.to_rest[self.shell.face[sel[use]]]
                uv = frames @ tangent
                valid = np.linalg.norm(uv, axis=1) > 1.e-10
                ids, amount = ids[valid], amount[valid]
                x, y = normalize(uv[valid]).T
                target = np.column_stack((x*x-y*y, 2*x*y))
            self.rgba[ids, 1:3] = axis_mix(self.before[ids, 1:3], target, amount)
        self.revision += 1

    def end(self):
        if self.before is None:
            return
        ids = np.flatnonzero((self.before != self.rgba).any(axis=1))
        if len(ids):
            del self.history[self.cursor:]
            self.history.append((ids, self.before[ids], self.rgba[ids]))
            self.history = self.history[-32:]
            self.cursor = len(self.history)
        self.before = self.coverage = self.priority = None

    def reset_axes(self):
        self.end()
        self.before = self.rgba.copy()
        self.rgba[:, 1:3] = (1, .5)
        self.revision += 1
        self.end()

    def undo(self, redo=False):
        self.end()
        index = self.cursor if redo else self.cursor-1
        if 0 <= index < len(self.history):
            ids, old, new = self.history[index]
            self.rgba[ids] = new if redo else old
            self.cursor += 1 if redo else -1
            self.revision += 1
