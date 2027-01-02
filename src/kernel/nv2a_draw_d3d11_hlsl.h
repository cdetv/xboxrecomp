/**
 * The D3D11 back end's one shader pair, as HLSL source (nv2a_draw_d3d11.c
 * compiles it at start-up).
 *
 * The vertex shader takes what the software path's vertex stage produced --
 * screen-space x, y, z with the clip-space w kept, as nv2a_vsh_run leaves
 * them -- and maps pixels back to clip space, times w so the GPU divides it
 * out again and interpolates texture coordinates with perspective. Colours
 * and fog interpolate across the screen without it, as xf_rows does. z is
 * in the zeta format's units (0..0xFFFFFF for Z24) and goes to the depth
 * buffer as 0..1; like xf_rows' z it interpolates linearly on the screen.
 *
 * The pixel shader has three paths, chosen per batch (mode.x):
 *   0  flat: the texel alone, or the triangle's first vertex colour
 *      (raster_triangle: fixed-function batches, no combiners);
 *   1  texel times the interpolated colour (xf_rows without combiners);
 *   2  the register combiners, evaluated from their registers in the
 *      constant buffer: a line-for-line port of nv2a_rc_eval
 *      (nv2a_combiner.c) and of rc_stage_fetch (nv2a_draw_sw.c). Keep the
 *      three in step; the software ones are the reference. The same source
 *      is also compiled once per combiner setup with the setup as literals
 *      (the K_ macros; ps_spec in nv2a_draw_d3d11.c).
 * Alpha test (mode.z, the GL function; 0 off) follows alpha_test_pass.
 *
 * 2D textures sample their mip chain (SampleGrad, with the coordinates'
 * derivatives taken once at the top of ps, outside any branch); the
 * software sampler reads level 0 only, so distant surfaces differ.
 * ponytail: volumes, cube maps and DOT_ST level 0 only (SampleLevel 0);
 * of the dot-product and dependent-read stage modes only DOTPRODUCT and
 * DOT_ST are drawn, the others read zero as the software path's fallback
 * does; an unbound stage reads white.
 */
#ifndef NV2A_DRAW_D3D11_HLSL_H
#define NV2A_DRAW_D3D11_HLSL_H

#include "hostfx_view.h"                /* HOSTFX_VIEW_HLSL: better water's */
#include "hostfx_eye.h"                 /* HOSTFX_EYE_HLSL: the rim light's */
#include "hostfx_caustics.h"            /* HOSTFX_CAUSTICS_HLSL: light ripples */

/* What both vertex shaders need -- this one (vs) and the one compiled per
 * vertex program (vs_gpu, s_hlsl_vsh_draw) -- and the pixel shader reads:
 * the constant buffer, the vertex the pixel shader takes, the fog unit. */
#define NV2A_D3D11_HLSL_COMMON \
"cbuffer C : register(b0) {\n" \
"  float4 rt;          /* x*rt.x+rt.z, y*rt.y+rt.w: pixels to NDC */\n" \
"  float4 tscale[4];   /* per stage: xy coordinates to normalised;\n" \
"                         z alpha reads 1, w red/blue swap (a surface\n" \
"                         sampled in another format, RTT_* flags) */\n" \
"  uint4  mode;        /* path, bound-stage bits, alpha func, alpha ref */\n" \
"  uint4  stage;       /* stage program, clip-plane mode, control, fog */\n" \
"  uint4  icw[8];      /* colour ICW, alpha ICW, colour OCW, alpha OCW */\n" \
"  float4 cf0[8];      /* FACTOR0 per stage */\n" \
"  float4 cf1[8];      /* FACTOR1 per stage */\n" \
"  uint4  fin;         /* final combiner words 0, 1 */\n" \
"  float4 fc0, fc1;    /* final combiner constants */\n" \
"  float4 fogc;        /* fog colour, r g b */\n" \
"  float4 fogp;        /* fog parameters 0, 1 */\n" \
"  float4 zsc;         /* x: guest depth units to 0..1 (1/0xFFFFFF Z24) */\n" \
"  float4 bmat[4];     /* per stage: bump-env matrix 00 01 10 11 */\n" \
"  float4 bsc[4];      /* per stage: bump scale, offset, input stage */\n" \
"};\n" \
"/* Colours and fog interpolate with perspective, as xemu's smooth ones do.\n" \
"   Not noperspective: the GPU path leaves near-plane clipping to the\n" \
"   rasteriser, and a strip running from behind the eye (Conker's bullet\n" \
"   smoke, w -777 to 720) came out as opaque bands across the screen:\n" \
"   the cut vertices' screen-linear colours are not clip_triangle's\n" \
"   (2026-10-20). The software path still interpolates them linearly. */\n" \
"struct V {\n" \
"  float4 p : SV_Position;\n" \
"  nointerpolation float4 cf : COLOR0;\n" \
"  float4 d0 : COLOR1;\n" \
"  float4 d1 : COLOR2;\n" \
"  float fog : FOG;\n" \
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n" \
"  float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n" \
"};\n" \
"\n" \
"/* fog_factor (nv2a_draw_sw.c): the fog unit, per vertex. */\n" \
"float fog_factor(float d) {\n" \
"  uint m = stage.w & 0xFFFF; float f;\n" \
"  if (!(stage.w & 0x10000)) return 1.0;\n" \
"  if (m == 0x800 || m == 0x802) f = fogp.x + exp2(d * fogp.y * 16.0) - 1.5;\n" \
"  else if (m == 0x801 || m == 0x803)\n" \
"    f = fogp.x + exp2(-d * d * fogp.y * fogp.y * 32.0) - 1.5;\n" \
"  else f = fogp.x + d * fogp.y - 1.0;\n" \
"  if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);\n" \
"  if (!(f == f)) f = 1.0;\n" \
"  return saturate(f);\n" \
"}\n"

