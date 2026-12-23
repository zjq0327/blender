/* SPDX-FileCopyrightText: 2019-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

[[node]]
void node_shader_to_rgba(Closure cl, float4 &outcol, float &outalpha)
{
#ifdef GPU_VERTEX_SHADER
  outcol = float4(0.0f);
#else
  outcol = closure_to_rgba(cl);
#endif
  outalpha = outcol.a;
}

[[node]]
void node_stocking(Closure cl,
                   float mask,
                   float stretch,
                   float3 warp,
                   float3 weft,
                   float debug_view,
                   float4 &outcol)
{
#if defined(MAT_STOCKING) && defined(GPU_FRAGMENT_SHADER)
  g_stock.mask = saturate(mask);
  g_stock.stretch = clamp(stretch, 15.0f, 70.0f);
  g_stock.warp = warp;
  g_stock.weft = weft;
  g_stock.view = floor(debug_view + 0.5f);
  g_stock_active = g_stock.view != 1.0f && (g_stock.mask > 0.0f || g_stock.view >= 3.0f);
  outcol = closure_to_rgba(cl);
  g_stock_active = false;
#elif defined(GPU_VERTEX_SHADER)
  outcol = float4(0.0f);
#else
  outcol = closure_to_rgba(cl);
#endif
}
