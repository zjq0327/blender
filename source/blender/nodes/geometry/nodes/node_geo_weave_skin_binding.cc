/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>

#include "BKE_attribute.hh"
#include "BKE_mesh.hh"
#include "BKE_node_runtime.hh"

#include "DNA_scene_types.h"
#include "DEG_depsgraph_query.hh"

#include "node_geometry_util.hh"

namespace blender::nodes::node_geo_weave_skin_binding_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Geometry>("Shell"_ustr)
      .supported_type(GeometryComponent::Type::Mesh)
      .description("Reference surface with fixed skin vertex triplets and barycentric weights");
  b.add_input<decl::Geometry>("Skin"_ustr)
      .supported_type(GeometryComponent::Type::Mesh)
      .description("Evaluated skin in the same object space and vertex order as the reference");
  b.add_input<decl::Int>("Skin Vertices"_ustr).min(0).default_value(0);
  b.add_input<decl::Float>("Offset (µm)"_ustr).min(0).default_value(240.0f);
  b.add_input<decl::Int>("Grid Stride"_ustr).min(0).default_value(0)
      .description("Row-major vertices per row of a local patch. Zero binds the complete shell");
  b.add_input<decl::Float>("Span U"_ustr).min(0.01f).max(1.0f).default_value(1.0f);
  b.add_input<decl::Float>("Span V"_ustr).min(0.01f).max(1.0f).default_value(1.0f);
  b.add_output<decl::Geometry>("Surface"_ustr).description("Static worn patch for UV binding");
  b.add_output<decl::Geometry>("Pose"_ustr).description("Same material points on the animated skin");
}

/* The sampling lattice covers the maximum swatch size. Fit U and V select a centered
 * subregion of it without changing the control topology or the brush's UV range.
 * Symmetric filtering removes triangle-edge kinks at the scale of the yarn. */
static void sample_grid(const Span<double3> points,
                        const int stride,
                        const double2 span,
                        MutableSpan<float3> output)
{
  if (stride == 0) {
    for (const int i : points.index_range()) {
      output[i] = float3(points[i]);
    }
    return;
  }
  const int w = stride - 1;
  const int h = int(points.size() / stride) - 1;
  const auto row = [&](const int x, const int y) -> double3 {
    const int a = std::clamp(x, 0, w);
    const double3 p = points[y * stride + a];
    return a == x ? p : 2.0 * p - points[y * stride + 2 * a - x];
  };
  const auto point = [&](const int x, const int y) -> double3 {
    const int b = std::clamp(y, 0, h);
    const double3 p = row(x, b);
    return b == y ? p : 2.0 * p - row(x, 2 * b - y);
  };
  const auto basis = [](const double t) -> double4 {
    const double s = 1.0 - t;
    return double4(s*s*s, 4.0-6.0*t*t+3.0*t*t*t, 4.0-6.0*s*s+3.0*s*s*s, t*t*t) / 6.0;
  };
  for (const int i : points.index_range()) {
    const double u = 0.5 * w + span.x * (i % stride - 0.5 * w);
    const double v = 0.5 * h + span.y * (i / stride - 0.5 * h);
    const int x = std::clamp(int(u), 0, w - 1);
    const int y = std::clamp(int(v), 0, h - 1);
    const double4 a = basis(u - x);
    const double4 b = basis(v - y);
    double3 p(0.0);
    for (int j = 0; j < 4; j++) {
      for (int k = 0; k < 4; k++) {
        p += point(x + k - 1, y + j - 1) * (a[k] * b[j]);
      }
    }
    output[i] = float3(p);
  }
}

