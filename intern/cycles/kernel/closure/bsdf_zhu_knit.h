/* SPDX-FileCopyrightText: 2009-2010 Sony Pictures Imageworks Inc., et al. All Rights Reserved.
 *
 * SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Lambert reference adapted from bsdf_diffuse.h (Open Shading Language). */

#pragma once

#include "kernel/closure/alloc.h"
#include "kernel/sample/mapping.h"

CCL_NAMESPACE_BEGIN

struct ZhuKnitBsdf {
  SHADER_CLOSURE_BASE;
  float3 N_ply;
  float ply_weight;
};

struct ZhuKnitGlossyBsdf {
  SHADER_CLOSURE_BASE;
  float3 T;
  float alpha;
  float optical_depth;
};

static_assert(sizeof(ZhuKnitBsdf) <= sizeof(ShaderClosure));
static_assert(sizeof(ZhuKnitGlossyBsdf) <= sizeof(ShaderClosure));

template<bool Transmission = false>
ccl_device void bsdf_zhu_knit_setup(ccl_private ShaderData *sd,
                                    const float3 N,
                                    const Spectrum weight,
                                    const float3 N_ply = zero_float3(),
                                    const float ply_weight = 0.0f)
{
  ccl_private ZhuKnitBsdf *bsdf = (ccl_private ZhuKnitBsdf *)bsdf_alloc(
      sd, sizeof(ZhuKnitBsdf), weight);
  if (bsdf) {
    bsdf->N = N;
    bsdf->N_ply = safe_normalize_fallback(N_ply, N);
    bsdf->ply_weight = saturatef(ply_weight);
    bsdf->type = Transmission ? CLOSURE_BSDF_ZHU_KNIT_DIFFUSE_TRANSMISSION_ID :
                                CLOSURE_BSDF_ZHU_KNIT_DIFFUSE_ID;
    sd->flag |= SD_BSDF | SD_BSDF_HAS_EVAL;
    if constexpr (Transmission) {
      sd->flag |= SD_BSDF_HAS_TRANSMISSION;
    }
  }
}

template<bool Transmission = false>
ccl_device void bsdf_zhu_knit_glossy_setup(ccl_private ShaderData *sd,
                                           const float3 N,
                                           const float3 N_ply,
                                           const float3 T_ply,
                                           const float twist,
                                           const float roughness,
                                           const float optical_depth,
                                           const Spectrum weight)
{
  if (!(optical_depth > 0.0f)) {
    return;
  }

  ccl_private ZhuKnitGlossyBsdf *bsdf = (ccl_private ZhuKnitGlossyBsdf *)bsdf_alloc(
      sd, sizeof(ZhuKnitGlossyBsdf), weight);
  if (bsdf) {
    float3 tangent = T_ply - N_ply * dot(T_ply, N_ply);
    if (len_squared(tangent) < 1e-12f) {
      float3 bitangent;
      make_orthonormals(N_ply, &tangent, &bitangent);
    }
    else {
      tangent = normalize(tangent);
    }
    bsdf->N = N;
    bsdf->T = tangent * cosf(twist) + cross(N_ply, tangent) * sinf(twist);
    bsdf->alpha = clamp(roughness, 0.02f, 1.0f);
    bsdf->optical_depth = optical_depth;
    bsdf->type = Transmission ? CLOSURE_BSDF_ZHU_KNIT_GLOSSY_TRANSMISSION_ID :
                                CLOSURE_BSDF_ZHU_KNIT_GLOSSY_ID;
    sd->flag |= SD_BSDF | SD_BSDF_HAS_EVAL;
    if constexpr (Transmission) {
      sd->flag |= SD_BSDF_HAS_TRANSMISSION;
    }
  }
}

template<bool Transmission>
ccl_device_inline Spectrum bsdf_zhu_knit_diffuse_projected(
    const ccl_private ShaderClosure *sc, const float3 wo, const float cosine_pdf)
{
  const ccl_private ZhuKnitBsdf *bsdf = (const ccl_private ZhuKnitBsdf *)sc;
  /* Zhu et al., supplementary Eq. (3) or (6), projected onto the incident hemisphere.
   * The closure weight already includes color and yarn coverage. */
  const float ply = fmaxf(dot(bsdf->N_ply, Transmission ? -wo : wo), 0.0f) * M_1_PI_F;
  return make_spectrum(mix(cosine_pdf, ply, bsdf->ply_weight));
}

template<bool Transmission = false>
ccl_device Spectrum bsdf_zhu_knit_eval(const ccl_private ShaderClosure *sc,
                                       const float3 wi,
                                       const float3 wo,
                                       ccl_private float *pdf)
{
  const float cosine = dot(sc->N, Transmission ? -wo : wo);
  *pdf = 0.0f;
  if (!(cosine > 0.0f && dot(sc->N, wi) > 0.0f)) {
    return zero_spectrum();
  }

  *pdf = cosine * M_1_PI_F;
  return bsdf_zhu_knit_diffuse_projected<Transmission>(sc, wo, *pdf);
}

