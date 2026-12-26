/*
 * Light ripples on the ground under water (caustics_d3d11.h; Conker to-do
 * 525): the net of light the waves throw on a pond's bed on a sunny day. The
 * pattern is ours, made by code: nothing of a title's is needed.
 *
 *   the pattern  a tiling 256 x 256 net: the borders between cells round 6 x 6
 *                points set at random (the distance to the second nearest
 *                point minus the nearest's, turned round and sharpened), all
 *                its mip levels
 *   seen from    better water's shader reads it at the world place of the bed
 *   above        under each pixel (nv2a_draw_d3d11_hlsl.h, K_CAUS)
 *   seen under   one full-screen pass here: the frame times 1 + the net where
 *   water        the ground lies below the water line and faces up. The
 *                blend is 2 x source x frame, so the frame needs no copy; half
 *                grey leaves a pixel exactly as it was
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "caustics_d3d11.h"

#if defined(XBOX_D3D11)        /* caustics_d3d11.h brings host_d3d11.h */

#include "hostfx_caustics.h"
#include "hostfx_eye.h"
#include "hostfx_view.h"

#define CELLS 6                         /* points along the tile's side */
#define GAIN  3.0f                      /* at strength 1: ground x (1 + 3 x
                                         * (net - mean)): lines about 3 times
                                         * as bright, between them a third */

static const char s_hlsl[] =
HOSTFX_VIEW_HLSL
HOSTFX_EYE_HLSL
HOSTFX_CAUSTICS_HLSL
"cbuffer C : register(b0) {\n"
"    float4 cq; float4 cv;   /* cau_light's */\n"
"    float4 co;              /* the water line; 1 / the reach */\n"
"};\n"
"Texture2D<float> t_z : register(t0);\n"
"float4 ps_caus(float4 pos : SV_Position) : SV_Target {\n"
"    float d = t_z.Load(int3(int2(pos.xy), 0));\n"
"    float z = hfx_dist(d, eye_p.x, eye_p.y);\n"
"    float3 p = eye_world(pos.xy, z);\n"
"    float3 r = p - float3(eye_x.w, eye_y.w, eye_z.w);\n"
"    float3 n = cross(ddx(p), ddy(p));\n"
"    n /= sqrt(max(dot(n, n), 1e-12));\n"
"    if (dot(n, r) > 0.0) n = -n;\n"
"    float under = co.x - p.y;\n"
"    float x = cau_light(p, under, cau_foot(p, z), cq, cv) * cq.z\n"
"              * smoothstep(0.15, 0.5, n.y) * smoothstep(0.0, 40.0, under)\n"
"              * exp(-sqrt(dot(r, r)) * co.y);\n"
"    if (d >= 1.0 || eye_o.y == 0.0) x = 0.0;\n"
"    return float4((float3)(0.5 + 0.5 * clamp(x, -1.0, 1.0)), 1.0);\n"
"}\n";

static ID3D11Texture2D *s_tex;
static ID3D11ShaderResourceView *s_srv;
static ID3D11SamplerState *s_samp;
static float s_mean;
static int s_tried;

static ID3D11VertexShader *s_vs;
static ID3D11PixelShader *s_ps;
static ID3D11Buffer *s_cb;
static ID3D11RasterizerState *s_rs;
static ID3D11BlendState *s_bs;
static int s_pass_tried;

