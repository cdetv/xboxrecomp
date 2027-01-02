/**
 * Sun shafts (sunshafts_d3d11.h; Conker to-do 528).
 *
 * The sun's place on the screen comes from its direction and the view's eye;
 * it may be off the picture (it usually is, above the top edge): the beams
 * then come in from there. Five draws:
 *
 *   mask    at about half size (at most ~720 lines): where the sky shows (the
 *           depth buffer at its far end; four spots a pixel), brighter sky
 *           counting more, less the farther from the sun's spot (from the
 *           picture's edge on, when the spot is outside)
 *   blur    three times 8 reads towards the spot, each pass 8 times as long
 *           as the one before: as 512 reads along the line. What stands
 *           before the sky leaves its dark streak, the rest is a beam. Each
 *           line ends at the picture's edge
 *   add     at full size, less on the sky itself and on what is close to the
 *           camera (the light hangs in the air between), a little noise against
 *           bands; laid on as light on light (1 - (1 - a)(1 - b)), so nothing
 *           clips to flat white
 *
 * Nothing is read outside the view's rectangle: a split screen's other view
 * gives no beams. Lengths are shares of the picture: the same look at every
 * render size.
 */
#include "sunshafts_d3d11.h"

#if defined(XBOX_D3D11)        /* sunshafts_d3d11.h brings host_d3d11.h */

#include "hostfx_view.h"
#include "nv2a_pb_state.h"

static const char s_hlsl[] =
HOSTFX_VIEW_HLSL
"cbuffer C : register(b0) {\n"
"    float4 rect;  /* the view: x0, y0, w, h (host pixels) */\n"
"    float4 work;  /* working size w, h; frame pixels a working pixel; view */\n"
"    float4 sun;   /* its spot (0..1 over the view), w / h, reach */\n"
"    float4 col;   /* colour; the sky's brightness that counts in full */\n"
"    float4 opt;   /* the blur's length, 1 / the surface's size, how far the\n"
"                     spot is off the picture (heights) */\n"
"    float4 cam;   /* near, far */\n"
"};\n"
"Texture2D<float>  t_z : register(t0);\n"
"Texture2D<float4> t_c : register(t1);\n"
"Texture2D<float>  t_m : register(t2);\n"
"SamplerState s_lin : register(s0);\n"
"float sky(float2 p) {\n"
"    float2 q = clamp(p, rect.xy + 0.5, rect.xy + rect.zw - 0.5);\n"
"    return t_z.Load(int3(int2(q), 0)) >= 1.0 ? 1.0 : 0.0;\n"
"}\n"
"float ps_mask(float4 pos : SV_Position) : SV_Target {\n"
"    float2 p = rect.xy + pos.xy * work.z, h = work.zz * 0.25;\n"
"    float s = sky(p + h) + sky(p - h) + sky(p + h * float2(1, -1))\n"
"              + sky(p + h * float2(-1, 1));\n"
"    float3 c = t_c.SampleLevel(s_lin, p * opt.yz, 0).rgb;\n"
"    float l = dot(c, float3(0.299, 0.587, 0.114));\n"
"    float2 d = (pos.xy / work.xy - sun.xy) * float2(sun.z, 1.0);\n"
"    float r = max(sqrt(dot(d, d)) - opt.w, 0.0) / sun.w;\n"
"    r *= r;\n"
"    return s * 0.25 * lerp(0.75, 1.0, smoothstep(0.3 * col.w, col.w, l))\n"
"           / ((1.0 + r) * sqrt(1.0 + r));\n"
"}\n"
"float ps_blur(float4 pos : SV_Position) : SV_Target {\n"
"    float2 u = pos.xy / work.xy, s = sun.xy - u;\n"
/* Not past the picture's edge: beyond it nothing is known. */
"    float2 e = (step(0.0, s) - u) / (abs(s) < 1e-4 ? 1e-4 : s);\n"
"    s *= saturate(min(1.0, min(abs(e.x), abs(e.y)) / 0.85)) * opt.x / 8.0;\n"
"    float sum = 0.0;\n"
"    [unroll] for (int i = 0; i < 8; i++)\n"
"        sum += t_m.SampleLevel(s_lin, u + s * i, 0);\n"
"    return sum / 8.0;\n"
"}\n"
"float4 ps_add(float4 pos : SV_Position) : SV_Target {\n"
"    float2 u = (pos.xy - rect.xy) / rect.zw;\n"
"    if (work.w > 0.5) {\n"
"        float2 e = abs(pos.xy - rect.xy - sun.xy * rect.zw);\n"
"        float a = rect.w / 40.0;\n"
"        if (max(e.x, e.y) < a && min(e.x, e.y) < 1.0 + rect.w / 700.0)\n"
"            return float4(1, 0, 1, 1);\n"
"    }\n"
"    float v = t_m.SampleLevel(s_lin, u, 0);\n"
"    float n = frac(52.9829189 * frac(dot(pos.xy,\n"
"                                         float2(0.06711056, 0.00583715))));\n"
/* The low end pressed down: beams, not a haze over everything. */
"    v = 1.0 - exp(-4.5 * v * v / (v + 0.22));\n"
"    v *= lerp(1.0, 0.12, sky(pos.xy));\n"
/* The light hangs in the air: little of it before what stands close by (the
 * character one plays keeps his colours). */
