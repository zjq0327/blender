/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>
#include <numbers>

#include "BKE_attribute.hh"
#include "BKE_curve_to_mesh.hh"
#include "BKE_curves.hh"
#include "BKE_mesh.hh"

#include "DNA_scene_types.h"

#include "DEG_depsgraph_query.hh"

#include "node_geo_curve_clearance.hh"
#include "node_geometry_util.hh"

namespace blender::nodes::node_geo_weave_geometry_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Float>("Warp Spacing (µm)"_ustr)
      .default_value(365.0f).min(0.001f)
      .description("Distance along U between adjacent warp yarns at rest");
  b.add_input<decl::Float>("Weft Spacing (µm)"_ustr)
      .default_value(365.0f).min(0.001f)
      .description("Distance along V between adjacent weft yarns at rest");
  b.add_input<decl::Float>("Crimp Height (µm)"_ustr)
      .default_value(67.0f).min(0.001f)
      .description("Offset from the sheet to either yarn center at each crossing");
  b.add_input<decl::Float>("Yarn Diameter (µm)"_ustr).default_value(120.0f).min(0.001f)
      .description("Circular preview tube diameter, independent of filament geometry");
  b.add_input<decl::Float>("Stretch"_ustr).subtype(PROP_PERCENTAGE)
      .default_value(0.0f).min(0.0f).max(30.0f)
      .description("Widen warp spacing along U without adding yarns");
  b.add_input<decl::Int>("Columns"_ustr).default_value(12).min(1).max(64)
      .description("Warp yarns running along V");
  b.add_input<decl::Int>("Rows"_ustr).default_value(12).min(1).max(64)
      .description("Weft yarns running along U");
  b.add_input<decl::Int>("Segments"_ustr).default_value(40).min(8).max(128)
      .description("Samples per interval on the longer grid dimension");
  b.add_input<decl::Int>("Sides"_ustr).default_value(12).min(8).max(128);
  b.add_input<decl::Bool>("Require Clear Preview"_ustr).default_value(true)
      .description("Require non-intersecting circular preview tubes before emitting guides");
  b.add_output<decl::Geometry>("Curve"_ustr)
      .description("Plain weave guides with yarn_id, weave_axis, crossing_id and s0_um");
  b.add_output<decl::Geometry>("Mesh"_ustr).description("Capped circular preview tubes");
  b.add_output<decl::Float>("Swatch Width (µm)"_ustr);
  b.add_output<decl::Float>("Swatch Height (µm)"_ustr);
  b.add_output<decl::Float>("Min Gap (µm)"_ustr);
  b.add_output<decl::Float>("Min Bend Radius (µm)"_ustr);
  b.add_output<decl::Float>("Fit U"_ustr).description("Worn width divided by relaxed width");
  b.add_output<decl::Float>("Fit V"_ustr).description("Worn height divided by relaxed height");
}

static Mesh *preview_mesh(const bke::CurvesGeometry &guide, const int sides, const float radius)
{
  bke::CurvesGeometry profile(sides, 1);
  profile.fill_curve_types(CURVE_TYPE_POLY);
  profile.cyclic_for_write()[0] = true;
  MutableSpan<float3> circle = profile.positions_for_write();
  for (const int i : circle.index_range()) {
    const float angle = 2.0f * std::numbers::pi_v<float> * float(i) / float(sides);
    circle[i] = radius * float3(std::cos(angle), std::sin(angle), 0);
  }
  return bke::curve_to_mesh_sweep(guide, profile, {}, true);
}