static const char s_hlsl[] =
"/* The combiner setup the pixel shader branches on: read from the constant\n"
"   buffer, or (ps_spec_source, RECOMP_PS_SPEC) defined ahead of this as one\n"
"   setup's literals, so the compiler folds every switch on them away. */\n"
"#ifndef PS_SPEC\n"
"#define K_PATH mode.x\n"
"#define K_BOUND mode.y\n"
"#define K_PROG stage.x\n"
"#define K_CLIP stage.y\n"
"#define K_CTRL stage.z\n"
"#define K_ICW(s) icw[s]\n"
"#define K_FIN fin\n"
"#define K_LOOP [loop]\n"
"#endif\n"
"Texture2D t0 : register(t0); Texture2D t1 : register(t1);\n"
"Texture2D t2 : register(t2); Texture2D t3 : register(t3);\n"
"/* Volume textures of stages that sample in 3D (mode.y bits 4-7). */\n"
"Texture3D v0 : register(t7); Texture3D v1 : register(t8);\n"
"Texture3D v2 : register(t9); Texture3D v3 : register(t10);\n"
"/* Cube maps of stages that have one (mode.y bits 8-11): the six faces\n"
"   +X -X +Y -Y +Z -Z as slices, picked as rc_stage_fetch picks them. */\n"
"Texture2DArray c0 : register(t11); Texture2DArray c1 : register(t12);\n"
"Texture2DArray c2 : register(t13); Texture2DArray c3 : register(t14);\n"
"/* Per stage: the picture an animated light map showed before (tsmooth.y). */\n"
"Texture2D lmp0 : register(t19); Texture2D lmp1 : register(t20);\n"
"Texture2D lmp2 : register(t21); Texture2D lmp3 : register(t22);\n"
"SamplerState s0 : register(s0); SamplerState s1 : register(s1);\n"
"SamplerState s2 : register(s2); SamplerState s3 : register(s3);\n"
NV2A_D3D11_HLSL_COMMON
"/* Per stage: the last texel centre a GPU surface read as it is may be\n"
"   sampled at (RECOMP_RTT_DIRECT: its copy's clamped edge); 0 = none.\n"
"   tfill: a boosted surface read by a pass drawing into itself (a blur in\n"
"   place, RECOMP_BOOST_FILL): x samples a side per tap, yz 1 / the copy's\n"
"   size; x 0 = a plain tap. tsmooth: the title's light maps\n"
"   (xbox_SetLightmaps): x read as a B-spline (bspline), y the share of the\n"
"   picture before (lm_prev; only with x), z and w its depth\n"
"   (lm_curve: the exponent less 1, 0 = as it is; the neutral value).\n"
"   tnear (RECOMP_BOOST_NEAREST, receiver_draw): x 1 = this pass only\n"
"   writes its depth (into an R32F target, blend MIN); y 1 = only the\n"
"   fragment at the depth nearz holds for this pixel is drawn. z, w: a\n"
"   batch lit through the characters' light map while the depth is set: how\n"
"   much of the first colour (the ambient) is left in full shade, and the\n"
"   stage that map is on; z 0 = as it is. */\n"
"/* tdot: x SET_DOT_RGBMAPPING (4 bits a stage from stage 1), y 1 = the\n"
"   dot-product modes are drawn (RECOMP_DOT_MODES). */\n"
"cbuffer D : register(b1) { float4 tclamp[4]; float4 tfill[4];\n"
"                           float4 tsmooth[4]; float4 tnear; uint4 tdot; };\n"
"Texture2D<float> nearz : register(t15);\n"
"/* The pixel's centre on its target (ps sets it), for tfill. */\n"
"static float2 PIX;\n"
"struct VI {\n"
"  float4 p : POSITION; float4 d0 : COLOR0; float4 d1 : COLOR1;\n"
"  float4 fog : TEXCOORD4;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n"
"  float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
"};\n"
"\n"
"V vs(VI i) {\n"
"  V o; float w = i.p.w;\n"
"  o.p = float4((i.p.x * rt.x + rt.z) * w, (i.p.y * rt.y + rt.w) * w,\n"
"               i.p.z * zsc.x * w, w);\n"
"  o.cf = i.d0; o.d0 = i.d0; o.d1 = i.d1; o.fog = fog_factor(i.fog.x);\n"
"  o.t0 = i.t0; o.t1 = i.t1; o.t2 = i.t2; o.t3 = i.t3;\n"
"  return o;\n"
"}\n"
"\n"
"/* One stage's texel at coordinates c; an unbound stage reads white.\n"
"   g: the coordinates' screen derivatives (ddx in xy, ddy in zw), which\n"
"   pick the mip level; taken in ps, as a derivative inside a branch is\n"
"   not defined for every pixel. */\n"
"/* A texture the title wants read smoothly (xbox_SetLightmaps, a baked\n"
"   light map): a cubic B-spline over the 4 x 4 texels round c, as four\n"
"   bilinear reads that each blend their 2 x 2 in the right proportions,\n"
"   at the level the gradients pick. Bilinear shows a stretched low-\n"
"   resolution picture's texel grid as steps along every dark edge. */\n"
"float4 bspline(Texture2D t, SamplerState s, float2 c, float2 gx,\n"
"               float2 gy) {\n"
"  float tw, th; t.GetDimensions(tw, th);\n"
"  float2 n = float2(tw, th), p = c * n - 0.5, i = floor(p), f = p - i;\n"
"  float2 f2 = f * f, f3 = f2 * f;\n"
"  float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;\n"
"  float2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;\n"
"  float2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;\n"
"  float2 w3 = f3 / 6.0;\n"
"  float2 g0 = w0 + w1, g1 = w2 + w3;\n"
"  float2 h0 = (i - 0.5 + w1 / g0) / n, h1 = (i + 1.5 + w3 / g1) / n;\n"
"  return g0.y * (g0.x * t.SampleGrad(s, h0, gx, gy)\n"
"               + g1.x * t.SampleGrad(s, float2(h1.x, h0.y), gx, gy))\n"
"       + g1.y * (g0.x * t.SampleGrad(s, float2(h0.x, h1.y), gx, gy)\n"
"               + g1.x * t.SampleGrad(s, h1, gx, gy));\n"
"}\n"
"\n"
"/* The picture stage st's animated light map showed before, read as its\n"
"   present one is. */\n"
"float4 lm_prev(SamplerState s, uint st, float2 c, float2 gx, float2 gy) {\n"
"  if (st == 0) return bspline(lmp0, s, c, gx, gy);\n"
"  if (st == 1) return bspline(lmp1, s, c, gx, gy);\n"
"  if (st == 2) return bspline(lmp2, s, c, gx, gy);\n"
"  return bspline(lmp3, s, c, gx, gy);\n"
"}\n"
"\n"
"float4 texel(Texture2D t, SamplerState s, uint st, float2 c, float4 g) {\n"
"  float4 x; float2 k = tscale[st].xy;\n"
"  if (!((K_BOUND >> st) & 1)) return float4(1, 1, 1, 1);\n"
"  float2 u = c * k;\n"
"  if (tclamp[st].x != 0.0) u = min(u, tclamp[st].xy);\n"
"  if (tfill[st].x != 0.0)\n"
"    /* The guest's tap stood for the area between the pixel and it (a\n"
"       half-texel tap, bilinear); drawn k times bigger it is k/2 texels\n"
"       out. The copy is box-blurred that wide (fill_blur), so its value\n"
"       at the middle of pixel o and tap is that square's average: no\n"
"       band of flat steps at the blurred edge. */\n"
"    x = t.SampleLevel(s, (PIX * tfill[st].yz + u) * 0.5, 0);\n"
"  else if (tsmooth[st].x != 0.0) {\n"
"    x = bspline(t, s, u, g.xy * k, g.zw * k);\n"
"    [branch] if (tsmooth[st].y != 0.0)\n"
"      x = lerp(x, lm_prev(s, st, u, g.xy * k, g.zw * k), tsmooth[st].y);\n"
"  } else\n"
"  x = t.SampleGrad(s, u, g.xy * k, g.zw * k);\n"
"  if (tscale[st].z != 0.0) x.a = 1.0;\n"
"  if (tscale[st].w != 0.0) x = x.bgra;\n"
"  return x;\n"
"}\n"
"\n"
"/* A volume stage's texel at (s, t, r), already normalised (volumes are\n"
"   swizzled). Conker picks a slice of its 64x64x16 grime volume per draw\n"
"   through r; read in 2D it only ever got slice 0, the clean one. */\n"
"float4 texel3(Texture3D t, SamplerState s, uint st, float3 c) {\n"
"  float4 x = t.SampleLevel(s, c, 0);\n"
"  if (tscale[st].z != 0.0) x.a = 1.0;\n"
"  if (tscale[st].w != 0.0) x = x.bgra;\n"
"  return x;\n"
"}\n"
"\n"
"/* A cube stage's texel in face f at (u, v), normalised (cube maps are\n"
"   swizzled); face 0 for the modes that read a cube in 2D. */\n"
"float4 texelc(Texture2DArray t, SamplerState s, uint st, float2 c, uint f) {\n"
"  float4 x = t.SampleLevel(s, float3(c, f), 0);\n"
"  if (tscale[st].z != 0.0) x.a = 1.0;\n"
"  if (tscale[st].w != 0.0) x = x.bgra;\n"
"  return x;\n"
"}\n"
"\n"
"/* rc_stage_fetch's CUBEMAP mode: the face by the largest axis of\n"
"   (s, t, r), then the other two over it. Shiny metal (lamp posts, bells,\n"
"   door fittings) and bottles; unbound, they all came out white. */\n"
"float4 cube_fetch(Texture2DArray t, SamplerState s, uint st, float3 c) {\n"
"  float3 a = abs(c); float ma, sc, tc; uint f;\n"
"  if (a.x >= a.y && a.x >= a.z) {\n"
"    f = c.x > 0.0 ? 0 : 1; ma = a.x; sc = c.x > 0.0 ? -c.z : c.z; tc = -c.y;\n"
"  } else if (a.y >= a.z) {\n"
"    f = c.y > 0.0 ? 2 : 3; ma = a.y; sc = c.x; tc = c.y > 0.0 ? c.z : -c.z;\n"
"  } else {\n"
"    f = c.z > 0.0 ? 4 : 5; ma = a.z; sc = c.z > 0.0 ? c.x : -c.x; tc = -c.y;\n"
"  }\n"
"  if (ma == 0.0) ma = 1.0;\n"
"  return texelc(t, s, st, float2(sc / ma + 1.0, tc / ma + 1.0) * 0.5, f);\n"
"}\n"
"\n"
"/* sign3 (nv2a_draw_sw.c): a two's-complement byte read as unsigned. */\n"
"float sign3(float x) {\n"
"  float b = floor(x * 255.0 + 0.5);\n"
"  return b >= 128.0 ? (b - 256.0) / 127.0 : b / 127.0;\n"
"}\n"
"\n"
"/* Signed channels (bsc[st].w: 1 alpha, 2 red, 4 green, 8 blue; FILTER\n"
"   bits 28-31) come as offset binary (texture_stage, tex_signed_mask), so\n"
"   the filtering blended them as signed values. sgn_conv keeps their value\n"
"   -1..1 in SG[st] (bump-env reads it) and returns the two's-complement\n"
"   byte read unsigned, as the combiners had them before. */\n"
"static float4 SG[4];\n"
"float4 sgn_conv(uint st, float4 x) {\n"
"  uint m = (uint)bsc[st].w;\n"
"  if (m == 0) return x;\n"
"  bool4 on = bool4((m & 2) != 0, (m & 4) != 0, (m & 8) != 0, (m & 1) != 0);\n"
"  float4 v = (x * 255.0 - 128.0) / 127.0;\n"
"  SG[st] = v;\n"
"  v *= 127.0 / 255.0;\n"
"  return on ? (v >= 0.0 ? v : v + 256.0 / 255.0) : x;\n"
"}\n"
"\n"
"/* pb_dot_map (nv2a_draw_sw.c): stage st's PS_DOTMAPPING of its input\n"
"   stage ip's colour p, as a vector. A signed input read -1..1 (SG) where\n"
"   the mapping is the signed one, as bump-env reads it. */\n"
"float3 dot_map(uint st, uint ip, float4 p) {\n"
"  uint dm = (tdot.x >> ((st - 1) * 4)) & 15, sm = (uint)bsc[ip].w;\n"
"  float3 x = p.rgb * 255.0;\n"
"  if (dm == 1) return (x - 128.0) / 127.0;\n"
"  if (dm == 2) return x >= 128.0 ? (x - 255.5) / 127.5 : (x + 0.5) / 127.5;\n"
"  if (dm == 3) {\n"
"    float3 r = float3(sign3(p.r), sign3(p.g), sign3(p.b));\n"
"    if (sm & 2) r.r = SG[ip].r;\n"
"    if (sm & 4) r.g = SG[ip].g;\n"
"    if (sm & 8) r.b = SG[ip].b;\n"
"    return r;\n"
"  }\n"
"  return p.rgb;\n"
"}\n"
"/* The dot-product stages' dots for this pixel (stage_fetch0). */\n"
"static float DOT[4] = { 0.0, 0.0, 0.0, 0.0 };\n"
"\n"
"/* rc_stage_fetch: what stage st contributes, by its program mode; P holds\n"
"   the earlier stages' results (bump-env and the dot products read one). */\n"
"float4 stage_fetch0(Texture2D t, Texture3D v, Texture2DArray cu,\n"
"                    SamplerState s, uint st, float4 c, float4 g,\n"
"                    float4 P[4]) {\n"
"  uint m = (K_PROG >> (st * 5)) & 31, j;\n"
"  bool cb = (K_BOUND >> (st + 8)) & 1;\n"
"  if (m == 0) return float4(0, 0, 0, 1);\n"
"  /* DOTPRODUCT (17) keeps (s, t, r) . the mapped input colour for the next\n"
"     stage and reads zero; DOT_ST (9) reads its 2D texture at (the previous\n"
"     stage's dot, its own), at level 0 (rc_stage_fetch). */\n"
"  if ((m == 17 || (m == 9 && st >= 2)) && st > 0 && tdot.y != 0) {\n"
"    uint ip = (uint)bsc[st].z;\n"
"    DOT[st] = dot(c.xyz, dot_map(st, ip, P[ip]));\n"
"    if (m == 17) return float4(0, 0, 0, 0);\n"
"    return texel(t, s, st, float2(DOT[st - 1], DOT[st]), float4(0, 0, 0, 0));\n"
"  }\n"
"  if (cb) {\n"
"    float q = c.w != 0.0 ? c.w : 1.0;\n"
"    if (m == 3) return cube_fetch(cu, s, st, c.xyz);\n"
"    if (m == 1 || m == 2) return texelc(cu, s, st, c.xy / q, 0);\n"
"    if (m == 6 || m == 7) return float4(1, 1, 1, 1);\n"
"  }\n"
"  if ((m == 6 || m == 7) && st > 0) {\n"
"    uint ip = (uint)bsc[st].z, im = (uint)bsc[ip].w;\n"
"    float4 p = P[ip], x;\n"
"    float du = (im & 8) ? SG[ip].b : sign3(p.b);\n"
"    float dv = (im & 4) ? SG[ip].g : sign3(p.g);\n"
"    x = texel(t, s, st, c.xy + float2(bmat[st].x * du + bmat[st].z * dv,\n"
"                                      bmat[st].y * du + bmat[st].w * dv), g);\n"
"    if (m == 7) x *= p.r * bsc[st].x + bsc[st].y;\n"
"    return x;\n"
"  }\n"
"  if (m == 1 || m == 2) {\n"
"    float q = c.w != 0.0 ? c.w : 1.0;\n"
"    if (m == 2 && ((K_BOUND >> (st + 4)) & 1))\n"
"      return texel3(v, s, st, c.xyz / q);\n"
"    return texel(t, s, st, c.xy / q, g);\n"
"  }\n"
"  if (m == 3) return texel(t, s, st, c.xy, g);\n"
"  if (m == 4) return saturate(c);\n"
"  if (m == 5) {\n"
"    [unroll] for (j = 0; j < 4; j++) {\n"
"      bool ge = (K_CLIP >> (st * 4 + j)) & 1;\n"
"      if (ge ? c[j] >= 0.0 : c[j] < 0.0) discard;\n"
"    }\n"
"  }\n"
"  return float4(0, 0, 0, 0);\n"
"}\n"
"/* A light map's value deeper or lighter (xbox_SetLightmapDepth): below\n"
"   its neutral value m (shade) m x (v / m) ^ (z + 1), from m up (lamp\n"
"   light) as it is, so the curve has no step at m. By the brightest\n"
"   channel, the three in proportion: each on its own turned a coloured\n"
"   shadow's hue. Next to black there is no hue to keep: grey; made\n"
"   lighter (z < 0), the compressed map's dark texels showed as green and\n"
"   orange blotches up to about 0.1: grey further up there. */\n"
"float3 lm_curve(float3 v, float z, float m) {\n"
"  float b = max(v.r, max(v.g, v.b));\n"
"  float3 d = lerp(1.0, v / max(b, 1e-4), \n"
"                  z < 0.0 ? saturate((b - 0.03) * 8.0) : saturate(b * 50.0));\n"
"  return b < m ? d * m * pow(max(b / m, 1e-6), z + 1.0) : v;\n"
"}\n"
"float4 stage_fetch(Texture2D t, Texture3D v, Texture2DArray cu,\n"
"                   SamplerState s, uint st, float4 c, float4 g,\n"
"                   float4 P[4]) {\n"
"  float4 x = stage_fetch0(t, v, cu, s, st, c, g, P);\n"
"  if ((K_BOUND >> st) & 1) {\n"
"    [branch] if (tsmooth[st].z != 0.0)\n"
"      x.rgb = lm_curve(x.rgb, tsmooth[st].z, tsmooth[st].w);\n"
"  }\n"
"  return sgn_conv(st, x);\n"
"}\n"
"\n"
"/* map_in / map_out (nv2a_combiner.c). Every selector here is the same\n"
"   for the whole draw (constant buffer), so the switches branch, cheaply,\n"
"   instead of computing every case. */\n"
"float3 map_in3(float3 x, uint b) {\n"
"  float3 p = max(x, 0.0), r;\n"
"  [forcecase] switch ((b >> 5) & 7) {\n"
"  case 0: r = p; break;\n"
"  case 1: r = 1.0 - saturate(x); break;\n"
"  case 2: r = 2.0 * p - 1.0; break;\n"
"  case 3: r = -2.0 * p + 1.0; break;\n"
"  case 4: r = p - 0.5; break;\n"
"  case 5: r = -p + 0.5; break;\n"
"  case 6: r = x; break;\n"
"  default: r = -x; break;\n"
"  }\n"
"  return r;\n"
"}\n"
"float map_in(float x, uint b) { return map_in3(x.xxx, b).x; }\n"
"float3 map_out3(float3 x, uint m) {\n"
"  float3 r;\n"
"  [forcecase] switch (m) {\n"
"  case 0x08: r = x - 0.5; break;\n"
"  case 0x10: r = x * 2.0; break;\n"
"  case 0x18: r = (x - 0.5) * 2.0; break;\n"
"  case 0x20: r = x * 4.0; break;\n"
"  case 0x30: r = x * 0.5; break;\n"
"  default: r = x; break;\n"
"  }\n"
"  return r;\n"
"}\n"
"float map_out(float x, uint m) { return map_out3(x.xxx, m).x; }\n"
"\n"
"/* The combiner registers, 1-15 (0 reads zero and is never written), as\n"
"   separate variables reached through switches on the register number.\n"
"   As an array indexed at run time (float4 R[16]) they were kept in\n"
"   slow indexable memory, for every pixel of every combiner draw: the\n"
"   limit at high render resolutions (2026-10-14). Same results. */\n"
"struct Regs { float4 x1, x2, x3, x4, x5, x6, x7, x8, x9, x10, x11, x12, x13, x14, x15; };\n"
"float4 rget(Regs R, uint i) {\n"
"  float4 r;\n"
"  [forcecase] switch (i & 15) {\n"
"  case 1: r = R.x1; break;\n"
"  case 2: r = R.x2; break;\n"
"  case 3: r = R.x3; break;\n"
"  case 4: r = R.x4; break;\n"
"  case 5: r = R.x5; break;\n"
"  case 6: r = R.x6; break;\n"
"  case 7: r = R.x7; break;\n"
"  case 8: r = R.x8; break;\n"
"  case 9: r = R.x9; break;\n"
"  case 10: r = R.x10; break;\n"
"  case 11: r = R.x11; break;\n"
"  case 12: r = R.x12; break;\n"
"  case 13: r = R.x13; break;\n"
"  case 14: r = R.x14; break;\n"
"  case 15: r = R.x15; break;\n"
"  default: r = float4(0, 0, 0, 0); break;\n"
"  }\n"
"  return r;\n"
"}\n"
"void rset_rgb(inout Regs R, uint d, float3 v) {\n"
"  [forcecase] switch (d) {\n"
"  case 1: R.x1.rgb = v; break;\n"
"  case 2: R.x2.rgb = v; break;\n"
"  case 3: R.x3.rgb = v; break;\n"
"  case 4: R.x4.rgb = v; break;\n"
"  case 5: R.x5.rgb = v; break;\n"
"  case 6: R.x6.rgb = v; break;\n"
"  case 7: R.x7.rgb = v; break;\n"
"  case 8: R.x8.rgb = v; break;\n"
"  case 9: R.x9.rgb = v; break;\n"
"  case 10: R.x10.rgb = v; break;\n"
"  case 11: R.x11.rgb = v; break;\n"
"  case 12: R.x12.rgb = v; break;\n"
"  case 13: R.x13.rgb = v; break;\n"
"  case 14: R.x14.rgb = v; break;\n"
"  case 15: R.x15.rgb = v; break;\n"
"  default: break;\n"
"  }\n"
"}\n"
"void rset_a(inout Regs R, uint d, float v) {\n"
"  [forcecase] switch (d) {\n"
"  case 1: R.x1.a = v; break;\n"
"  case 2: R.x2.a = v; break;\n"
"  case 3: R.x3.a = v; break;\n"
"  case 4: R.x4.a = v; break;\n"
"  case 5: R.x5.a = v; break;\n"
"  case 6: R.x6.a = v; break;\n"
"  case 7: R.x7.a = v; break;\n"
"  case 8: R.x8.a = v; break;\n"
"  case 9: R.x9.a = v; break;\n"
"  case 10: R.x10.a = v; break;\n"
"  case 11: R.x11.a = v; break;\n"
"  case 12: R.x12.a = v; break;\n"
"  case 13: R.x13.a = v; break;\n"
"  case 14: R.x14.a = v; break;\n"
"  case 15: R.x15.a = v; break;\n"
"  default: break;\n"
"  }\n"
"}\n"
"float3 rd_rgb(Regs R, uint b) {\n"
"  float4 r = rget(R, b);\n"
"  return map_in3((b & 0x10) ? r.aaa : r.rgb, b);\n"
"}\n"
"float rd_a(Regs R, uint b) {\n"
"  float4 r = rget(R, b);\n"
"  return map_in((b & 0x10) ? r.a : r.b, b);\n"
"}\n"
"\n"
"/* nv2a_rc_eval. Registers: 0 zero, 1 c0, 2 c1, 3 fog, 4 v0, 5 v1,\n"
" * 8-11 t0-t3, 12 r0, 13 r1, 14 v1+r0, 15 E*F. */\n"
"float4 combine(float4 v0, float4 v1, float fogf, float4 T[4]) {\n"
"  Regs R = (Regs)0; uint s, n = min(K_CTRL & 0xFF, 8), fl8 = K_CTRL >> 8;\n"
"  R.x3 = float4(fogc.rgb, fogf); R.x4 = v0; R.x5 = v1;\n"
"  R.x8 = T[0]; R.x9 = T[1]; R.x10 = T[2]; R.x11 = T[3];\n"
"  R.x12.a = (K_PROG & 31) ? T[0].a : 1.0;\n"
"  K_LOOP for (s = 0; s < n; s++) {\n"
"    uint4 w = K_ICW(s);\n"
"    uint ic = w.x, ai = w.y, oc = w.z, ao = w.w;\n"
"    uint fl = oc >> 12, afl = ao >> 12, d;\n"
"    float3 A, B, Cc, D, pab, pcd, sum, ab, cd, ms;\n"
"    float aA, aB, aC, aD, apab, apcd, asum, aab, acd, ams;\n"
"    bool mux;\n"
"    R.x1 = cf0[(fl8 & 0x010) ? s : 0]; R.x2 = cf1[(fl8 & 0x100) ? s : 0];\n"
"    mux = (fl8 & 1) ? R.x12.a >= 0.5 : ((int)(R.x12.a * 255.0) & 1) != 0;\n"
"    A = rd_rgb(R, ic >> 24); B = rd_rgb(R, ic >> 16);\n"
"    Cc = rd_rgb(R, ic >> 8); D = rd_rgb(R, ic);\n"
"    aA = rd_a(R, ai >> 24); aB = rd_a(R, ai >> 16);\n"
"    aC = rd_a(R, ai >> 8);  aD = rd_a(R, ai);\n"
"    pab = (fl & 2) ? dot(A, B).xxx : A * B;\n"
"    pcd = (fl & 1) ? dot(Cc, D).xxx : Cc * D;\n"
"    sum = (fl & 4) ? (mux ? pcd : pab) : pab + pcd;\n"
"    ab = clamp(map_out3(pab, fl & 0x38), -1.0, 1.0);\n"
"    cd = clamp(map_out3(pcd, fl & 0x38), -1.0, 1.0);\n"
"    ms = clamp(map_out3(sum, fl & 0x38), -1.0, 1.0);\n"
"    apab = aA * aB; apcd = aC * aD;\n"
"    asum = (afl & 4) ? (mux ? apcd : apab) : apab + apcd;\n"
"    aab = clamp(map_out(apab, afl & 0x38), -1.0, 1.0);\n"
"    acd = clamp(map_out(apcd, afl & 0x38), -1.0, 1.0);\n"
"    ams = clamp(map_out(asum, afl & 0x38), -1.0, 1.0);\n"
"    d = (oc >> 4) & 15;\n"
"    rset_rgb(R, d, ab); if (fl & 0x80) rset_a(R, d, ab.b);\n"
"    d = oc & 15;\n"
"    rset_rgb(R, d, cd); if (fl & 0x40) rset_a(R, d, cd.b);\n"
"    rset_rgb(R, (oc >> 8) & 15, ms);\n"
"    rset_a(R, (ao >> 4) & 15, aab);\n"
"    rset_a(R, ao & 15, acd);\n"
"    rset_a(R, (ao >> 8) & 15, ams);\n"
"  }\n"
"  if (K_FIN.x || K_FIN.y) {\n"
"    uint w0 = K_FIN.x, w1 = K_FIN.y, ff = w1 & 0xFF;\n"
"    float3 a, b, A, B, Cc, D, E, F;\n"
"    float4 o;\n"
"    R.x1 = fc0; R.x2 = fc1;\n"
"    a = (ff & 0x40) ? 1.0 - R.x5.rgb : R.x5.rgb;\n"
"    b = (ff & 0x20) ? 1.0 - R.x12.rgb : R.x12.rgb;\n"
"    R.x14 = float4((ff & 0x80) ? saturate(a + b) : a + b, 0.0);\n"
"    E = rd_rgb(R, w1 >> 24); F = rd_rgb(R, w1 >> 16);\n"
"    R.x15 = float4(E * F, 0.0);\n"
"    A = rd_rgb(R, w0 >> 24); B = rd_rgb(R, w0 >> 16);\n"
"    Cc = rd_rgb(R, w0 >> 8); D = rd_rgb(R, w0);\n"
"    o.rgb = D + Cc * (1.0 - A) + B * A;\n"
"    o.a = rd_a(R, w1 >> 8);\n"
"    return saturate(o);\n"
"  }\n"
"  return saturate(R.x12);\n"
"}\n"
"\n"
"/* The derivatives of the 2D coordinates stage st samples at: divided by\n"
"   q for the projective modes in the combiner path, as stage_fetch reads\n"
"   them; the bump-env modes shift them per pixel and keep these. */\n"
"float4 grad(uint st, float4 c) {\n"
"  uint m = (K_PROG >> (st * 5)) & 31;\n"
"  float q = c.w != 0.0 ? c.w : 1.0;\n"
"  float2 x = (K_PATH == 2 && (m == 1 || m == 2)) ? c.xy / q : c.xy;\n"
"  return float4(ddx(x), ddy(x));\n"
"}\n"
"\n"
"float4 ps(V i) : SV_Target {\n"
"  float4 o;\n"
"  PIX = i.p.xy;\n"
"  float4 g0 = grad(0, i.t0), g1 = grad(1, i.t1);\n"
"  float4 g2 = grad(2, i.t2), g3 = grad(3, i.t3);\n"
"  if (K_PATH == 2) {\n"
"    float4 T[4];\n"
"    T[0] = T[1] = T[2] = T[3] = float4(0, 0, 0, 1);\n"
"    T[0] = stage_fetch(t0, v0, c0, s0, 0, i.t0, g0, T);\n"
"    T[1] = stage_fetch(t1, v1, c1, s1, 1, i.t1, g1, T);\n"
"    T[2] = stage_fetch(t2, v2, c2, s2, 2, i.t2, g2, T);\n"
"    T[3] = stage_fetch(t3, v3, c3, s3, 3, i.t3, g3, T);\n"
"    /* The light-map depth on a character: its map only dims the key\n"
"       light, so in shade the ambient goes with it. */\n"
"    float4 v0 = i.d0;\n"
"    [branch] if (tnear.z != 0.0) {\n"
"      float lm = tnear.w < 1.5 ? (tnear.w < 0.5 ? T[0].g : T[1].g)\n"
"                               : (tnear.w < 2.5 ? T[2].g : T[3].g);\n"
"      v0.rgb = saturate(v0.rgb * lerp(tnear.z, 1.0, saturate(lm)));\n"
"    }\n"
"    o = combine(v0, i.d1, i.fog, T);\n"
"  } else {\n"
"    float4 t = sgn_conv(0, texel(t0, s0, 0, i.t0.xy, g0));\n"
"    if (K_PATH == 1) o = t * i.d0;\n"
"    else o = (K_BOUND & 1) ? t : i.cf;\n"
"  }\n"
"  if (mode.z) {\n"
"    int v = (int)(o.a * 255.0 + 0.5), r = (int)mode.w;\n"
"    bool ok = true;\n"
"    switch (mode.z) {\n"
"    case 0x200: ok = false; break;\n"
"    case 0x201: ok = v <  r; break;\n"
"    case 0x202: ok = v == r; break;\n"
"    case 0x203: ok = v <= r; break;\n"
"    case 0x204: ok = v >  r; break;\n"
"    case 0x205: ok = v != r; break;\n"
"    case 0x206: ok = v >= r; break;\n"
"    }\n"
"    if (!ok) discard;\n"
"  }\n"
"  /* A shadow projected onto two receivers at once (a rug over the floor):\n"
"     each pixel takes it from the nearest one only. */\n"
"  if (tnear.x != 0.0) return float4(i.p.z, 0, 0, 1);\n"
"  if (tnear.y != 0.0 && i.p.z > nearz.Load(int3(int2(i.p.xy), 0)))\n"
"    discard;\n"
"  return o;\n"
"}\n"
"\n"
"/* The zeta copy pass (texture_from_zeta): a depth/stencil buffer read as\n"
"   a colour texture. Each pixel becomes the dword zeta_readback writes to\n"
"   guest memory (Z24 << 8 | stencil), decoded as pb_tex_texel decodes\n"
"   that dword in format zk.x. zk.yz: the buffer's size; past it, 0. */\n"
"Texture2D<float> zd : register(t4); Texture2D<uint2> zst : register(t5);\n"
"cbuffer Z : register(b1) { uint4 zk; };\n"
"float4 zvs(uint id : SV_VertexID) : SV_Position {\n"
"  float2 p = float2((id << 1) & 2, id & 2);\n"
"  return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
"}\n"
"float4 zps(float4 p : SV_Position) : SV_Target {\n"
"  int3 c = int3(p.xy, 0); uint d = 0, a;\n"
"  if ((uint)c.x < zk.y && (uint)c.y < zk.z)\n"
"    d = min((uint)(zd.Load(c) * 16777215.0 + 0.5), 0xFFFFFFu) << 8\n"
"        | (zst.Load(c).y & 0xFF);\n"
"  if (zk.x == 0x41) a = (d << 24) | (d >> 8);\n"
"  else if (zk.x == 0x40) a = (d << 24) | ((d >> 8) & 0xFF) << 16\n"
"                           | ((d >> 16) & 0xFF) << 8 | (d >> 24);\n"
"  else if (zk.x == 0x3F) a = (d & 0xFF00FF00u) | ((d & 0xFF) << 16)\n"
"                           | ((d >> 16) & 0xFF);\n"
"  else if (zk.x == 0x1E) a = d | 0xFF000000u;\n"
"  else a = d;\n"
"  return float4((a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF, a >> 24)\n"
"         / 255.0;\n"
"}\n"
"\n"
"/* The stretch copy (blit_stretch), on zvs: a rectangle of bt sampled\n"
"   bilinearly over the viewport. bk.xy: texture units per target pixel,\n"
"   bk.zw: the rectangle's corner in texture units, bo.xy: the viewport's\n"
"   corner in target pixels. */\n"
"Texture2D bt : register(t6); SamplerState bsm : register(s4);\n"
"cbuffer Bc : register(b2) { float4 bk; float4 bo; };\n"
"float4 bps(float4 p : SV_Position) : SV_Target {\n"
"  return bt.Sample(bsm, (p.xy - bo.xy) * bk.xy + bk.zw);\n"
"}\n";

