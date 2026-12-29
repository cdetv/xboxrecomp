/**
 * Reflections on calm water (ssr_d3d11.h; Conker to-do 532), in screen space.
 *
 * Run when a view's whole 3D picture is there (characters and their fur are
 * drawn after the water), so whoever stands on the bank is in it. Two draws:
 *
 *   trace   (low: at half size) each water pixel's view ray mirrored at the
 *           surface, bent by the slope the mask holds, and followed over the
 *           picture in 24 (low) or 48 (high) steps, closer together near the
 *           start; where it passes behind something (at most a thickness
 *           behind it, or a post would mirror as a wall) the place is halved in
 *           five times and that pixel's colour taken. A ray that meets
 *           nothing takes the sky where it ends, or the last sky it crossed
 *           (something nearer may stand before its end). The colour comes with
 *           a weight: how much water reflects at that angle (2 % looking
 *           straight down, strong at a flat angle), less towards the
 *           picture's edges, far away and on moving water; 0 where nothing
 *           is found: the water stays as it was
 *   apply   at full size, the mean of the nearest traced pixels (the steps'
 *           noise), laid over the frame by its weight
 *
 * What is off the picture cannot be mirrored: hence the fade at the edges.
 * Something drawn in front of the water (nearer in the depth buffer than the
 * mask's distance) keeps its look, and what the water hides (the bed, seen
 * through it) is never mirrored.
 */
#include "ssr_d3d11.h"

#if defined(XBOX_D3D11)        /* ssr_d3d11.h brings host_d3d11.h */

#include "hostfx_eye.h"
#include "hostfx_view.h"
#include "nv2a_pb_state.h"

#define REACH 9000.0f                   /* how far off water still reflects; a ray is
                                         * followed four times as far (world) */

