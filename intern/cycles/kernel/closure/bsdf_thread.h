/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/closure/alloc.h"
#include "kernel/closure/bsdf_principled_hair_chiang.h"

CCL_NAMESPACE_BEGIN

/* Xia et al., "Predicting Fabric Appearance Through Thread Scattering and Inversion",
 * equations (4)-(5). A curve represents a whole thread. R, TT and TRT describe lobes of
 * that thread, not three explicit dielectric paths through one of the filaments. */
struct ThreadExtra {
  Spectrum attenuation[3];
  float probability[3];
  float gamma_i;
  float gamma_t;
};

struct ThreadBsdf {
  SHADER_CLOSURE_BASE;

  float variance[3];
  float scale[3];
  float sin_theta_i;
  float cos_theta_i;
  ccl_private ThreadExtra *extra;
};

static_assert(sizeof(ShaderClosure) >= sizeof(ThreadBsdf), "ThreadBsdf is too large!");
static_assert(sizeof(ShaderClosure) >= sizeof(ThreadExtra), "ThreadExtra is too large!");

/* Use Chiang's mappings separately for every lobe, without hair's relative lobe multipliers. */
ccl_device_inline float thread_variance(const float roughness)
{
  const float a = clamp(roughness, 0.001f, 1.0f);
  return sqr(0.726f * a + 0.812f * sqr(a) + 3.700f * pow20(a));
}

ccl_device_inline float thread_scale(const float roughness)
{
  const float b = clamp(roughness, 0.001f, 1.0f);
  return (0.265f * b + 1.194f * sqr(b) + 5.372f * pow22(b)) * M_SQRT_PI_8_F;
}

/* At very low roughness, the usual log(I0(x)) - sin_i sin_o / v - 1 / v
 * subtracts numbers of order 10^6. Use exp(-x) I0(x) and the squared distance
 * between the unit circle directions instead. For these v, exp(-2/v) underflows. */
ccl_device_inline float thread_narrow_longitudinal(const float sin_i,
                                                   const float cos_i,
                                                   const float sin_o,
                                                   const float cos_o,
                                                   const float v)
{
  const float x = cos_i * cos_o / v;
  float scaled_i0;
  if (x < 7.5f) {
    scaled_i0 = bessel_I0(x) * expf(-x);
  }
  else {
    const float u = 1.0f / x;
    const float series = 1.0f + u * (0.125f + u * (9.0f / 128.0f + u * (225.0f / 3072.0f)));
    scaled_i0 = series * sqrtf(M_1_2PI_F * u);
  }
  const float distance_squared = sqr(sin_i + sin_o) + sqr(cos_i - cos_o);
  return scaled_i0 * expf(-0.5f * distance_squared / v) / v;
}

