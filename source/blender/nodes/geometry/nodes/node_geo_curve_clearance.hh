/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

#include "BLI_array.hh"
#include "BLI_bounds_types.hh"
#include "BLI_math_vector.hh"
#include "BLI_span.hh"

namespace blender::nodes::curve_clearance {

namespace detail {

/* Use double precision before subtracting endpoints. A fixed length tolerance is unsuitable for
 * yarns that may span either a few Blender units or a few micrometers in a metric scene. */
inline double segment_distance_squared(const double3 &a,
                                       const double3 &b,
                                       const double3 &c,
                                       const double3 &d)
{
  const double3 u = b - a;
  const double3 v = d - c;
  const double3 w = c - a;
  const double3 normal = math::cross(u, v);
  const double det = math::length_squared(normal);
  if (det > 0.0) {
    const double s = math::dot(math::cross(w, v), normal);
    const double t = math::dot(math::cross(w, u), normal);
    if (s > 0.0 && s < det && t > 0.0 && t < det) {
      const double projected = math::dot(w, normal);
      return projected * projected / det;
    }
  }

  /* Outside the line-line solution, including parallel lines, an endpoint realizes the minimum. */
  const auto point_to_edge = [](const double3 &offset, const double3 &edge) {
    const double t = std::clamp(math::dot(offset, edge) / math::length_squared(edge), 0.0, 1.0);
    return math::length_squared(offset - t * edge);
  };
  return std::min({point_to_edge(a - c, v),
                   point_to_edge(b - c, v),
                   point_to_edge(c - a, u),
                   point_to_edge(d - a, u)});
}

/* A contiguous subtree with n segments occupies 2n - 1 nodes in preorder. Grouping by curve
 * order also lets the self-contact traversal skip whole runs of nearly straight segments. */
struct SegmentRange {
  Bounds<double3> box;
  int start;
  int size;
};

inline void build_tree(const Span<float3> points,
                       const MutableSpan<SegmentRange> tree,
                       const int node,
                       const int start,
                       const int size)
{
  SegmentRange &range = tree[node];
  range.start = start;
  range.size = size;
  if (size == 1) {
    const double3 a(points[start]);
    const double3 b(points[start + 1]);
    range.box = {math::min(a, b), math::max(a, b)};
    return;
  }
  const int half = size / 2;
  const int left = node + 1;
  const int right = node + 2 * half;
  build_tree(points, tree, left, start, half);
  build_tree(points, tree, right, start + half, size - half);
  range.box = {math::min(tree[left].box.min, tree[right].box.min),
               math::max(tree[left].box.max, tree[right].box.max)};
}

}  // namespace detail

/* Indices address points in the flattened array, including the segment start
 * on each side of a collision. All distances use the input coordinate system. */
struct ClearanceReport {
  int first = -1;
  int second = -1;
  double bend_radius = std::numeric_limits<double>::infinity();
  double cross_gap = std::numeric_limits<double>::infinity();
};

/** Test equally sampled tubular curves. The caller groups curves and decides whether a
 * candidate at or inside the summed radii constitutes a collision. Keep the BVH and the
 * local bend checks independent of any specific node or material.
 * Compute the minimum centerline separation minus both radii across distinct curves.
 * Each swept side face lies inside its segment capsule. Reject possible nonlocal self-contact
 * separately, without counting the overlap of neighboring capsules as inter-filament contact. */
template<typename ContactTest>
inline bool check(const Span<float3> positions,
                  const int count,
                  const int samples,
                  const Span<float> diameters,
                  float &min_gap,
                  std::string &error,
                  ClearanceReport &report,
                  const int curves_per_group,
                  const bool cyclic,
                  const ContactTest &contact_test,
                  const Span<float> point_diameters = {})
{
  using namespace detail;
  report = {};
  min_gap = 0.0f;
  if (count < 1 || curves_per_group < 1 || count % curves_per_group != 0 || samples < 2 ||
      positions.size() != int64_t(count) * samples || diameters.size() != count ||
      (!point_diameters.is_empty() && point_diameters.size() != positions.size()))
  {
    error = "Invalid filament diameter or sample count";
    return false;
  }
  const int segments = samples - 1;
  const int tree_size = segments * 2 - 1;
  Array<SegmentRange> tree(count * tree_size);
  Array<double> angle(positions.size());
  double within_gap = std::numeric_limits<double>::infinity();

  for (const int strand : IndexRange(count)) {
    const double diameter = diameters[strand];
    if (!std::isfinite(diameter) || diameter <= 0.0) {
      error = "Invalid diameter on filament " + std::to_string(strand);
      return false;
    }
    const int first = strand * samples;
    /* Strand maxima still bound entire BVH branches. Each leaf uses its own capsule. */
    if (!point_diameters.is_empty()) {
      for (const float d : point_diameters.slice(first, samples)) {
        if (!(d > 0.0f && d <= diameter)) {
          error = "Invalid local diameter on filament " + std::to_string(strand);
          return false;
        }
      }
    }
    double3 previous(0.0);
    double previous_length = 0.0;
    double inset = 0.0;
    angle[first] = 0.0;
    /* The periodic path includes a temporary copy of point zero at the end.
     * Visit the first segment again to test its bend against the closing edge. */
    double first_inset = 0.0;
    for (const int i : IndexRange(first, segments + int(cyclic))) {
      const int start = i == first + segments ? first : i;
      report.first = start;
      const double3 delta = double3(positions[start + 1]) - double3(positions[start]);
      const double length = math::length(delta);
      if (!std::isfinite(length) || length <= 1e-12 * diameter) {
        error = "A filament contains a collapsed or invalid segment at filament " +
                std::to_string(strand) + ", segment " + std::to_string(i - first);
        return false;
      }
      const double3 direction = delta / length;
      if (i != first) {
        const double cosine = std::clamp(math::dot(previous, direction), -1.0, 1.0);
        if (cosine <= -1.0 + 1e-10) {
          error = "A filament reverses direction at filament " + std::to_string(strand) +
                  ", segment " + std::to_string(i - first);
          return false;
        }
        /* Each corner consumes radius * tan(turn / 2) on both adjoining segments. */
        const double corner_d = point_diameters.is_empty() ? diameter : point_diameters[start];
        const double next_inset = 0.5 * corner_d * std::sqrt((1.0 - cosine) / (1.0 + cosine));
        if (next_inset > 0) {
          /* Circumradius of the three sampled centerline points. */
          const double sine = math::length(math::cross(previous, direction));
          const double chord = math::length(previous_length * previous + delta);
          const double radius = sine > 0 ? 0.5 * chord / sine :
                                           std::numeric_limits<double>::infinity();
          report.bend_radius = std::min(report.bend_radius, radius);
        }
        if (i == first + 1) {
          first_inset = next_inset;
        }
        if (inset + next_inset >= previous_length || next_inset >= length ||
            (i == first + segments && next_inset + first_inset >= length))
        {
          error = "A bend is too tight for the filament diameter at filament " +
                  std::to_string(strand) + ", segment " + std::to_string(i - first);
          return false;
        }
        inset = next_inset;
        angle[i] = angle[i - 1] + std::acos(cosine);
      }
      previous = direction;
      previous_length = length;
    }
    build_tree(positions, tree, strand * tree_size, first, segments);
  }

  double contact_sq;
  double best_sq;
  double max_contact;
  double pair_gap;
  const auto separated = [&](auto &&recurse, const int a, const int b, const bool same) -> bool {
    const SegmentRange &u = tree[a];
    const SegmentRange &v = tree[b];
    if (same) {
      const int last = v.start + v.size - 1;
      if (last <= u.start + 1 || angle[last] - angle[u.start] < std::numbers::pi / 2.0 - 1e-9) {
        return true;
      }
      if (cyclic) {
        /* Apply the same local-neighbor test in the other direction around the ring. */
        const int end = (u.start / samples + 1) * samples - 1;
        const double across = angle[end] - angle[v.start] + angle[u.start + u.size - 1];
        if (across < std::numbers::pi / 2.0 - 1e-9) {
          return true;
        }
      }
    }
    const double3 gap = math::max(double3(0.0),
                                  math::max(u.box.min - v.box.max, v.box.min - u.box.max));
    const double lower_sq = math::length_squared(gap);
    if (same ? lower_sq > contact_sq : lower_sq >= best_sq) {
      return true;
    }
    if (u.size >= v.size && u.size > 1) {
      return recurse(recurse, a + 1, b, same) && recurse(recurse, a + 2 * (u.size / 2), b, same);
    }
    if (v.size > 1) {
      return recurse(recurse, a, b + 1, same) && recurse(recurse, a, b + 2 * (v.size / 2), same);
    }
    const double distance_sq = segment_distance_squared(double3(positions[u.start]),
                                                        double3(positions[u.start + 1]),
                                                        double3(positions[v.start]),
                                                        double3(positions[v.start + 1]));
    double local_contact_sq = contact_sq;
    if (!point_diameters.is_empty()) {
      /* The larger end ring bounds the whole tapered side face. Using the global maximum
       * at a leaf would spuriously reject a thin part of the same core. */
      const auto diameter_at = [&](const int k) -> double {
        return std::max(point_diameters[k], point_diameters[k + 1]);
      };
      const double local_contact = 0.5 * (diameter_at(u.start) + diameter_at(v.start));
      local_contact_sq = local_contact * local_contact;
      if (!same) {
        pair_gap = std::min(pair_gap, std::sqrt(distance_sq) - local_contact);
        best_sq = (pair_gap + max_contact) * (pair_gap + max_contact);
      }
    }
    else if (!same) {
      best_sq = std::min(best_sq, distance_sq);
    }
    if (contact_test(distance_sq, local_contact_sq, same)) {
      report.first = u.start;
      report.second = v.start;
      error = same ? "Possible self-intersection" : "3D contact or overlap";
      error += " at filament " + std::to_string(u.start / samples) + ", segment " +
               std::to_string(u.start % samples) + " and filament " +
               std::to_string(v.start / samples) + ", segment " +
               std::to_string(v.start % samples);
      return false;
    }
    return true;
  };
  for (const int i : IndexRange(count)) {
    for (int j = i; j < count; j++) {
      /* Convert the global surface gap to a center-distance bound for this pair. */
      const double contact = 0.5 * (double(diameters[i]) + diameters[j]);
      max_contact = contact;
      contact_sq = contact * contact;
      double &best_gap = i / curves_per_group == j / curves_per_group ? within_gap :
                                                                        report.cross_gap;
      best_sq = (best_gap + contact) * (best_gap + contact);
      pair_gap = best_gap;
      if (!separated(separated, i * tree_size, j * tree_size, i == j)) {
        return false;
      }
      if (i != j) {
        best_gap = point_diameters.is_empty() ?
                       std::min(best_gap, std::sqrt(best_sq) - contact) :
                       pair_gap;
      }
    }
  }
  if (count > 1) {
    min_gap = float(std::min(within_gap, report.cross_gap));
  }
  report.first = -1;
  return true;
}

}  // namespace blender::nodes::curve_clearance