/* fill_blur's pass (RECOMP_BOOST_FILL, xbox_SetSurfaceBoostBlur), on the
 * zeta pass's vertex shader; its own source, so a change here re-keys no
 * other cached shader (shader_file hashes the source). FillConsts in C. */
static const char s_hlsl_fill[] =
"/* xd.xy: 1 / the source's size, xd.zw: the pass's axis, (1, 0) or (0, 1);\n"
"   xr: the first (xy) and last (zw) texel centre that may be read, UV;\n"
"   xn.x: taps used. Per tap (xw, two a register): offset along the axis\n"
"   in texels, weight. The source's texel (x, y) is the target's pixel. */\n"
"Texture2D bt : register(t6); SamplerState bsm : register(s4);\n"
"cbuffer Xc : register(b2) { float4 xd; float4 xr; float4 xn;\n"
"                            float4 xw[32]; };\n"
"float4 xps(float4 p : SV_Position) : SV_Target {\n"
"  float2 c = p.xy * xd.xy, s = xd.zw * xd.xy;\n"
"  float4 x = float4(0, 0, 0, 0); uint n = (uint)xn.x, j;\n"
"  [loop] for (j = 0; j < n; j++) {\n"
"    float4 e = xw[j >> 1]; float2 ow = (j & 1) ? e.zw : e.xy;\n"
"    x += ow.y * bt.SampleLevel(bsm, clamp(c + s * ow.x, xr.xy, xr.zw), 0);\n"
"  }\n"
"  return x;\n"
"}\n";

