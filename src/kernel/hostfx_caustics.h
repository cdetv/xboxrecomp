/**
 * Light ripples on the ground under water (caustics): the text both users of
 * the pattern put in front of their shaders, behind HOSTFX_EYE_HLSL: better
 * water's pixel shader (s_hlsl_water, K_CAUS: the bed seen from above) and
 * the pass for a camera under water (caustics_d3d11.c).
 *
 *   cau_light(b, d, foot, q, v)   how much brighter (above 0) or darker the
 *                     light net makes the ground at world place b, d world
 *                     units under the surface; foot the world units one
 *                     pixel covers there
 *   cau_foot(b, dist) that size for the place b, dist in front of the camera
 *   q                 1 / the tile's size in the world, the pattern's mean,
 *                     the strength (the caller multiplies by it), the caller's
 *   v                 how far the two layers have moved, in tiles
 *
 * Two layers of one tiling net (t23, s7) lie across each other and drift
 * different ways; the darker of the two is kept, which makes the lines
 * part and join as they do under real waves. The layers' places come from
 * the clock, not from a list of pictures: smooth at every frame rate. The
 * mean is taken off, so a pond is not brighter as a whole. The net slants
 * with depth (light never falls straight down), so on a wall it runs
 * aslant, not in upright stripes. Far away, where a pixel covers more than
 * the lines, it fades out: no shimmer.
 */
#ifndef HOSTFX_CAUSTICS_H
#define HOSTFX_CAUSTICS_H

#define CAUSTICS_TILE 256u              /* the pattern's side in texels */

#define HOSTFX_CAUSTICS_HLSL \
"Texture2D<float> cau_t : register(t23);\n" \
"SamplerState cau_s : register(s7);\n" \
"float cau_foot(float3 b, float dist) {\n" \
"  float3 r = b - float3(eye_x.w, eye_y.w, eye_z.w);\n" \
"  float g = abs(r.y) / sqrt(max(dot(r, r), 1e-6));\n" \
"  return dist * 2.0 * eye_p.z * eye_r.z / sqrt(max(g, 0.05));\n" \
"}\n" \
"float cau_light(float3 b, float d, float foot, float4 q, float4 v) {\n" \
"  float2 u = (b.xz + d * float2(0.35, 0.22)) * q.x;\n" \
"  float2 w = 1.17 * float2(0.8 * u.x - 0.6 * u.y, 0.6 * u.x + 0.8 * u.y);\n" \
"  float lod = max(log2(max(foot * q.x * 256.0, 1e-3)), 0.0);\n" \
"  float m = min(cau_t.SampleLevel(cau_s, u + v.xy, lod),\n" \
"                cau_t.SampleLevel(cau_s, w + v.zw, lod));\n" \
"  return (m - q.y) * saturate(1.4 - 0.35 * lod);\n" \
"}\n"

#endif
