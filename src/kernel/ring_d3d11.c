/**
 * A ring of light on the ground (ring_d3d11.h; Conker to-do 521, King of the
 * Hill's zone: "A solid glowing ring").
 *
 * No mesh: one pass over the part of the view that can hold it, two things a
 * pixel:
 *
 *   the wall   the pixel's ray cut with the upright cylinder round the
 *              middle: up to two places, the near and the far side, each as
 *              bright as it is low over the ground there (the circle's 64
 *              heights, blended) and hidden where the scene is nearer (its
 *              distance from the depth buffer). So the circle is smooth at
 *              every size, and no edge flickers against the ground
 *   the band   what the pixel shows (its place in the world, from the depth
 *              buffer) lit by how near it is to the circle's line: it lies on
 *              the ground as the ground is, also between the 64 points, and
 *              on the feet of whoever stands on it
 *
 * With straight sides (RingParams.sides) the wall is one upright plane a side
 * and the band goes by the nearest side; all else is the same, "round" being
 * the share of the way along the sides.
 *
 * Laid over the frame, what is behind it dimmed where it is bright: only added,
 * it was nearly gone on sunlit snow (the game doubles that). Never thinner than
 * a pixel far away. The time only moves a slow pulse and a slow drift.
 */
#include "ring_d3d11.h"

#if defined(XBOX_D3D11)        /* ring_d3d11.h brings host_d3d11.h */

#include "hostfx_eye.h"
#include "hostfx_view.h"

static const char s_hlsl[] =
HOSTFX_VIEW_HLSL
HOSTFX_EYE_HLSL
"cbuffer C : register(b0) {\n"
"    float4 at;      /* the middle; the radius */\n"
"    float4 look;    /* the wall's height, strength, pulse, drift */\n"
"    float4 col;     /* .w: how many straight sides, 0 = a circle */\n"
"    float4 gh[16];  /* the ground over the middle at the 64 points */\n"
"    float4 side[16];  /* a side's first corner from the middle (x z), its\n"
"                       * place and its length as shares of the whole way */\n"
"};\n"
"Texture2D<float> t_z : register(t0);\n"
"static const float k_turn = 6.2831853;\n"
"float g_at(uint i) {\n"
"    uint4 w = uint4(0, 1, 2, 3) == (i & 3u);\n"
"    return dot(gh[(i & 63u) >> 2], (float4)w);\n"
"}\n"
/* The ground under the line at the share a of the way round (world height). */
"float ground(float a) {\n"
"    float u = a * 64.0, i = floor(u);\n"
"    return at.y + lerp(g_at((uint)i), g_at((uint)i + 1u), u - i);\n"
"}\n"
/* The circle's share in direction d from the middle. */
"float turn(float2 d) {\n"
"    float a = atan2(d.y, d.x) / k_turn;\n"
"    return a - floor(a);\n"
"}\n"
/* The wall at t (in front of the camera) along ray v from eye e; zs the
 * scene's distance there; a the share of the way round, n the wall's own
 * direction outwards (seen from above, length 1). */
"float wall(float3 e, float3 v, float t, float zs, float a, float2 n) {\n"
"    if (t <= 0.0 || zs + 8.0 + 0.004 * t < t) return 0.0;\n"
"    float3 p = e + v * t;\n"
"    float y = (p.y - ground(a)) / look.x;\n"
"    if (y >= 1.0 || y < -1.0) return 0.0;\n"
"    float up = 1.0 - max(y, 0.0);\n"
"    float hid = saturate(1.0 + (zs - t) / (8.0 + 0.004 * t));\n"
/* Slow light rising in it, the pattern whole round the circle. */
"    float s = 0.5 + 0.5 * sin(k_turn * (a * 9.0 + look.w) + y * 3.0);\n"
"    float r = 0.5 + 0.5 * sin(k_turn * (a * 5.0 - look.w * 2.0) + 1.7);\n"
/* Seen along its side more of it lies behind a pixel: brighter edges. */
"    float2 vh = v.xz / sqrt(max(dot(v.xz, v.xz), 1e-9));\n"
"    float across = abs(dot(vh, n));\n"
"    float edge = min(1.0 / max(across, 0.05), 1.5);\n"
"    float nr = smoothstep(30.0, 160.0, t);\n"
"    return up * up * (0.55 + 0.25 * s + 0.20 * r) * edge * hid * nr;\n"
"}\n"
/* The wall of a circle: the ray against the cylinder, A t^2 + 2 B t + C = 0
 * seen from above. */