/* Vertex programs on the GPU (RECOMP_VSH_GPU, nv2a_vsh_gpu.c): each
 * program's vertex shader is s_hlsl_vsh_head, the fetch and the program
 * (nv2a_vsh_hlsl.c), then this. vs_gpu reads the vertex at SV_VertexID (the
 * batch's own index: the draw is indexed with no base), runs the program and
 * maps its screen-space position to clip space as vs does. The GPU then
 * clips; the two clip distances are clip_triangle's planes, w past NV_CLIP_W
 * and z in front of the viewport's near plane (c[58], c[59] as the Xbox D3D
 * epilogue leaves them), so a triangle loses what the CPU path cut off
 * whether or not the depth clip is on. A vertex that is not finite goes to
 * NaN everywhere, which the rasteriser drops with its triangles, as
 * mark_unclipped drops them. A w of 0 (a corner level with the eye) counts as
 * the least the program's own rcc can have divided by (pb_w_away0): times 0
 * the position was gone and its triangles with it. The position is precise:
 * two programs that compute it the same way must give the same depth (layered
 * passes test LEQUAL against the base pass), so no fusing or reordering. */
static const char s_hlsl_vsh_head[] = NV2A_D3D11_HLSL_COMMON;
/* The vertex both drawing entries hand on (the bytes of s_hlsl_vsh_draw are
 * the disk cache's key: change them and every shader compiles again). */
#define NV2A_D3D11_HLSL_VG \
"struct VG {\n" \
"  float4 p : SV_Position;\n" \
"  nointerpolation float4 cf : COLOR0;\n" \
"  float4 d0 : COLOR1;\n" \
"  float4 d1 : COLOR2;\n" \
"  float fog : FOG;\n" \
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n" \
"  float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n" \
"  float2 cd : SV_ClipDistance0;\n" \
"};\n"
static const char s_hlsl_vsh_draw[] =
NV2A_D3D11_HLSL_VG
"VG vs_gpu(uint id : SV_VertexID) {\n"
"  float4 v[16]; VshOut r; VG o;\n"
"  vsh_inputs(id, v);\n"
"  r = vsh_prog(v);\n"
"  {\n"
"    precise float w = r.pos.w;\n"
"    if (vsh_abs(w) < 5.30654e-20)        /* pb_w_away0 */\n"
"      w = (asuint(w) & 0x80000000u) ? -5.30654e-20 : 5.30654e-20;\n"
"    precise float4 p = float4((r.pos.x * rt.x + rt.z) * w,\n"
"                              (r.pos.y * rt.y + rt.w) * w,\n"
"                              r.pos.z * zsc.x * w, w);\n"
"    o.p = p;\n"
"    o.cd.x = w - 1e-3;\n"
"    o.cd.y = vc[58].z != 0.0 ? (r.pos.z - vc[59].z) / vc[58].z * w : 0.0;\n"
"    if (!all(isfinite(r.pos))) {\n"
"      o.p = asfloat(0x7FC00000u).xxxx; o.cd = asfloat(0x7FC00000u).xx;\n"
"    }\n"
"  }\n"
"  o.cf = r.d0; o.d0 = r.d0; o.d1 = r.d1; o.fog = fog_factor(r.fog.x);\n"
"  o.t0 = r.t0; o.t1 = r.t1; o.t2 = r.t2; o.t3 = r.t3;\n"
"  return o;\n"
"}\n";

/* A POINTS batch on the GPU (RECOMP_GPU_POINTS, nv2a_vsh_gpu_point_shader):
 * pb_point_quad (nv2a_draw_sw.c) in the vertex shader. The index list holds
 * guest index * 6 + k for each point, k = the six corners of its square's
 * two triangles (0 1 2, 0 2 3; corners 0..3 at (0,0) (1,0) (1,1) (0,1)), so
 * the program runs once per corner. Size in guest pixels: zsc.y
 * (SET_POINT_SIZE / 8), or the program's oPts.x when zsc.z bit 0 says point
 * params are on; under 1 (or NaN) is 1, at most 2047. zsc.z bit 1: point
 * sprites, t3 = the corner (x, y, 1, 1). The corners share the centre's
 * depth and w, so the clip distances, the centre's, drop a point whole as
 * pb_point_quad drops it, and a point is never culled (the back end draws
 * it without cull_state). */
static const char s_hlsl_vsh_points[] =
NV2A_D3D11_HLSL_VG
"VG vs_gpu_pts(uint id : SV_VertexID) {\n"
"  float4 v[16]; VshOut r; VG o;\n"
"  uint k = id % 6u, c = k < 3u ? k : (k == 3u ? 0u : k - 2u);\n"
"  uint fl = (uint)zsc.z;\n"
"  float2 cc = float2(c == 1u || c == 2u ? 1.0 : 0.0, c >= 2u ? 1.0 : 0.0);\n"
"  vsh_inputs(id / 6u, v);\n"
"  r = vsh_prog(v);\n"
"  {\n"
"    float s = (fl & 1u) ? r.pts : zsc.y;\n"
"    precise float w = r.pos.w;\n"
"    if (vsh_abs(w) < 5.30654e-20)        /* pb_w_away0 */\n"
"      w = (asuint(w) & 0x80000000u) ? -5.30654e-20 : 5.30654e-20;\n"
"    precise float x, y;\n"
"    if (!(s >= 1.0)) s = 1.0;\n"
"    s = min(s, 2047.0);\n"
"    x = r.pos.x + (cc.x - 0.5) * s;\n"
"    y = r.pos.y + (cc.y - 0.5) * s;\n"
"    o.p = float4((x * rt.x + rt.z) * w, (y * rt.y + rt.w) * w,\n"
"                 r.pos.z * zsc.x * w, w);\n"
"    o.cd.x = w - 1e-3;\n"
"    o.cd.y = vc[58].z != 0.0 ? (r.pos.z - vc[59].z) / vc[58].z * w : 0.0;\n"
"    if (!all(isfinite(r.pos))) {\n"
"      o.p = asfloat(0x7FC00000u).xxxx; o.cd = asfloat(0x7FC00000u).xx;\n"
"    }\n"
"  }\n"
"  o.cf = r.d0; o.d0 = r.d0; o.d1 = r.d1; o.fog = fog_factor(r.fog.x);\n"
"  o.t0 = r.t0; o.t1 = r.t1; o.t2 = r.t2;\n"
"  o.t3 = (fl & 2u) ? float4(cc, 1.0, 1.0) : r.t3;\n"
"  return o;\n"
"}\n";

/* Per-pixel lighting's maths (nv2a_vsh_lit.h has the pattern), for the lit
 * vertex shader (its vertex check) and the lit pixel shader: the program's
 * own formula, step by step as the scan found it, from the captured normal
 * n, blob x / y / height p and factor f, with the title's rows (K_LIT_*,
 * defined ahead of the source) and the program word K_LIT
 * (nv2a_vsh_lit_word). Reads vc[] (cbuffer VshC, b3): the constants the
 * vertex program read. At a vertex, with the program's own normal, it
 * gives the program's colours (the vertex view checks that). */
#define NV2A_D3D11_HLSL_LIT_MATHS \
"#define LIT_LAYOUT (K_LIT & 7u)\n" \
"#define LIT_GROUPS ((K_LIT >> 3) & 7u)\n" \
"#define LIT_FLOOR ((K_LIT >> 6) & 1u)\n" \
"#define LIT_FROW ((K_LIT >> 8) & 255u)\n" \
"#define LIT_FCOMP ((K_LIT >> 16) & 3u)\n" \
"#define LIT_WKIND ((K_LIT >> 18) & 3u)\n" \
"#define LIT_WROW ((K_LIT >> 20) & 255u)\n" \
"#define LIT_WCOMP ((K_LIT >> 28) & 3u)\n" \
"#define LIT_WN (K_LIT >> 30)\n" \
"float lit_abs(float x) { return asfloat(asuint(x) & 0x7FFFFFFFu); }\n" \
"float lit_rcc(float x) {   /* the ILU's rcc, as vsh_rcc */\n" \
"  float r = 1.0 / x, s = r < 0.0 ? -1.0 : 1.0;\n" \
"  if (lit_abs(r) < 5.42101e-20) r = s * 5.42101e-20;\n" \
"  if (lit_abs(r) > 1.884467e19) r = s * 1.884467e19;\n" \
"  return r;\n" \
"}\n" \
"float lit_dph(float3 n, float4 c) { return dot(n, c.xyz) + c.w; }\n" \
"/* The ambient: per channel, two DPH stages over its four rows. */\n" \
"float3 lit_ambient(float3 n) {\n" \
"  float3 a; uint ch;\n" \
"  [unroll] for (ch = 0; ch < 3; ch++) {\n" \
"    uint r = K_LIT_AMB + 4u * ch;\n" \
"    float3 s = float3(lit_dph(n, vc[r]), lit_dph(n, vc[r + 1u]),\n" \
"                      lit_dph(n, vc[r + 2u]));\n" \
"    a[ch] = dot(n, s) + lit_dph(n, vc[r + 3u]);\n" \
"  }\n" \
"  return a;\n" \
"}\n" \
"/* The key light: LIT's y of dot(n, -key). */\n" \
"float lit_key(float3 n) {\n" \
"  float d = dot(n, -vc[K_LIT_KEY].xyz);\n" \
"  return d > 0.0 ? d : 0.0;\n" \
"}\n" \
"/* The blobs: per group, four blobs a row; strength x rcc(distance^2) of\n" \
"   each blob the point is at or above the clip height of. ramp > 0 (per\n" \
"   pixel, soft blobs: xbox_SetBlobSoftness): that step becomes a smooth\n" \
"   one, ramp x sqrt(strength) either side of the clip height. */\n" \
"float lit_blobs(float3 p, float ramp) {\n" \
"  float s = 0.0; uint g;\n" \
"  [unroll] for (g = 0; g < 3; g++) if ((LIT_GROUPS >> g) & 1u) {\n" \
"    uint b = K_LIT_BLOBS + 4u * g;\n" \
"    float4 dx = vc[b] - p.x, dy = vc[b + 1u] - p.y;\n" \
"    float4 d2 = dy * dy + dx * dx;\n" \
"    float4 on = (float4)(p.zzzz >= vc[b + 2u]);\n" \
"    if (ramp > 0.0) {\n" \
"      float4 e = max(ramp * sqrt(abs(vc[b + 3u])), 1e-6);\n" \
"      on = smoothstep(-e, e, p.zzzz - vc[b + 2u]);\n" \
"    }\n" \
"    float4 st = on * vc[b + 3u];\n" \
"    float4 r = float4(lit_rcc(d2.x), lit_rcc(d2.y), lit_rcc(d2.z),\n" \
"                      lit_rcc(d2.w));\n" \
"    s += dot(r, st);\n" \
"  }\n" \
"  return s;\n" \
"}\n" \
"/* The blobs' sum as the shadow it casts. knee > 0 (per pixel): it reaches\n" \
"   full shadow (1) through a rounded corner, knee either side of 1, so\n" \
"   where blobs overlap or a blob's middle starts the shadow darkens\n" \
"   without a band; 0: the program's own sum. */\n" \
"float lit_knee(float s, float k) {\n" \
"  if (k <= 0.0) return s;\n" \
"  float d = s - (1.0 - k);\n" \
"  return d <= 0.0 ? s : d >= 2.0 * k ? 1.0 : s - d * d / (4.0 * k);\n" \
"}\n" \
"/* key x (1 - blobs), floored as the program floors it. */\n" \
"float lit_term(float key, float s) {\n" \
"  float t = key - key * s;\n" \
"  if (LIT_FLOOR) { float lo = vc[LIT_FROW][LIT_FCOMP]; t = t >= lo ? t : lo; }\n" \
"  return t;\n" \
"}\n" \
"/* The colours as the program writes them (layouts A-D); alphas as they\n" \
"   came, but oD1.w when the program writes a blob or normal term there.\n" \
"   ramp, knee: the blobs' softness (0, 0 = the program's own maths). */\n" \
"void lit_colours(float3 n, float3 p, float4 f, float ramp, float knee,\n" \
"                 inout float4 d0, inout float4 d1) {\n" \
"  float3 amb = lit_ambient(n);\n" \
"  float s = lit_knee(lit_blobs(p, ramp), knee);\n" \
"  float3 kc = lit_term(lit_key(n), s) * vc[K_LIT_COLOUR].xyz;\n" \
"  if (LIT_LAYOUT == 1u) { d0.rgb = saturate(amb); d1.rgb = saturate(kc); }\n" \
"  else if (LIT_LAYOUT == 2u) {\n" \
"    d0.rgb = saturate(amb * f.xyz); d1.rgb = saturate(kc);\n" \
"  }\n" \
"  else if (LIT_LAYOUT == 3u) d0.rgb = saturate(kc + amb);\n" \
"  else d0.rgb = saturate(kc + amb * f.xyz);\n" \
"  if (LIT_WKIND == 1u) d1.a = saturate(vc[LIT_WROW][LIT_WCOMP] * (1.0 - s));\n" \
"  else if (LIT_WKIND == 2u) d1.a = saturate(vc[LIT_WROW][LIT_WCOMP] - s);\n" \
"  else if (LIT_WKIND == 3u) d1.a = saturate(vc[LIT_WROW][LIT_WCOMP] - n[LIT_WN]);\n" \
"}\n"