ccl_device void bsdf_thread_setup(ccl_private ShaderData *sd,
                                  const Spectrum weight,
                                  const Spectrum sigma,
                                  const float eta,
                                  const float3 longitudinal,
                                  const float3 azimuthal,
                                  const float3 r0,
                                  const float r1,
                                  const float3 r2)
{
  if (!(sd->type & PRIMITIVE_CURVE)) {
    return;
  }

  /* Use the known path direction as the incident direction of the fitted model, including
   * for light sampling. In a camera path sd->wi points towards the preceding camera vertex.
   * N is its projection onto the cross section. The azimuth is zero along N. */
  const float3 T = safe_normalize(sd->dPdu);
  if (is_zero(T)) {
    return;
  }
  float cosine;
  float3 B = safe_normalize_len(cross(T, sd->wi), &cosine);
  float3 N;
  if (cosine > 1e-6f) {
    N = normalize(cross(B, T));
  }
  else {
    make_orthonormals(T, &N, &B);
  }
  const float c = saturatef(cosine);

  /* Thick curves (including linear segments) have v = 0. Their radial normal gives the
   * signed impact parameter. For ribbons v already stores the signed transverse position. */
  const float h = clamp((sd->type & PRIMITIVE_CURVE) == PRIMITIVE_CURVE_RIBBON ?
                            -sd->v :
                            -dot(sd->Ng, B),
                        -1.0f,
                        1.0f);
  const float ior = fmaxf(eta, 1.0f);
  const float refracted = sqrtf((ior - 1.0f) * (ior + 1.0f) + sqr(c));
  const float sin_gamma_t = (refracted > 0.0f) ? h * (c / refracted) : h;
  const float cos_theta_t = fmaxf(refracted / ior, 1e-6f);
  /* sigma includes the reference filament radius, not the thickness of the rendered curve. */
  const Spectrum Tr = exp(-max(sigma, zero_spectrum()) * (2.0f * cos_from_sin(sin_gamma_t) /
                                                           cos_theta_t));
  const float denominator = r2.x * c + r2.y;
  const float lambda0 = fmaxf((r0.x * c + r0.y) * c + r0.z, 0.0f);
  const float lambda1 = fmaxf(r1 * c, 0.0f);
  const float lambda2 = (fabsf(denominator) > 1e-6f) ?
                            fmaxf(1.0f / denominator + r2.z, 0.0f) :
                            0.0f;
  const Spectrum A0 = make_spectrum(lambda0);
  const Spectrum A1 = lambda1 * Tr;
  const Spectrum A2 = lambda2 * Tr;
  const float energy = average(A0) + average(A1) + average(A2);
  if (!(energy > 0.0f) || !isfinite_safe(energy)) {
    return;
  }

  ccl_private ThreadBsdf *bsdf = (ccl_private ThreadBsdf *)bsdf_alloc(
      sd, sizeof(ThreadBsdf), weight);
  if (!bsdf) {
    return;
  }
  ccl_private ThreadExtra *extra = (ccl_private ThreadExtra *)closure_alloc_extra(
      sd, sizeof(ThreadExtra));
  if (!extra) {
    return;
  }

  bsdf->type = CLOSURE_BSDF_THREAD_ID;
  bsdf->N = N;
  bsdf->extra = extra;
  bsdf->sin_theta_i = clamp(dot(sd->wi, T), -1.0f, 1.0f);
  bsdf->cos_theta_i = c;
  bsdf->variance[0] = thread_variance(longitudinal.x);
  bsdf->variance[1] = thread_variance(longitudinal.y);
  bsdf->variance[2] = thread_variance(longitudinal.z);
  bsdf->scale[0] = thread_scale(azimuthal.x);
  bsdf->scale[1] = thread_scale(azimuthal.y);
  bsdf->scale[2] = thread_scale(azimuthal.z);
  extra->gamma_i = safe_asinf(h);
  extra->gamma_t = safe_asinf(sin_gamma_t);
  extra->attenuation[0] = A0;
  extra->attenuation[1] = A1;
  extra->attenuation[2] = A2;
  /* Normalize only the sampling probabilities. Preserve absolute fitted lobe energies. */
  for (int p = 0; p < 3; p++) {
    extra->probability[p] = average(extra->attenuation[p]) / energy;
  }
  bsdf->sample_weight *= energy;
  sd->flag |= SD_BSDF | SD_BSDF_HAS_EVAL | SD_BSDF_HAS_TRANSMISSION;
}

ccl_device_inline float2 bsdf_thread_roughness(const ccl_private ShaderClosure *sc)
{
  const ccl_private ThreadBsdf *bsdf = (const ccl_private ThreadBsdf *)sc;
  float2 roughness = zero_float2();
  for (int p = 0; p < 3; p++) {
    roughness += bsdf->extra->probability[p] *
                 make_float2(saturatef(bsdf->variance[p]), saturatef(bsdf->scale[p]));
  }
  return roughness;
}

ccl_device Spectrum bsdf_thread_eval(const ccl_private ShaderData *sd,
                                     const ccl_private ShaderClosure *sc,
                                     const float3 wo,
                                     ccl_private float *pdf)
{
  const ccl_private ThreadBsdf *bsdf = (const ccl_private ThreadBsdf *)sc;
  const ccl_private ThreadExtra *extra = bsdf->extra;
  const float3 T = safe_normalize(sd->dPdu);
  const float3 B = cross(T, bsdf->N);
  const float sin_theta_o = clamp(dot(wo, T), -1.0f, 1.0f);
  const float cos_theta_o = cos_from_sin(sin_theta_o);
  const float phi = atan2f(dot(wo, B), dot(wo, bsdf->N));

  /* M is a density in sin(theta), N in azimuth. Their product is already per solid angle,
   * with the curve projection accounted for in Cycles' BSDF convention. */
  Spectrum value = zero_spectrum();
  *pdf = 0.0f;
  for (int p = 0; p < 3; p++) {
    if (extra->probability[p] == 0.0f) {
      continue;
    }
    const float v = bsdf->variance[p];
    float M;
    if (v < thread_variance(0.055f)) {
      /* Use the actual transverse projection near the axis, where sin(theta) rounds to 1. */
      const float transverse = sqrtf(sqr(dot(wo, B)) + sqr(dot(wo, bsdf->N)));
      M = thread_narrow_longitudinal(
          bsdf->sin_theta_i, bsdf->cos_theta_i, sin_theta_o, transverse, v);
    }
    else {
      M = longitudinal_scattering(
          sin_theta_o, cos_theta_o, bsdf->sin_theta_i, bsdf->cos_theta_i, v);
    }
    const float N = azimuthal_scattering(phi, p, bsdf->scale[p], extra->gamma_i, extra->gamma_t);
    value += extra->attenuation[p] * (M * N);
    *pdf += extra->probability[p] * (M * N);
  }
  return value;
}