"float round_wall(float3 e, float3 v, float2 o, float zs, float px) {\n"
"    float A = max(dot(v.xz, v.xz), 1e-9), B = dot(o, v.xz);\n"
"    float C = dot(o, o) - at.w * at.w, D = B * B - A * C;\n"
"    if (D <= 0.0) return 0.0;\n"
"    float q = sqrt(D), t0 = (-B - q) / A, t1 = (-B + q) / A;\n"
"    float2 d0 = o + v.xz * t0, d1 = o + v.xz * t1;\n"
/* Its left and right edges, soft. */
"    float tm = max(-B / A, 0.0);\n"
"    float miss = at.w - sqrt(max(dot(o + v.xz * tm, o + v.xz * tm), 0));\n"
"    float soft = C > 0.0 ? smoothstep(0.0, max(1.5 * px * tm, 14.0), miss) : 1.0;\n"
"    return (wall(e, v, t0, zs, turn(d0), d0 / at.w)\n"
"            + wall(e, v, t1, zs, turn(d1), d1 / at.w)) * soft;\n"
"}\n"
/* The walls of straight sides: o + t v = c + u s. */
"float side_walls(float3 e, float3 v, float2 o, float zs) {\n"
"    float w = 0.0;\n"
"    uint n = (uint)col.w;\n"
"    [loop] for (uint i = 0u; i < n; i++) {\n"
"        float2 c = side[i].xy, s = side[i + 1u < n ? i + 1u : 0u].xy - c;\n"
"        float2 q = c - o;\n"
"        float den = v.x * s.y - v.z * s.x;\n"
"        if (abs(den) > 1e-6) {\n"
"            float t = (q.x * s.y - q.y * s.x) / den;\n"
"            float u = (q.x * v.z - q.y * v.x) / den;\n"
"            if (u >= 0.0 && u <= 1.0)\n"
"                w += wall(e, v, t, zs, side[i].z + u * side[i].w,\n"
"                          float2(s.y, -s.x) / max(length(s), 1.0));\n"
"        }\n"
"    }\n"
"    return min(w, 2.0);\n"
"}\n"
/* How far r (from the middle) is from the nearest side; a its share there. */
"float side_near(float2 r, out float a) {\n"
"    float best = 1e9;\n"
"    uint n = (uint)col.w;\n"
"    a = 0.0;\n"
"    [loop] for (uint i = 0u; i < n; i++) {\n"
"        float2 c = side[i].xy, s = side[i + 1u < n ? i + 1u : 0u].xy - c;\n"
"        float u = saturate(dot(r - c, s) / max(dot(s, s), 1.0));\n"
"        float d = length(r - c - s * u);\n"
"        if (d < best) {\n"
"            best = d;\n"
"            a = side[i].z + u * side[i].w;\n"
"        }\n"
"    }\n"
"    return best;\n"
"}\n"
"float4 ps_ring(float4 pos : SV_Position) : SV_Target {\n"
"    if (eye_o.y == 0.0) return float4(0, 0, 0, 0);\n"
"    float d = t_z.Load(int3(int2(pos.xy), 0));\n"
"    float zs = d >= 1.0 ? 1e9 : hfx_dist(d, eye_p.x, eye_p.y);\n"
"    float3 e = float3(eye_x.w, eye_y.w, eye_z.w);\n"
"    float3 v = eye_world(pos.xy, 1.0) - e;\n"
"    float2 o = e.xz - at.xz;\n"
"    float px = 2.0 * eye_p.z * eye_r.z;      /* a pixel's width at 1 */\n"
"    float w;\n"
"    [branch] if (col.w > 0.0) w = side_walls(e, v, o, zs);\n"
"    else w = round_wall(e, v, o, zs, px);\n"
/* The band on what the pixel shows. */
"    float b = 0.0, core = 0.0;\n"
"    if (zs < 1e8) {\n"
"        float3 p = e + v * zs;\n"
"        float2 r = p.xz - at.xz;\n"
"        float off, a;\n"
"        [branch] if (col.w > 0.0) off = side_near(r, a);\n"
"        else {\n"
"            off = abs(sqrt(max(dot(r, r), 1e-6)) - at.w);\n"
"            a = turn(r);\n"
"        }\n"
"        float g = abs(p.y - ground(a));\n"
"        float flat_ = max(abs(v.y) / sqrt(dot(v, v)), 0.05);\n"
"        float wide = max(11.0, 0.8 * px * zs / flat_);\n"
"        float on = smoothstep(80.0, 30.0, g);\n"
"        core = exp(-(off * off) / (wide * wide)) * on;\n"
"        b = core + 0.25 * max(exp(-off / 45.0) - 0.05, 0.0) * on;\n"
"    }\n"
"    float s = (0.80 * w + 0.90 * b) * look.y * look.z;\n"
"    float3 c = lerp(col.rgb, float3(1, 1, 1), 0.22 * saturate(core)) * s;\n"
"    return float4(c, saturate(0.85 * s + 0.3 * core * look.y));\n"
"}\n";

static HfxCommon s_c;
static ID3D11PixelShader *s_ps;
static ID3D11BlendState *s_bs;
static int s_tried;

