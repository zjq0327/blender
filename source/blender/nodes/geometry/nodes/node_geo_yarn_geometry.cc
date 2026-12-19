/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

#include "BKE_attribute.hh"
#include "BKE_curve_to_mesh.hh"
#include "BKE_curves.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node_runtime.hh"

#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "DEG_depsgraph_query.hh"

#include "NOD_rna_define.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "node_geo_yarn_geometry_clearance.hh"
#include "node_geo_yarn_geometry_paths.hh"
#include "node_geometry_util.hh"

namespace blender::nodes::node_geo_yarn_geometry_cc {

enum YarnMode : int { ByGap, ByWidth, Covered, SingleCovered };

static void node_layout(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "mode", UI_ITEM_NONE, "", ICON_NONE);
}

enum Packing : int { Compact, Random, Realistic };

static const EnumPropertyItem packing_items[] = {
    {Compact, "COMPACT", 0, N_("Compact"), N_("Hexagonal shells around a central filament")},
    {Random, "RANDOM", 0, N_("Random"), N_("Seeded random section with minimum separation")},
    {Realistic, "REALISTIC", 0, N_("Realistic"), N_("Procedural variation along the yarn axis")},
    {0, nullptr, 0, nullptr, nullptr},
};

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  const bool scy = node && node->custom1 == SingleCovered;
  const bool covered = scy || (node && node->custom1 == Covered);
  const bool by_width = node && node->custom1 == ByWidth;
  b.add_input<decl::Geometry>("Curve"_ustr)
      .only_realized_data()
      .supported_type(GeometryComponent::Type::Curve)
      .description(
          "One open guide with optional reference, twist and cross-section point attributes");
  b.add_input<decl::Material>("Material"_ustr)
      .description("Material of the ordinary filaments or outer wraps");
  b.add_input<decl::Menu>("Packing"_ustr)
      .static_items(packing_items)
      .default_value(Compact)
      .available(!covered);
  b.add_input<decl::Int>("Filament Count"_ustr)
      .default_value(7)
      .min(1)
      .max(37)
      .description("Total number of filaments including the core, if present")
      .available(!scy);
  b.add_input<decl::Bool>("Use Material Diameter"_ustr)
      .default_value(true)
      .description("Read Diameter from the Filament BSDF when a material is supplied");
  b.add_input<decl::Float>("Diameter (µm)"_ustr)
      .default_value(20.0f)
      .min(0.001f)
      .description("Physical diameter when not reading a Filament BSDF");
  b.add_input<decl::Float>("Gap (µm)"_ustr)
      .default_value(3.0f)
      .min(0.001f)
      .description("Nominal section gap. The 3D clearance can be smaller after twisting")
      .available(!by_width);
  b.add_input<decl::Float>("Turns"_ustr)
      .default_value(0.0f)
      .description("Total signed turns unless the guide provides twist_turns_per_mm")
      .available(!covered);
  b.add_input<decl::Float>("Phase"_ustr).subtype(PROP_ANGLE).default_value(0.0f);
  b.add_input<decl::Int>("Seed"_ustr).default_value(73).available(!covered);
  b.add_input<decl::Float>("Length (µm)"_ustr)
      .default_value(200.0f)
      .min(0.001f)
      .description("Reference length of the axis or core when no guide is connected");
  b.add_input<decl::Float>("Bend"_ustr)
      .subtype(PROP_ANGLE)
      .default_value(0.0f)
      .min(-float(M_PI))
      .max(float(M_PI))
      .description("Arc angle when no guide is connected");
  b.add_input<decl::Int>("Segments"_ustr).default_value(96).min(2).max(1024);
  b.add_input<decl::Int>("Sides"_ustr).default_value(96).min(8).max(512);
  b.add_input<decl::Float>("Stretch"_ustr)
      .subtype(PROP_PERCENTAGE)
      .default_value(0.0f)
      .min(-99.9f)
      .max(1000.0f)
      .description("Axial elongation in percent. Leave at zero on a deformed guide with s0_um");
  b.add_input<decl::Int>("Yarn ID"_ustr)
      .default_value(0)
      .description("Stable bundle identifier unless provided by the guide");
  b.add_input<decl::Float>("Target Width (µm)"_ustr)
      .default_value(66.0f)
      .min(0.001f)
      .description("Solve for spacing at each section while preserving filament diameters")
      .available(by_width);
  b.add_input<decl::Float>("Flattening"_ustr)
      .default_value(1.0f)
      .min(0.001f)
      .description("Multiply the original width-to-thickness ratio without resizing filaments")
      .available(!covered);
  b.add_input<decl::Float>("Flattening Angle"_ustr)
      .subtype(PROP_ANGLE)
      .description("Orientation of the width axis. Compression acts perpendicular to it")
      .available(!covered);
  b.add_input<decl::Material>("Core Material"_ustr)
      .description("Independent material for filament zero")
      .available(covered);
  b.add_input<decl::Float>("Core Diameter (µm)"_ustr)
      .default_value(30.0f)
      .min(0.001f)
      .available(covered);
  b.add_input<decl::Float>("Wrap Pitch (µm)"_ustr)
      .default_value(200.0f)
      .min(0.001f)
      .description("Reference core length per turn. Replaces Turns")
      .available(covered && !scy);
  b.add_input<decl::Bool>("Reverse Wrap"_ustr).available(covered);
  b.add_input<decl::Float>("Wrap Rest Length (µm)"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .description("Reference arc length per wrap. Zero uses the relaxed path of each filament")
      .available(covered);
  b.add_input<decl::Float>("Wraps per Meter"_ustr)
      .default_value(1200.0f)
      .min(0.001f)
      .description("Turns of the entire seven-filament cover per meter of relaxed core")
      .available(scy);
  b.add_input<decl::Float>("Bundle Spread"_ustr)
      .default_value(1.0f)
      .min(0.001f)
      .description(
          "Angular spacing multiplier, overridden by the guide's scy_spread point attribute")
      .available(scy);
  b.add_output<decl::Geometry>("Mesh"_ustr).description("Separate capped filament tubes");
  b.add_output<decl::Geometry>("Curves"_ustr).description("One centerline per filament");
  b.add_output<decl::Float>("Min Gap (µm)"_ustr)
      .description(
          "Closest distance between 3D polyline axes minus both radii, zero for one filament");
  b.add_output<decl::Float>("Current Length (µm)"_ustr).description("Current axis arc length");
  b.add_output<decl::Float>("Total Turns"_ustr).description("Signed integral of reference twist");
  b.add_output<decl::Float>("Pitch (µm)"_ustr)
      .description("Length per net revolution, zero for no net turns. Local pitch may differ");
  b.add_output<decl::Float>("Width (µm)"_ustr).description("Maximum local envelope width");
  b.add_output<decl::Float>("Thickness (µm)"_ustr).description("Maximum local envelope thickness");
  b.add_output<decl::Float>("Core Length (µm)"_ustr).available(covered);
  b.add_output<decl::Float>("Wrap Length (µm)"_ustr)
      .description("First wrap arc length. See filament_length_um for every strand")
      .available(covered);
}

