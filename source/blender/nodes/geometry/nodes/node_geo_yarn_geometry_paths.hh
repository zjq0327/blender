/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

#include "BLI_array.hh"
#include "BLI_math_vector.hh"
#include "BLI_noise.hh"
#include "BLI_rand.hh"
#include "BLI_span.hh"

namespace blender::nodes::node_geo_yarn_geometry_cc {

namespace yarn_paths {

constexpr float tau = 2.0f * std::numbers::pi_v<float>;

/* Walk each hexagonal shell from its +X corner. Each new shell has six more sites. */
inline void compact_section(const MutableSpan<float2> offsets, const float pitch)
{
  const float h = std::sqrt(0.75f);
  const float2 corners[] = {{1, 0}, {0.5f, h}, {-0.5f, h}, {-1, 0}, {-0.5f, -h}, {0.5f, -h}};
  offsets[0] = float2(0.0f);
  int i = 1;
  for (int ring = 1; i < offsets.size(); ring++) {
    for (int side = 0; side < 6; side++) {
      for (int k = 0; k < ring && i < offsets.size(); k++) {
        offsets[i++] = pitch *
                       (corners[side] * float(ring - k) + corners[(side + 1) % 6] * float(k));
      }
    }
  }
}

/* Sample the section once. Re-sampling at every axis point would scramble filament IDs. */
inline bool random_section(const MutableSpan<float2> offsets,
                           const float pitch,
                           RandomNumberGenerator &rng)
{
  offsets[0] = float2(0.0f);
  const float radius = pitch * 0.75f * std::sqrt(float(offsets.size()));
  for (int i = 1; i < offsets.size(); i++) {
    bool found = false;
    for (int attempt = 0; attempt < 1024 && !found; attempt++) {
      const float a = tau * rng.get_float();
      const float r = radius * std::sqrt(rng.get_float());
      const float2 candidate = r * float2(std::cos(a), std::sin(a));
      found = true;
      for (int j = 0; j < i; j++) {
        if (math::distance_squared(candidate, offsets[j]) < pitch * pitch) {
          found = false;
          break;
        }
      }
      if (found) {
        offsets[i] = candidate;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

/* Dimensions in micrometers. Angle rotates the width axis about the guide, with
 * thickness measured perpendicular to it. Only the filament centers move. */
struct Section {
  float gap;
  float ratio;
  float angle;
  float width = 0;
  float thickness = 0;
  float spread = 1;
  float compression = 0;
  /* Zero keeps the reference layout. Only Single Cover deforms its core. */
  float core_diameter_um = 0;
};

struct Bundle {
  float diameter;
  float core_diameter; /* Zero for an ordinary bundle. */
  float target_width;  /* Zero for specification mode. */
  float um_per_bu;
};

/* A single multifilament wrapping yarn. Its seven continuous filaments travel together
 * on one side of the core. Indices 1..4 are the inner row, 5 and 6 flank 7 on the
 * outer row. The center of the outer row follows the specified phase exactly. */
struct SingleCover {
  static constexpr int count = 8; /* Includes the core. */
  double pitch_um = 0;
  double ds0_um = 0;
  double reference_um[count] = {};
  float2 previous[count];

  /* Step and gap units keep the same packing when the core contracts. Filament 7
   * is the angular reference, so twist and total turns still describe its orbit. */
  float strength = 0.0f;
  uint32_t key = 0;
  double turns = 0.0;
  float steps[count] = {};
  float lift[count] = {};

  float init_variation(const float amount, const int seed, const int yarn_id, const double winding)
  {
    strength = amount;
    key = noise::hash(uint32_t(seed), uint32_t(yarn_id));
    turns = winding;
    return strength * tau * (noise::hash_to_float(key) - 0.5f);
  }

  void sample_variation(const double t)
  {
    /* A smooth periodic field in normalized rest length. Integer cell counts give
     * identical endpoints and derivatives, including on a closed, transported guide.
     * Fields with fewer than two cells stay constant on short samples. */
    const auto field = [&](const uint32_t channel, const double cells_per_turn) {
      const int cells = int(std::round(turns * cells_per_turn));
      const double x = (t == 1.0 ? 0.0 : t) * cells + noise::hash_to_float(key, channel);
      const int i = int(x);
      const float f = float(x - i);
      const float w = f * f * f * (f * (6.0f * f - 15.0f) + 10.0f);
      const auto value = [&](const int k) {
        return 2.0f * noise::hash_to_float(key, channel, uint32_t(k % std::max(cells, 1))) - 1.0f;
      };
      return std::lerp(value(i), value(i + 1), w);
    };
    /* Specify five positive neighbor spacings instead of moving strands
     * independently across one another. The inner row can slide under the outer. */
    const float spread = 0.065f + 0.075f * field(0, 1.25);
    const auto spacing = [&](const uint32_t channel) {
      return 1.0f + strength * (spread + 0.04f * field(channel, 2.15));
    };
    const float slide = 0.34f * strength * field(1, 0.83);
    const float half = 0.5f * spacing(2);
    steps[2] = slide - half;
    steps[3] = slide + half;
    steps[1] = steps[2] - spacing(3);
    steps[4] = steps[3] + spacing(4);
    steps[5] = -spacing(5);
    steps[6] = spacing(6);
    for (int j = 1; j < count; j++) {
      lift[j] = (j <= 4 ? 0.26f : 0.38f) * strength * field(6 + j, 1.75);
    }
  }

  bool layout(const Bundle &bundle,
              const float angle,
              Section &section,
              const MutableSpan<float2> centers,
              std::string &error) const
  {
    if (centers.size() != count || !(section.spread > 0) || !std::isfinite(section.spread)) {
      error = "Single cover requires seven wraps in one bundle and positive spread";
      return false;
    }
    const float d = bundle.diameter;
    const float inner = 0.5f * (bundle.core_diameter + d) + section.gap;
    const float outer = inner + d + section.gap;
    /* Compensate for the tilt of the helix in reference space. A chord of length d+gap
     * in an axial cut alone can give intersecting inclined tubes. The final spatial
     * clearance test also covers bending and changes to the packing along the axis. */
    const auto angular_step = [&](const float radius) {
      const double slope = tau * radius / pitch_um;
      const double chord = (d + section.gap) * std::hypot(1.0, slope);
      const double sine = chord / (2.0 * radius);
      return sine < 1.0 ? float(2 * std::asin(sine)) * section.spread : tau;
    };
    const float inner_step = angular_step(inner);
    const float outer_step = angular_step(outer);
    float2 lo(-0.5f * bundle.core_diameter), hi(0.5f * bundle.core_diameter);
    centers[0] = float2(0.0f);
    for (int j = 1; j < count; j++) {
      float radius = j <= 4 ? inner : outer;
      float offset = j <= 4 ? (j - 2.5f) * inner_step :
                     j == 7 ? 0.0f :
                              (j == 5 ? -outer_step : outer_step);
      if (strength > 0.0f) {
        radius += section.gap * lift[j];
        offset = steps[j] * (j <= 4 ? inner_step : outer_step);
      }
      if (!(std::abs(offset) < 0.25f * tau)) {
        error = "Bundle exceeds half the core. Reduce spread, variation or wraps per meter";
        return false;
      }
      const float a = angle + offset;
      const float2 p = radius * float2(std::cos(a), std::sin(a));
      centers[j] = p;
      lo = math::min(lo, p - float2(0.5f * d));
      hi = math::max(hi, p + float2(0.5f * d));
    }
    section.width = hi.x - lo.x;
    section.thickness = hi.y - lo.y;
    return true;
  }

  bool place(const Bundle &bundle,
             const float angle,
             const bool first,
             Section &section,
             const MutableSpan<float2> centers,
             std::string &error)
  {
    /* A moving orbit must not redefine the relaxed length of any of the seven wraps. */
    if (!layout(bundle, angle, section, centers, error)) {
      return false;
    }
    for (int j = 1; j < count; j++) {
      const float2 p = centers[j];
      if (!first) {
        reference_um[j] += std::hypot(ds0_um, math::distance(double2(p), double2(previous[j])));
      }
      previous[j] = p;
    }
    if (section.core_diameter_um > 0 && section.core_diameter_um != bundle.core_diameter) {
      Bundle live = bundle;
      live.core_diameter = section.core_diameter_um;
      return layout(live, angle, section, centers, error);
    }
    return true;
  }
};

/* Keep the projected bounding rectangle area fixed while changing its aspect.
 * In target mode solve for the nominal gap before flattening. Even procedural
 * migration is affine in gap per center, though the two extreme IDs can change. */
inline bool shape_section(const Bundle &bundle,
                          const Span<float2> sites,
                          const Span<float2> drift,
                          const float angle,
                          Section &section,
                          const MutableSpan<float2> centers,
                          std::string &error)
{
  const float d = bundle.diameter;
  const bool covered = bundle.core_diameter > 0;
  const float center_d = covered ? bundle.core_diameter : d;
  const float base = (center_d + d) * 0.5f;
  const float c = std::cos(angle - section.angle);
  const float s = std::sin(angle - section.angle);
  const auto place = [&](const float gap) {
    float2 lo(-center_d * 0.5f), hi(center_d * 0.5f);
    centers[0] = float2(0);
    for (int j = 1; j < sites.size(); j++) {
      const float2 p = (base + gap) * sites[j] + gap * drift[j];
      centers[j] = float2(c * p.x - s * p.y, s * p.x + c * p.y);
      lo = math::min(lo, centers[j] - float2(0.5f * d));
      hi = math::max(hi, centers[j] + float2(0.5f * d));
    }
    return hi - lo;
  };
  const float factor = std::sqrt(section.ratio);
  if (bundle.target_width > 0) {
    const float width = bundle.target_width / factor;
    float low = 0, high = std::max(width, d);
    if (sites.size() == 1 || place(low).x >= width) {
      error = "Target width leaves no gap or cannot be set for one filament";
      return false;
    }
    for (int step = 0; step < 16 && place(high).x < width; step++) {
      high *= 2;
    }
    if (place(high).x < width) {
      error = "Target width is unreachable on this projection";
      return false;
    }
    for (int step = 0; step < 28; step++) {
      const float mid = 0.5f * (low + high);
      if (place(mid).x < width) {
        low = mid;
      }
      else {
        high = mid;
      }
    }
    section.gap = high;
  }
  const float2 size = place(section.gap);
  section.width = size.x * factor;
  section.thickness = size.y / factor;
  if (section.ratio != 1.0f) {
    if (covered || size.x <= d || size.y <= d || section.thickness <= d || section.width <= d) {
      error = "Flattening requires a two-dimensional bundle with room for round filaments";
      return false;
    }
    const float2 scale((section.width - d) / (size.x - d), (section.thickness - d) / (size.y - d));
    for (float2 &p : centers) {
      p *= scale;
    }
  }
  return true;
}

}  // namespace yarn_paths

struct SectionFrame {
  float3 normal;
  float3 binormal;
};

/* A cyclic axis repeats point zero for the last integration step. Use the same
 * centered tangent at both copies, but retain the frame's net rotation. */
inline bool section_frames(const Span<float3> axis,
                           const bool cyclic,
                           const float3 &surface_normal,
                           MutableSpan<SectionFrame> frames,
                           std::string &error)
{
  Array<float3> edges(axis.size() - 1);
  for (const int64_t i : edges.index_range()) {
    float length;
    edges[i] = math::normalize_and_get_length(axis[i + 1] - axis[i], length);
    if (!(length > 0.0f) || !std::isfinite(length)) {
      error = "The axis contains coincident or invalid samples";
      return false;
    }
  }

  float3 previous(0.0f), normal(0.0f);
  for (const int64_t i : axis.index_range()) {
    float3 tangent;
    if (cyclic && (i == 0 || i == axis.size() - 1)) {
      tangent = math::normalize(edges.last() + edges.first());
      if (math::length_squared(tangent) < 0.5f) {
        error = "The seam reverses direction";
        return false;
      }
    }
    else if (i == 0) {
      tangent = edges.size() == 1 ? edges[0] : math::normalize(3.0f * edges[0] - edges[1]);
    }
    else if (i == axis.size() - 1) {
      tangent = edges.size() == 1 ? edges[0] : math::normalize(3.0f * edges[i - 1] - edges[i - 2]);
    }
    else {
      if (math::dot(edges[i - 1], edges[i]) < -0.99999f) {
        error = "The axis reverses direction. Smooth the bend";
        return false;
      }
      tangent = math::normalize(edges[i - 1] + edges[i]);
    }

    if (i == 0) {
      /* For a +Y axis start on +X, with positive twist going towards +Z. */
      float3 up = surface_normal;
      if (math::length_squared(math::cross(tangent, up)) < 1e-6f) {
        up = std::abs(tangent.z) < 0.99f ? float3(0, 0, 1) : float3(0, -1, 0);
      }
      normal = math::normalize(math::cross(tangent, up));
    }
    else {
      /* Parallel transport by the shortest rotation between consecutive unit tangents. */
      const float denom = 1.0f + math::dot(previous, tangent);
      if (denom < 1e-5f) {
        error = "The axis turns too sharply for a continuous section frame";
        return false;
      }
      normal -= (previous + tangent) * (math::dot(normal, tangent) / denom);
      normal = math::normalize(normal - tangent * math::dot(normal, tangent));
    }
    previous = tangent;
    frames[i] = {normal, math::cross(normal, tangent)};
  }
  return true;
}

/**
 * The axis is sampled at equal reference arc lengths. Output stores all samples of filament
 * 0, then all samples of filament 1, etc. Section clearance alone does not exclude contact between
 * different sections. Check distances between the finished paths before sweeping.
 */
inline bool build_yarn_paths(const Span<float3> axis,
                             const Span<SectionFrame> frames,
                             const int count,
                             const yarn_paths::Bundle &bundle,
                             const MutableSpan<yarn_paths::Section> sections,
                             yarn_paths::SingleCover *single_cover,
                             const Span<float> rotations,
                             const float phase,
                             const int packing,
                             const int seed,
                             const MutableSpan<float3> positions,
                             std::string &error)
{
  if (count < 1 || count > 37 || axis.size() < 2 || positions.size() != count * axis.size() ||
      packing < 0 || packing > 2 || sections.size() != axis.size() ||
      !std::isfinite(bundle.diameter) || bundle.diameter <= 0 || !std::isfinite(phase) ||
      rotations.size() != axis.size())
  {
    error = "Invalid yarn dimensions, packing or sample count";
    return false;
  }

  RandomNumberGenerator rng{uint32_t(seed)};
  Array<float2, 37> offsets(count);
  Array<float2, 37> phases(count);
  Array<float2, 37> centers(count);
  Array<float2, 37> drift(count, float2(0.0f));
  const bool covered = bundle.core_diameter > 0;
  if (!single_cover && covered) {
    offsets[0] = float2(0);
    for (int i = 1; i < count; i++) {
      const float a = yarn_paths::tau * float(i - 1) / float(count - 1);
      offsets[i] = float2(std::cos(a), std::sin(a));
    }
  }
  else if (!single_cover && packing == 1) {
    if (!yarn_paths::random_section(offsets, 1.0f, rng)) {
      error = "Could not place all filaments. Try a different seed";
      return false;
    }
  }
  else if (!single_cover) {
    yarn_paths::compact_section(offsets, 1.0f);
    if (packing == 2) {
      for (float2 &p : phases) {
        p.x = yarn_paths::tau * rng.get_float();
        p.y = yarn_paths::tau * rng.get_float();
      }
    }
  }

  for (const int64_t i : axis.index_range()) {
    const float3 &normal = frames[i].normal;
    const float3 &binormal = frames[i].binormal;
    const float t = float(i) / float(axis.size() - 1);
    yarn_paths::Section &section = sections[i];
    if (!(section.gap > 0) || !(section.ratio > 0) ||
        !std::isfinite(section.gap + section.ratio + std::abs(section.angle)))
    {
      error = "Invalid gap, flattening or angle at section " + std::to_string(i);
      return false;
    }
    if (!covered && packing == 2) {
      /* Bound migration by a quarter of the local nominal gap. */
      for (int j = 1; j < count; j++) {
        drift[j].x = 0.16f * std::sin(yarn_paths::tau * 0.8f * t + phases[j].x);
        drift[j].y = 0.16f * std::sin(yarn_paths::tau * 1.2f * t + phases[j].y);
      }
    }
    const float angle = phase + rotations[i];
    if (single_cover && single_cover->strength > 0.0f) {
      single_cover->sample_variation(double(i) / double(axis.size() - 1));
    }
    const bool placed = single_cover ?
                            single_cover->place(bundle, angle, i == 0, section, centers, error) :
                            yarn_paths::shape_section(
                                bundle, offsets, drift, angle, section, centers, error);
    if (!placed) {
      error += " at section " + std::to_string(i);
      return false;
    }
    const float c = std::cos(section.angle);
    const float s = std::sin(section.angle);
    const float3 u = c * normal + s * binormal;
    const float3 v = c * binormal - s * normal;
    if (section.compression > 0.0f && !covered && count > 1) {
      /* Project the swatch normal into the transported section. Only move the centers:
       * the swept radius, twist integral and axis stay unchanged. */
      float2 thickness(u.z, v.z);
      if (math::length_squared(thickness) > 1e-8f) {
        thickness = math::normalize(thickness);
        float2 lo(0.0f), hi(0.0f);
        for (float2 &p : centers) {
          p -= thickness * (math::dot(p, thickness) * section.compression);
          lo = math::min(lo, p);
          hi = math::max(hi, p);
        }
        section.width = hi.x - lo.x + bundle.diameter;
        section.thickness = hi.y - lo.y + bundle.diameter;
      }
    }
    for (int j = 0; j < count; j++) {
      positions[j * axis.size() + i] = axis[i] +
                                       (centers[j].x * u + centers[j].y * v) / bundle.um_per_bu;
    }
  }
  return true;
}

}  // namespace blender::nodes::node_geo_yarn_geometry_cc
