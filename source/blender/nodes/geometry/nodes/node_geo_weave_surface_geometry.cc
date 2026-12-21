/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>

#include "BKE_attribute.hh"
#include "BKE_curves.hh"
#include "BKE_image.hh"
#include "BKE_mesh.hh"
#include "BKE_node_runtime.hh"

#include "GEO_reverse_uv_sampler.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf_types.hh"

#include "node_geo_weave_deform.hh"
#include "node_geometry_util.hh"

namespace blender::nodes::node_geo_weave_surface_geometry_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Geometry>("Curve"_ustr)
      .supported_type(GeometryComponent::Type::Curve)
      .description("Flat yarns from Weave Geometry with weave_uv and s0_um");
  b.add_input<decl::Geometry>("Surface"_ustr)
      .supported_type(GeometryComponent::Type::Mesh)
      .description("Static worn mesh, built from the relaxed shell with the weave fit applied once");
  b.add_input<decl::String>("UV Map"_ustr)
      .default_value("UVMap")
      .description("One continuous UV sheet, U along the weft, V along the warp");
  b.add_input<decl::Bool>("Close U"_ustr)
      .description("Join weft-only guides across a welded U seam, retaining its full reference length");
  b.add_input<decl::Geometry>("Pose"_ustr)
      .supported_type(GeometryComponent::Type::Mesh)
      .description("Optional posed copy of Surface with matching topology and vertex order");
  b.add_input<decl::Image>("Stretch Map"_ustr)
      .description("Optional Non-Color data. R controls strength and GB encode the double angle "
                   "from the U direction. Unassigned means full strength along U");
  b.add_input<decl::Bool>("Apply Paint"_ustr)
      .default_value(true)
      .description("Fit a shared deformation field to the painted material targets");
  b.add_input<decl::Bool>("Free Sheet"_ustr)
      .description("Unbounded XY swatch in the rest frame, without a pose or periodic seam");
  b.add_input<decl::Bool>("Refine Paint"_ustr)
      .description("Refine the directional stretch on the actual yarn samples after smoothing");
  b.add_output<decl::Geometry>("Curve"_ustr)
      .description("Surface guides with triangle indices, barycentric weights and signed heights");
}

/* Sample at texel centers. Only U on a closed guide is periodic. Filtering the double
 * angle before normalizing makes 179 and 1 degrees interpolate through horizontal. */
static float3 sample_paint(const ImBuf &buf, const float2 uv, const bool close)
{
  const float2 p = uv * float2(buf.x, buf.y) - float2(0.5f);
  const int x = int(std::floor(p.x));
  const int y = int(std::floor(p.y));
  const auto fetch = [&](int i, int j) -> float3 {
    i = close ? (i + buf.x) % buf.x : std::clamp(i, 0, buf.x - 1);
    j = std::clamp(j, 0, buf.y - 1);
    const size_t index = size_t(j) * buf.x + i;
    if (const float *pixels = buf.float_data()) {
      const float *rgb = pixels + index * buf.channels;
      if (buf.channels == 1) {
        return float3(rgb[0], 1.0f, 0.5f);
      }
      return float3(rgb[0], rgb[1], rgb[2]);
    }
    const uint8_t *rgb = buf.byte_data() + index * 4;
    return float3(rgb[0], rgb[1], rgb[2]) / 255.0f;
  };
  const float3 a = math::interpolate(fetch(x, y), fetch(x + 1, y), p.x - x);
  const float3 b = math::interpolate(fetch(x, y + 1), fetch(x + 1, y + 1), p.x - x);
  return math::interpolate(a, b, p.y - y);
}