"    float z = hfx_dist(t_z.Load(int3(int2(pos.xy), 0)), cam.x, cam.y);\n"
"    v *= lerp(0.35, 1.0, smoothstep(250.0, 1800.0, z));\n"
"    return float4(max(col.rgb * v + (n - 0.5) / 255.0 * (v > 0.0), 0.0), 0);\n"
"}\n";

static HfxCommon s_c;
static ID3D11PixelShader *s_mask_ps, *s_blur_ps, *s_add_ps;
static ID3D11BlendState *s_bs;
static HfxTex s_a, s_b;
static int s_tried;

static int setup(ID3D11Device *dev)
{
    static const char name[] = "sunshafts_d3d11";

    if (s_tried)
        return s_add_ps != NULL;
    s_tried = 1;
    if (!hfx_common(dev, &s_c, s_hlsl, name, 96)
        || !hfx_blend(dev, D3D11_BLEND_INV_SRC_COLOR, &s_bs)
        || !hfx_ps(dev, s_hlsl, name, "ps_mask", &s_mask_ps)
        || !hfx_ps(dev, s_hlsl, name, "ps_blur", &s_blur_ps)
        || !hfx_ps(dev, s_hlsl, name, "ps_add", &s_add_ps)) {
        fprintf(stderr, "[GPU] sun shafts: could not be set up; not drawn%c",
                10);
        s_add_ps = NULL;
        return 0;
    }
    return 1;
}

/* The sun's spot over the view (0..1 inside it) and how strong its beams are
 * for that: all of it in view, none from 1.6 views outside (*out: how far, in
 * heights), and none as it
 * comes round to the side (the camera's angle to it), so nothing jumps. */
static float sun_spot(const HfxEye *e, const float to[3], float spot[2],
                      float *out)
{
    float c[3], len, ox, oy, off, side;

    if (!hfx_to_cam(e, to, 1, c))
        return 0.0f;
    len = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
    if (!(len > 1e-6f) || c[2] <= 0.02f * len)
        return 0.0f;
    spot[0] = c[0] / c[2] * e->m00 * 0.5f + 0.5f;
    spot[1] = 0.5f - c[1] / c[2] * e->m11 * 0.5f;
    ox = spot[0] < 0.0f ? -spot[0] : spot[0] > 1.0f ? spot[0] - 1.0f : 0.0f;
    oy = spot[1] < 0.0f ? -spot[1] : spot[1] > 1.0f ? spot[1] - 1.0f : 0.0f;
    ox *= e->w / e->h;
    *out = sqrtf(ox * ox + oy * oy);
    off = 1.0f - *out / 1.6f;
    side = (c[2] / len - 0.02f) / 0.3f;
    off = off < 0.0f ? 0.0f : off;
    side = side < 0.0f ? 0.0f : side > 1.0f ? 1.0f : side;
    return off * off * (3.0f - 2.0f * off) * side;
}

