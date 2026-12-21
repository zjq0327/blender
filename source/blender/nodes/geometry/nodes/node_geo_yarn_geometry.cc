/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>

#include "BLI_set.hh"

#include "BKE_attribute.hh"
#include "BKE_curves.hh"
#include "BKE_material.hh"
#include "BKE_node_runtime.hh"

#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "DEG_depsgraph_query.hh"

#include "NOD_rna_define.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "node_geo_filament_geometry.hh"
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
      .description("Open guides or periodic guides from Weave Surface Geometry");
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
      .description("Signed turns per guide unless the guide provides twist_turns_per_mm")
      .available(!covered);
  b.add_input<decl::Float>("Phase"_ustr).subtype(PROP_ANGLE).default_value(0.0f);
  b.add_input<decl::Int>("Seed"_ustr).default_value(73).available(!covered || scy);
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
  b.add_input<decl::Int>("Segments"_ustr).default_value(96).min(2).max(16384);
  b.add_input<decl::Int>("Sides"_ustr)
      .default_value(96)
      .min(8)
      .max(512)
      .description("Profile resolution of the Mesh output only");
  b.add_input<decl::Float>("Stretch"_ustr)
      .subtype(PROP_PERCENTAGE)
      .default_value(0.0f)
      .min(-99.9f)
      .max(1000.0f)
      .description("Axial elongation in percent. Leave at zero on a deformed guide with s0_um");
  b.add_input<decl::Int>("Yarn ID"_ustr)
      .default_value(0)
      .description("First bundle ID, incremented per spline unless guides supply yarn_id");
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
  b.add_input<decl::Bool>("Preserve Core Volume"_ustr)
      .default_value(false)
      .description("Vary core diameter with local axial stretch and refit the seven wraps. "
                   "The supplied core diameter refers to the relaxed axis")
      .available(scy);
  b.add_input<decl::Float>("Wrap Variation"_ustr)
      .subtype(PROP_FACTOR)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .description("Vary the start angle per yarn and the packing along the relaxed core. "
                   "Seed and yarn ID select a repeatable pattern. Zero keeps the regular 4+3 rows")
      .available(scy);
  b.add_output<decl::Geometry>("Mesh"_ustr)
      .description("Compatibility output using Filament Geometry and the Sides input");
  b.add_output<decl::Geometry>("Curves"_ustr)
      .description("One polyline per filament with radius, identifiers and material slots");
  b.add_output<decl::Float>("Min Gap (µm)"_ustr)
      .description(
          "Smallest segment gap using the larger end radius of each segment, zero for one filament");
  b.add_output<decl::Float>("Current Length (µm)"_ustr)
      .description("Sum of current axis lengths over all guides");
  b.add_output<decl::Float>("Total Turns"_ustr).description("Sum of signed turns over all guides");
  b.add_output<decl::Float>("Pitch (µm)"_ustr)
      .description("Total length per absolute turn count, zero if there are no turns");
  b.add_output<decl::Float>("Width (µm)"_ustr).description("Maximum local envelope width");
  b.add_output<decl::Float>("Cross Gap (µm)"_ustr)
      .description("Smallest filament gap across different guides, zero for one guide");
  b.add_output<decl::Float>("Min Bend Radius (µm)"_ustr)
      .description("Smallest sampled filament bend radius, zero for straight paths");
  b.add_output<decl::Int>("Problem Crossing"_ustr).description("First unsafe crossing, or -1");
  b.add_output<decl::Int>("Other Crossing"_ustr).description("Second unsafe crossing, or -1");
  b.add_output<decl::Float>("Thickness (µm)"_ustr).description("Maximum local envelope thickness");
  b.add_output<decl::Float>("Core Length (µm)"_ustr).available(covered);
  b.add_output<decl::Float>("Wrap Length (µm)"_ustr)
      .description("Sum of first wrap lengths. See filament_length_um for individual strands")
      .available(covered);
  b.add_output<decl::Geometry>("Thread Axes"_ustr)
      .description("One curve per yarn, with local core radius before the cover is added")
      .available(scy);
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
  float3 surface_normal = float3(0);
  /* Point indices for discrete attributes on an incoming poly guide. */
  Array<int> source_indices;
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

  /* Stretch is sampled on uniform material intervals. Average over a physical gauge length
   * before sweeping: mapping the guide to a triangulated surface can introduce abrupt changes
   * in the segment derivatives. No samples are shared between separate guides. */
  bool fit_core(const float rest_diameter, const bool cyclic)
  {
    const int n = int(stretch.size()) - 1;
    const double ds = rest_um / n;
    if (!(ds > 0.0 && std::isfinite(ds))) {
      return false;
    }
    Array<double> values(n);
    Array<double> scratch(n);
    for (const int i : IndexRange(n)) {
      if (!(stretch[i] > 0.0f && std::isfinite(stretch[i]))) {
        return false;
      }
      values[i] = stretch[i];
    }
    const auto index = [&](int i) {
      return cyclic ? (i + n) % n : std::clamp(i, 0, n - 1);
    };
    const int radius = int(std::min(double(n / 2), std::floor(0.5 * rest_diameter / ds)));
    /* Two box filters form a triangular window. Clamped open ends, periodic closed ends. */
    for (int pass = 0; radius > 0 && pass < 2; pass++) {
      double sum = 0.0;
      for (int j = -radius; j <= radius; j++) {
        sum += values[index(j)];
      }
      for (const int i : IndexRange(n)) {
        scratch[i] = sum / (2 * radius + 1);
        sum += values[index(i + radius + 1)] - values[index(i - radius)];
      }
      std::swap(values, scratch);
    }
    /* Average neighboring intervals at a ring. Normalize the integral of the squared
     * piecewise-linear diameter so smoothing does not create or destroy core volume. */
    Array<double> factors(n + 1);
    double volume = 0.0;
    for (const int i : IndexRange(n + 1)) {
      const double b = std::sqrt(2.0 / (values[index(i - 1)] + values[index(i)]));
      factors[i] = b;
      if (i > 0) {
        const double a = factors[i - 1];
        volume += double(stretch[i - 1]) * (a * a + a * b + b * b) / 3.0;
      }
    }
    const double scale = rest_diameter * std::sqrt(n / volume);
    for (const int i : IndexRange(n + 1)) {
      const float d = float(scale * factors[i]);
      if (!(d > 0.0f && std::isfinite(d))) {
        return false;
      }
      sections[i].core_diameter_um = d;
    }
    return true;
  }

  void write_attributes(bke::CurvesGeometry &paths,
                        const IndexRange strands,
                        const float phase,
                        const Curves *guide) const
  {
    const int samples = rotations.size();
    const auto write = [&](const StringRef name, auto value) {
      auto attr = paths.attributes_for_write().lookup_or_add_for_write_span<decltype(value(0, 0))>(
          name, bke::AttrDomain::Point);
      for (const int strand : strands) {
        for (const int i : rotations.index_range()) {
          attr.span[strand * samples + i] = value(strand - strands.start(), i);
        }
      }
      attr.finish();
    };
    write("yarn_id", [&](int, int) { return id; });
    write("filament_id", [](int strand, int) { return strand; });
    if (!source_indices.is_empty()) {
      const bke::AttributeAccessor attrs = guide->geometry.wrap().attributes();
      for (const StringRef name : {"row_id", "column_id", "crossing_id", "weave_axis"}) {
        if (const auto values = attrs.lookup<int>(name, bke::AttrDomain::Point)) {
          write(name, [&](int, int i) { return values.varray[source_indices[i]]; });
        }
      }
    }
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
      if (sections.first().core_diameter_um > 0) {
        write("core_diameter_um", [&](int, int i) { return sections[i].core_diameter_um; });
      }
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
                         const int index,
                         const double um_per_bu,
                         const double scale,
                         const float turns,
                         const MutableSpan<float3> axis,
                         YarnProfile &profile,
                         std::string &error)
{
  const bke::CurvesGeometry &curves = guide.geometry.wrap();
  const IndexRange controls = curves.points_by_curve()[index];
  Span<float3> points = curves.evaluated_positions().slice(
      curves.evaluated_points_by_curve()[index]);
  if (points.size() < 2) {
    error = "Each guide must be a non-degenerate spline";
    return false;
  }
  const bke::AttributeAccessor attrs = curves.attributes();
  if (const auto normals = attrs.lookup<float3>("weave_normal", bke::AttrDomain::Point)) {
    profile.surface_normal = normals.varray[controls.start()];
  }
  const bool cyclic = curves.cyclic()[index];
  Array<float3> unrolled;
  float period = 0.0f;
  if (cyclic) {
    const auto lengths = attrs.lookup<float>("weave_period_um", bke::AttrDomain::Curve);
    if (!lengths || !attrs.contains("s0_um") || attrs.contains("twist_turns_per_mm") ||
        curves.curve_types()[index] != CURVE_TYPE_POLY || points.size() < 3 || axis.size() < 4)
    {
      error = "A closed guide needs a periodic polyline, uniform twist and at least 3 segments";
      return false;
    }
    period = lengths.varray[index];
    unrolled.reinitialize(points.size() + 1);
    unrolled.as_mutable_span().drop_back(1).copy_from(points);
    unrolled.last() = points.first();
    points = unrolled;
  }
  if (const auto meta = attrs.lookup_meta_data("yarn_id")) {
    if (meta->data_type != bke::AttrType::Int32) {
      error = "yarn_id must be an integer";
      return false;
    }
    const auto ids = attrs.lookup<int>("yarn_id", bke::AttrDomain::Point);
    profile.id = ids.varray[controls.start()];
    for (const int point : controls) {
      if (ids.varray[point] != profile.id) {
        error = "A single guide cannot change yarn_id";
        return false;
      }
    }
  }
  if (curves.curve_types()[index] == CURVE_TYPE_POLY &&
      (attrs.contains("crossing_id") || attrs.contains("column_id") || attrs.contains("row_id")))
  {
    profile.source_indices.reinitialize(axis.size());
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
    if (cyclic) {
      dst.drop_back(1).copy_from(Span<float>(values).slice(controls));
      dst.last() = dst.first() + (name == "s0_um" ? period : 0.0f);
    }
    else {
      curves.ensure_can_interpolate_to_evaluated();
      curves.interpolate_to_evaluated(
          index, GSpan(Span<float>(values).slice(controls)), GMutableSpan(dst));
    }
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
    if (!profile.source_indices.is_empty()) {
      /* A boundary belongs to its outgoing segment. Snap float round-off at the seam. */
      const double tolerance = 2 * std::numeric_limits<float>::epsilon() * profile.rest_um;
      const int source = rest[next] - s0 <= tolerance ? next : prev;
      profile.source_indices[i] = controls.start() + (cyclic && source == controls.size() ? 0 : source);
    }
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

/* Arc lengths are measured on each generated polyline, including on curved guides.
 * Reference wrap length affects strain only, never the prescribed turn count. */
static double measure_covered(bke::CurvesGeometry &paths,
                              const IndexRange strands,
                              const YarnProfile &profile,
                              const yarn_paths::Bundle &bundle,
                              const float wrap_rest)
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
  for (const int strand : strands) {
    const int local = strand - strands.start();
    const Span<float3> strand_points = points.slice(ranges[strand]);
    double length = 0;
    for (int i = 1; i < strand_points.size(); i++) {
      length += math::distance(double3(strand_points[i]), double3(strand_points[i - 1]));
    }
    lengths.span[strand] = float(length * bundle.um_per_bu);
    const double wrap_reference = (profile.single_cover && wrap_rest == 0) ?
                                      profile.single_cover->reference_um[local] :
                                      reference;
    rest.span[strand] = local == 0 ? float(profile.rest_um) : float(wrap_reference);
    strains.span[strand] = lengths.span[strand] / rest.span[strand];
    is_core.span[strand] = local == 0;
  }
  const double first_wrap = lengths.span[strands.start() + 1];
  lengths.finish();
  rest.finish();
  strains.finish();
  is_core.finish();
  return first_wrap;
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
  const bool preserve_core = scy && params.extract_input<bool>("Preserve Core Volume"_ustr);
  const bool from_material = params.extract_input<bool>("Use Material Diameter"_ustr);
  float diameter_um = params.extract_input<float>("Diameter (µm)"_ustr);
  const float target = by_width ? params.extract_input<float>("Target Width (µm)"_ustr) : 0;
  const float ratio = covered ? 1.0f : params.extract_input<float>("Flattening"_ustr);
  const float angle = covered ? 0.0f : params.extract_input<float>("Flattening Angle"_ustr);
  const float gap_um = by_width ? 1.0f : params.extract_input<float>("Gap (µm)"_ustr);
  const float turns = covered ? 0.0f : params.extract_input<float>("Turns"_ustr);
  const float phase = params.extract_input<float>("Phase"_ustr);
  const int seed = covered && !scy ? 0 : params.extract_input<int>("Seed"_ustr);
  const float variation = scy ? params.extract_input<float>("Wrap Variation"_ustr) : 0.0f;
  const float length_um = params.extract_input<float>("Length (µm)"_ustr);
  const float bend = params.extract_input<float>("Bend"_ustr);
  const int segments = params.extract_input<int>("Segments"_ustr);
  const int sides = params.extract_input<int>("Sides"_ustr);
  const bool need_mesh = params.output_is_required("Mesh"_ustr);
  const double scale = 1.0 + params.extract_input<float>("Stretch"_ustr) / 100.0;
  const int yarn_id = params.extract_input<int>("Yarn ID"_ustr);
  const auto fail = [&](const StringRef message) {
    params.error_message_add(NodeWarningType::Error, message);
    params.set_default_remaining_outputs();
  };
  if (count < 1 || count > 37 || segments < 2 || segments > 16384 ||
      (need_mesh && (sides < 8 || sides > 512)))
  {
    fail(TIP_("Choose 1 to 37 filaments, 2 to 16384 segments and 8 to 512 sides"));
    return;
  }
  Material *core = covered ? params.extract_input<Material *>("Core Material"_ustr) : nullptr;
  float core_d = covered ? params.extract_input<float>("Core Diameter (µm)"_ustr) : 0;
  const float spread = scy ? params.extract_input<float>("Bundle Spread"_ustr) : 1.0f;
  const float wraps_per_meter = scy ? params.extract_input<float>("Wraps per Meter"_ustr) : 0.0f;
  if (!(variation >= 0.0f && variation <= 1.0f)) {
    fail(TIP_("Wrap Variation must be between zero and one"));
    return;
  }
  if (scy && (!(wraps_per_meter > 0) || !std::isfinite(wraps_per_meter))) {
    fail(TIP_("Wraps per Meter must be finite and positive"));
    return;
  }
  const float pitch = scy     ? 1e6f / wraps_per_meter :
                      covered ? params.extract_input<float>("Wrap Pitch (µm)"_ustr) :
                                0;
  const bool reverse = covered && params.extract_input<bool>("Reverse Wrap"_ustr);
  const float wrap_rest = covered ? params.extract_input<float>("Wrap Rest Length (µm)"_ustr) : 0;
  if (from_material && (!filament::read_material_diameter(material, diameter_um) ||
                        !filament::read_material_diameter(core, core_d)))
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
  const int samples = segments + 1;
  const Curves *guide = input.get_curves();
  const int guides = guide ? guide->geometry.wrap().curves_num() : 1;
  if (guides < 1 || !(scale > 0.0) || !std::isfinite(scale)) {
    fail(TIP_("Supply a guide and a positive axial scale"));
    return;
  }
  const bool cyclic = guide && guide->geometry.wrap().cyclic()[0];
  if (guide && !guide->geometry.wrap().cyclic().is_single()) {
    const VArray<bool> flags = guide->geometry.wrap().cyclic();
    for (const int row : IndexRange(guides)) {
      if (flags[row] != cyclic) {
        fail(TIP_("Use separate Yarn Geometry nodes for open and closed guides"));
        return;
      }
    }
  }
  if (cyclic && packing == Realistic) {
    fail(TIP_("Use a periodic packing without random migration on closed guides"));
    return;
  }
  const bool need_axes = scy && params.output_is_required("Thread Axes"_ustr);
  /* In the whole-thread branch the radius needs the same reference-length fit as the
   * full sweep. No helical paths or collision tests are needed unless the user also
   * requests explicit strands or one of their measurements. */
  bool axes_only = need_axes && !need_mesh;
  if (axes_only) {
    for (const bNodeSocket *socket : params.node().output_sockets()) {
      if (socket->is_available() && socket->identifier_ustr() != "Thread Axes"_ustr &&
          params.output_is_required(socket->identifier_ustr()))
      {
        axes_only = false;
        break;
      }
    }
  }
  const int64_t total_points = int64_t(guides) * (axes_only ? 1 : count) * samples;
  if (int64_t(guides) * (axes_only ? 1 : count) > 2048 || total_points > 1048576 ||
      (need_mesh && total_points * sides > 8388608))
  {
    fail(TIP_("Reduce guide count, segments or sides for this yarn mesh"));
    return;
  }
  if (yarn_id > std::numeric_limits<int>::max() - (guides - 1)) {
    fail(TIP_("The initial yarn ID is too large for this number of guides"));
    return;
  }

  /* The same spline order is used for path construction, collision tests, mesh
   * generation and core material assignment. Filament IDs restart per guide. */
  std::optional<bke::CurvesGeometry> axes;
  const int axis_size = cyclic ? segments : samples;
  if (need_axes) {
    axes.emplace(guides * axis_size, guides);
    axes->fill_curve_types(CURVE_TYPE_POLY);
    MutableSpan<int> axis_offsets = axes->offsets_for_write();
    for (const int i : axis_offsets.index_range()) {
      axis_offsets[i] = i * axis_size;
    }
    if (cyclic) {
      axes->cyclic_for_write().fill(true);
    }
  }
  const int strands_num = axes_only ? 0 : count * guides;
  Array<float, 37> diameters(strands_num, diameter_um / um_per_bu);
  Array<float> point_diameters(preserve_core && !axes_only ? total_points : 0,
                               diameter_um / um_per_bu);
  bke::CurvesGeometry paths(strands_num * samples, strands_num);
  paths.fill_curve_types(CURVE_TYPE_POLY);
  MutableSpan<int> offsets = paths.offsets_for_write();
  for (const int i : offsets.index_range()) {
    offsets[i] = i * samples;
  }
  Set<int> ids;
  double length = 0.0, winding = 0.0, revolutions = 0.0, wrap_length = 0.0;
  float width = 0, thickness = 0;
  std::string error;
  for (const int row : IndexRange(guides)) {
    const IndexRange strands(row * count, count);
    if (covered && !axes_only) {
      diameters[strands.start()] = core_d / um_per_bu;
    }
    YarnProfile profile(samples, yarn_id + row);
    profile.wrap_pitch = pitch;
    profile.target_width = by_width;
    if (scy) {
      profile.single_cover.emplace().pitch_um = pitch;
    }
    yarn_paths::Section section{gap_um, ratio, angle};
    section.spread = spread;
    profile.sections.fill(section);
    Array<float3> axis(samples);
    if (guide) {
      if (!sample_guide(*guide, row, um_per_bu, scale, turns, axis, profile, error)) {
        fail("Guide " + std::to_string(row) + ": " + error);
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
        if (preserve_core) {
          if (!profile.fit_core(core_d, cyclic)) {
            fail(TIP_("Invalid material length or axial stretch for the core"));
            return;
          }
          if (!axes_only) {
            const int core_index = strands.start();
            float maximum = 0.0f;
            for (const int i : IndexRange(samples)) {
              const float d = profile.sections[i].core_diameter_um / um_per_bu;
              point_diameters[core_index * samples + i] = d;
              maximum = std::max(maximum, d);
            }
            diameters[core_index] = maximum;
          }
        }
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
    if (axes) {
      const IndexRange dst(row * axis_size, axis_size);
      axes->positions_for_write().slice(dst).copy_from(axis.as_span().take_front(axis_size));
      const auto write = [&](const StringRef name, auto get) {
        auto attr = axes->attributes_for_write().lookup_or_add_for_write_span<decltype(get(0))>(
            name, bke::AttrDomain::Point);
        for (const int i : IndexRange(axis_size)) {
          attr.span[dst.start() + i] = get(i);
        }
        attr.finish();
      };
      const auto core_um = [&](int i) {
        return preserve_core ? profile.sections[i].core_diameter_um : core_d;
      };
      write("radius", [&](int i) { return 0.5f * core_um(i) / um_per_bu; });
      write("core_diameter_um", core_um);
      write("core_stretch", [&](int i) { return profile.stretch[i]; });
      write("gap_um", [&](int i) { return profile.sections[i].gap; });
      write("s0_um", [&](int i) { return float(profile.start_um + profile.rest_um * i / segments); });
      write("yarn_id", [&](int) { return profile.id; });
      if (guide && !profile.source_indices.is_empty()) {
        const auto attrs = guide->geometry.wrap().attributes();
        if (const auto values = attrs.lookup<int>("weave_axis", bke::AttrDomain::Point)) {
          write("weave_axis", [&](int i) { return values.varray[profile.source_indices[i]]; });
        }
      }
      if (axes_only) {
        if (!ids.add(profile.id)) {
          fail(TIP_("Each guide needs a distinct yarn_id"));
          return;
        }
        continue;
      }
    }
    Array<SectionFrame> frames(samples);
    if (!section_frames(axis, cyclic, profile.surface_normal, frames, error)) {
      fail("Guide " + std::to_string(row) + ": " + error);
      return;
    }
    if (cyclic) {
      /* Parallel transport may rotate the frame around a closed guide. Pick the
       * nearest compatible winding and distribute the residual over rest length. */
      const float3 n = frames.first().normal;
      const double fraction = std::atan2(math::dot(n, frames.last().binormal),
                                         math::dot(n, frames.last().normal)) /
                              (2.0 * std::numbers::pi);
      const double adjusted = std::round(profile.total_turns - fraction) + fraction;
      profile.constant_twist(float(adjusted));
      if (covered) {
        if (std::abs(adjusted) < 1e-7) {
          fail(TIP_("The yarn is too short for a full wrap"));
          return;
        }
        profile.wrap_pitch = float(profile.rest_um / std::abs(adjusted));
        if (scy) {
          profile.single_cover->pitch_um = profile.wrap_pitch;
        }
      }
    }
    if (!std::isfinite(profile.total_turns) || !std::isfinite(float(profile.length_um)) ||
        !std::isfinite(float(profile.max_rate)))
    {
      fail(TIP_("Invalid axial length or twist"));
      return;
    }
    /* Use the largest local rate. Opposing twists can cancel in the total. */
    if (count > 1 && profile.max_rate * profile.rest_um * 24.0 > 1000.0 * segments + 1e-6) {
      fail(TIP_("Increase Segments to sample the strongest local twist at 24 segments per turn"));
      return;
    }
    if (!ids.add(profile.id)) {
      fail(TIP_("Each guide needs a distinct yarn_id"));
      return;
    }
    float guide_phase = phase;
    if (variation > 0.0f) {
      guide_phase += profile.single_cover->init_variation(
          variation, seed, profile.id, std::abs(profile.total_turns));
    }
    MutableSpan<float3> positions = paths.positions_for_write().slice(row * count * samples,
                                                                      count * samples);
    if (!build_yarn_paths(axis,
                          frames,
                          count,
                          bundle,
                          profile.sections,
                          scy ? &*profile.single_cover : nullptr,
                          profile.rotations,
                          guide_phase,
                          int(packing),
                          seed,
                          positions,
                          error))
    {
      fail("Guide " + std::to_string(row) + ": " + error);
      return;
    }
    if (cyclic) {
      for (const int j : IndexRange(count)) {
        MutableSpan<float3> path = positions.slice(j * samples, samples);
        if (math::distance(path.first(), path.last()) > 0.01f * diameters[strands.start() + j]) {
          fail(TIP_("Filament cross section is discontinuous at the seam"));
          return;
        }
        path.last() = path.first();
      }
    }
    profile.write_attributes(paths, strands, guide_phase, guide);
    if (covered) {
      wrap_length += measure_covered(paths, strands, profile, bundle, wrap_rest);
    }
    for (const auto &section : profile.sections) {
      width = std::max(width, section.width);
      thickness = std::max(thickness, section.thickness);
    }
    length += profile.length_um;
    winding += profile.total_turns;
    revolutions += std::abs(profile.total_turns);
  }
  if (axes) {
    params.set_output("Thread Axes"_ustr,
                      GeometrySet::from_curves(bke::curves_new_nomain(std::move(*axes))));
    if (axes_only) {
      return;
    }
  }
  float min_gap = 0;
  curve_clearance::ClearanceReport report;
  const bool valid = check_yarn_clearance(
      paths.positions(), samples, diameters, min_gap, error, report, count, cyclic, point_diameters);
  const auto crossings = paths.attributes().lookup<int>("crossing_id", bke::AttrDomain::Point);
  const int first = crossings && report.first >= 0 ? crossings.varray[report.first] : -1;
  const int second = crossings && report.second >= 0 ? crossings.varray[report.second] : -1;
  params.set_output("Problem Crossing"_ustr, first);
  params.set_output("Other Crossing"_ustr, second);
  params.set_output("Min Bend Radius (µm)"_ustr,
                    std::isfinite(report.bend_radius) ? float(report.bend_radius * um_per_bu) :
                                                        0.0f);
  params.set_output("Cross Gap (µm)"_ustr,
                    std::isfinite(report.cross_gap) ? float(report.cross_gap * um_per_bu) : 0.0f);
  if (!valid) {
    if (first >= 0) {
      std::string message = "Weave crossing " + std::to_string(first);
      if (second >= 0) {
        message += " and crossing " + std::to_string(second);
      }
      error = message + ": " + error;
    }
    fail(error);
    return;
  }
  if (cyclic) {
    /* Drop the duplicated integration endpoint before sweeping. The final edge
     * joins the first ring of the same filament, without caps or extra faces. */
    Array<int> ends(strands_num);
    for (const int strand : IndexRange(strands_num)) {
      ends[strand] = (strand + 1) * samples - 1;
    }
    IndexMaskMemory memory;
    paths.remove_points(IndexMask::from_indices(ends.as_span(), memory), {});
    paths.cyclic_for_write().fill(true);
  }
  if (covered) {
    params.set_output("Core Length (µm)"_ustr, float(length));
    params.set_output("Wrap Length (µm)"_ustr, float(wrap_length));
  }
  params.set_output("Width (µm)"_ustr, width);
  params.set_output("Thickness (µm)"_ustr, thickness);
  params.set_output("Current Length (µm)"_ustr, float(length));
  params.set_output("Total Turns"_ustr, float(winding));
  params.set_output("Pitch (µm)"_ustr, revolutions > 1e-12 ? float(length / revolutions) : 0.0f);
  params.set_output("Min Gap (µm)"_ustr, min_gap * um_per_bu);
  /* Keep one public boundary for both paths. No packing or guide metadata is needed
   * by the sweep. A mesh-only graph also owns the temporary curves through GeometrySet. */
  const bool need_curves = params.output_is_required("Curves"_ustr);
  if (need_mesh || need_curves) {
    MutableSpan<float> radii = paths.radius_for_write();
    for (const int i : paths.curves_range()) {
      MutableSpan<float> strand = radii.slice(paths.points_by_curve()[i]);
      if (preserve_core && i % count == 0) {
        /* Closed paths no longer contain the repeated endpoint used by the clearance test. */
        for (const int j : strand.index_range()) {
          strand[j] = 0.5f * point_diameters[i * samples + j];
        }
      }
      else {
        strand.fill(0.5f * diameters[i]);
      }
    }
    if (covered) {
      auto indices = paths.attributes_for_write().lookup_or_add_for_write_only_span<int>(
          "material_index", bke::AttrDomain::Curve);
      indices.span.fill(0);
      for (const int row : IndexRange(guides)) {
        indices.span[row * count] = 1;
      }
      indices.finish();
    }
    Curves *curves = bke::curves_new_nomain(std::move(paths));
    if (covered) {
      BKE_id_material_eval_assign(&curves->id, 2, core);
    }
    if (material) {
      BKE_id_material_eval_assign(&curves->id, 1, material);
    }
    GeometrySet lines = GeometrySet::from_curves(curves);
    if (need_mesh) {
      Mesh *mesh = filament::sweep(*curves, sides, error);
      if (mesh) {
        params.set_output("Mesh"_ustr, GeometrySet::from_mesh(mesh));
      }
      else {
        params.error_message_add(NodeWarningType::Error, error);
        params.set_output("Mesh"_ustr, GeometrySet());
      }
    }
    if (need_curves) {
      params.set_output("Curves"_ustr, std::move(lines));
    }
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