/* A lit program's triangles (per-pixel lighting, nv2a_vsh_lit.c; the third
 * drawing shader kind, nv2a_vsh_gpu_lit_shader): vs_gpu as it is, plus the
 * lighting terms the program's lit translation captured (nv2a_vsh_hlsl_lit:
 * the normal, the blob x / y / height, the ambient's factor), handed on
 * after VG's own fields and before the clip distances, so the pixel shaders
 * that read V still link and ps_lit (s_hlsl_lit) reads them in order. The
 * position path is vs_gpu's to the letter (precise). The vertex view
 * (zsc.w & 15 == 1, xbox_SetLitView) puts the per-pixel maths' colours at
 * the vertex in place of the program's: they must be the same picture. */
static const char s_hlsl_vsh_lit[] =
NV2A_D3D11_HLSL_LIT_MATHS
"struct VGL {\n"
"  float4 p : SV_Position;\n"
"  nointerpolation float4 cf : COLOR0;\n"
"  float4 d0 : COLOR1;\n"
"  float4 d1 : COLOR2;\n"
"  float fog : FOG;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n"
"  float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
"  float4 ln : TEXCOORD4; float4 lp : TEXCOORD5; float4 lf : TEXCOORD6;\n"
"  float2 cd : SV_ClipDistance0;\n"
"};\n"
"VGL vs_gpu_lit(uint id : SV_VertexID) {\n"
"  float4 v[16]; VshOut r; VGL o;\n"
"  vsh_inputs(id, v);\n"
"  r = vsh_prog(v);\n"
"  {\n"
"    precise float w = r.pos.w;\n"
"    if (vsh_abs(w) < 5.30654e-20)        /* pb_w_away0 */\n"
"      w = (asuint(w) & 0x80000000u) ? -5.30654e-20 : 5.30654e-20;\n"
"    precise float4 p = float4((r.pos.x * rt.x + rt.z) * w,\n"
"                              (r.pos.y * rt.y + rt.w) * w,\n"
"                              r.pos.z * zsc.x * w, w);\n"
"    o.p = p;\n"
"    o.cd.x = w - 1e-3;\n"
"    o.cd.y = vc[58].z != 0.0 ? (r.pos.z - vc[59].z) / vc[58].z * w : 0.0;\n"
"    if (!all(isfinite(r.pos))) {\n"
"      o.p = asfloat(0x7FC00000u).xxxx; o.cd = asfloat(0x7FC00000u).xx;\n"
"    }\n"
"  }\n"
"  o.cf = r.d0; o.d0 = r.d0; o.d1 = r.d1; o.fog = fog_factor(r.fog.x);\n"
"  o.t0 = r.t0; o.t1 = r.t1; o.t2 = r.t2; o.t3 = r.t3;\n"
"  o.ln = lit_n; o.lp = lit_p; o.lf = lit_f;\n"
"  if (((uint)zsc.w & 15u) == 1u)\n"
"    lit_colours(lit_n.xyz, lit_p.xyz, lit_f, 0.0, 0.0, o.d0, o.d1);\n"
"  return o;\n"
"}\n";

/* The lit pixel shader's entry, appended after s_hlsl (with or without a
 * setup's K_ literals; ps_spec_source_lit adds K_LIT, the program's
 * nv2a_vsh_lit_word, and the title's rows): ps_lit works the lighting out
 * at the pixel from VGL's terms -- the interpolated normal renormalised, as
 * the program normalises its own -- and hands ps the colours. The vertex
 * program's constants are bound at b3 for it too
 * (nv2a_vsh_gpu_bind_ps_constants). zsc.w (d3d_draw): bits 0-3 the debug
 * view (NV2A_LIT_VIEW_*), bit 4 culling is off, bit 5 the side the title's
 * culling keeps is D3D's front. With culling off the other side (the
 * inside of a sleeve through a stump) keeps the vertex colours.
 *
 * The rim light (xbox_SetRimLight; a host's extra, the program has none):
 * a thin line of the key light at a character's outline when the light
 * comes from behind him. lit_rim: how nearly edge-on the surface is
 * (1 - |n . v|, cubed), times how far the light travels towards the camera
 * (none from the camera's own side), times the side that faces the light
 * (soft: past the terminator it is gone), times (1 - the blob shadows), in
 * the key light's colour. It is added where the program puts its key light
 * (layouts A, B: oD1, which the title also dims by its light map; C, D:
 * oD0), cut at 1 as that is. Only for programs with all three blob groups:
 * those are the skinned characters; props have one or none. Strength 0 (or
 * the eye not known): the program's maths alone, to the bit.
 *
 * The shine (NV_HOST_FX_CHAR_LOOK; a wet character): lit_shine, the key
 * light's highlight round the half-way direction between the light and the
 * eye, none on the side away from the light nor in a blob shadow, in the key
 * light's colour, added where the rim is. For every lit program: the title
 * says which draws (what a wet character holds is wet too). */
static const char s_hlsl_lit[] =
"cbuffer VshC : register(b3) { float4 vc[193]; };\n"
HOSTFX_EYE_HLSL
NV2A_D3D11_HLSL_LIT_MATHS
"#define LIT_CHARACTER (LIT_GROUPS == 7u)\n"
"float lit_edge(float3 n, float3 v) {\n"
"  float e = 1.0 - saturate(lit_abs(dot(n, v)));\n"
"  return e * e * e;\n"
"}\n"
"float3 lit_rim(float3 n, float3 v, float s) {\n"
"  float3 l = vc[K_LIT_KEY].xyz;\n"
"  l /= sqrt(max(dot(l, l), 1e-8));\n"
"  float back = smoothstep(0.0, 0.6, -dot(l, v));\n"
"  float side = saturate(0.35 - dot(n, l));\n"
"  return max(vc[K_LIT_COLOUR].xyz, 0.0)\n"
"         * (lit_edge(n, v) * back * side * saturate(1.0 - s));\n"
"}\n"
"float3 lit_shine(float3 n, float3 v, float k, float s) {\n"
"  float3 l = vc[K_LIT_KEY].xyz;\n"
"  l /= sqrt(max(dot(l, l), 1e-8));\n"
"  float3 h = -(l + v);\n"
"  h /= sqrt(max(dot(h, h), 1e-8));\n"
"  float g = pow(max(saturate(dot(n, h)), 1e-4), k);\n"
"  return max(vc[K_LIT_COLOUR].xyz, 0.0)\n"
"         * (g * saturate(-4.0 * dot(n, l)) * saturate(1.0 - s));\n"
"}\n"
"struct VL {\n"
"  float4 p : SV_Position;\n"
"  nointerpolation float4 cf : COLOR0;\n"
"  float4 d0 : COLOR1;\n"
"  float4 d1 : COLOR2;\n"
"  float fog : FOG;\n"
"  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n"
"  float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
"  float4 ln : TEXCOORD4; float4 lp : TEXCOORD5; float4 lf : TEXCOORD6;\n"
"};\n"
"float4 ps_lit(VL i, bool front : SV_IsFrontFace) : SV_Target {\n"
"  V v;\n"
"  uint m = (uint)zsc.w, view = m & 15u;\n"
"  bool outside = !(m & 16u) || (front == ((m & 32u) != 0u));\n"
"  float ramp = (float)((m >> 8) & 255u) * 0.01;\n"
"  float knee = (float)((m >> 16) & 255u) * 0.01;\n"
"  v.p = i.p; v.cf = i.cf; v.d0 = i.d0; v.d1 = i.d1; v.fog = i.fog;\n"
"  v.t0 = i.t0; v.t1 = i.t1; v.t2 = i.t2; v.t3 = i.t3;\n"
"  if (view == 6u)\n"
"    return outside ? float4(0, 1, 0, 1) : float4(1, 0, 0, 1);\n"
"  if (view != 1u && outside) {\n"
"    float3 n = normalize(i.ln.xyz);\n"
"    if (view == 2u) return float4(lit_key(n).xxx, 1);\n"
"    if (view == 3u) return float4(saturate(lit_ambient(n)), 1);\n"
"    if (view == 4u)\n"
"      return float4(saturate(1.0 - lit_knee(lit_blobs(i.lp.xyz, ramp),\n"
"                                            knee)).xxx, 1);\n"
"    if (view == 5u)\n"
"      return float4(saturate(lit_term(lit_key(n),\n"
"                                      lit_knee(lit_blobs(i.lp.xyz, ramp),\n"
"                                               knee))\n"
"                             * vc[K_LIT_COLOUR].xyz), 1);\n"
"    if (view == 7u) {\n"
"      if (eye_o.y == 0.0) return float4(1, 0, 1, 1);\n"
"      if (!LIT_CHARACTER) return float4(0, 0, 0.35, 1);\n"
"      return float4(lit_edge(n, eye_view(i.p.xy)).xxx, 1);\n"
"    }\n"
"    lit_colours(n, i.lp.xyz, i.lf, ramp, knee, v.d0, v.d1);\n"
"    if (LIT_CHARACTER) {\n"
"      [branch] if (eye_o.x > 0.0) {\n"
"        float3 rim = eye_o.x * lit_rim(n, eye_view(i.p.xy),\n"
"                       lit_knee(lit_blobs(i.lp.xyz, ramp), knee));\n"
"        if (LIT_LAYOUT == 1u || LIT_LAYOUT == 2u)\n"
"          v.d1.rgb = saturate(v.d1.rgb + rim);\n"
"        else v.d0.rgb = saturate(v.d0.rgb + rim);\n"
"      }\n"
"    }\n"
"    [branch] if (eye_o.z > 0.0) {\n"
"      float3 sh = eye_o.z * lit_shine(n, eye_view(i.p.xy), eye_o.w,\n"
"                    lit_knee(lit_blobs(i.lp.xyz, ramp), knee));\n"
"      if (LIT_LAYOUT == 1u || LIT_LAYOUT == 2u)\n"
"        v.d1.rgb = saturate(v.d1.rgb + sh);\n"
"      else v.d0.rgb = saturate(v.d0.rgb + sh);\n"
"    }\n"
"  }\n"
"  return ps(v);\n"
"}\n";