static void node_geo_exec(GeoNodeExecParams params)
{
  const double dx = params.extract_input<float>("Warp Spacing (µm)"_ustr);
  const double dy = params.extract_input<float>("Weft Spacing (µm)"_ustr);
  const double crimp = params.extract_input<float>("Crimp Height (µm)"_ustr);
  const double diameter = params.extract_input<float>("Yarn Diameter (µm)"_ustr);
  const double stretch = params.extract_input<float>("Stretch"_ustr) / 100.0;
  const int cols = params.extract_input<int>("Columns"_ustr);
  const int rows = params.extract_input<int>("Rows"_ustr);
  const int segments = params.extract_input<int>("Segments"_ustr);
  const int sides = params.extract_input<int>("Sides"_ustr);
  const bool require_clear = params.extract_input<bool>("Require Clear Preview"_ustr);
  const bool mesh = params.output_is_required("Mesh"_ustr);
  const bool check = require_clear || mesh || params.output_is_required("Min Gap (µm)"_ustr) ||
                     params.output_is_required("Min Bend Radius (µm)"_ustr);
  const auto fail = [&](const StringRef reason) {
    params.error_message_add(NodeWarningType::Error, reason);
    params.set_default_remaining_outputs();
  };
  if (!(dx > 0 && dy > 0 && crimp > 0 && stretch >= 0 && stretch <= 0.30) ||
      !std::isfinite(float(128 * (dx + dy + crimp))) ||
      (check && (!(diameter > 0) || !std::isfinite(diameter)))) {
    fail(TIP_("Use positive finite dimensions and 0 to 30 percent stretch"));
    return;
  }
  if (cols < 1 || cols > 64 || rows < 1 || rows > 64 || segments < 8 || segments > 128 ||
      (mesh && (sides < 8 || sides > 128))) {
    fail(TIP_("Check warp and weft counts, samples and preview sides"));
    return;
  }
  const int count = cols + rows;
  const int steps = segments * std::max(cols, rows);
  const int samples = steps + 1;
  if (mesh && int64_t(count) * samples * sides > 8388608) {
    fail(TIP_("Reduce swatch size or preview resolution"));
    return;
  }
  const Scene *scene = DEG_get_input_scene(params.depsgraph());
  const double unit = 1.0e6 * (scene->unit.system ? scene->unit.scale_length : 1.0f);
  const double width = dx * cols, height = dy * rows;
  const double fit = 1.0 + stretch;
  bke::CurvesGeometry guide(count * samples, count);
  guide.fill_curve_types(CURVE_TYPE_POLY);
  MutableSpan<int> offsets = guide.offsets_for_write();
  for (const int i : offsets.index_range()) {
    offsets[i] = i * samples;
  }
  MutableSpan<float3> points = guide.positions_for_write();
  auto attrs = guide.attributes_for_write();
  const auto domain = bke::AttrDomain::Point;
  auto arc = attrs.lookup_or_add_for_write_only_span<float>("s0_um", domain);
  auto id = attrs.lookup_or_add_for_write_only_span<int>("yarn_id", domain);
  auto axis = attrs.lookup_or_add_for_write_only_span<int>("weave_axis", domain);
  auto column = attrs.lookup_or_add_for_write_only_span<int>("column_id", domain);
  auto row = attrs.lookup_or_add_for_write_only_span<int>("row_id", domain);
  auto cross = attrs.lookup_or_add_for_write_only_span<int>("crossing_id", domain);
  auto uv = attrs.lookup_or_add_for_write_only_span<float2>("weave_uv", domain);
  auto rest_pos = attrs.lookup_or_add_for_write_only_span<float3>("weave_rest_position", domain);
  auto rest_uv = attrs.lookup_or_add_for_write_only_span<float2>("weave_rest_uv", domain);
  auto extension = attrs.lookup_or_add_for_write_only_span<float>("weave_extension", domain);
  extension.span.fill(float(stretch));
  /* One open path per yarn. At the center of cell (i,j) the two families have
   * opposite signed heights, alternating on both axes. At the edges z is zero.
   * Measure s0 on the original path, independent of final UV fit and pose. */
  for (const int yarn : guide.curves_range()) {
    const bool warp = yarn < cols;
    const int line = warp ? yarn : yarn - cols;
    double length = 0;
    double3 prev(0);
    for (const int k : IndexRange(samples)) {
      const int index = yarn * samples + k;
      const double t = double(k) / steps;
      const double u = warp ? (line + 0.5) / cols : t;
      const double v = warp ? t : (line + 0.5) / rows;
      const double phase = t * (warp ? rows : cols) + line;
      const double z = (warp ? crimp : -crimp) * std::sin(std::numbers::pi * phase);
      const double3 p((u - 0.5) * width, (v - 0.5) * height, z);
      if (k != 0) {
        length += math::distance(p, prev);
      }
      prev = p;
      const int x = std::min(int(u * cols), cols - 1);
      const int y = std::min(int(v * rows), rows - 1);
      points[index] = float3(double3(p.x * fit, p.y, p.z) / unit);
      rest_pos.span[index] = float3(p / unit);
      uv.span[index] = rest_uv.span[index] = float2(u, v);
      arc.span[index] = float(length);
      id.span[index] = yarn;
      axis.span[index] = int(warp);
      column.span[index] = x;
      row.span[index] = y;
      cross.span[index] = y * cols + x;
    }
  }
  arc.finish();
  id.finish();
  axis.finish();
  column.finish();
  row.finish();
  cross.finish();
  uv.finish();
  rest_pos.finish();
  rest_uv.finish();
  extension.finish();

  const float diameter_bu = float(diameter / unit);
  float gap = 0;
  curve_clearance::ClearanceReport report;
  if (check) {
    const Array<float> diameters(count, diameter_bu);
    std::string error;
    const auto contact = [](double d2, double limit, bool) { return d2 <= limit; };
    if (!curve_clearance::check(
            points, count, samples, diameters, gap, error, report, 1, false, contact)) {
      fail(error);
      return;
    }
  }
  params.set_output("Swatch Width (µm)"_ustr, float(width * fit));
  params.set_output("Swatch Height (µm)"_ustr, float(height));
  params.set_output("Fit U"_ustr, float(fit));
  params.set_output("Fit V"_ustr, 1.0f);
  params.set_output("Min Gap (µm)"_ustr, float(gap * unit));
  params.set_output("Min Bend Radius (µm)"_ustr,
                    std::isfinite(report.bend_radius) ? float(report.bend_radius * unit) : 0.0f);
  if (mesh) {
    params.set_output("Mesh"_ustr,
                      GeometrySet::from_mesh(preview_mesh(guide, sides, 0.5f * diameter_bu)));
  }
  if (params.output_is_required("Curve"_ustr)) {
    params.set_output("Curve"_ustr,
                      GeometrySet::from_curves(bke::curves_new_nomain(std::move(guide))));
  }
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeWeaveGeometry"_ustr);
  ntype.ui_name = "Weave Geometry";
  ntype.ui_description = "Generate interlaced warp and weft guides for a 1/1 plain weave";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_weave_geometry_cc
