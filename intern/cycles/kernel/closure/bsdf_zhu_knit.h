/* SPDX-FileCopyrightText: 2009-2010 Sony Pictures Imageworks Inc., et al. All Rights Reserved.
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
};

static_assert(sizeof(ZhuKnitBsdf) <= sizeof(ShaderClosure), "ZhuKnitBsdf is too large!");

ccl_device void bsdf_zhu_knit_setup(ccl_private ShaderData *sd,
                                    const float3 N,
                                    const Spectrum weight)
{
  ccl_private ZhuKnitBsdf *bsdf = (ccl_private ZhuKnitBsdf *)bsdf_alloc(
      sd, sizeof(ZhuKnitBsdf), weight);
  if (bsdf) {
    bsdf->N = N;
    bsdf->type = CLOSURE_BSDF_ZHU_KNIT_DIFFUSE_ID;
    sd->flag |= SD_BSDF | SD_BSDF_HAS_EVAL;
  }
}

/* Evaluate a given outgoing direction. Cycles applies the color through the closure weight. */
ccl_device Spectrum bsdf_zhu_knit_eval(const ccl_private ShaderClosure *sc,
                                       const float3 /*wi*/,
                                       const float3 wo,
                                       ccl_private float *pdf)
{
  const float cos_theta = fmaxf(dot(sc->N, wo), 0.0f);
  const float projected_bsdf = cos_theta * M_1_PI_F;
  *pdf = projected_bsdf;  /* Density of the cosine-weighted sampler below. */
  return make_spectrum(projected_bsdf);
}

ccl_device int bsdf_zhu_knit_sample(const ccl_private ShaderClosure *sc,
                                    const float3 Ng,
                                    const float3 /*wi*/,
                                    const float2 rand,
                                    ccl_private Spectrum *eval,
                                    ccl_private float3 *wo,
                                    ccl_private float *pdf)
{
  sample_cos_hemisphere(sc->N, rand, wo, pdf);
  if (dot(Ng, *wo) > 0.0f) {
    /* For Lambert, the projected BSDF equals the sampling density. */
    *eval = make_spectrum(*pdf);
  }
  else {
    *pdf = 0.0f;
    *eval = zero_spectrum();
  }
  return LABEL_REFLECT | LABEL_DIFFUSE;
}

CCL_NAMESPACE_END