static int setup(ID3D11Device *dev)
{
    if (s_tried)
        return s_ps != NULL;
    s_tried = 1;
    if (!hfx_common(dev, &s_c, s_hlsl, "ring_d3d11", 35u * 16u)
        || !hfx_blend(dev, D3D11_BLEND_INV_SRC_ALPHA, &s_bs)
        || !hfx_ps(dev, s_hlsl, "ring_d3d11", "ps_ring", &s_ps)) {
        fprintf(stderr, "[GPU] ring: could not be set up; not drawn%c", 10);
        s_ps = NULL;
        return 0;
    }
    return 1;
}

/* The part of the eye's rectangle the ring can touch; 0: none of it. */
static int ring_rect(const HfxEye *e, const RingParams *p, D3D11_RECT *sc)
{
    float lo = p->ground[0], hi = p->ground[0];
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    const float r = p->radius + 220.0f;         /* the band's soft edge */
    int i, near_ = 0, ahead = 0;

    for (i = 1; i < RING_POINTS; i++) {
        lo = p->ground[i] < lo ? p->ground[i] : lo;
        hi = p->ground[i] > hi ? p->ground[i] : hi;
    }
    lo -= 90.0f;
    hi += p->height > 90.0f ? p->height : 90.0f;
    for (i = 0; i < 8; i++) {
        const float w[3] = { p->at[0] + (i & 1 ? r : -r),
                             p->at[1] + (i & 2 ? hi : lo),
                             p->at[2] + (i & 4 ? r : -r) };
        float c[3], x, y;
        if (!hfx_to_cam(e, w, 0, c))
            return 0;
        if (c[2] < e->zn) {
            near_ = 1;
            continue;
        }
        ahead = 1;
        x = e->x0 + (c[0] / c[2] * e->m00 * 0.5f + 0.5f) * e->w;
        y = e->y0 + (0.5f - c[1] / c[2] * e->m11 * 0.5f) * e->h;
        x0 = x < x0 ? x : x0;
        y0 = y < y0 ? y : y0;
        x1 = x > x1 ? x : x1;
        y1 = y > y1 ? y : y1;
    }
    if (!ahead)
        return 0;
    if (near_ || x0 < e->x0) x0 = e->x0;
    if (near_ || y0 < e->y0) y0 = e->y0;
    if (near_ || x1 > e->x0 + e->w) x1 = e->x0 + e->w;
    if (near_ || y1 > e->y0 + e->h) y1 = e->y0 + e->h;
    sc->left = (LONG)floorf(x0);
    sc->top = (LONG)floorf(y0);
    sc->right = (LONG)ceilf(x1);
    sc->bottom = (LONG)ceilf(y1);
    return sc->left < sc->right && sc->top < sc->bottom;
}

int ring_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
              ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *depth,
              const HfxEye *eye, const RingParams *p)
{
    float k[140], way = 0.0f;
    D3D11_RECT sc;
    int i;

    if (!rtv || !depth || !(eye->w >= 1.0f && eye->h >= 1.0f)
        || !(p->radius > 1.0f) || !(p->height > 1.0f) || !setup(dev))
        return 0;
    if (!(p->strength > 0.0f) || !ring_rect(eye, p, &sc))
        return 1;
    k[0] = p->at[0];
    k[1] = p->at[1];
    k[2] = p->at[2];
    k[3] = p->radius;
    k[4] = p->height;
    k[5] = p->strength;
    /* The clock runs for hours: worked out in double, sent as a share. */
    k[6] = 0.9f + 0.1f * (float)sin((double)p->time * 2.2);
    k[7] = (float)fmod((double)p->time * 0.12, 1.0);
    k[8] = p->colour[0];
    k[9] = p->colour[1];
    k[10] = p->colour[2];
    k[11] = (float)p->sides;
    memcpy(k + 12, p->ground, sizeof p->ground);
    memset(k + 76, 0, 64u * sizeof k[0]);
    for (i = 0; i < p->sides; i++) {
        const float *c = p->corner[i], *d = p->corner[(i + 1) % p->sides];
        const float x = d[0] - c[0], z = d[1] - c[1];
        k[76 + 4 * i] = c[0];
        k[77 + 4 * i] = c[1];
        k[78 + 4 * i] = way;
        k[79 + 4 * i] = sqrtf(x * x + z * z);
        way += k[79 + 4 * i];
    }
    for (i = 0; i < p->sides && way > 0.0f; i++) {
        k[78 + 4 * i] /= way;
        k[79 + 4 * i] /= way;
    }
    if (!hfx_fill(ctx, &s_c, k, sizeof k))
        return 0;
    hfx_pass(ctx, &s_c, s_ps, rtv, s_bs, &depth, 1, (UINT)eye->x0,
             (UINT)eye->y0, (UINT)eye->w, (UINT)eye->h, &sc);
    return 1;
}

#else

typedef int ring_d3d11_none;            /* no D3D11 here: nothing to draw */

#endif