static const char s_hlsl[] =
HOSTFX_VIEW_HLSL
HOSTFX_EYE_HLSL
"cbuffer C : register(b0) {\n"
"    float4 rect;  /* the view: x0, y0, w, h (host pixels) */\n"
"    float4 work;  /* working size w, h; frame pixels a working pixel; steps */\n"
"    float4 opt;   /* the slopes' gain, the angle's power, reach, views */\n"
"    float4 siz;   /* 1 / the surface's size */\n"
"};\n"
"Texture2D<float>  t_z : register(t0);\n"
"Texture2D<float4> t_c : register(t1);\n"
"Texture2D<float4> t_m : register(t2);\n"
"Texture2D<float4> t_r : register(t3);\n"
"SamplerState s_lin : register(s0);\n"
"float dist_at(float2 p) {\n"
"    float2 q = clamp(p, rect.xy + 0.5, rect.xy + rect.zw - 0.5);\n"
"    float d = t_z.Load(int3(int2(q), 0));\n"
"    return d >= 1.0 ? 1e9 : hfx_dist(d, eye_p.x, eye_p.y);\n"
"}\n"
/* The mask at p, w 0 where something stands in front of the water. */
"float4 mask_at(float2 p) {\n"
"    float4 m = t_m.Load(int3(int2(p), 0));\n"
"    if (dist_at(p) < m.z * 0.985 - 3.0) m.w = 0.0;\n"
"    return m;\n"
"}\n"
"float2 proj(float3 c) {\n"
"    float2 n = c.xy / (eye_p.zw * c.z);\n"
"    return rect.xy + (n * float2(0.5, -0.5) + 0.5) * rect.zw;\n"
"}\n"
"float4 ps_trace(float4 pos : SV_Position) : SV_Target {\n"
"    float2 px = rect.xy + floor(pos.xy) * work.z + floor(work.z * 0.5) + 0.5;\n"
"    px = min(px, rect.xy + rect.zw - 0.5);\n"
"    float4 m = mask_at(px), none = float4(0, 0, 0, 0);\n"
"    if (m.w <= 0.0 || eye_o.y == 0.0) return none;\n"
"    float3 P = eye_ray(px) * m.z;\n"
"    float far_ = saturate((opt.z - m.z) / (0.4 * opt.z));\n"
/* The slopes calm down with distance (else far water is noise). */
"    float2 g = m.xy * opt.x / (1.0 + m.z / 2500.0);\n"
"    float3 up = normalize(eye_y.xyz);\n"
"    float3 N = normalize(eye_y.xyz - g.x * eye_x.xyz - g.y * eye_z.xyz);\n"
"    float3 D = normalize(P), R = reflect(D, N);\n"
"    if (dot(D, up) > -0.002 || far_ <= 0.0) return none;\n"
"    R += up * max(0.01 - dot(R, up), 0.0);\n"
"    float f = 0.02 + 0.98 * pow(saturate(1.0 - dot(-D, N)), opt.y);\n"
"    float T = opt.z * 4.0;\n"
"    if (R.z < 0.0) T = min(T, (P.z - eye_p.x * 1.5) / -R.z);\n"
"    if (T <= 1.0) return none;\n"
"    float3 Q = P + R * T;\n"
"    float2 a = proj(P), d = proj(Q) - a;\n"
"    float len = sqrt(dot(d, d));\n"
"    if (len < 1.0) return none;\n"
/* The line's end: where it leaves the picture. */
"    float2 lo = rect.xy + 0.5, hi = rect.xy + rect.zw - 0.5;\n"
"    float2 e = ((d >= 0.0 ? hi : lo) - a)\n"
"               / (abs(d) < 1e-3 ? (d >= 0.0 ? 1e-3 : -1e-3) : d);\n"
"    float s1 = saturate(min(e.x, e.y));\n"
"    float k0 = 1.0 / P.z, k1 = 1.0 / Q.z;\n"
"    float j = frac(52.9829189 * frac(dot(floor(pos.xy),\n"
"                                         float2(0.06711056, 0.00583715))));\n"
"    float s0 = 0.0, z0 = P.z, hs = -1.0, hz = 0.0, sk = -1.0;\n"
"    [loop] for (float i = 0.0; i < work.w && hs < 0.0; i += 1.0) {\n"
"        float t = (i + 0.3 + 0.7 * j) / work.w;\n"
"        float s = s1 * t * (0.35 + 0.65 * t);\n"
"        float rz = 1.0 / lerp(k0, k1, s), zs = dist_at(a + d * s);\n"
"        float thick = 8.0 + rz * (0.005 + rz * 1.5e-5) + abs(rz - z0);\n"
"        if (rz > zs + 1.0 + 0.002 * rz && rz < zs + thick) hs = s;\n"
"        else { s0 = s; z0 = rz; if (zs > 1e8) sk = s; }\n"
"    }\n"
"    float2 q = a + d * s1;\n"
"    float w = 1.0;\n"
"    if (hs >= 0.0) {\n"
"        [unroll] for (int b = 0; b < 5; b++) {\n"
"            float s = 0.5 * (s0 + hs);\n"
"            if (1.0 / lerp(k0, k1, s) > dist_at(a + d * s)) hs = s;\n"
"            else s0 = s;\n"
"        }\n"
"        q = a + d * hs;\n"
"        hz = dist_at(q);\n"
/* Under the surface (the bed through the water): not what the ray met. A
 * jump over an edge the halving fell into: the ray went on behind that
 * thing, so the last sky it crossed, or without one the thing at half
 * weight (nothing at all there leaves the picture full of holes). */
"        float3 H = eye_ray(q) * hz;\n"
"        float rz = 1.0 / lerp(k0, k1, hs);\n"
"        float ok = saturate(2.0 - abs(rz - hz) / (30.0 + 0.02 * rz));\n"
"        w = 0.5 + 0.5 * ok;\n"
"        if (dot(H - P, up) < -4.0) w = 0.0;\n"
"        if (ok < 0.5 && sk >= 0.0 && R.z > 0.0) { q = a + d * sk; w = 1.0; }\n"
"    } else {\n"
"        if (dist_at(q) < 1e8) q = a + d * sk;\n"
/* No sky, no hit: what stands at the ray's far end, if it is farther. */
"        float ze = dist_at(q);\n"
"        w = R.z <= 0.0 ? 0.0 : ze > 1e8 ? 1.0\n"
"            : 0.7 * saturate(ze / P.z - 1.5);\n"
"    }\n"
"    float2 b = min(q - rect.xy, rect.xy + rect.zw - q) / rect.zw;\n"
"    w *= smoothstep(0.0, 0.10, b.x) * smoothstep(0.0, 0.14, b.y);\n"
"    w *= f * far_ * saturate(m.w);\n"
"    float3 c = t_c.SampleLevel(s_lin, q * siz.xy, 0).rgb;\n"
"    return float4(c * w, w);\n"
"}\n"
"float4 ps_apply(float4 pos : SV_Position) : SV_Target {\n"
"    float4 m = mask_at(pos.xy);\n"
"    if (opt.w == 1.0) return float4((float3)m.w, 1);\n"
"    if (m.w <= 0.0) return float4(0, 0, 0, opt.w == 2.0 ? 1.0 : 0.0);\n"
"    float2 u = (pos.xy - rect.xy) / (work.xy * work.z), o = 0.75 / work.xy;\n"
"    float4 r = t_r.SampleLevel(s_lin, u, 0) * 2.0;\n"
"    r += t_r.SampleLevel(s_lin, u + o, 0);\n"
"    r += t_r.SampleLevel(s_lin, u - o, 0);\n"
"    r += t_r.SampleLevel(s_lin, u + o * float2(1, -1), 0);\n"
"    r += t_r.SampleLevel(s_lin, u + o * float2(-1, 1), 0);\n"
"    r /= 6.0;\n"
"    return opt.w == 2.0 ? float4(r.rgb, 1) : r;\n"
"}\n";