int sunshafts_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                   ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *srv,
                   ID3D11ShaderResourceView *depth, UINT tw, UINT th,
                   const HfxEye *eye, const SunShaftsParams *p, int *drawn)
{
    const UINT x0 = (UINT)eye->x0, y0 = (UINT)eye->y0;
    const UINT w = (UINT)eye->w, h = (UINT)eye->h;
    const int view = (p->flags & NV_HOST_SHAFTS_VIEW) != 0;
    ID3D11ShaderResourceView *in[3];
    float k[24], spot[2] = { 0.0f, 0.0f }, fade, out = 0.0f;
    UINT scale, ww, wh;
    int i;

    *drawn = 0;
    if (!rtv || !srv || !depth || w < 16 || h < 16 || !tw || !th
        || !setup(dev))
        return 0;
    fade = sun_spot(eye, p->to_sun, spot, &out);
    if (!(fade > 0.004f))
        return 1;
    scale = (h + 719) / 720;
    scale = scale < 2 ? 2 : scale;
    ww = (w + scale - 1) / scale;
    wh = (h + scale - 1) / scale;
    if (!hfx_tex(dev, &s_a, ww, wh, DXGI_FORMAT_R16_FLOAT)
        || !hfx_tex(dev, &s_b, ww, wh, DXGI_FORMAT_R16_FLOAT))
        return 0;
    /* A sun in the picture shines on all around it: its beams are kept lower,
     * or they are a haze; from outside only the beams themselves come in. */
    fade *= 0.45f + 0.30f * (out < 0.5f ? out / 0.5f : 1.0f);
    k[0] = (float)x0;
    k[1] = (float)y0;
    k[2] = (float)w;
    k[3] = (float)h;
    k[4] = (float)ww;
    k[5] = (float)wh;
    k[6] = (float)scale;
    k[7] = view ? 1.0f : 0.0f;
    k[8] = spot[0];
    k[9] = spot[1];
    k[10] = (float)w / (float)h;
    k[11] = 0.55f;
    for (i = 0; i < 3; i++)
        k[12 + i] = p->colour[i] * fade;
    k[15] = p->bright > 0.05f ? p->bright : 0.05f;
    k[17] = 1.0f / (float)tw;
    k[18] = 1.0f / (float)th;
    k[19] = out;
    k[20] = eye->zn;
    k[21] = eye->zf;
    k[22] = k[23] = 0.0f;

    in[0] = depth;
    in[1] = srv;
    in[2] = NULL;
    k[16] = 0.0f;
    if (!hfx_fill(ctx, &s_c, k, sizeof k))
        return 0;
    hfx_pass(ctx, &s_c, s_mask_ps, s_a.rtv, NULL, in, 2, 0, 0, ww, wh, NULL);
    in[0] = in[1] = NULL;
    for (i = 0; i < 3; i++) {
        static const float len[3] = { 0.85f / 64.0f, 0.85f / 8.0f, 0.85f };
        HfxTex *from = i & 1 ? &s_b : &s_a, *to = i & 1 ? &s_a : &s_b;
        k[16] = len[i];
        if (!hfx_fill(ctx, &s_c, k, sizeof k))
            return 0;
        in[2] = from->srv;
        hfx_pass(ctx, &s_c, s_blur_ps, to->rtv, NULL, in, 3, 0, 0, ww, wh,
                 NULL);
    }
    in[0] = depth;
    in[2] = s_b.srv;
    hfx_pass(ctx, &s_c, s_add_ps, rtv, s_bs, in, 3, x0, y0, w, h, NULL);
    *drawn = 1;
    return 1;
}

#else

typedef int sunshafts_d3d11_none;       /* no D3D11 here: nothing to draw */

#endif