/* Better water's pixel shader entry (NV_HOST_FX_WATER_COPY / _PASS,
 * ps_spec_source_water), appended after s_hlsl with a setup's K_ literals
 * and K_WATER ahead: bits 0-1 the stage that reads the title's copy of the
 * frame through bump-env, bit 4 on. Only water setups get it, so every
 * other shader's text, and its cached file, stays as it was.
 *
 * The title's own shading runs as it is (ps), with the sharp copy of the
 * bed (the back end's, made at the title's copy) bound in place of the
 * title's small blurred one. Then the pixel goes back toward the bed by
 * how thin the water is there: o = lerp(bed, ps, f), f = 1 - exp(-t / L),
 * t the water's thickness along the view ray from the distance twin (wz,
 * made with the copy). Deep water stays the title's; at the bank the bed
 * shows. The bed is the sample ps itself took (same coordinates, same
 * bend), so for a title that mixes lerp(copy, colour, a) this is the
 * colour mix thinned, with the alpha test (inside ps) left as the title's:
 * a pool that test keeps still has every pixel. Where the bent spot is
 * nearer than the surface (something above the water, in the copy) the
 * bed is read unbent. The thickness is measured where the bed is read
 * (the bent spot, else the pixel's own): measured at the pixel's own spot
 * while the bed came from the bent one, anything under the surface (a
 * swimmer's legs, a fish) showed twice, bent in colour and as a clear
 * hole of its own shape unbent (2026-11-28). Receiver passes (tnear.x)
 * return ps's depth as is.
 *
 * K_FLUID (a coloured fluid: sewage, juice, slime, pools; WATER_W_FLUID):
 * clear water's rule with the fluid's own values: o = lerp(bed, look, f),
 * f = max(1 - exp(-t * wf.x), wf.y), the look the title's combiner run
 * over the sharp bed. Deep, the fluid is the title's look, never murkier:
 * a first version went over to an opaque deep colour, which hid what the
 * title shows through the fluid (UBend's pipe a dark blob, the slime seen
 * at a low angle a flat picture; Conker 2026-11-28). wf.y keeps some of
 * the fluid's colour where it is thinnest (a shallow trough of juice). The
 * bed is read unbent where the bent spot is above the fluid; far away
 * (wk.zw) the title's look over the bent copy. K_WDOT: the copy is read
 * through DOT_ST at (the previous stage's dot, its own), which in Conker
 * spans only a corner of it (dots 0..0.03: no picture of the bed). Read
 * as a bent spot, the bed and its distance came from that corner, so the
 * look changed with whatever was there as the camera moved (Conker's
 * prune juice flipped between clear and the title's look, split by hard
 * lines; 2026-11-28). So the stage keeps the title's own copy (the look
 * exactly the title's) and the bed is the back end's copy at t6 (wcol)
 * under the pixel, its distance there. ps itself runs only for what it alone does:
 * an alpha test (mode.z), the receiver passes (tnear). Debug views as
 * clear water's. Clear water's text, as the preprocessor leaves it, is
 * unchanged by this (its shaders keep their cached names).
 *
 * K_FLOW (clear water's ripples, WATER_W_FLOW; the flow block of
 * nv2a_draw_d3d11.c, water_flow.c): two layers of a tiling ripple pattern
 * (t17) drift with the current the mesh's flow map (t16) holds at the
 * swirl's coordinates without the scroll (stage 0's, fb.xy the scroll),
 * two copies each half a cycle apart and faded as they restart. Their
 * slope adds to the swirl's du / dv (less in thin water), and this entry
 * runs the stages after the copy's, the combiners, the alpha test and the
 * receiver passes itself with that bend (ps would take the title's), then
 * clear water's lerp to the bed, a shade by the slope (fe.x: the surface,
 * which shows on deep water too) and sparkles (fd.z). Behind its own
 * #ifdef like the fluids': clear water without ripples keeps its text.
 *
 * K_CAUS (light ripples on the bed, WATER_W_CAUS; hostfx_caustics.h, clear
 * water only): the bed is lit by the net of light at its own place in the
 * world, worked out from the spot that was really read (bent or not) and its
 * distance, before clear water's lerp: so the lines lie on the ground, not on
 * the surface, and fade where the water hides the bed. None at the bank (the
 * first 40 world units of depth bring them in) and far away (wk.zw). Behind
 * its own #ifdef too.
 *
 * K_REFL (reflections, WATER_W_REFL; NV_HOST_FX_REFLECT, clear water only):
 * the entry ps_water_r, ps_water with a second target (ssr_d3d11.c's mask):
 * the surface's slope (the title's swirl, the ripples, the rings), its
 * distance, and how much it reflects: less on a fast current and in the
 * first few units at the bank, none seen from below. Behind its own #ifdef.
 *
 * Every variant first asks w_below: where the eye is below the surface (a
 * free or photo camera under the water while the title still draws as if
 * above it) the title's look is kept (ps), as the copy behind the surface
 * then holds what is above the water, not its bed: thinned by that "depth"
 * the surface's underside became a clear window onto the world above. */
/* NV_HOST_FX_TINT: the setup's own shader, then its blue as another colour.
 * How much of the title's blue a pixel holds is its blue above its red, less
 * towards green and purple; that much of the difference between the two
 * colours is added, so greys and whites stay and a darker or half-blended
 * blue becomes the same shade of the new colour. A blue with more colour in
 * it than the title's has at any shade is another one and stays. Its own piece and entry:
 * the other shaders' source (and cached names) is untouched. */
static const char s_hlsl_tint[] =
"cbuffer Tint : register(b8) { float4 tint_to; float4 tint_base; };\n"
"float4 ps_tint(V i) : SV_Target {\n"
"  float4 o = ps(i);\n"
"  if (tnear.x != 0.0) return o;\n"
"  float3 c = saturate(o.rgb);\n"
"  float d = max(c.b - c.r, 0.0), q = max(d, 0.0001);\n"
"  float a = d * saturate(1.0 - max(c.g - c.b, 0.0) / q)\n"
"              * saturate(1.0 - max(c.r - c.g, 0.0) / q)\n"
"              / max(tint_base.b - tint_base.r, 0.05);\n"
"  float own = max(tint_base.b - tint_base.r, 0.05) / max(tint_base.b, 0.05);\n"
"  a *= saturate(1.0 - (d / max(c.b, 0.0001) - own - 0.06) / 0.12);\n"
"  o.rgb = saturate(c + a * (tint_to.rgb - tint_base.rgb));\n"
"  return o;\n"
"}\n";

/* NV_HOST_FX_NEARCUT: the setup's own shader, nothing of it nearer than
 * near_cut.w (the clip w, as SV_Position hands it over). Tint's buffer: the
 * two are never on together. */
static const char s_hlsl_near[] =
"cbuffer Tint : register(b8) { float4 near_cut; float4 near_unused; };\n"
"float4 ps_near(V i) : SV_Target {\n"
"  if (i.p.w < near_cut.w) discard;\n"
"  return ps(i);\n"
"}\n";