ccl_device int bsdf_thread_sample(const ccl_private ShaderClosure *sc,
                                  const ccl_private ShaderData *sd,
                                  const float3 rand,
                                  ccl_private Spectrum *eval,
                                  ccl_private float3 *wo,
                                  ccl_private float *pdf,
                                  ccl_private float2 *sampled_roughness)
{
  const ccl_private ThreadBsdf *bsdf = (const ccl_private ThreadBsdf *)sc;
  const ccl_private ThreadExtra *extra = bsdf->extra;
  *sampled_roughness = bsdf_thread_roughness(sc);

  /* Reuse the residual of the discrete choice for the longitudinal sample. Remember the
   * last nonzero interval in case the CDF sums to slightly less than one. */
  int p = -1;
  float u = 0.0f;
  float cdf = 0.0f;
  for (int i = 0; i < 3; i++) {
    const float q = extra->probability[i];
    if (q > 0.0f) {
      p = i;
      u = (rand.z - cdf) / q;
      cdf += q;
      if (rand.z < cdf) {
        break;
      }
    }
  }
  if (p < 0) {
    *eval = zero_spectrum();
    *pdf = 0.0f;
    return LABEL_NONE;
  }
  u = clamp(u, 1e-7f, 1.0f);
  const float v = bsdf->variance[p];
  const float delta = -v * logf(u + (1.0f - u) * expf(-2.0f / v));
  const float fac = 1.0f - delta;
  const float psi = M_2PI_F * rand.y;
  float sin_theta_o, cos_theta_o;
  if (v < thread_variance(0.055f)) {
    /* Avoid quantizing the polar sample to the axis when 1 - delta rounds to 1. */
    const float spread = safe_sqrtf(delta * (2.0f - delta));
    const float offset = spread * cosf(psi);
    sin_theta_o = -fac * bsdf->sin_theta_i + offset * bsdf->cos_theta_i;
    cos_theta_o = sqrtf(sqr(fac * bsdf->cos_theta_i + offset * bsdf->sin_theta_i) +
                        sqr(spread * sinf(psi)));
  }
  else {
    sin_theta_o = clamp(-fac * bsdf->sin_theta_i +
                            sin_from_cos(fac) * cosf(psi) * bsdf->cos_theta_i,
                        -1.0f,
                        1.0f);
    cos_theta_o = cos_from_sin(sin_theta_o);
  }
  const float phi = delta_phi(p, extra->gamma_i, extra->gamma_t) +
                    sample_trimmed_logistic(clamp(rand.x, 1e-7f, 1.0f - 1e-7f), bsdf->scale[p]);
  const float3 T = safe_normalize(sd->dPdu);
  const float3 B = cross(T, bsdf->N);
  *wo = normalize(sin_theta_o * T + cos_theta_o * (cosf(phi) * bsdf->N + sinf(phi) * B));

  /* The sampled lobe is latent. Evaluate the entire mixture and classify the resulting
   * direction exactly as light sampling does, including high-order backscattering. */
  *eval = bsdf_thread_eval(sd, sc, *wo, pdf);
  return LABEL_GLOSSY | ((dot(bsdf->N, *wo) < 0.0f) ? LABEL_TRANSMIT : LABEL_REFLECT);
}

ccl_device void bsdf_thread_blur(ccl_private ShaderClosure *sc, const float roughness)
{
  ccl_private ThreadBsdf *bsdf = (ccl_private ThreadBsdf *)sc;
  for (int p = 0; p < 3; p++) {
    bsdf->variance[p] = fmaxf(bsdf->variance[p], roughness);
    bsdf->scale[p] = fmaxf(bsdf->scale[p], roughness);
  }
}

ccl_device_inline Spectrum bsdf_thread_albedo(const ccl_private ShaderClosure *sc,
                                              const bool reflection,
                                              const bool transmission)
{
  const ccl_private ThreadExtra *extra = ((const ccl_private ThreadBsdf *)sc)->extra;
  /* Lobe-based estimate for color passes. Wide lobes can spill across the hemisphere. */
  Spectrum value = reflection ? extra->attenuation[0] + extra->attenuation[2] : zero_spectrum();
  if (transmission) {
    value += extra->attenuation[1];
  }
  return value;
}

CCL_NAMESPACE_END
