/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "node_geo_curve_clearance.hh"

namespace blender::nodes::node_geo_yarn_geometry_cc {

/* Actual filament surfaces must remain disjoint, even if the preview envelope was ignored.
 * Group by source guide so cross-course and within-bundle gaps stay separate. */
inline bool check_yarn_clearance(const Span<float3> positions,
                                 const int samples,
                                 const Span<float> diameters,
                                 float &min_gap,
                                 std::string &error,
                                 curve_clearance::ClearanceReport &report,
                                 const int strands_per_yarn,
                                 const bool cyclic,
                                 const Span<float> point_diameters = {})
{
  const auto reject_contact = [](const double distance_sq, const double contact_sq, const bool) {
    return distance_sq <= contact_sq;
  };
  return curve_clearance::check(positions,
                                int(diameters.size()),
                                samples,
                                diameters,
                                min_gap,
                                error,
                                report,
                                strands_per_yarn,
                                cyclic,
                                reject_contact,
                                point_diameters);
}

}  // namespace blender::nodes::node_geo_yarn_geometry_cc