static const char s_hlsl_water[] =
HOSTFX_VIEW_HLSL
"Texture2D<float> wz : register(t5);\n"
"#ifdef K_WDOT\n"
"Texture2D wcol : register(t6); SamplerState wsm : register(s4);\n"
"#endif\n"
"#ifdef K_FLOW\n"
"Texture2D wfm : register(t16); Texture2D wrp : register(t17);\n"
"SamplerState wfl : register(s4); SamplerState wfs : register(s5);\n"
"cbuffer WF : register(b5) {\n"
"  float4 fa;  /* flow map: uv0, uvk (it is read at (uv - uv0) * uvk) */\n"
"  float4 fb;  /* the swirl's scroll u, v; ripple repeats per uv, A, B */\n"
"  float4 fc;  /* phases A, B (0..1); ripple texels moved a phase, A, B */\n"
"  float4 fd;  /* strength A, B; sparkle; 1 / depth for the full bend */\n"
"  float4 fe;  /* shade (lighter / darker on the slopes), 0, 0, 0 */\n"
"};\n"
"#endif\n"
"#ifdef K_RING\n"
"Texture2D wsh : register(t18); SamplerState wrs : register(s6);\n"
"cbuffer WR : register(b6) {\n"
"  float4 ra;  /* world x = dot(ra.xyz, the camera-space point) + ra.w */\n"
"  float4 rb;  /* world z the same */\n"
"  float4 rc;  /* the sheet's corner x, z, 1 / its size (world units), the\n"
"                 blend between its last two steps */\n"
"  float4 rd;  /* bend, shade, sparkle, 1: the level-space checker */\n"
"  float4 re;  /* the sheet's centre x, z; a cell in uv; 1 / two cells */\n"
"  float4 rf;  /* 0 */\n"
"};\n"
"#endif\n"
"cbuffer W : register(b4) {\n"
"  float4 wr;  /* the copy's rectangle on the surface: x0, y0, w, h (host px) */\n"
"  float4 wc;  /* near, far, 1 / m00, 1 / m11 */\n"
"  float4 wk;  /* 1 / L, least f, far fade start, end (distances) */\n"
"  float4 wt;  /* the twins' size in texels w, h; texels per host px; view */\n"
"  float4 wu;  /* the world's up in camera space (0: not known); margin */\n"
"#ifdef K_FLUID\n"
"  float4 wf;  /* fluids: 1 / depth, the least share, 0, 0 */\n"
"#endif\n"
"#ifdef K_CAUS\n"
"  float4 wf0; /* wf's place: never both */\n"
"  float4 wq; float4 wv;  /* cau_light's (wq.w: the debug view) */\n"
"#endif\n"
"};\n"
"#ifdef K_CAUS\n"
HOSTFX_EYE_HLSL
HOSTFX_CAUSTICS_HLSL
"/* What the bed read at px (host px), zb in front of the camera, is lit by\n"
"   more (above 0) or less, under the surface at sp, zs; ff the far fade. */\n"
"float w_caus(float2 px, float zb, float2 sp, float zs, float ff) {\n"
"  if (eye_o.y == 0.0) return 0.0;\n"
"  float3 b = eye_world(px, zb);\n"
"  float d = eye_world(sp, zs).y - b.y;\n"
"  return cau_light(b, d, cau_foot(b, zb), wq, wv) * wq.z\n"
"         * smoothstep(0.0, 40.0, d) * (1.0 - ff);\n"
"}\n"
"#endif\n"
"#ifdef K_REFL\n"
"static float4 W_RF = float4(0, 0, 0, 0);\n"
"#endif\n"
"#define W_CS (K_WATER & 3u)\n"
"float4 w_texel(uint st, float2 c, float4 g) {\n"
"  if (st == 1) return texel(t1, s1, 1, c, g);\n"
"  if (st == 2) return texel(t2, s2, 2, c, g);\n"
"  return texel(t3, s3, 3, c, g);\n"
"}\n"
"float w_dist(float2 tc) {\n"
"  int2 p = clamp(int2(tc), int2(0, 0), int2(wt.xy) - 1);\n"
"  return wz.Load(int3(p, 0));\n"
"}\n"
"/* The eye below the water surface (the view from under water). Seen from\n"
"   below, the copy behind the surface holds what is above the water\n"
"   (farther than the surface: the thickness comes out positive), not the\n"
"   bed, so the title's look is kept there. Below: the pixel's spot more\n"
"   than wu.w above the eye in the world (wu.xyz the world's up in camera\n"
"   space) and the eye more than wu.w under the surface's own plane there\n"
"   (the height alone would take the top of a river rising away from a low\n"
"   camera for its underside). wu.xyz 0: not known, never below. */\n"
"bool w_below(float4 pos) {\n"
"  float zs = hfx_dist(pos.z, wc.x, wc.y);\n"
"  float2 ndc = (pos.xy - wr.xy) / wr.zw * float2(2, -2) + float2(-1, 1);\n"
"  float3 v = float3(ndc * wc.zw * zs, zs);\n"
"  float3 n = cross(ddx(v), ddy(v));\n"
"  if (dot(n, wu.xyz) < 0.0) n = -n;\n"
"  return dot(wu.xyz, wu.xyz) > 0.0 && dot(v, wu.xyz) > wu.w\n"
"         && dot(n, v) > wu.w * length(n);\n"
"}\n"
"/* The title's look where the eye is below the surface; the debug views\n"
"   (share, leak, flow) show those pixels blue. */\n"
"float4 w_under(V i) {\n"
"  float4 o = ps(i);\n"
"  if (tnear.x == 0.0 && wt.w != 0.0) o.rgb = float3(0.1, 0.35, 1.0);\n"
"  return o;\n"
"}\n"
"#ifdef K_RING\n"
"float w_rh(float2 u) {\n"
"  float2 h = wsh.SampleLevel(wrs, u, 0).rg;\n"
"  return lerp(h.g, h.r, rc.w);\n"
"}\n"
"/* The rings at a pixel (host px, its distance zs): the sheet's slope there\n"
"   (world units up per unit across, x and z), faded out at the sheet's\n"
"   edge; wp the pixel's spot in the world. */\n"
"float2 w_ring(float2 px, float zs, out float2 wp) {\n"
"  float2 ndc = (px - wr.xy) / wr.zw * float2(2, -2) + float2(-1, 1);\n"
"  float3 v = float3(ndc * wc.zw * zs, zs);\n"
"  wp = float2(dot(ra.xyz, v) + ra.w, dot(rb.xyz, v) + rb.w);\n"
"  float2 u = (wp - rc.xy) * rc.z;\n"
"  float2 g = float2(w_rh(u + float2(re.z, 0)) - w_rh(u - float2(re.z, 0)),\n"
"                    w_rh(u + float2(0, re.z)) - w_rh(u - float2(0, re.z)))\n"
"             * re.w;\n"
"  float2 e = saturate(min(u, 1.0 - u) * 12.0);\n"
"  return g * (e.x * e.y);\n"
"}\n"
"/* The bend of the bed by the rings' slope g at spot wp, t the water's\n"
"   thickness there: the bed point moves by -g x t (as under a real surface\n"
"   of that slope; t at most 150), turned into the copy's coordinates (0..1\n"
"   over the view) through how wp changes from pixel to pixel. */\n"
"float2 w_ringbend(float2 g, float2 wp, float t) {\n"
"  float2 a = ddx(wp), b = ddy(wp);\n"
"  float det = a.x * b.y - a.y * b.x;\n"
"  float2 o = -g * min(t, 150.0) * rd.x;\n"
"  if (abs(det) < 1e-6) return float2(0, 0);\n"
"  return float2(b.y * o.x - b.x * o.y, a.x * o.y - a.y * o.x) / det\n"
"         / wr.zw;\n"
"}\n"
"/* The surface shaded by the rings: lighter on slopes facing a light high\n"
"   up to one side of the world, darker on the others, sparkles where a\n"
"   crest faces it; fade: how much of it shows (clear water's far fade;\n"
"   not the fog factor, which was about 0 near the camera at DogFish). The\n"
"   debug view: a checker of 100 world units (its yellow squares as bright\n"
"   as the fog factor fog), a red ring 40 units round the sheet's centre\n"
"   (the player), its edge in magenta. */\n"
"float3 w_ringshade(float3 o, float2 g, float2 wp, float fade, float fog) {\n"
"  o *= 1.0 + rd.y * fade * clamp(dot(g, float2(0.8, 0.53)) * 8.0, -1.0, 1.0);\n"
"  if (rd.z > 0.0) {\n"
"    float3 n = normalize(float3(-g * 6.0, 1.0));\n"
"    o += pow(saturate(dot(n, float3(0.36, 0.24, 0.9))), 24.0) * rd.z * fade;\n"
"  }\n"
"  if (rd.w != 0.0) {\n"
"    float2 q = floor(wp / 100.0);\n"
"    bool k = frac((q.x + q.y) * 0.5) > 0.25;\n"
"    float2 u = abs((wp - rc.xy) * rc.z - 0.5);\n"
"    o = lerp(o, k ? float3(1.0, 0.9, 0.2) * fog : float3(0.1, 0.3, 1.0),\n"
"             0.45);\n"
"    o += float3(saturate(g.x * 8.0), saturate(g.y * 8.0), 0.0);\n"
"    if (abs(length(wp - re.xy) - 40.0) < 3.0) o = float3(1, 0, 0);\n"
"    if (max(u.x, u.y) > 0.495 && max(u.x, u.y) < 0.5) o = float3(1, 0, 1);\n"
"  }\n"
"  return o;\n"
"}\n"
"#endif\n"
"#ifdef K_FLUID\n"
"float4 ps_water(V i) : SV_Target {\n"
"  if (w_below(i.p)) return w_under(i);\n"
"  float4 T[4], o = float4(0, 0, 0, 1);\n"
"  bool own = mode.z != 0 || tnear.x != 0.0 || tnear.y != 0.0;\n"
"  if (own) {\n"
"    o = ps(i);\n"
"    if (tnear.x != 0.0) return o;\n"
"  }\n"
"  PIX = i.p.xy;\n"
"  float4 c = W_CS == 1 ? i.t1 : W_CS == 2 ? i.t2 : i.t3;\n"
"  float4 g0 = grad(0, i.t0), g1 = grad(1, i.t1);\n"
"  float4 g2 = grad(2, i.t2), g3 = grad(3, i.t3);\n"
"  float4 gc = grad(W_CS, c);\n"
"  T[0] = T[1] = T[2] = T[3] = float4(0, 0, 0, 1);\n"
"  T[0] = stage_fetch(t0, v0, c0, s0, 0, i.t0, g0, T);\n"
"  T[1] = stage_fetch(t1, v1, c1, s1, 1, i.t1, g1, T);\n"
"  T[2] = stage_fetch(t2, v2, c2, s2, 2, i.t2, g2, T);\n"
"  T[3] = stage_fetch(t3, v3, c3, s3, 3, i.t3, g3, T);\n"
"  float zs = hfx_dist(i.p.z, wc.x, wc.y);\n"
"  float4 lb = combine(i.d0, i.d1, i.fog, T), ld = lb;\n"
"#ifdef K_WDOT\n"
"  bool leak = false;\n"
"  float zb = w_dist((i.p.xy - wr.xy) * wt.z);\n"
"  float4 bed = wcol.SampleLevel(wsm, (i.p.xy - wr.xy) / wr.zw, 0);\n"
"  if (tscale[W_CS].w != 0.0) bed = bed.bgra;\n"
"#else\n"
"  uint ip = (uint)bsc[W_CS].z, im = (uint)bsc[ip].w;\n"
"  float4 p = T[ip];\n"
"  float du = (im & 8) ? SG[ip].b : sign3(p.b);\n"
"  float dv = (im & 4) ? SG[ip].g : sign3(p.g);\n"
"  float2 ub = (c.xy + float2(bmat[W_CS].x * du + bmat[W_CS].z * dv,\n"
"                             bmat[W_CS].y * du + bmat[W_CS].w * dv))\n"
"              * tscale[W_CS].xy;\n"
"  float zu = w_dist(ub * wt.xy);\n"
"  bool leak = zu < zs;\n"
"  float zb = leak ? w_dist((i.p.xy - wr.xy) * wt.z) : zu;\n"
"  float4 bent = T[W_CS], bed = bent;\n"
"  if (leak) {\n"
"    bed = w_texel(W_CS, c.xy, gc);\n"
"    if (((K_PROG >> (W_CS * 5)) & 31) == 7)\n"
"      bed *= p.r * bsc[W_CS].x + bsc[W_CS].y;\n"
"    T[W_CS] = float4(bed.rgb, bent.a);\n"
"    ld = combine(i.d0, i.d1, i.fog, T);\n"
"  }\n"
"#endif\n"
"  float2 ndc = (i.p.xy - wr.xy) / wr.zw * float2(2, -2) + float2(-1, 1);\n"
"  float t = max(zb - zs, 0.0) * length(float3(ndc * wc.zw, 1.0));\n"
"  if (!own) o.a = lb.a;\n"
"  float fa = saturate((zs - wk.z) / max(wk.w - wk.z, 1.0));\n"
"  float f = max(1.0 - exp(-t * wf.x), wf.y);\n"
"  if (wt.w == 1.0) return float4((float3)lerp(f, 1.0, fa), o.a);\n"
"  if (wt.w == 2.0) return float4(leak ? 1.0 : 0.0, f, 0.0, o.a);\n"
"  float3 r = lerp(lerp(bed.rgb, ld.rgb, f), lb.rgb, fa);\n"
"#ifdef K_RING\n"
"  {\n"
"    float2 wp;\n"
"    float2 rg = w_ring(i.p.xy, zs, wp);\n"
"    r = w_ringshade(r, rg, wp, 1.0 - fa, saturate(i.fog));\n"
"  }\n"
"#endif\n"
"  return float4(saturate(r), o.a);\n"
"}\n"
"#elif defined(K_FLOW)\n"
"/* One ripple layer drifting with the current fv (uv a second): two copies\n"
"   half a cycle apart, each faded out as it starts over (flow mapping),\n"
"   their sum kept at one copy's height. */\n"
"float2 w_ripple(float2 u, float2 fv, float n, float ph, float mv,\n"
"                float2 off) {\n"
"  float p1 = frac(ph + 0.5), w = abs(1.0 - 2.0 * ph);\n"
"  float2 a = wrp.Sample(wfs, u * n + off - fv * (ph * mv)).rg;\n"
"  float2 b = wrp.Sample(wfs, u * n + off + float2(0.37, 0.71)\n"
"                             - fv * (p1 * mv)).rg;\n"
"  return (a * (1.0 - w) + b * w) * rsqrt((1.0 - w) * (1.0 - w) + w * w);\n"
"}\n"
"float4 ps_water(V i) : SV_Target {\n"
"  if (w_below(i.p)) return w_under(i);\n"
"  float4 T[4];\n"
"  PIX = i.p.xy;\n"
"  float4 c = W_CS == 1 ? i.t1 : W_CS == 2 ? i.t2 : i.t3;\n"
"  float4 g0 = grad(0, i.t0), g1 = grad(1, i.t1);\n"
"  float4 g2 = grad(2, i.t2), g3 = grad(3, i.t3);\n"
"  float4 gc = grad(W_CS, c);\n"
"  T[0] = T[1] = T[2] = T[3] = float4(0, 0, 0, 1);\n"
"  T[0] = stage_fetch(t0, v0, c0, s0, 0, i.t0, g0, T);\n"
"  if (W_CS > 1) T[1] = stage_fetch(t1, v1, c1, s1, 1, i.t1, g1, T);\n"
"  if (W_CS > 2) T[2] = stage_fetch(t2, v2, c2, s2, 2, i.t2, g2, T);\n"
"  uint m = (K_PROG >> (W_CS * 5)) & 31, ip = (uint)bsc[W_CS].z;\n"
"  uint im = (uint)bsc[ip].w;\n"
"  float4 p = T[ip];\n"
"  float du = (im & 8) ? SG[ip].b : sign3(p.b);\n"
"  float dv = (im & 4) ? SG[ip].g : sign3(p.g);\n"
"  float zs = hfx_dist(i.p.z, wc.x, wc.y);\n"
"  float2 tp = (i.p.xy - wr.xy) * wt.z;\n"
"  float2 ndc = (i.p.xy - wr.xy) / wr.zw * float2(2, -2) + float2(-1, 1);\n"
"  float rl = length(float3(ndc * wc.zw, 1.0));\n"
"  /* The ripples, drifting with the current: the swirl's coordinates\n"
"     without its scroll, the flow map read there. They add to the swirl's\n"
"     own bend, less where the water is thin (a thin layer moves the bed\n"
"     seen through it less). */\n"
"  float2 su = i.t0.xy / (i.t0.w != 0.0 ? i.t0.w : 1.0) - fb.xy;\n"
"  float2 fv = wfm.SampleLevel(wfl, (su - fa.xy) * fa.zw, 0).rg;\n"
"  float2 rip = w_ripple(su, fv, fb.z, fc.x, fc.z, float2(0, 0)) * fd.x;\n"
"  if (fd.y > 0.0)\n"
"    rip += w_ripple(su, fv, fb.w, fc.y, fc.w, float2(0.43, 0.17)) * fd.y;\n"
"  float2 rb = rip * saturate(max(w_dist(tp) - zs, 0.0) * rl * fd.w);\n"
"  du += rb.x;\n"
"  dv += rb.y;\n"
"  float2 bend = float2(bmat[W_CS].x * du + bmat[W_CS].z * dv,\n"
"                       bmat[W_CS].y * du + bmat[W_CS].w * dv);\n"
"#ifdef K_RING\n"
"  float2 wp;\n"
"  float2 rg = w_ring(i.p.xy, zs, wp);\n"
"  bend += w_ringbend(rg, wp, max(w_dist(tp) - zs, 0.0) * rl);\n"
"#endif\n"
"  float2 ub = (c.xy + bend) * tscale[W_CS].xy;\n"
"  float zu = w_dist(ub * wt.xy);\n"
"  bool leak = zu < zs;\n"
"  float zb = leak ? w_dist(tp) : zu;\n"
"  float4 bent = w_texel(W_CS, c.xy + bend, gc);\n"
"  if (m == 7) bent *= p.r * bsc[W_CS].x + bsc[W_CS].y;\n"
"  float4 bed = bent;\n"
"  if (leak) {\n"
"    bed = w_texel(W_CS, c.xy, gc);\n"
"    if (m == 7) bed *= p.r * bsc[W_CS].x + bsc[W_CS].y;\n"
"  }\n"
"  /* The title's look over the bent copy, as ps makes it but with this\n"
"     bend: the copy's stage, the stages after it, the combiners, then its\n"
"     alpha test and the receiver passes. */\n"
"  T[W_CS] = sgn_conv(W_CS, bent);\n"
"  if (W_CS < 2) T[2] = stage_fetch(t2, v2, c2, s2, 2, i.t2, g2, T);\n"
"  if (W_CS < 3) T[3] = stage_fetch(t3, v3, c3, s3, 3, i.t3, g3, T);\n"
"  float4 o = combine(i.d0, i.d1, i.fog, T);\n"
"  if (mode.z) {\n"
"    int va = (int)(o.a * 255.0 + 0.5), ra = (int)mode.w;\n"
"    bool ok = true;\n"
"    switch (mode.z) {\n"
"    case 0x200: ok = false; break;\n"
"    case 0x201: ok = va <  ra; break;\n"
"    case 0x202: ok = va == ra; break;\n"
"    case 0x203: ok = va <= ra; break;\n"
"    case 0x204: ok = va >  ra; break;\n"
"    case 0x205: ok = va != ra; break;\n"
"    case 0x206: ok = va >= ra; break;\n"
"    }\n"
"    if (!ok) discard;\n"
"  }\n"
"  if (tnear.x != 0.0) return float4(i.p.z, 0, 0, 1);\n"
"  if (tnear.y != 0.0 && i.p.z > nearz.Load(int3(int2(i.p.xy), 0)))\n"
"    discard;\n"
"  float t = max(zb - zs, 0.0) * rl;\n"
"#ifdef K_REFL\n"
"  W_RF = float4((float2(du, dv) - rb + rip) * 0.06, zs,\n"
"                (1.0 - 0.3 * smoothstep(0.5, 3.0, length(fv) * 20.0))\n"
"                * smoothstep(0.0, 6.0, max(w_dist(tp) - zs, 0.0) * rl));\n"
"#ifdef K_RING\n"
"  W_RF.xy += rg;\n"
"#endif\n"
"#endif\n"
"  float f = max(1.0 - exp(-t * wk.x), wk.y);\n"
"  float ff = saturate((zs - wk.z) / max(wk.w - wk.z, 1.0));\n"
"  f = lerp(f, 1.0, ff);\n"
"  if (wt.w == 1.0) return float4(f, f, f, o.a);\n"
"  if (wt.w == 2.0) return float4(leak ? 1.0 : 0.0, f, 0.0, o.a);\n"
"  if (wt.w == 3.0)\n"
"    return float4(saturate(0.5 + 0.5 * rip / max(fd.x + fd.y, 0.01)),\n"
"                  saturate(length(fv) * 20.0), o.a);\n"
"#ifdef K_CAUS\n"
"  float ca = w_caus(leak ? i.p.xy : wr.xy + ub * wr.zw, zb, i.p.xy, zs, ff);\n"
"  if (wq.w != 0.0) return float4((float3)saturate(0.3 + ca), o.a);\n"
"  bed.rgb *= max(1.0 + ca, 0.0);\n"
"#endif\n"
"  o.rgb = lerp(bed.rgb, o.rgb, f);\n"
"  /* The surface itself: a little lighter on the slopes that face a light\n"
"     high up to one side, darker on the others (deep water too, where the\n"
"     title's colour hides the bend), and small sparkles where a crest faces\n"
"     it. The ripples' own, so they drift with them; faded far off (clear\n"
"     water's far fade; not by the fog factor, which is about 0 near the\n"
"     camera at Conker's DogFish: they hardly showed there, 2026-11-28). */\n"
"  float2 rs = rip / max(fd.x + fd.y, 0.01);\n"
"  float fade = 1.0 - ff;\n"
"  if (fe.x > 0.0)\n"
"    o.rgb *= 1.0 + fe.x * fade * clamp(dot(rs, float2(0.8, 0.53)), -1.0, 1.0);\n"
"  if (fd.z > 0.0) {\n"
"    float3 n = normalize(float3(-rip * 1.5, 1.0));\n"
"    float s = pow(saturate(dot(n, float3(0.36, 0.24, 0.9))), 24.0);\n"
"    o.rgb += s * fd.z * fade;\n"
"  }\n"
"#ifdef K_RING\n"
"  o.rgb = w_ringshade(o.rgb, rg, wp, fade, saturate(i.fog));\n"
"#endif\n"
"  return float4(saturate(o.rgb), o.a);\n"
"}\n"
"#else\n"
"float4 ps_water(V i) : SV_Target {\n"
"  if (w_below(i.p)) return w_under(i);\n"
"  float4 T[4];\n"
"  float4 c = W_CS == 1 ? i.t1 : W_CS == 2 ? i.t2 : i.t3;\n"
"  float4 g0 = grad(0, i.t0), g1 = grad(1, i.t1), g2 = grad(2, i.t2);\n"
"  float4 gc = grad(W_CS, c);\n"
"  T[0] = T[1] = T[2] = T[3] = float4(0, 0, 0, 1);\n"
"  T[0] = stage_fetch(t0, v0, c0, s0, 0, i.t0, g0, T);\n"
"  if (W_CS > 1) T[1] = stage_fetch(t1, v1, c1, s1, 1, i.t1, g1, T);\n"
"  if (W_CS > 2) T[2] = stage_fetch(t2, v2, c2, s2, 2, i.t2, g2, T);\n"
"  uint m = (K_PROG >> (W_CS * 5)) & 31, ip = (uint)bsc[W_CS].z;\n"
"  uint im = (uint)bsc[ip].w;\n"
"  float4 p = T[ip];\n"
"  float du = (im & 8) ? SG[ip].b : sign3(p.b);\n"
"  float dv = (im & 4) ? SG[ip].g : sign3(p.g);\n"
"  float2 bend = float2(bmat[W_CS].x * du + bmat[W_CS].z * dv,\n"
"                       bmat[W_CS].y * du + bmat[W_CS].w * dv);\n"
"  float zs = hfx_dist(i.p.z, wc.x, wc.y);\n"
"  float2 tp = (i.p.xy - wr.xy) * wt.z;\n"
"  float2 ub = (c.xy + bend) * tscale[W_CS].xy;\n"
"  float zu = w_dist(ub * wt.xy);\n"
"  bool leak = zu < zs;\n"
"  float zb = leak ? w_dist(tp) : zu;\n"
"  float4 bed = w_texel(W_CS, leak ? c.xy : c.xy + bend, gc);\n"
"  if (m == 7) bed *= p.r * bsc[W_CS].x + bsc[W_CS].y;\n"
"  float2 ndc = (i.p.xy - wr.xy) / wr.zw * float2(2, -2) + float2(-1, 1);\n"
"  float t = max(zb - zs, 0.0) * length(float3(ndc * wc.zw, 1.0));\n"
"  float f = max(1.0 - exp(-t * wk.x), wk.y);\n"
"  f = lerp(f, 1.0, saturate((zs - wk.z) / max(wk.w - wk.z, 1.0)));\n"
"#ifdef K_RING\n"
"  float2 wp;\n"
"  float2 rg = w_ring(i.p.xy, zs, wp);\n"
"#endif\n"
"#ifdef K_REFL\n"
"  W_RF = float4(float2(du, dv) * 0.06, zs,\n"
"                smoothstep(0.0, 6.0, max(w_dist(tp) - zs, 0.0)));\n"
"#ifdef K_RING\n"
"  W_RF.xy += rg;\n"
"#endif\n"
"#endif\n"
"  float4 o = ps(i);\n"
"  if (tnear.x != 0.0) return o;\n"
"  if (wt.w == 1.0) return float4(f, f, f, o.a);\n"
"  if (wt.w == 2.0) return float4(leak ? 1.0 : 0.0, f, 0.0, o.a);\n"
"#ifdef K_CAUS\n"
"  float ca = w_caus(leak ? i.p.xy : wr.xy + ub * wr.zw, zb, i.p.xy, zs,\n"
"                    saturate((zs - wk.z) / max(wk.w - wk.z, 1.0)));\n"
"  if (wq.w != 0.0) return float4((float3)saturate(0.3 + ca), o.a);\n"
"  bed.rgb *= max(1.0 + ca, 0.0);\n"
"#endif\n"
"  o.rgb = lerp(bed.rgb, o.rgb, f);\n"
"#ifdef K_RING\n"
"  o.rgb = saturate(w_ringshade(o.rgb, rg, wp,\n"
"      1.0 - saturate((zs - wk.z) / max(wk.w - wk.z, 1.0)), saturate(i.fog)));\n"
"#endif\n"
"  return o;\n"
"}\n"
"#endif\n"
"#ifdef K_REFL\n"
"struct WR2 { float4 c : SV_Target0; float4 m : SV_Target1; };\n"
"WR2 ps_water_r(V i) {\n"
"  WR2 o;\n"
"  o.c = ps_water(i);\n"
"  o.m = W_RF;\n"
"  return o;\n"
"}\n"
"#endif\n";

