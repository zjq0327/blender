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

namespace blender::nodes::node_geo_knit_geometry_cc {

/* Existing single-stitch nodes have custom1 == 0 and no saved grid sockets.
 * New nodes start with a swatch. The socket values alone drive evaluation. */
static void node_init(bNodeTree * /*tree*/, bNode *node)
{
  node->custom1 = 2;
}

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Float>("Stitch Pitch (µm)"_ustr)
      .default_value(500.0f)
      .min(0.001f)
      .description("Relaxed distance between adjacent stitches along X");
  b.add_input<decl::Float>("Course Spacing (µm)"_ustr)
      .default_value(380.0f)
      .min(0.001f)
      .description("Relaxed row spacing along Y, including overlap between successive loops");
  b.add_input<decl::Float>("Yarn Diameter (µm)"_ustr)
      .default_value(66.0f)
      .min(0.001f)
      .description("Diameter of the preview tube only, independent of individual filaments");
  b.add_input<decl::Float>("Stretch"_ustr)
      .subtype(PROP_PERCENTAGE)
      .default_value(0.0f)
      .min(0.0f)
      .max(30.0f)
      .description("Increase in stitch pitch from rest, not the axial strain of the yarn");
  b.add_input<decl::Int>("Segments"_ustr).default_value(256).min(32).max(1024);
  b.add_input<decl::Int>("Sides"_ustr).default_value(32).min(8).max(128);
  const int initial_size = b.node_or_null() && b.node_or_null()->custom1 == 0 ? 1 : 4;
  b.add_input<decl::Int>("Columns"_ustr)
      .default_value(initial_size)
      .min(1)
      .max(64)
      .description("Number of stitches in each continuous course along X");
  b.add_input<decl::Int>("Rows"_ustr)
      .default_value(initial_size)
      .min(1)
      .max(64)
      .description("Number of intermeshing courses along Y");
  b.add_input<decl::Bool>("Require Clear Preview"_ustr)
      .default_value(true)
      .description(
          "Reject guides if their circular preview tubes touch. Disable to let downstream "
          "filaments determine clearance independently");
  b.add_input<decl::Float>("Loop Lobe Scale"_ustr)
      .default_value(1.0f)
      .min(0.85f)
      .max(1.15f)
      .description("Adjust lateral bend of the loop legs without changing the stitch pitch");
  b.add_output<decl::Geometry>("Curve"_ustr)
      .description("One continuous open spline per course, with s0_um measured from its start");
  b.add_output<decl::Geometry>("Mesh"_ustr)
      .description("Capped circular preview, use separately from the filament mesh");
  b.add_output<decl::Float>("Rest Length (µm)"_ustr).description("Yarn per relaxed stitch");
  b.add_output<decl::Float>("Current Length (µm)"_ustr).description("Yarn per deformed stitch");
  b.add_output<decl::Float>("Current Pitch (µm)"_ustr).description("Repeat distance along X");
  b.add_output<decl::Float>("Current Spacing (µm)"_ustr).description("Repeat distance along Y");
  b.add_output<decl::Float>("Loop Height (µm)"_ustr)
      .description("Centerline height from sinker to crown, excluding yarn thickness");
  b.add_output<decl::Float>("Course Length (µm)"_ustr)
      .description("Current arc length of one continuous row");
  b.add_output<decl::Float>("Swatch Width (µm)"_ustr)
      .description("Span between the two ends of one row, excluding the yarn radius");
  b.add_output<decl::Float>("Min Gap (µm)"_ustr)
      .description("Minimum 3D clearance between preview tubes, zero for one row");
  b.add_output<decl::Float>("Length Change (µm)"_ustr).description("Change in arc length per row");
  b.add_output<decl::Float>("Min Bend Radius (µm)"_ustr)
      .description("Smallest discrete circumradius on the sampled guide");
  b.add_output<decl::Int>("Problem Loop"_ustr).description("First unsafe loop, or -1");
  b.add_output<decl::Int>("Other Loop"_ustr).description("Second unsafe loop, or -1");
  b.add_output<decl::Float>("Fit U"_ustr)
      .description("Worn width divided by relaxed width, applied once to the control surface");
  b.add_output<decl::Float>("Fit V"_ustr)
      .description("Worn sheet height divided by relaxed height, including both outer crowns");
}