/* Sample in relaxed material coordinates. Changes in Segments never redefine the
 * reference length or the integral of the supplied twist profile. */
struct YarnProfile {
  int id;
  double start_um = 0.0;
  double rest_um;
  double length_um;
  double total_turns = 0.0;
  double max_rate = 0.0;
  Array<float> rotations;
  Array<float> rates;
  Array<float> stretch;
  Array<yarn_paths::Section> sections;
  float wrap_pitch = 0.0f;
  std::optional<yarn_paths::SingleCover> single_cover;
  bool target_width = false;

  YarnProfile(const int samples, const int yarn_id)
      : id(yarn_id), rotations(samples), rates(samples), stretch(samples), sections(samples)
  {
  }

  void constant_twist(const float turns)
  {
    total_turns = turns;
    const double rate = turns * 1000.0 / rest_um;
    max_rate = std::abs(rate);
    rates.fill(float(rate));
    for (const int i : rotations.index_range()) {
      const float t = float(i) / float(rotations.size() - 1);
      rotations[i] = yarn_paths::tau * turns * t;
    }
  }

  void write_attributes(bke::CurvesGeometry &paths, const float phase) const
  {
    const int samples = rotations.size();
    const auto write = [&](const StringRef name, auto value) {
      auto attr = paths.attributes_for_write().lookup_or_add_for_write_span<decltype(value(0, 0))>(
          name, bke::AttrDomain::Point);
      for (const int strand : paths.curves_range()) {
        for (const int i : rotations.index_range()) {
          attr.span[strand * samples + i] = value(strand, i);
        }
      }
      attr.finish();
    };
    write("yarn_id", [&](int, int) { return id; });
    write("filament_id", [](int strand, int) { return strand; });
    write("s0_um", [&](int, int i) { return float(start_um + rest_um * i / (samples - 1)); });
    write("yarn_stretch", [&](int, int i) { return stretch[i]; });
    write("twist_turns_per_mm", [&](int, int i) { return rates[i]; });
    write("current_twist_turns_per_mm", [&](int, int i) { return rates[i] / stretch[i]; });
    write("twist_angle_rad", [&](int, int i) { return phase + rotations[i]; });
    write("gap_um", [&](int, int i) { return sections[i].gap; });
    write("flattening_ratio", [&](int, int i) { return sections[i].ratio; });
    write("flattening_angle_rad", [&](int, int i) { return sections[i].angle; });
    write("yarn_width_um", [&](int, int i) { return sections[i].width; });
    write("yarn_thickness_um", [&](int, int i) { return sections[i].thickness; });
    if (single_cover) {
      write("scy_spread", [&](int, int i) { return sections[i].spread; });
      write("scy_layer", [](int strand, int) { return strand == 0 ? 0 : strand <= 4 ? 1 : 2; });
    }
    if (wrap_pitch > 0) {
      write("core_stretch", [&](int, int i) { return stretch[i]; });
      write("wrap_pitch_um", [&](int, int) { return wrap_pitch; });
      write("current_wrap_pitch_um", [&](int, int i) { return wrap_pitch * stretch[i]; });
    }
  }
};