/* Better water's rings (rip_step): one step of a view's wave sheet (256 x
 * 256 cells, each texel the height now and a step before) into its other
 * texture: the wave equation h' = (2 h - h_before + c2 x (the four
 * neighbours - 4 h)) x damp, read with the sheet's corner moved by sa.xy
 * cells (the content shifted the other way, so rings stay put in the
 * world; outside the old sheet 0), then this step's rings as soft dips,
 * and the border soaking waves up. */
static const char s_hlsl_rsheet[] =
HOSTFX_VIEW_HLSL
"Texture2D<float2> rsh : register(t0);\n"
"cbuffer RS : register(b2) {\n"
"  float4 sa;      /* the corner's move (cells x, z), c2, damp */\n"
"  float4 sb;      /* how many rings in this step */\n"
"  float4 sr[32];  /* each: its cell x, z, 1 / radius^2 (cells), dip */\n"
"};\n"
"float2 rs_at(int2 c) {\n"
"  return all(c >= 0) && all(c < 256) ? rsh.Load(int3(c, 0)) : float2(0, 0);\n"
"}\n"
"float2 rs_ps(float4 pos : SV_Position) : SV_Target {\n"
"  int2 c = int2(pos.xy);\n"
"  int2 s = c + int2(sa.xy);\n"
"  float2 m = rs_at(s);\n"
"  float lap = rs_at(s + int2(1, 0)).r + rs_at(s - int2(1, 0)).r\n"
"            + rs_at(s + int2(0, 1)).r + rs_at(s - int2(0, 1)).r - 4.0 * m.r;\n"
"  float h = (2.0 * m.r - m.g + sa.z * lap) * sa.w;\n"
"  uint n = (uint)sb.x;\n"
"  for (uint j = 0; j < n; j++) {\n"
"    float2 d = float2(c) + 0.5 - sr[j].xy;\n"
"    h -= sr[j].w * exp(-dot(d, d) * sr[j].z);\n"
"  }\n"
"  int e = min(min(c.x, c.y), min(255 - c.x, 255 - c.y));\n"
"  if (e < 16) h *= 0.9 + 0.1 * (float)e / 16.0;\n"
"  return float2(h, m.r);\n"
"}\n";

/* Better water's copy (water_take): the view's rectangle of the colour
 * surface and its depth buffer into the two twins the water shader reads,
 * at full or half size: the colour sampled (at half size the 2 x 2 average,
 * one bilinear tap at their shared corner), the depth as the distance in
 * front of the camera (hfx_dist; at half size the farthest of the 2 x 2,
 * so a bank's edge does not thin the water beside it). One pass in place
 * of two whole-surface copies. sr: the rectangle's x0, y0 (host px), host
 * px per twin texel; sk: 1 / the surface texture's size, near, far. */
static const char s_hlsl_wshrink[] =
HOSTFX_VIEW_HLSL
"Texture2D wsc : register(t0); Texture2D<float> wsz : register(t1);\n"
"SamplerState wss : register(s0);\n"
"cbuffer WS : register(b2) { float4 sr; float4 sk; };\n"
"struct WSO { float4 c : SV_Target0; float z : SV_Target1; };\n"
"WSO ws_ps(float4 pos : SV_Position) {\n"
"  WSO o;\n"
"  float2 src = sr.xy + pos.xy * sr.z;\n"
"  o.c = wsc.SampleLevel(wss, src * sk.xy, 0);\n"
"  if (sr.z > 1.0) {\n"
"    int2 b = int2(floor(src - 0.5));\n"
"    float d = max(max(wsz.Load(int3(b, 0)), wsz.Load(int3(b + int2(1, 0), 0))),\n"
"                  max(wsz.Load(int3(b + int2(0, 1), 0)),\n"
"                      wsz.Load(int3(b + int2(1, 1), 0))));\n"
"    o.z = hfx_dist(d, sk.z, sk.w);\n"
"  } else {\n"
"    o.z = hfx_dist(wsz.Load(int3(int2(src), 0)), sk.z, sk.w);\n"
"  }\n"
"  return o;\n"
"}\n";

#endif