static HfxCommon s_c;
static ID3D11PixelShader *s_trace_ps, *s_apply_ps;
static ID3D11BlendState *s_bs;
static HfxTex s_mask, s_r;
static int s_tried;
static char *s_dev_txt; static FILETIME s_dev_t; /*FXDEV*/
#define SRC (s_dev_txt ? s_dev_txt : s_hlsl)

HfxTex *ssr_mask(ID3D11Device *dev, UINT tw, UINT th)
{
    return tw && th && hfx_tex(dev, &s_mask, tw, th,
                               DXGI_FORMAT_R16G16B16A16_FLOAT)
           ? &s_mask : NULL;
}

static int setup(ID3D11Device *dev)
{
    static const char name[] = "ssr_d3d11";

    if (hfx_dev("ssr", &s_dev_txt, s_hlsl, &s_dev_t)) s_tried = s_c.tried = 0; /*FXDEV*/
    if (s_tried)
        return s_apply_ps != NULL;
    s_tried = 1;
    if (!hfx_common(dev, &s_c, SRC, name, 64)
        || !hfx_blend(dev, D3D11_BLEND_INV_SRC_ALPHA, &s_bs)
        || !hfx_ps(dev, SRC, name, "ps_trace", &s_trace_ps)
        || !hfx_ps(dev, SRC, name, "ps_apply", &s_apply_ps)) {
        fprintf(stderr, "[GPU] reflections: could not be set up; not drawn%c",
                10);
        s_apply_ps = NULL;
        return 0;
    }
    return 1;
}

int ssr_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
             ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *srv,
             ID3D11ShaderResourceView *depth, const HfxEye *eye,
             const SsrParams *p)
{
    const UINT x0 = (UINT)eye->x0, y0 = (UINT)eye->y0;
    const UINT w = (UINT)eye->w, h = (UINT)eye->h;
    const UINT scale = p->quality >= 2 ? 1 : 2;
    const UINT ww = (w + scale - 1) / scale, wh = (h + scale - 1) / scale;
    ID3D11ShaderResourceView *in[4];
    float k[16];

    if (!rtv || !srv || !depth || !s_mask.tex || w < 16 || h < 16
        || !setup(dev)
        || !hfx_tex(dev, &s_r, ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT))
        return 0;
    k[0] = (float)x0;
    k[1] = (float)y0;
    k[2] = (float)w;
    k[3] = (float)h;
    k[4] = (float)ww;
    k[5] = (float)wh;
    k[6] = (float)scale;
    k[7] = p->quality >= 2 ? 48.0f : 24.0f;
    k[8] = p->ripple >= 0.0f ? p->ripple : 1.0f;
    k[9] = 3.0f;
    k[10] = REACH;
    k[11] = p->flags & NV_HOST_REFLECT_MASK ? 1.0f
            : p->flags & NV_HOST_REFLECT_ALONE ? 2.0f : 0.0f;
    k[12] = 1.0f / (float)s_mask.w;
    k[13] = 1.0f / (float)s_mask.h;
    k[14] = k[15] = 0.0f;
    if (!hfx_fill(ctx, &s_c, k, sizeof k))
        return 0;
    in[0] = depth;
    in[1] = srv;
    in[2] = s_mask.srv;
    in[3] = NULL;
    hfx_pass(ctx, &s_c, s_trace_ps, s_r.rtv, NULL, in, 3, 0, 0, ww, wh, NULL);
    in[1] = NULL;
    in[3] = s_r.srv;
    hfx_pass(ctx, &s_c, s_apply_ps, rtv, s_bs, in, 4, x0, y0, w, h, NULL);
    return 1;
}

#else

typedef int ssr_d3d11_none;             /* no D3D11 here: nothing to draw */

#endif