static bool sample_guide(const Curves &guide,
                         const double um_per_bu,
                         const double scale,
                         const float turns,
                         const MutableSpan<float3> axis,
                         YarnProfile &profile,
                         std::string &error)
{
  const bke::CurvesGeometry &curves = guide.geometry.wrap();
  if (curves.curves_num() != 1 || curves.cyclic()[0] || curves.evaluated_points_num() < 2) {
    error = "Connect one open, non-degenerate guide spline";
    return false;
  }
  const Span<float3> points = curves.evaluated_positions();
  const bke::AttributeAccessor attrs = curves.attributes();
  if (const auto meta = attrs.lookup_meta_data("yarn_id")) {
    if (meta->data_type != bke::AttrType::Int32) {
      error = "yarn_id must be an integer";
      return false;
    }
    const VArraySpan<int> ids = *attrs.lookup<int>("yarn_id", bke::AttrDomain::Point);
    profile.id = ids[0];
    for (const int id : ids) {
      if (id != profile.id) {
        error = "A single guide cannot change yarn_id";
        return false;
      }
    }
  }
  const bool has_rest = attrs.contains("s0_um");
  const bool local_twist = attrs.contains("twist_turns_per_mm");
  if (has_rest && scale != 1.0) {
    error = "A guide with s0_um already specifies deformation. Set Stretch to zero";
    return false;
  }
  const auto read_profile = [&](const StringRef name, MutableSpan<float> dst) {
    const auto meta = attrs.lookup_meta_data(name);
    if (!meta || meta->domain != bke::AttrDomain::Point || meta->data_type != bke::AttrType::Float)
    {
      return false;
    }
    const VArraySpan<float> values = *attrs.lookup<float>(name);
    curves.ensure_can_interpolate_to_evaluated();
    curves.interpolate_to_evaluated(0, GSpan(Span<float>(values)), GMutableSpan(dst));
    for (const float v : dst) {
      if (!std::isfinite(v)) {
        return false;
      }
    }
    return true;
  };

  Array<float> reference(has_rest ? points.size() : 0);
  Array<float> rate(local_twist ? points.size() : 0);
  if ((has_rest && !read_profile("s0_um", reference)) ||
      (local_twist && !read_profile("twist_turns_per_mm", rate)))
  {
    error = "s0_um and twist_turns_per_mm must be finite point-domain floats";
    return false;
  }

  if (profile.target_width && attrs.contains("gap_um")) {
    error = "Target width and gap_um cannot both drive the section";
    return false;
  }
  if (profile.wrap_pitch > 0 && (local_twist || attrs.contains("flattening_ratio") ||
                                 attrs.contains("flattening_angle_rad")))
  {
    error = "Covered yarn uses reference wrap pitch and a circular orbit";
    return false;
  }
  Array<float> spreads(profile.single_cover && attrs.contains("scy_spread") ? points.size() : 0);
  Array<float> gaps(attrs.contains("gap_um") ? points.size() : 0);
  Array<float> ratios(attrs.contains("flattening_ratio") ? points.size() : 0);
  Array<float> angles(attrs.contains("flattening_angle_rad") ? points.size() : 0);
  const auto valid = [&](StringRef name, MutableSpan<float> values, bool positive) {
    if (values.is_empty()) {
      return true;
    }
    if (!read_profile(name, values) ||
        (positive && std::any_of(values.begin(), values.end(), [](float v) { return v <= 0; })))
    {
      error = std::string(name) + " must contain finite " + (positive ? "positive " : "") +
              "point-domain floats";
      return false;
    }
    return true;
  };
  if (!valid("gap_um", gaps, true) || !valid("flattening_ratio", ratios, true) ||
      !valid("flattening_angle_rad", angles, false) || !valid("scy_spread", spreads, true))
  {
    return false;
  }

  Array<double> rest(points.size());
  Array<double> current(points.size());
  Array<double> integral(points.size());
  rest[0] = current[0] = integral[0] = 0.0;
  profile.start_um = has_rest ? reference[0] : 0.0;
  for (const int i : points.index_range()) {
    if (local_twist) {
      profile.max_rate = std::max(profile.max_rate, std::abs(double(rate[i])));
    }
    if (i == 0) {
      continue;
    }
    current[i] = current[i - 1] +
                 math::distance(double3(points[i - 1]), double3(points[i])) * um_per_bu * scale;
    rest[i] = has_rest ? double(reference[i]) - profile.start_um : current[i] / scale;
    if (!(rest[i] > rest[i - 1]) || !(current[i] > current[i - 1]) || !std::isfinite(current[i])) {
      error = "Guide segments must have positive lengths and strictly increasing s0_um";
      return false;
    }
    if (local_twist) {
      integral[i] = integral[i - 1] +
                    (double(rate[i - 1]) + rate[i]) * (rest[i] - rest[i - 1]) / 2000.0;
    }
  }
  profile.length_um = current.last();
  profile.rest_um = rest.last();
  if (local_twist) {
    profile.total_turns = integral.last();
  }
  else {
    profile.constant_twist(turns);
  }

  const double ds0 = profile.rest_um / (axis.size() - 1);
  const float3 center = math::interpolate(points.first(), points.last(), 0.5f);
  double previous = 0.0;
  int next = 1;
  for (const int i : axis.index_range()) {
    const double s0 = (i == axis.size() - 1) ? rest.last() : i * ds0;
    while (next + 1 < points.size() && rest[next] < s0) {
      next++;
    }
    const int prev = next - 1;
    const double delta = s0 - rest[prev];
    const double f = delta / (rest[next] - rest[prev]);
    auto &section = profile.sections[i];
    const auto at = [&](Span<float> values, float fallback) {
      return values.is_empty() ? fallback :
                                 math::interpolate(values[prev], values[next], float(f));
    };
    section.gap = at(gaps, section.gap);
    section.spread = at(spreads, section.spread);
    section.ratio = at(ratios, section.ratio);
    section.angle = at(angles, section.angle);
    axis[i] = math::interpolate(points[prev], points[next], float(f));
    if (scale != 1.0) {
      axis[i] = center + (axis[i] - center) * float(scale);
    }
    const double distance = current[prev] + f * (current[next] - current[prev]);
    if (i > 0) {
      /* On a point store the outgoing segment ratio. Repeat it at the final point. */
      profile.stretch[i - 1] = float((distance - previous) / ds0);
    }
    previous = distance;
    if (local_twist) {
      /* Exact integral of a piecewise linear profile up to this material point,
       * including any source knots that lie between two output samples. */
      const double value = rate[prev] + f * (double(rate[next]) - rate[prev]);
      const double winding = integral[prev] + (rate[prev] + value) * delta / 2000.0;
      profile.rates[i] = float(value);
      profile.rotations[i] = float(yarn_paths::tau * winding);
    }
  }
  profile.stretch.last() = profile.stretch[axis.size() - 2];
  return true;
}