static void node_geo_exec(GeoNodeExecParams params)
{
  GeometrySet input = params.extract_input<GeometrySet>("Curve"_ustr);
  const GeometrySet surface = params.extract_input<GeometrySet>("Surface"_ustr);
  const GeometrySet pose = params.extract_input<GeometrySet>("Pose"_ustr);
  Image *paint = params.extract_input<Image *>("Stretch Map"_ustr);
  const std::string name = params.extract_input<std::string>("UV Map"_ustr);
  const bool close = params.extract_input<bool>("Close U"_ustr);
  const bool apply = params.extract_input<bool>("Apply Paint"_ustr);
  const bool free_sheet = params.extract_input<bool>("Free Sheet"_ustr);
  const bool refine = params.extract_input<bool>("Refine Paint"_ustr);
  const auto fail = [&](StringRef message) {
    params.error_message_add(NodeWarningType::Error, message);
    params.set_default_remaining_outputs();
  };
  const Mesh *mesh = surface.get_mesh();
  const Mesh *posed = pose.get_mesh();
  Curves *data = input.get_curves_for_write();
  if (free_sheet && (close || posed || !apply)) {
    fail(TIP_("Free Sheet needs Apply Paint with Close U disabled and Pose disconnected"));
    return;
  }
  if (!mesh || mesh->faces_num == 0 || !data || data->geometry.wrap().is_empty()) {
    fail(TIP_("Connect flat warp and weft guides and a realized control mesh with faces"));
    return;
  }
  if (!posed && params.node().input_by_identifier("Pose"_ustr)->is_directly_linked()) {
    fail(TIP_("Pose requires a realized mesh when connected"));
    return;
  }
  if (posed && (posed->verts_num != mesh->verts_num || posed->face_offsets() != mesh->face_offsets() ||
                posed->corner_verts() != mesh->corner_verts()))
  {
    fail(TIP_("Pose and Surface must have identical vertex and face corner order"));
    return;
  }
  bke::CurvesGeometry &curves = data->geometry.wrap();
  const bke::AttributeAccessor attrs = curves.attributes();
  const auto uv = attrs.lookup<float2>("weave_uv", bke::AttrDomain::Point);
  const auto rest = attrs.lookup<float>("s0_um", bke::AttrDomain::Point);
  const auto map = mesh->attributes().lookup<float2>(name);
  if (!map || map.domain != bke::AttrDomain::Corner || !uv || !rest ||
      attrs.contains("weave_triangle"))
  {
    fail(TIP_("Use a face corner UV map and unmapped guides from Weave Geometry"));
    return;
  }
  const VArraySpan<float2> uv_map(map.varray);
  for (const float2 p : uv_map) {
    if (!(p.x >= 0 && p.x <= 1 && p.y >= 0 && p.y <= 1)) {
      fail(TIP_("Use a finite normalized UV sheet"));
      return;
    }
  }
  const Span<int3> tris = mesh->corner_tris();
  const Span<int> verts = mesh->corner_verts();
  const Span<float3> positions = mesh->vert_positions();
  const Span<float3> normals = mesh->vert_normals();
  const Span<float3> pose_positions = posed ? posed->vert_positions() : positions;
  const Span<float3> pose_normals = posed ? posed->vert_normals() : normals;
  using Sampler = geometry::ReverseUVSampler;
  const Sampler sampler(uv_map, tris, /*stable_ties=*/true);
  Array<Sampler::Result> hits(curves.points_num());
  const VArraySpan<float2> coords(uv.varray);
  for (const float2 coord : coords) {
    if (!(coord.x >= 0 && coord.x <= 1 && coord.y >= 0 && coord.y <= 1)) {
      fail(TIP_("Weave coordinates must be in the unit UV square"));
      return;
    }
  }
  const Span<float3> flat = curves.positions();
  const auto point = bke::AttrDomain::Point;
  const auto extension = attrs.lookup_or_default<float>("weave_extension", point, 0.0f);
  const auto rest_pos = attrs.lookup<float3>("weave_rest_position", point);
  const auto rest_uv = attrs.lookup<float2>("weave_rest_uv", point);
  const auto col = attrs.lookup<int>("column_id", point);
  const bool solve = free_sheet || (apply && paint);
  if (solve && (!rest_pos || !rest_uv || !col || !attrs.contains("weave_extension"))) {
    fail(TIP_("Paint deformation requires rest positions and material coordinates from Weave Geometry"));
    return;
  }

  /* The first point of a woven yarn lies halfway across a cell. Measure
   * the entire grid using the ends of both orthogonal yarn families. */
  double2 size(1), extent(1);
  int columns = 1, rows = 1;
  if (solve) {
    const auto row = attrs.lookup<int>("row_id", point);
    if (!row) {
      fail(TIP_("Missing weft row indices"));
      return;
    }
    double2 lo(flat[0].x, flat[0].y), hi = lo;
    double2 lo0(rest_pos.varray[0].x, rest_pos.varray[0].y), hi0 = lo0;
    for (const int i : flat.index_range()) {
      const float3 p0 = rest_pos.varray[i];
      const double2 p(flat[i].x, flat[i].y), r(p0.x, p0.y);
      hi = math::max(hi, p);
      lo = math::min(lo, p);
      hi0 = math::max(hi0, r);
      lo0 = math::min(lo0, r);
      columns = std::max(columns, std::clamp(col.varray[i], 0, 63) + 1);
      rows = std::max(rows, std::clamp(row.varray[i], 0, 63) + 1);
    }
    size = hi0 - lo0;
    extent = hi - lo;
    if (!(size.x > 0 && size.y > 0 && extent.x > 0 && extent.y > 0) ||
        !std::isfinite(math::length_squared(size) + math::length_squared(extent))) {
      fail(TIP_("Invalid dimensions on the weave sheet"));
      return;
    }
  }
  /* The paint solver is optional. Guides already include the global width
   * stretch when paint is disabled, so the measurement must include it too. */
  const double2 fit = free_sheet || !rest_pos ? double2(1) :
                      solve                   ? extent / size :
                                                double2(1.0 + extension.varray[0], 1.0);
  weave_deform::Sheet sheet(columns, rows, size, extension.varray[0], close, free_sheet);
  Array<float3> samples(flat.size());
  bool solved = true;
  bool changed = false;
  const auto read_field = [&](const ImBuf *buf) {
    const auto sample = [&](const float2 p) -> float3 {
      return buf ? sample_paint(*buf, p, close) : float3(1.0f, 1.0f, 0.5f);
    };
    for (const int i : flat.index_range()) {
      samples[i] = sample(free_sheet ? rest_uv.varray[i] : coords[i]);
    }
    if (solve) {
      solved = sheet.solve(fit, [&](const float2 p) {
        const float3 rgb = sample(p);
        const weave_deform::Target t(rgb);
        changed |= t.fraction != 1.0 || t.axis2 != double2(1, 0);
        return rgb;
      });
    }
  };
  if (paint) {
    if (!IMB_colormanagement_space_name_is_data(paint->colorspace_settings.name)) {
      fail(TIP_("Stretch Map must use Non-Color data"));
      return;
    }
    ImageUser user;
    BKE_imageuser_default(&user);
    void *lock = nullptr;
    ImBuf *buf = BKE_image_acquire_ibuf(paint, &user, &lock);
    if (!buf || buf->x <= 0 || buf->y <= 0 ||
        (buf->float_data() ? (buf->channels != 1 && buf->channels < 3) : !buf->byte_data()))
    {
      if (buf) {
        BKE_image_release_ibuf(paint, buf, lock);
      }
      fail(TIP_("Cannot read Stretch Map pixels"));
      return;
    }
    read_field(buf);
    BKE_image_release_ibuf(paint, buf, lock);
  }
  else {
    read_field(nullptr);
  }
  if (!solved) {
    fail(TIP_("The weave sheet solver did not converge"));
    return;
  }

  const bool deform = free_sheet || (solve && changed && extension.varray[0] > 0);
  if (deform && refine && !free_sheet) {
    sheet.refine(fit, samples, VArraySpan<float2>(rest_uv.varray));
  }
  Array<float2> binding(flat.size());
  Array<float3> sheet_positions(flat.size());
  Array<weave_deform::Frame> frames(flat.size());
  for (const int i : flat.index_range()) {
    binding[i] = coords[i];
    sheet_positions[i] = flat[i];
    frames[i] = {double2(fit.x, 0), double2(0, fit.y)};
    if (!deform) {
      continue;
    }
    const double2 material(rest_uv.varray[i]);
    const float3 p = rest_pos.varray[i];
    if (!(material.x >= 0 && material.x <= 1 && material.y >= 0 && material.y <= 1)) {
      fail(TIP_("Invalid relaxed material coordinates"));
      return;
    }
    const double2 delta = sheet.at(material);
    frames[i] = sheet.frame(material, fit);
    if (!(frames[i].determinant() > 1.e-5)) {
      fail(TIP_("Weave deformation folds over. Reduce contrast or broaden the stroke"));
      return;
    }
    /* Apply the same in-plane displacement to both sides of a crossing. */
    const double2 q = double2(p.x, p.y) * fit + delta;
    sheet_positions[i] = float3(float(q.x), float(q.y), p.z);
    if (free_sheet) {
      binding[i] = rest_uv.varray[i];
      continue;
    }
    double2 b = double2(0.5) + q / extent;
    if (close) {
      b.x -= std::floor(b.x);
    }
    if (!(b.x >= -1.e-5 && b.x <= 1.00001 && b.y >= -1.e-5 && b.y <= 1.00001)) {
      fail(TIP_("Weave deformation leaves the fitted sheet"));
      return;
    }
    binding[i] = float2(float(std::clamp(b.x, 0.0, 1.0)), float(std::clamp(b.y, 0.0, 1.0)));
  }
  sampler.sample_many(binding, hits);
  Array<float3> mapped(flat.size());
  Array<float3> directions(flat.size());
  Array<float3> worn(flat.size());
  Array<float3> worn_normals(flat.size());
  for (const int i : flat.index_range()) {
    Sampler::Result &hit = hits[i];
    if (free_sheet) {
      worn[i] = mapped[i] = sheet_positions[i];
      directions[i] = worn_normals[i] = float3(0, 0, 1);
      continue;
    }
    if (hit.type != Sampler::ResultType::Ok) {
      fail(std::string(hit.type == Sampler::ResultType::Multiple ? "Overlapping UVs" :
                                                                    "Missing UV coverage") +
           " at weave point " + std::to_string(i));
      return;
    }
    const int3 tri = tris[hit.tri_index];
    float3 &w = hit.bary_weights;
    w /= w.x + w.y + w.z;
    const auto interpolate = [&](const Span<float3> values) {
      return w.x * values[verts[tri.x]] + w.y * values[verts[tri.y]] +
             w.z * values[verts[tri.z]];
    };
    /* Bind only on the static surface. Even if a posed quad changes diagonal,
     * reuse the three original vertices and the same barycentric weights.
     * No position or strain is integrated from the previous evaluation. */
    worn_normals[i] = math::normalize(interpolate(normals));
    worn[i] = interpolate(positions) + flat[i].z * worn_normals[i];
    directions[i] = posed ? math::normalize(interpolate(pose_normals)) : worn_normals[i];
    mapped[i] = posed ? interpolate(pose_positions) + flat[i].z * directions[i] : worn[i];
    if (!(math::length_squared(worn_normals[i]) > 0.0f) ||
        !std::isfinite(math::length_squared(worn[i])) ||
        !(math::length_squared(directions[i]) > 0.0f) ||
        !std::isfinite(math::length_squared(mapped[i])))
    {
      fail(TIP_("The surface has a degenerate normal or invalid positions"));
      return;
    }
  }

  /* Validate both UV sides before removing any endpoints. The tolerance is
   * relative to the width of the unrolled sheet, independent of scene units. */
  const OffsetIndices ranges = curves.points_by_curve();
  Array<int> ends(curves.curves_num());
  Array<float> periods(curves.curves_num());
  for (const int row : curves.curves_range()) {
    const IndexRange range = ranges[row];
    if (curves.cyclic()[row] || range.size() < 4 || curves.curve_types()[row] != CURVE_TYPE_POLY) {
      fail(TIP_("Use one open poly spline per yarn"));
      return;
    }
    const int a = range.first(), b = range.last();
    ends[row] = b;
    periods[row] = rest.varray[b] - rest.varray[a];
    if (close) {
      if (std::abs(coords[a].x - coords[b].x) < 0.99f) {
        fail(TIP_("Close U requires weft-only guides. Warp yarns run along V"));
        return;
      }
      const float width = math::distance(flat[a], flat[b]);
      const auto seam_matches = [&](Span<float3> p, Span<float3> n) {
        const float3 before = math::normalize(p[b] - p[b - 1]);
        const float3 after = math::normalize(p[a + 1] - p[a]);
        return math::distance(p[a], p[b]) <= width * 1e-5f && math::dot(n[a], n[b]) >= 0.999f &&
               math::dot(before, after) >= 0.95f;
      };
      if (!(periods[row] > 0) || !seam_matches(worn, worn_normals) ||
          (posed && !seam_matches(mapped, directions)))
      {
        fail("U seam does not match position, normal or tangent on yarn " + std::to_string(row));
        return;
      }
    }
  }

  auto dst = curves.attributes_for_write();
  auto bound = dst.lookup_or_add_for_write_only_span<float2>("weave_bound_uv", point);
  auto sheet_pos = dst.lookup_or_add_for_write_only_span<float3>("weave_sheet_position", point);
  auto actual = dst.lookup_or_add_for_write_only_span<float>("weave_actual_percent", point);
  auto error = dst.lookup_or_add_for_write_only_span<float>("weave_error_percent", point);
  auto principal = dst.lookup_or_add_for_write_only_span<float2>("weave_actual_axis2", point);
  auto area = dst.lookup_or_add_for_write_only_span<float>("weave_area_ratio", point);
  auto solve_scale = dst.lookup_or_add_for_write_only_span<float>("weave_solve_scale", point);
  auto strength = dst.lookup_or_add_for_write_only_span<float>("weave_paint_strength", point);
  auto axis = dst.lookup_or_add_for_write_only_span<float2>("weave_paint_axis2", point);
  auto target = dst.lookup_or_add_for_write_only_span<float>("weave_target_percent", point);
  auto triangle = dst.lookup_or_add_for_write_only_span<int>("weave_triangle", point);
  auto weights = dst.lookup_or_add_for_write_only_span<float3>("weave_barycentric", point);
  auto height = dst.lookup_or_add_for_write_only_span<float>("weave_height", point);
  auto direction = dst.lookup_or_add_for_write_only_span<float3>("weave_normal", point);
  auto base = dst.lookup_or_add_for_write_only_span<float3>("weave_worn_position", point);
  auto base_normal = dst.lookup_or_add_for_write_only_span<float3>("weave_worn_normal", point);
  if (!triangle || !weights || !height || !direction || !base || !base_normal || !strength ||
      !axis || !target || !bound || !sheet_pos || !actual || !error || !principal || !area ||
      !solve_scale)
  {
    fail(TIP_("Incompatible existing weave binding attributes"));
    return;
  }
  for (const int i : flat.index_range()) {
    const weave_deform::Target t(samples[i]);
    strength.span[i] = float(t.fraction);
    axis.span[i] = float2(t.axis2);
    target.span[i] = 100.0f * extension.varray[i] * strength.span[i];
    actual.span[i] = float(100.0 * frames[i].stretch(t.axis2));
    error.span[i] = actual.span[i] - target.span[i];
    principal.span[i] = float2(frames[i].principal_axis());
    area.span[i] = float(frames[i].determinant());
    triangle.span[i] = free_sheet ? -1 : hits[i].tri_index;
    weights.span[i] = free_sheet ? float3(0) : hits[i].bary_weights;
    height.span[i] = flat[i].z;
    direction.span[i] = directions[i];
  }
  bound.span.copy_from(binding);
  sheet_pos.span.copy_from(sheet_positions);
  bound.finish();
  sheet_pos.finish();
  actual.finish();
  error.finish();
  principal.finish();
  area.finish();
  solve_scale.span.fill(float(sheet.correction_scale()));
  solve_scale.finish();
  triangle.finish();
  strength.finish();
  axis.finish();
  target.finish();
  weights.finish();
  height.finish();
  direction.finish();
  base.span.copy_from(worn);
  base_normal.span.copy_from(worn_normals);
  base.finish();
  base_normal.finish();
  curves.positions_for_write().copy_from(mapped);
  curves.tag_positions_changed();
  if (close) {
    auto period = dst.lookup_or_add_for_write_only_span<float>("weave_period_um",
                                                               bke::AttrDomain::Curve);
    if (!period) {
      fail(TIP_("Incompatible weave_period_um attribute"));
      return;
    }
    period.span.copy_from(periods);
    period.finish();
    IndexMaskMemory memory;
    curves.remove_points(IndexMask::from_indices(ends.as_span(), memory), {});
    curves.cyclic_for_write().fill(true);
  }
  input.keep_only({GeometryComponent::Type::Curve});
  params.set_output("Curve"_ustr, std::move(input));
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeWeaveSurfaceGeometry"_ustr);
  ntype.ui_name = "Weave Surface Geometry";
  ntype.ui_description = "Bind warp and weft to a UV surface, preserving crimp heights";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.default_width = bke::NodeWidth::_240;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_weave_surface_geometry_cc
