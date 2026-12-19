/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/geom/primitive.h"
#include "kernel/integrator/state.h"

CCL_NAMESPACE_BEGIN

/* Observe the *sampled* events. Depth counters alone cannot distinguish repeated
 * hits on the same cylinder from a path through two or three different fibers. */
ccl_device_inline void yarn_record_boundary(KernelGlobals kg,
                                            IntegratorState state,
                                            const ShaderData *sd,
                                            const int label)
{
  auto &path = state->yarn;
  if (path.invalid) {
    return;
  }
  if (!(sd->type & PRIMITIVE_TRIANGLE) || !(label & (LABEL_REFLECT | LABEL_TRANSMIT)) ||
      (label & (LABEL_TRANSPARENT | LABEL_RAY_PORTAL | LABEL_DIFFUSE)))
  {
    path.invalid = true;
    return;
  }
  const AttributeDescriptor desc = find_attribute(kg, sd, kernel_data.film.yarn_attribute_id);
  if (!is_attribute_found(desc) || desc.type != NODE_ATTR_FLOAT) {
    path.invalid = true;
    return;
  }
  /* Yarn Geometry writes a constant ID over each connected tube. Read one vertex
   * directly so barycentric interpolation cannot perturb a large integer ID. */
  const auto read_id = [&](const AttributeDescriptor &attr) {
    if (attr.element == ATTR_ELEMENT_VERTEX) {
      const uint3 indices = kernel_data_fetch(tri_vindex, sd->prim);
      return attribute_data_fetch<float>(kg, attr.element, attr.offset + int(indices.x));
    }
    return primitive_surface_attribute<float>(kg, sd, attr);
  };
  const float id = read_id(desc);
  if (!(id >= -0.001f && id <= 255.001f && fabsf(id - floorf(id + 0.5f)) < 0.001f)) {
    path.invalid = true;
    return;
  }
  const int filament = int(id + 0.5f);
  const AttributeDescriptor bundle_desc = find_attribute(
      kg, sd, kernel_data.film.yarn_bundle_attribute_id);
  int bundle = 0;
  if (is_attribute_found(bundle_desc)) {
    if (bundle_desc.type != NODE_ATTR_FLOAT) {
      path.invalid = true;
      return;
    }
    const float value = read_id(bundle_desc);
    /* SVM stores integer attributes in a float channel. Reject lossy identifiers. */
    if (!(fabsf(value) < 16777216.0f && floorf(value) == value)) {
      path.invalid = true;
      return;
    }
    bundle = int(value);
  }
  int index = 0;
  while (index < path.count &&
         (path.object[index] != sd->object || path.bundle[index] != bundle ||
          path.filament[index] != filament))
  {
    index++;
  }
  if (index == path.count && index < 3) {
    path.object[index] = sd->object;
    path.bundle[index] = bundle;
    path.filament[index] = uint8_t(filament);
    path.count++;
  }

  /* Strict A-in, A-out, B-external reflection, C-in, C-out. A fourth
   * distinct filament has index 3 and cannot match the last event. */
  const bool transmit = label & LABEL_TRANSMIT;
  const bool inside = sd->flag & SD_BACKFACING;
  const int event = path.events;
  const int expected_index = (event < 2) ? 0 : ((event == 2) ? 1 : 2);
  path.ttrtt &= event < 5 && index == expected_index &&
                ((event == 2) ? bool(label & LABEL_REFLECT) && !transmit : transmit) &&
                inside == (event == 1 || event == 4);
  if (event < 6) {
    path.events++;
  }
}

CCL_NAMESPACE_END