template<bool Transmission = false>
ccl_device int bsdf_zhu_knit_sample(const ccl_private ShaderClosure *sc,
                                    const float3 Ng,
                                    const float3 wi,
                                    const float2 rand,
                                    ccl_private Spectrum *eval,
                                    ccl_private float3 *wo,
                                    ccl_private float *pdf)
{
  sample_cos_hemisphere(Transmission ? -sc->N : sc->N, rand, wo, pdf);
  if (*pdf > 0.0f && dot(sc->N, wi) > 0.0f && dot(Ng, Transmission ? -*wo : *wo) > 0.0f) {
    *eval = bsdf_zhu_knit_diffuse_projected<Transmission>(sc, *wo, *pdf);
  }
  else {
    *pdf = 0.0f;
    *eval = zero_spectrum();
  }
  return (Transmission ? LABEL_TRANSMIT : LABEL_REFLECT) | LABEL_DIFFUSE;
}

ccl_device_inline float zhu_knit_sggx_projected_area(const float3 direction,
                                                    const float3 tangent,
                                                    const float alpha_squared)
{
  const float axial = saturatef(sqr(dot(direction, tangent)));
  return sqrtf((1.0f - axial) + alpha_squared * axial);
}

ccl_device_inline float zhu_knit_one_minus_exp_neg(const float x)
{
  return x < 1e-3f ? x * (1.0f - 0.5f * x) : 1.0f - expf(-x);
}

template<bool Transmission = false>
ccl_device Spectrum bsdf_zhu_knit_glossy_eval(const ccl_private ShaderClosure *sc,
                                              const float3 wi,
                                              const float3 wo,
                                              ccl_private float *pdf)
{
  /* Cycles wi points back toward the observer; wo is the direction of the incident light. */
  const float cos_i = dot(sc->N, Transmission ? -wo : wo);
  const float cos_o = dot(sc->N, wi);
  *pdf = 0.0f;
  if (!(cos_i > 0.0f && cos_o > 0.0f)) {
    return zero_spectrum();
  }

  *pdf = cos_i * M_1_PI_F;
  const float3 half_sum = wi + wo;
  if (len_squared(half_sum) < 1e-14f) {
    return zero_spectrum();
  }

  const ccl_private ZhuKnitGlossyBsdf *bsdf = (const ccl_private ZhuKnitGlossyBsdf *)sc;
  const float alpha_squared = sqr(bsdf->alpha);
  const float axial = saturatef(sqr(dot(normalize(half_sum), bsdf->T)));
  /* Fiber-like SGGX has eigenvalues (1, 1, alpha^2), with the third axis along T. */
  const float q = (1.0f - axial) + axial / alpha_squared;
  const float D = M_1_PI_F / (bsdf->alpha * sqr(q));

  const float sigma_i = zhu_knit_sggx_projected_area(wo, bsdf->T, alpha_squared);
  const float sigma_o = zhu_knit_sggx_projected_area(wi, bsdf->T, alpha_squared);
  const float depth = bsdf->optical_depth;

  if constexpr (Transmission) {
    /* Zhu et al., supplementary Eqs. (4)-(5); SpongeCake Eq. (16).
     * Lambda_i and Lambda_o have opposite signs. Evaluate the equivalent depth integral
     * with both exponents non-positive. Use the continuous limit at equal optical paths. */
    const float path_i = depth * sigma_i / fmaxf(cos_i, 1e-20f);
    const float path_o = depth * sigma_o / fmaxf(cos_o, 1e-20f);
    const float delta = fabsf(path_i - path_o);
    const float normalized = delta < 1e-3f ? 1.0f - 0.5f * delta :
                                             zhu_knit_one_minus_exp_neg(delta) / delta;
    const float G = depth * expf(-fminf(path_i, path_o)) * normalized;
    return make_spectrum(0.25f * D * G / fmaxf(cos_o, 1e-20f));
  }

  /* Zhu et al., supplementary Eqs. (1)-(2). Cross-multiply Lambda_i + Lambda_o
   * with the two cosines so the projected BRDF does not divide by a grazing cosine. */
  const float projected_area = sigma_i * cos_o + sigma_o * cos_i;
  const float optical_path = depth * projected_area / fmaxf(cos_i * cos_o, 1e-30f);
  return make_spectrum(0.25f * D * zhu_knit_one_minus_exp_neg(optical_path) * cos_i /
                       projected_area);
}

template<bool Transmission = false>
ccl_device int bsdf_zhu_knit_glossy_sample(const ccl_private ShaderClosure *sc,
                                           const float3 Ng,
                                           const float3 wi,
                                           const float2 rand,
                                           ccl_private Spectrum *eval,
                                           ccl_private float3 *wo,
                                           ccl_private float *pdf)
{
  sample_cos_hemisphere(Transmission ? -sc->N : sc->N, rand, wo, pdf);
  if (dot(Ng, Transmission ? -*wo : *wo) > 0.0f) {
    *eval = bsdf_zhu_knit_glossy_eval<Transmission>(sc, wi, *wo, pdf);
  }
  else {
    *pdf = 0.0f;
    *eval = zero_spectrum();
  }
  return (Transmission ? LABEL_TRANSMIT : LABEL_REFLECT) | LABEL_GLOSSY;
}

CCL_NAMESPACE_END