static void sample_arc(const float length, const float bend, const MutableSpan<float3> axis)
{
  /* Center the bounding box and avoid 1-cos(a) cancellation near zero bend. */
  for (const int i : axis.index_range()) {
    const float t = float(i) / float(axis.size() - 1) - 0.5f;
    if (std::abs(bend) < 1e-7f) {
      axis[i] = float3(0, length * t, 0);
      continue;
    }
    const float radius = length / bend;
    const float half = std::sin(bend * t * 0.5f);
    const float quarter = std::sin(bend * 0.25f);
    axis[i] = float3(
        radius * (2 * half * half - quarter * quarter), radius * std::sin(bend * t), 0);
  }
}

static Mesh *sweep(const bke::CurvesGeometry &paths, const int sides, const Span<float> diameters)
{
  bke::CurvesGeometry profile(sides, 1);
  profile.fill_curve_types(CURVE_TYPE_POLY);
  profile.cyclic_for_write()[0] = true;
  MutableSpan<float3> circle = profile.positions_for_write();
  for (const int i : circle.index_range()) {
    const float angle = 2.0f * std::numbers::pi_v<float> * float(i) / float(sides);
    circle[i] = (0.5f * diameters.last()) * float3(std::cos(angle), std::sin(angle), 0);
  }
  if (diameters.first() == diameters.last()) {
    return bke::curve_to_mesh_sweep(paths, profile, {}, true);
  }
  Array<float> scales(paths.points_num(), 1.0f);
  scales.as_mutable_span()
      .slice(paths.points_by_curve()[0])
      .fill(diameters.first() / diameters.last());
  return bke::curve_to_mesh_sweep(paths, profile, VArray<float>::from_span(scales), true);
}