/* One period from the middle of one sinker arc to the next. Translation by the pitch
 * matches both position and tangent. Shape ratios reproduce the four-stitch preview:
 * (pitch, spacing, height) changes from (500, 380, 580) to (650, 350, 540) micrometers.
 * The second harmonic alternates depth between the legs and crown. */
struct Stitch {
  double pitch;
  double spacing;
  double height;
  double lobe;
  double depth;

  Stitch(const double pitch_um,
         const double spacing_um,
         const double stretch,
         const double lobe_scale)
  {
    const double t = stretch / 30.0;
    pitch = pitch_um * (1.0 + stretch / 100.0);
    spacing = spacing_um * (380.0 - 30.0 * t) / 380.0;
    height = spacing_um * (580.0 - 40.0 * t) / 380.0;
    lobe = pitch_um * (0.22 + 0.02 * t) * lobe_scale;
    depth = pitch_um * 0.15;
  }

  double3 position(const double u) const
  {
    const double a = 2.0 * std::numbers::pi * u;
    return double3(pitch * u + lobe * std::sin(2.0 * a),
                   0.5 * height * std::cos(a),
                   depth * std::cos(2.0 * a));
  }
};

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
  const float pitch = params.extract_input<float>("Stitch Pitch (µm)"_ustr);
  const float spacing = params.extract_input<float>("Course Spacing (µm)"_ustr);
  const float diameter = params.extract_input<float>("Yarn Diameter (µm)"_ustr);
  const float stretch = params.extract_input<float>("Stretch"_ustr);
  const int segments = params.extract_input<int>("Segments"_ustr);
  const int sides = params.extract_input<int>("Sides"_ustr);
  const int columns = params.extract_input<int>("Columns"_ustr);
  const int rows = params.extract_input<int>("Rows"_ustr);
  const bool need_mesh = params.output_is_required("Mesh"_ustr);
  const bool require_clear = params.extract_input<bool>("Require Clear Preview"_ustr);
  const float lobe_scale = params.extract_input<float>("Loop Lobe Scale"_ustr);
  const bool check_preview = require_clear || need_mesh ||
                             params.output_is_required("Min Gap (µm)"_ustr) ||
                             params.output_is_required("Min Bend Radius (µm)"_ustr) ||
                             params.output_is_required("Problem Loop"_ustr) ||
                             params.output_is_required("Other Loop"_ustr);
  const auto fail = [&](const StringRef message) {
    params.error_message_add(NodeWarningType::Error, message);
    params.set_default_remaining_outputs();
  };
  if (!(pitch > 0 && spacing > 0) || !std::isfinite(pitch + spacing) ||
      (check_preview && (!(diameter > 0) || !std::isfinite(diameter))) ||
      !(stretch >= 0 && stretch <= 30))
  {
    fail(TIP_("Use finite positive dimensions and a stretch between 0 and 30 percent"));
    return;
  }
  if (!(lobe_scale >= 0.85f && lobe_scale <= 1.15f)) {
    fail(TIP_("Use a loop lobe scale between 0.85 and 1.15"));
    return;
  }
  if (segments < 32 || segments > 1024 || (need_mesh && (sides < 8 || sides > 128))) {
    fail(TIP_("Choose 32 to 1024 segments and 8 to 128 sides"));
    return;
  }

  if (columns < 1 || rows < 1 || columns > 64 || rows > 64) {
    fail(TIP_("Choose 1 to 64 columns and rows"));
    return;
  }
  const int samples = columns * segments + 1;
  const int point_count = samples * rows;
  const bool respond = params.node().custom1 >= 2;
  if (point_count > 1048576 || (need_mesh && int64_t(point_count) * sides > 8388608)) {
    fail(TIP_("Reduce stitch count, segments per stitch or preview sides for this swatch"));
    return;
  }

  const Scene *scene = DEG_get_input_scene(params.depsgraph());
  const double um_per_bu = 1e6 * (scene->unit.system ? scene->unit.scale_length : 1.0f);
  const Stitch rest(pitch, spacing, 0, lobe_scale);
  const Stitch current(pitch, spacing, stretch, lobe_scale);
  /* Cache a single repeat. A stitch shares its last sample with the next one, so
   * no coincident edges, caps or reference-length resets occur inside a course. */
  Array<double3> repeat(segments + 1);
  Array<double3> relaxed(segments + 1);
  Array<double> rest_arc(segments + 1);
  double current_length = 0.0;
  double3 prev_rest;
  rest_arc[0] = 0.0;
  for (const int i : repeat.index_range()) {
    const double u = double(i) / segments - 0.5;
    const double3 p0 = rest.position(u);
    relaxed[i] = p0;
    repeat[i] = current.position(u);
    if (i > 0) {
      rest_arc[i] = rest_arc[i - 1] + math::distance(prev_rest, p0);
      current_length += math::distance(repeat[i - 1], repeat[i]);
    }
    prev_rest = p0;
  }
  const double rest_length = rest_arc.last();
  if (!std::isfinite(float(rest_length * columns)) ||
      !std::isfinite(float(current_length * columns)) ||
      !std::isfinite(float(current.spacing * rows)))
  {
    fail(TIP_("Stitch dimensions exceed the supported range"));
    return;
  }

  bke::CurvesGeometry guide(point_count, rows);
  guide.fill_curve_types(CURVE_TYPE_POLY);
  MutableSpan<int> offsets = guide.offsets_for_write();
  for (const int row : offsets.index_range()) {
    offsets[row] = row * samples;
  }
  MutableSpan<float3> points = guide.positions_for_write();
  auto attrs = guide.attributes_for_write();
  const auto domain = bke::AttrDomain::Point;
  auto reference = attrs.lookup_or_add_for_write_only_span<float>("s0_um", domain);
  auto yarn = attrs.lookup_or_add_for_write_only_span<int>("yarn_id", domain);
  auto course = attrs.lookup_or_add_for_write_only_span<int>("course_id", domain);
  auto column = attrs.lookup_or_add_for_write_only_span<int>("column_id", domain);
  auto loop = attrs.lookup_or_add_for_write_only_span<int>("loop_id", domain);
  /* The sheet covers the full repeat width and both outer loop crowns. Keep this
   * coordinate in material space, independent of the target triangles. */
  auto uv = attrs.lookup_or_add_for_write_only_span<float2>("knit_uv", domain);
  auto rest_pos = attrs.lookup_or_add_for_write_only_span<float3>("knit_rest_position", domain);
  auto rest_uv = attrs.lookup_or_add_for_write_only_span<float2>("knit_rest_uv", domain);
  const double sheet_height = (rows - 1) * current.spacing + current.height;
  const double rest_height = (rows - 1) * rest.spacing + rest.height;
  for (const int row : guide.curves_range()) {
    /* In phase across rows, the crown passes in front of the next row's legs
     * and the legs pass behind its sinkers. Do not flatten or stagger the Z wave. */
    const double y = (row - 0.5 * (rows - 1)) * current.spacing;
    for (const int i : IndexRange(samples)) {
      const int col = std::min(i / segments, columns - 1);
      const int local = i - col * segments;
      const int index = row * samples + i;
      const double x = (col - 0.5 * (columns - 1)) * current.pitch;
      const double3 p0 = relaxed[local] + double3((col - 0.5 * (columns - 1)) * rest.pitch,
                                                  (row - 0.5 * (rows - 1)) * rest.spacing,
                                                  0.0);
      rest_pos.span[index] = float3(p0 / um_per_bu);
      rest_uv.span[index] = float2(0.5 + p0.x / (columns * rest.pitch), 0.5 + p0.y / rest_height);
      points[index] = float3((repeat[local] + double3(x, y, 0.0)) / um_per_bu);
      uv.span[index] = float2(0.5 + (x + repeat[local].x) / (columns * current.pitch),
                              0.5 + (y + repeat[local].y) / sheet_height);
      reference.span[index] = float(col * rest_length + rest_arc[local]);
      yarn.span[index] = row;
      course.span[index] = row;
      column.span[index] = col;
      loop.span[index] = row * columns + col;
    }
  }
  reference.finish();
  yarn.finish();
  course.finish();
  column.finish();
  loop.finish();
  uv.finish();
  rest_pos.finish();
  rest_uv.finish();

  /* Material-space tags let Yarn Geometry update the bundle without scaling
   * the single filaments or applying another stretch. Keep legacy files intact. */
  if (respond) {
    auto extension = attrs.lookup_or_add_for_write_only_span<float>("knit_extension", domain);
    auto crown = attrs.lookup_or_add_for_write_only_span<float>("knit_crown", domain);
    extension.span.fill(stretch / 100.0f);
    for (const int i : points.index_range()) {
      const int local = (i % samples) % segments;
      const double a = 2.0 * std::numbers::pi * double(local) / segments;
      const double t = std::clamp((std::abs(std::cos(a)) - 0.60) / 0.40, 0.0, 1.0);
      crown.span[i] = float(t * t * (3.0 - 2.0 * t));
    }
    extension.finish();
    crown.finish();
  }

  const float diameter_bu = float(diameter / um_per_bu);
  float gap = 0.0f;
  std::string error;
  curve_clearance::ClearanceReport report;
  bool valid = true;
  if (check_preview) {
    /* The preview tube is a proxy. It can be larger than the yarn in the actual contact
     * direction. Never emit an unsafe preview, but allow a guide-only pipeline to proceed. */
    const Array<float> diameters(rows, diameter_bu);
    const auto preview_contact = [](const double distance_sq,
                                    const double contact_sq,
                                    const bool) { return distance_sq <= contact_sq; };
    valid = curve_clearance::check(
        points, rows, samples, diameters, gap, error, report, 1, false, preview_contact);
  }
  const auto loop_id = [&](const int i) {
    return i < 0 ? -1 : (i / samples) * columns + std::min((i % samples) / segments, columns - 1);
  };
  const int first = loop_id(report.first);
  const int second = loop_id(report.second);
  if (!valid) {
    std::string message = "Knit loop " + std::to_string(first);
    if (second >= 0) {
      message += " and loop " + std::to_string(second);
    }
    params.error_message_add(require_clear ? NodeWarningType::Error : NodeWarningType::Warning,
                             message + ": " + error);
  }
  params.set_output("Problem Loop"_ustr, first);
  params.set_output("Other Loop"_ustr, second);
  params.set_output("Min Bend Radius (µm)"_ustr,
                    std::isfinite(report.bend_radius) ? float(report.bend_radius * um_per_bu) :
                                                        0.0f);
  params.set_output("Length Change (µm)"_ustr, float((current_length - rest_length) * columns));
  params.set_output("Min Gap (µm)"_ustr, float(gap * um_per_bu));
  if (need_mesh) {
    params.set_output("Mesh"_ustr,
                      valid ?
                          GeometrySet::from_mesh(preview_mesh(guide, sides, 0.5f * diameter_bu)) :
                          GeometrySet());
  }
  if (params.output_is_required("Curve"_ustr)) {
    if (!valid && respond && require_clear) {
      params.set_default_remaining_outputs();
      return;
    }
    Curves *curves = bke::curves_new_nomain(std::move(guide));
    params.set_output("Curve"_ustr, GeometrySet::from_curves(curves));
  }
  params.set_output("Rest Length (µm)"_ustr, float(rest_length));
  params.set_output("Current Length (µm)"_ustr, float(current_length));
  params.set_output("Current Pitch (µm)"_ustr, float(current.pitch));
  params.set_output("Current Spacing (µm)"_ustr, float(current.spacing));
  params.set_output("Loop Height (µm)"_ustr, float(current.height));
  params.set_output("Course Length (µm)"_ustr, float(current_length * columns));
  params.set_output("Swatch Width (µm)"_ustr, float(current.pitch * columns));
  params.set_output("Fit U"_ustr, float(current.pitch / rest.pitch));
  params.set_output("Fit V"_ustr, float(sheet_height / rest_height));
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeKnitGeometry"_ustr);
  ntype.ui_name = "Knit Geometry";
  ntype.ui_description = "Generate continuous plain-knit courses as yarn guides and preview tubes";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.initfunc = node_init;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_knit_geometry_cc
