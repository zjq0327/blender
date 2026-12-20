/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>
#include <numbers>

#include "BLI_array.hh"
#include "BLI_math_vector.hh"

#include "BKE_attribute.hh"
#include "BKE_curve_to_mesh.hh"
#include "BKE_curves.hh"
#include "BKE_mesh.hh"
#include "BKE_node_runtime.hh"

#include "DNA_material_types.h"

#include "MEM_guardedalloc.h"

#include "node_geo_filament_geometry.hh"
#include "node_geometry_util.hh"

namespace blender::nodes::filament {

/* Optional adapter for old material-driven graphs. The sweep itself never reads a shader. */
bool read_material_diameter(Material *material, float &diameter_um)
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
  diameter_um = shaders.first()->custom3;
  return true;
}

Mesh *sweep(const Curves &curves, const int sides, std::string &error)
{
  const bke::CurvesGeometry &paths = curves.geometry.wrap();
  if (paths.points_num() == 0) {
    return nullptr;
  }
  if (sides < 8 || sides > 512 || int64_t(paths.points_num()) * sides > 8388608) {
    error = "Use 8 to 512 sides and at most 8388608 swept vertices";
    return nullptr;
  }
  if (!paths.is_single_type(CURVE_TYPE_POLY) || !paths.attributes().contains("radius")) {
    error = "Supply polyline centerlines with a point radius in Blender units";
    return nullptr;
  }
  const OffsetIndices ranges = paths.points_by_curve();
  const VArray<bool> cyclic = paths.cyclic();
  for (const int i : paths.curves_range()) {
    if (ranges[i].size() < (cyclic[i] ? 3 : 2)) {
      error = "A filament needs at least two points, or three on a closed curve";
      return nullptr;
    }
  }

  /* Preserve the original profile and relative scales for bit-identical legacy meshes.
   * A point-domain radius also supports tapered strands and mixed open/closed inputs. */
  const VArraySpan<float> radii(paths.radius());
  const float reference = radii.last();
  bool uniform = true;
  for (const float radius : radii) {
    if (!(radius > 0.0f) || !std::isfinite(radius)) {
      error = "Filament radii must be finite and positive";
      return nullptr;
    }
    uniform &= radius == reference;
  }
  bke::CurvesGeometry profile(sides, 1);
  profile.fill_curve_types(CURVE_TYPE_POLY);
  profile.cyclic_for_write()[0] = true;
  MutableSpan<float3> circle = profile.positions_for_write();
  for (const int i : circle.index_range()) {
    const float angle = 2.0f * std::numbers::pi_v<float> * float(i) / float(sides);
    circle[i] = reference * float3(std::cos(angle), std::sin(angle), 0);
  }
  Array<float> scales(uniform ? 0 : paths.points_num());
  for (const int i : scales.index_range()) {
    scales[i] = radii[i] / reference;
    if (!std::isfinite(scales[i])) {
      error = "Filament radius ratio is too large";
      return nullptr;
    }
  }
  const VArray<float> scale = uniform ? VArray<float>() : VArray<float>::from_span(scales);
  Mesh *mesh = bke::curve_to_mesh_sweep(paths, profile, scale, true);
  if (mesh) {
    mesh->mat = MEM_dupalloc(curves.mat);
    mesh->totcol = curves.totcol;
    /* A built-in curve material slot is not reliably mapped to the face domain by a
     * generic sweep. Each polyline contributes one contiguous range, including its caps.
     * Neither curve order, yarn membership nor a particular core index is assumed. */
    if (const auto slots = paths.attributes().lookup<int>("material_index",
                                                          bke::AttrDomain::Curve))
    {
      auto indices = mesh->attributes_for_write().lookup_or_add_for_write_only_span<int>(
          "material_index", bke::AttrDomain::Face);
      int start = 0;
      for (const int i : paths.curves_range()) {
        const int faces = cyclic[i] ? ranges[i].size() * sides :
                                      (ranges[i].size() - 1) * sides + 2;
        indices.span.slice(start, faces).fill(slots.varray[i]);
        start += faces;
      }
      BLI_assert(start == mesh->faces_num);
      indices.finish();
    }
  }
  return mesh;
}

}  // namespace blender::nodes::filament

namespace blender::nodes::node_geo_filament_geometry_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Geometry>("Curves"_ustr)
      .only_realized_data()
      .supported_type(GeometryComponent::Type::Curve)
      .description("One polyline per filament with a positive point radius in Blender units");
  b.add_input<decl::Int>("Sides"_ustr).default_value(12).min(8).max(512);
  b.add_output<decl::Geometry>("Mesh"_ustr)
      .propagate_all_geometry()
      .description("Sweep each filament independently, closing only the ends of open curves");
}

static void node_geo_exec(GeoNodeExecParams params)
{
  const GeometrySet geometry = params.extract_input<GeometrySet>("Curves"_ustr);
  const int sides = params.extract_input<int>("Sides"_ustr);
  const Curves *curves = geometry.get_curves();
  if (!curves) {
    params.set_default_remaining_outputs();
    return;
  }
  std::string error;
  Mesh *mesh = filament::sweep(*curves, sides, error);
  if (!mesh) {
    if (!error.empty()) {
      params.error_message_add(NodeWarningType::Error, error);
    }
    params.set_default_remaining_outputs();
    return;
  }
  params.set_output("Mesh"_ustr, GeometrySet::from_mesh(mesh));
}

static void node_register()
{
  static bke::bNodeType ntype;
  geo_node_type_base(&ntype, "GeometryNodeFilamentGeometry"_ustr);
  ntype.ui_name = "Filament Geometry";
  ntype.ui_description = "Build filament tubes from centerlines and point radii";
  ntype.nclass = NODE_CLASS_GEOMETRY;
  ntype.declare = node_declare;
  ntype.geometry_node_execute = node_geo_exec;
  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_geo_filament_geometry_cc