static bool material_diameter(Material *material, float &diameter)
{
  if (!material) {
    return true;
  }
  if (!material->nodetree) {
    return false;
  }
  material->nodetree->ensure_topology_cache();
  const auto shaders = material->nodetree->nodes_by_type("ShaderNodeBsdfFilament"_ustr);
  if (shaders.size() != 1 || shaders.first()->is_muted()) {
    return false;
  }
  diameter = shaders.first()->custom3;
  return true;
}

/* Arc lengths are measured on each generated polyline, including on curved guides.
 * Reference wrap length affects strain only, never the prescribed turn count. */
static void measure_covered(bke::CurvesGeometry &paths,
                            const YarnProfile &profile,
                            const yarn_paths::Bundle &bundle,
                            const float wrap_rest,
                            GeoNodeExecParams &params)
{
  const Span<float3> points = paths.positions();
  const OffsetIndices ranges = paths.points_by_curve();
  auto attrs = paths.attributes_for_write();
  const bke::AttrDomain domain = bke::AttrDomain::Curve;
  auto lengths = attrs.lookup_or_add_for_write_span<float>("filament_length_um", domain);
  auto rest = attrs.lookup_or_add_for_write_span<float>("rest_length_um", domain);
  auto strains = attrs.lookup_or_add_for_write_span<float>("filament_stretch", domain);
  auto is_core = attrs.lookup_or_add_for_write_span<bool>("is_core", domain);
  const double radius = (bundle.diameter + bundle.core_diameter) * 0.5 +
                        profile.sections.first().gap;
  const double reference = wrap_rest > 0 ?
                               wrap_rest :
                               std::hypot(profile.rest_um,
                                          2 * std::numbers::pi * radius * profile.total_turns);
  for (const int strand : paths.curves_range()) {
    const Span<float3> strand_points = points.slice(ranges[strand]);
    double length = 0;
    for (int i = 1; i < strand_points.size(); i++) {
      length += math::distance(double3(strand_points[i]), double3(strand_points[i - 1]));
    }
    lengths.span[strand] = float(length * bundle.um_per_bu);
    const double wrap_reference = (profile.single_cover && wrap_rest == 0) ?
                                      profile.single_cover->reference_um[strand] :
                                      reference;
    rest.span[strand] = strand == 0 ? float(profile.rest_um) : float(wrap_reference);
    strains.span[strand] = lengths.span[strand] / rest.span[strand];
    is_core.span[strand] = strand == 0;
  }
  params.set_output("Core Length (µm)"_ustr, lengths.span[0]);
  params.set_output("Wrap Length (µm)"_ustr, lengths.span[1]);
  lengths.finish();
  rest.finish();
  strains.finish();
  is_core.finish();
}