static void node_geo_exec(GeoNodeExecParams params)
{
  GeometrySet shell = params.extract_input<GeometrySet>("Shell"_ustr);
  const GeometrySet body = params.extract_input<GeometrySet>("Skin"_ustr);
  const int expected = params.extract_input<int>("Skin Vertices"_ustr);
  const int stride = params.extract_input<int>("Grid Stride"_ustr);
  const double2 span(params.extract_input<float>("Span U"_ustr),
                     params.extract_input<float>("Span V"_ustr));
  const Scene *scene = DEG_get_input_scene(params.depsgraph());
  const double gap = params.extract_input<float>("Offset (µm)"_ustr) /
                     (1.e6 * (scene->unit.system ? scene->unit.scale_length : 1.0f));
  const auto fail = [&](StringRef message) {
    params.error_message_add(NodeWarningType::Error, message);
    params.set_default_remaining_outputs();
  };
  const Mesh *rest = shell.get_mesh();
  const Mesh *skin = body.get_mesh();
  if (!rest || !skin || !rest->faces_num || !skin->faces_num ||
      (expected != 0 && skin->verts_num != expected)) {
    fail(TIP_("Bind the shell to the original skin with matching subdivision and vertex order"));
    return;
  }
  if ((stride != 0 && (stride < 3 || rest->verts_num % stride || rest->verts_num / stride < 3)) ||
      !(span.x > 0 && span.x <= 1 && span.y > 0 && span.y <= 1 && gap >= 0 && std::isfinite(gap))) {
    fail(TIP_("Invalid weave skin offset or patch sampling lattice"));
    return;
  }
  const auto attrs = rest->attributes();
  const auto domain = bke::AttrDomain::Point;
  const auto a = attrs.lookup<int>("weave_skin_a", domain);
  const auto b = attrs.lookup<int>("weave_skin_b", domain);
  const auto c = attrs.lookup<int>("weave_skin_c", domain);
  const auto weight = attrs.lookup<float3>("weave_skin_weights", domain);
  const auto initial_normal = attrs.lookup<float3>("weave_skin_normal", domain);
  if (!a || !b || !c || !weight || !initial_normal) {
    fail(TIP_("Missing material binding on the weave shell"));
    return;
  }
  const Span<float3> positions = skin->vert_positions();
  const Span<float3> normals = skin->vert_normals();
  Array<double3> base(rest->verts_num);
  Array<double3> current(rest->verts_num);
  for (const int i : base.index_range()) {
    const int3 index(a.varray[i], b.varray[i], c.varray[i]);
    const double3 t(weight.varray[i]);
    const double sum = t.x + t.y + t.z;
    if (!(sum > 0.999 && sum < 1.001 && t.x >= -1.e-5 && t.y >= -1.e-5 && t.z >= -1.e-5) ||
        !positions.index_range().contains(index.x) || !positions.index_range().contains(index.y) ||
        !positions.index_range().contains(index.z)) {
      fail(TIP_("Invalid skin triangle or barycentric weights. Rebind the weave shell"));
      return;
    }
    const auto interpolate = [&](const Span<float3> data) {
      return (double3(data[index.x]) * t.x + double3(data[index.y]) * t.y +
              double3(data[index.z]) * t.z) / sum;
    };
    const double3 n = math::normalize(interpolate(normals));
    const double3 n0 = math::normalize(double3(initial_normal.varray[i]));
    base[i] = double3(rest->vert_positions()[i]) + gap * n0;
    current[i] = interpolate(positions) + gap * n;
    if (!(math::length_squared(n) > 0 && math::length_squared(n0) > 0) ||
        !std::isfinite(math::length_squared(current[i]) + math::length_squared(base[i]))) {
      fail(TIP_("Degenerate weave skin binding"));
      return;
    }
  }
  shell.keep_only({GeometryComponent::Type::Mesh});
  GeometrySet pose = shell;
  Mesh *posed = pose.get_mesh_for_write();
  sample_grid(current, stride, span, posed->vert_positions_for_write());
  posed->tag_positions_changed();
  Mesh *reference = shell.get_mesh_for_write();
  sample_grid(base, stride, span, reference->vert_positions_for_write());
  reference->tag_positions_changed();
  params.set_output("Surface"_ustr, std::move(shell));
  params.set_output("Pose"_ustr, std::move(pose));
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeWeaveSkinBinding"_ustr);
  ntype.ui_name = "Weave Skin Binding";
  ntype.ui_description = "Follow a skinned character with fixed weave surface coordinates";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_weave_skin_binding_cc
