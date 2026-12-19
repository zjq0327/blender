/* SPDX-FileCopyrightText: 2019-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "gpu_shader_math_vector_safe_lib.glsl"

[[node]]
void node_bsdf_diffuse(float4 color, float roughness, float3 N, float weight, Closure &result)
{
  ClosureDiffuse diffuse_data;
  diffuse_data.weight = weight;
  diffuse_data.color = color.rgb;
  diffuse_data.N = safe_normalize(N);

  result = closure_eval(diffuse_data);
}

/* Material preview fallback for the Cycles Yarn node. */
[[node]]
void node_bsdf_yarn(float4 color, float3 N, float weight, Closure &result)
{
  node_bsdf_diffuse(color, 0.0f, N, weight, result);
}