static void node_geo_exec(GeoNodeExecParams params)
{
  GeometrySet input = params.extract_input<GeometrySet>("Curve"_ustr);
  Material *material = params.extract_input<Material *>("Material"_ustr);
  const bool scy = params.node().custom1 == SingleCovered;
  const bool covered = scy || params.node().custom1 == Covered;
  const bool by_width = params.node().custom1 == ByWidth;
  const Packing packing = covered ? Compact : params.extract_input<Packing>("Packing"_ustr);
  const int count = scy ? yarn_paths::SingleCover::count :
                          params.extract_input<int>("Filament Count"_ustr);
  const bool from_material = params.extract_input<bool>("Use Material Diameter"_ustr);
  float diameter_um = params.extract_input<float>("Diameter (µm)"_ustr);
  const float target = by_width ? params.extract_input<float>("Target Width (µm)"_ustr) : 0;
  const float ratio = covered ? 1.0f : params.extract_input<float>("Flattening"_ustr);
  const float angle = covered ? 0.0f : params.extract_input<float>("Flattening Angle"_ustr);
  const float gap_um = by_width ? 1.0f : params.extract_input<float>("Gap (µm)"_ustr);
  const float turns = covered ? 0.0f : params.extract_input<float>("Turns"_ustr);
  const float phase = params.extract_input<float>("Phase"_ustr);
  const int seed = covered ? 0 : params.extract_input<int>("Seed"_ustr);
  const float length_um = params.extract_input<float>("Length (µm)"_ustr);
  const float bend = params.extract_input<float>("Bend"_ustr);
  const int segments = params.extract_input<int>("Segments"_ustr);
  const int sides = params.extract_input<int>("Sides"_ustr);
  const double scale = 1.0 + params.extract_input<float>("Stretch"_ustr) / 100.0;
  const int yarn_id = params.extract_input<int>("Yarn ID"_ustr);
  const auto fail = [&](const StringRef message) {
    params.error_message_add(NodeWarningType::Error, message);
    params.set_default_remaining_outputs();
  };
  if (count < 1 || count > 37 || segments < 2 || segments > 1024 || sides < 8 || sides > 512) {
    fail(TIP_("Choose 1 to 37 filaments, 2 to 1024 segments and 8 to 512 sides"));
    return;
  }
  Material *core = covered ? params.extract_input<Material *>("Core Material"_ustr) : nullptr;
  float core_d = covered ? params.extract_input<float>("Core Diameter (µm)"_ustr) : 0;
  const float spread = scy ? params.extract_input<float>("Bundle Spread"_ustr) : 1.0f;
  const float wraps_per_meter = scy ? params.extract_input<float>("Wraps per Meter"_ustr) : 0.0f;
  if (scy && (!(wraps_per_meter > 0) || !std::isfinite(wraps_per_meter))) {
    fail(TIP_("Wraps per Meter must be finite and positive"));
    return;
  }
  const float pitch = scy     ? 1e6f / wraps_per_meter :
                      covered ? params.extract_input<float>("Wrap Pitch (µm)"_ustr) :
                                0;
  const bool reverse = covered && params.extract_input<bool>("Reverse Wrap"_ustr);
  const float wrap_rest = covered ? params.extract_input<float>("Wrap Rest Length (µm)"_ustr) : 0;
  if (from_material &&
      (!material_diameter(material, diameter_um) || !material_diameter(core, core_d)))
  {
    fail(TIP_(
        "Use exactly one unmuted Filament BSDF per material or disable Use Material Diameter"));
    return;
  }
  if (!(diameter_um > 0) || !std::isfinite(diameter_um)) {
    fail(TIP_("The filament diameter must be finite and positive"));
    return;
  }
  if (covered && (count < 2 || !(core_d > 0) || !(pitch > 0) || wrap_rest < 0 ||
                  !std::isfinite(core_d + pitch + wrap_rest)))
  {
    fail(TIP_("A core needs a wrap, positive diameters and pitch, and a valid rest length"));
    return;
  }
  if (by_width && (!(target > 0) || !std::isfinite(target))) {
    fail(TIP_("Target width must be finite and positive"));
    return;
  }
  const Scene *scene = DEG_get_input_scene(params.depsgraph());
  const float um_per_bu = 1e6f * (scene->unit.system ? scene->unit.scale_length : 1.0f);
  const yarn_paths::Bundle bundle{diameter_um, core_d, target, um_per_bu};
  Array<float, 37> diameters(count, diameter_um / um_per_bu);
  if (covered) {
    diameters[0] = core_d / um_per_bu;
  }
  const int samples = segments + 1;
  if (!(scale > 0.0) || !std::isfinite(scale)) {
    fail(TIP_("Stretch must leave a positive axis length"));
    return;
  }
  std::string error;
  YarnProfile profile(samples, yarn_id);
  profile.wrap_pitch = pitch;
  profile.target_width = by_width;
  if (scy) {
    profile.single_cover.emplace().pitch_um = pitch;
  }
  yarn_paths::Section section{gap_um, ratio, angle};
  section.spread = spread;
  profile.sections.fill(section);
  Array<float3> axis(samples);
  if (const Curves *guide = input.get_curves()) {
    if (!sample_guide(*guide, um_per_bu, scale, turns, axis, profile, error)) {
      fail(error);
      return;
    }
  }
  else {
    if (params.node().input_by_identifier("Curve"_ustr)->is_directly_linked()) {
      fail(TIP_("The connected guide must supply a realized curve"));
      return;
    }
    if (!(length_um > 0) || !std::isfinite(length_um) || !std::isfinite(bend) ||
        std::abs(bend) > float(M_PI) ||
        std::abs(bend) * std::max(diameter_um, core_d) >= 2 * length_um * scale)
    {
      fail(TIP_("Invalid yarn length or bend radius"));
      return;
    }
    profile.rest_um = length_um;
    profile.length_um = length_um * scale;
    profile.stretch.fill(float(scale));
    profile.constant_twist(turns);
    sample_arc(float(profile.length_um) / um_per_bu, bend, axis);
  }
  if (covered) {
    profile.constant_twist(float((reverse ? -1 : 1) * profile.rest_um / pitch));
    if (scy) {
      profile.single_cover->ds0_um = profile.rest_um / segments;
    }
    else if (wrap_rest == 0 && std::any_of(profile.sections.begin(),
                                           profile.sections.end(),
                                           [&](const yarn_paths::Section &section) {
                                             return section.gap != profile.sections.first().gap;
                                           }))
    {
      fail(TIP_("Set Wrap Rest Length for a varying wrap radius"));
      return;
    }
  }
  if (!std::isfinite(profile.total_turns) || !std::isfinite(float(profile.length_um)) ||
      !std::isfinite(float(profile.max_rate)))
  {
    fail(TIP_("Invalid axial length or twist"));
    return;
  }
  /* Use the largest local rate. Opposite lobes can cancel in the total. */
  if (count > 1 && profile.max_rate * profile.rest_um * 24.0 > 1000.0 * segments + 1e-6) {
    fail(TIP_("Increase Segments to sample the strongest local twist at 24 segments per turn"));
    return;
  }

  bke::CurvesGeometry paths(count * samples, count);
  paths.fill_curve_types(CURVE_TYPE_POLY);
  MutableSpan<int> offsets = paths.offsets_for_write();
  for (const int i : offsets.index_range()) {
    offsets[i] = i * samples;
  }
  float min_gap = 0;
  if (!build_yarn_paths(axis,
                        count,
                        bundle,
                        profile.sections,
                        scy ? &*profile.single_cover : nullptr,
                        profile.rotations,
                        phase,
                        int(packing),
                        seed,
                        paths.positions_for_write(),
                        error) ||
      !check_yarn_clearance(paths.positions(), count, samples, diameters, min_gap, error))
  {
    fail(error);
    return;
  }

  profile.write_attributes(paths, phase);
  if (covered) {
    measure_covered(paths, profile, bundle, wrap_rest, params);
  }
  float width = 0, thickness = 0;
  for (const auto &section : profile.sections) {
    width = std::max(width, section.width);
    thickness = std::max(thickness, section.thickness);
  }
  params.set_output("Width (µm)"_ustr, width);
  params.set_output("Thickness (µm)"_ustr, thickness);
  params.set_output("Current Length (µm)"_ustr, float(profile.length_um));
  params.set_output("Total Turns"_ustr, float(profile.total_turns));
  const double revolutions = std::abs(profile.total_turns);
  params.set_output("Pitch (µm)"_ustr,
                    revolutions > 1e-12 ? float(profile.length_um / revolutions) : 0.0f);
  params.set_output("Min Gap (µm)"_ustr, min_gap * um_per_bu);
  if (params.output_is_required("Mesh"_ustr)) {
    Mesh *mesh = sweep(paths, sides, diameters);
    if (mesh && covered) {
      BKE_id_material_eval_assign(&mesh->id, 2, core);
      /* Assign faces directly, including both caps. Each swept tube has its own vertices. */
      const OffsetIndices faces = mesh->faces();
      const Span<int> vertices = mesh->corner_verts();
      auto indices = mesh->attributes_for_write().lookup_or_add_for_write_only_span<int>(
          "material_index", bke::AttrDomain::Face);
      for (const int i : faces.index_range()) {
        indices.span[i] = vertices[faces[i].start()] < samples * sides ? 1 : 0;
      }
      indices.finish();
    }
    if (mesh && material) {
      BKE_id_material_eval_assign(&mesh->id, 1, material);
    }
    params.set_output("Mesh"_ustr, GeometrySet::from_mesh(mesh));
  }
  if (params.output_is_required("Curves"_ustr)) {
    MutableSpan<float> radii = paths.radius_for_write();
    for (const int i : paths.curves_range()) {
      radii.slice(paths.points_by_curve()[i]).fill(0.5f * diameters[i]);
    }
    if (covered) {
      auto indices = paths.attributes_for_write().lookup_or_add_for_write_only_span<int>(
          "material_index", bke::AttrDomain::Curve);
      indices.span.fill(0);
      indices.span[0] = 1;
      indices.finish();
    }
    Curves *curves = bke::curves_new_nomain(std::move(paths));
    if (covered) {
      BKE_id_material_eval_assign(&curves->id, 2, core);
    }
    if (material) {
      BKE_id_material_eval_assign(&curves->id, 1, material);
    }
    params.set_output("Curves"_ustr, GeometrySet::from_curves(curves));
  }
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeYarnGeometry"_ustr);
  ntype.ui_name = "Yarn Geometry";
  ntype.ui_description = "Generate separate closed filaments and centerlines along a yarn guide";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  ntype.draw_buttons = node_layout;
  bke::node_register_type(ntype);
  static const EnumPropertyItem mode_items[] = {
      {ByGap, "GAP", ICON_NONE, "By Gap", "Specify nominal filament spacing"},
      {ByWidth, "WIDTH", ICON_NONE, "Target Width", "Solve nominal spacing for the desired width"},
      {Covered, "COVERED", ICON_NONE, "Covered Yarn", "One core and one or more helical wraps"},
      {SingleCovered,
       "SCY",
       ICON_NONE,
       "Single Cover (7F)",
       "One seven-filament yarn wrapped around one core"},
      {0, nullptr, 0, nullptr, nullptr},
  };
  RNA_def_node_enum(ntype.rna_ext.srna,
                    "mode",
                    "Mode",
                    "Construction of the yarn",
                    mode_items,
                    NOD_inline_enum_accessors(custom1),
                    ByGap);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_yarn_geometry_cc
