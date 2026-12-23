/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#if defined(MAT_STOCKING) && defined(GPU_FRAGMENT_SHADER)

/* UVZ is one packed index per direction, plus the material stretch dimension.
 * These variables are local to the execution of node_stocking's skin branch. */
struct StockingData {
  float3 warp, weft, normal;
  float3 yarn, k, f;
  float mask, stretch, view, depth;
  float2 view_coord;
  bool facing;
};
StockingData g_stock;
bool g_stock_active = false;

struct StockingPair {
  float3 skin;
  float3 fiber;
};

float3 stocking_local(float3 dir)
{
  return float3(dot(dir, g_stock.weft), dot(dir, g_stock.warp), dot(dir, g_stock.normal));
}

float2 stocking_angles(float3 dir)
{
  float theta = acos(saturate(dir.z)) * (180.0f / M_PI);
  float az = dot(dir.xy, dir.xy) > 1e-12f ? atan(dir.y, dir.x) : 0.0f;
  float polar = theta <= 80.0f ? theta * 0.1f : 8.0f + (theta - 80.0f) * 0.2f;
  return float2(min(9.0f, polar), 16.0f * fract(az * (0.5f / M_PI)));
}

void stocking_prepare(float3 n, float3 V)
{
  g_stock.normal = n;
  float3 b = g_stock.warp - dot(g_stock.warp, n) * n;
  if (dot(b, b) < 1e-8f) {
    b = cross(n, abs(n.z) < 0.99f ? float3(0, 0, 1) : float3(1, 0, 0));
  }
  g_stock.warp = normalize(b);
  float3 t = cross(g_stock.warp, n);
  g_stock.weft = dot(t, g_stock.weft) < 0.0f ? -t : t;
  g_stock.yarn = float3(0.0f);
  g_stock.k = float3(0.0f);
  g_stock.f = float3(0.0f);
  g_stock.facing = dot(n, V) > 0.0f;
  g_stock.view_coord = stocking_angles(stocking_local(V));
  g_stock.depth = ((g_stock.stretch - 15.0f) * 0.2f + 0.5f) / 12.0f;
}

void stocking_sort(float &a, float &b, int4 &i, int4 &j)
{
  if (a < b) {
    float t = a;
    a = b;
    b = t;
    int4 tmp = i;
    i = j;
    j = tmp;
  }
}

void stocking_add(int4 p, float weight, StockingPair &res)
{
  int2 idx = min(p.xz, int2(9)) + 10 * (p.yw & int2(15));
  float3 at = float3((float2(idx) + 0.5f) * (1.0f / 160.0f), g_stock.depth);
  res.skin += weight * textureLod(stocking_skin_tx, at, 0.0f).rgb;
  res.fiber += weight * textureLod(stocking_fiber_tx, at, 0.0f).rgb;
}

/* Sort the four fractions once, then traverse one simplex in the joint direction grid.
 * Spatially coincident light and eye directions stay on the grid diagonal. */
StockingPair stocking_lookup(float3 L)
{
  StockingPair pair;
  pair.skin = float3(0.0f);
  pair.fiber = float3(0.0f);
  if (dot(L, g_stock.normal) <= 0.0f || !g_stock.facing) {
    return pair;
  }
  float4 coord = float4(stocking_angles(stocking_local(L)), g_stock.view_coord);
  int4 k = int4(floor(coord));
  float4 f = fract(coord);
  int4 a = int4(1, 0, 0, 0);
  int4 b = int4(0, 1, 0, 0);
  int4 c = int4(0, 0, 1, 0);
  int4 d = int4(0, 0, 0, 1);
  stocking_sort(f.x, f.y, a, b);
  stocking_sort(f.z, f.w, c, d);
  stocking_sort(f.x, f.z, a, c);
  stocking_sort(f.y, f.w, b, d);
  stocking_sort(f.y, f.z, b, c);
  stocking_add(k, 1.0f - f.x, pair);
  k += a;
  stocking_add(k, f.x - f.y, pair);
  k += b;
  stocking_add(k, f.y - f.z, pair);
  k += c;
  stocking_add(k, f.z - f.w, pair);
  k += d;
  stocking_add(k, f.w, pair);
  return pair;
}

#endif