static uint32_t rnd(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* The net into out (CAUSTICS_TILE squared bytes), and the mean of the darker
 * of two such layers laid across each other: the chance that both are at
 * least v, summed over v. */
static float make_net(uint8_t *out)
{
    const int n = (int)CAUSTICS_TILE;
    float px[CELLS][CELLS], py[CELLS][CELLS], mean = 0.0f;
    uint32_t seed = 0x2545F491u, hist[256];
    int x, y, i, j, v;
    double tail = 0.0;

    for (y = 0; y < CELLS; y++)
        for (x = 0; x < CELLS; x++) {
            px[y][x] = 0.1f + 0.8f * (float)(rnd(&seed) & 0xFFFFu) / 65535.0f;
            py[y][x] = 0.1f + 0.8f * (float)(rnd(&seed) & 0xFFFFu) / 65535.0f;
        }
    memset(hist, 0, sizeof hist);
    for (y = 0; y < n; y++)
        for (x = 0; x < n; x++) {
            const float fx = ((float)x + 0.5f) * CELLS / (float)n;
            const float fy = ((float)y + 0.5f) * CELLS / (float)n;
            const int cx = (int)fx, cy = (int)fy;
            float d1 = 9.0f, d2 = 9.0f, e;
            for (j = -2; j <= 2; j++)
                for (i = -2; i <= 2; i++) {
                    const int gx = (cx + i + CELLS) % CELLS;
                    const int gy = (cy + j + CELLS) % CELLS;
                    const float dx = (float)(cx + i) + px[gy][gx] - fx;
                    const float dy = (float)(cy + j) + py[gy][gx] - fy;
                    const float d = sqrtf(dx * dx + dy * dy);
                    if (d < d1) {
                        d2 = d1;
                        d1 = d;
                    } else if (d < d2) {
                        d2 = d;
                    }
                }
            e = 1.0f - (d2 - d1);
            e = e > 0.0f ? e : 0.0f;
            e = e * e * e * e;
            v = (int)(e * 255.0f + 0.5f);
            v = v > 255 ? 255 : v;
            out[y * n + x] = (uint8_t)v;
            hist[v]++;
        }
    for (v = 255; v >= 1; v--) {
        tail += (double)hist[v] / ((double)n * n);
        mean += (float)(tail * tail / 255.0);
    }
    return mean;
}

int caustics_setup(ID3D11Device *dev)
{
    D3D11_SUBRESOURCE_DATA sd[12];
    D3D11_TEXTURE2D_DESC td;
    D3D11_SAMPLER_DESC smp;
    uint8_t *lv[12];
    uint32_t levels = 0, s, x, y;

    if (s_tried)
        return s_samp != NULL;
    s_tried = 1;
    memset(lv, 0, sizeof lv);
    for (s = CAUSTICS_TILE; s; s >>= 1) {
        lv[levels] = (uint8_t *)malloc((size_t)s * s);
        if (!lv[levels])
            goto out;
        if (!levels) {
            s_mean = make_net(lv[0]);
        } else {                        /* each level the 2 x 2 mean */
            const uint8_t *u = lv[levels - 1];
            const uint32_t p = s * 2;
            for (y = 0; y < s; y++)
                for (x = 0; x < s; x++)
                    lv[levels][y * s + x] = (uint8_t)(
                        (u[2 * y * p + 2 * x] + u[2 * y * p + 2 * x + 1]
                         + u[(2 * y + 1) * p + 2 * x]
                         + u[(2 * y + 1) * p + 2 * x + 1] + 2) / 4);
        }
        sd[levels].pSysMem = lv[levels];
        sd[levels].SysMemPitch = s;
        sd[levels].SysMemSlicePitch = 0;
        levels++;
    }
    memset(&td, 0, sizeof td);
    td.Width = td.Height = CAUSTICS_TILE;
    td.MipLevels = levels;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, sd, &s_tex))
        || FAILED(ID3D11Device_CreateShaderResourceView(dev,
               (ID3D11Resource *)s_tex, NULL, &s_srv)))
        goto out;
    memset(&smp, 0, sizeof smp);
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(dev, &smp, &s_samp)))
        s_samp = NULL;
out:
    for (s = 0; s < 12; s++)
        free(lv[s]);
    fprintf(stderr, "[GPU] d3d11: light ripples under water %s%c",
            s_samp ? "ready" : "failed (none drawn)", 10);
    return s_samp != NULL;
}

/* How far a layer that drifts rate tiles a second has come, 0..1 (worked out
 * in double: the clock runs for hours). */
static float drift(float clock, double rate)
{
    const double a = (double)clock * rate;

    return (float)(a - floor(a));
}

void caustics_values(float clock, float strength, float size, float speed,
                     float out[CAUSTICS_FLOATS])
{
    if (!(clock >= 0.0f))
        clock = 0.0f;
    if (!(speed >= 0.0f))
        speed = 1.0f;
    out[0] = 1.0f / (size >= 10.0f ? size : 240.0f);
    out[1] = s_mean;
    out[2] = GAIN * (strength > 0.0f ? (strength < 1.0f ? strength : 1.0f)
                                     : 0.0f);
    out[3] = 0.0f;
    out[4] = drift(clock, 0.050 * speed);
    out[5] = drift(clock, 0.031 * speed);
    out[6] = drift(clock, -0.043 * speed);
    out[7] = drift(clock, 0.037 * speed);
}

void caustics_bind(ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_PSSetShaderResources(ctx, 23, 1, &s_srv);
    ID3D11DeviceContext_PSSetSamplers(ctx, 7, 1, &s_samp);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(s_hlsl, sizeof s_hlsl - 1, "caustics_d3d11", NULL,
                            NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] caustics: shader %s failed: %s%c", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?",
                10);
        if (code)
            ID3D10Blob_Release(code);
        code = NULL;
    }
    if (err)
        ID3D10Blob_Release(err);
    return code;
}

static int pass_setup(ID3D11Device *dev)
{
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    D3D11_BLEND_DESC bl;
    ID3DBlob *code;
    HRESULT hr;

    if (s_pass_tried)
        return s_ps != NULL;
    s_pass_tried = 1;
    code = compile("hfx_vs", "vs_5_0");
    hr = code ? ID3D11Device_CreateVertexShader(dev,
            ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code),
            NULL, &s_vs) : E_FAIL;
    if (code)
        ID3D10Blob_Release(code);
    if (SUCCEEDED(hr)) {
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 48;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_cb);
    }
    if (SUCCEEDED(hr)) {
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        hr = ID3D11Device_CreateRasterizerState(dev, &rd, &s_rs);
    }
    if (SUCCEEDED(hr)) {                /* 2 x source x frame, RGB only */
        memset(&bl, 0, sizeof bl);
        bl.RenderTarget[0].BlendEnable = TRUE;
        bl.RenderTarget[0].SrcBlend = D3D11_BLEND_DEST_COLOR;
        bl.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
        bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED
                | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        hr = ID3D11Device_CreateBlendState(dev, &bl, &s_bs);
    }
    if (SUCCEEDED(hr)) {                /* last: says all above was made */
        code = compile("ps_caus", "ps_5_0");
        hr = code ? ID3D11Device_CreatePixelShader(dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &s_ps) : E_FAIL;
        if (code)
            ID3D10Blob_Release(code);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] caustics: the pass under water could not be set"
                " up (hr %08lX); not drawn%c", (unsigned long)hr, 10);
        s_ps = NULL;
        return 0;
    }
    return 1;
}

int caustics_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                  ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *depth,
                  UINT x0, UINT y0, UINT w, UINT h, const CausticsParams *p)
{
    static ID3D11ShaderResourceView *const none[1];
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_VIEWPORT vp;
    float k[12];

    if (!rtv || !depth || !w || !h || !(p->reach > 0.0f)
        || !caustics_setup(dev) || !pass_setup(dev))
        return 0;
    memcpy(k, p->q, sizeof p->q);
    k[8] = p->line;
    k[9] = 1.0f / p->reach;
    k[10] = k[11] = 0.0f;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)s_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return 0;
    memcpy(map.pData, k, sizeof k);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)s_cb, 0);

    /* The depth buffer is read, so it is not bound as a target (no DSV). */
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, s_bs, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, s_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &s_cb);
    caustics_bind(ctx);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &depth);
    ID3D11DeviceContext_RSSetState(ctx, s_rs);
    vp.TopLeftX = (float)x0;
    vp.TopLeftY = (float)y0;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    return 1;
}

#else

typedef int caustics_d3d11_none;        /* no D3D11 here: nothing to draw */

#endif
