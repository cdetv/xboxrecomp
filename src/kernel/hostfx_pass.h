/**
 * What the host effects of one full-screen shader each share (ring, sun
 * shafts, reflections; *_d3d11.c): their compile, the states every pass
 * sets, a work texture, one pass, and the view's eye on the CPU's side.
 * Static functions, so an effect file is built alone by its test.
 */
#ifndef HOSTFX_PASS_H
#define HOSTFX_PASS_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The view (NV_HOST_FX_EYE) as the shaders' cbuffer Eye has it
 * (hostfx_eye.h): row 0-3, 4-7, 8-11 a camera-space point to world x, y, z;
 * the rectangle in host pixels of its surface. */
typedef struct {
    float row[12];
    float zn, zf;               /* near, far */
    float m00, m11;             /* the projection's x / y scale, above 0 */
    float x0, y0, w, h;
} HfxEye;

/* World to camera space (x right, y up, z the distance in front): a point,
 * or with dir a direction. 0: the rows cannot be turned round. */
static inline int hfx_to_cam(const HfxEye *e, const float v[3], int dir,
                             float out[3])
{
    const float *r = e->row;
    const double a = r[0], b = r[1], c = r[2], d = r[4], f = r[5], g = r[6],
                 h = r[8], i = r[9], j = r[10];
    const double x = v[0] - (dir ? 0.0 : r[3]), y = v[1] - (dir ? 0.0 : r[7]),
                 z = v[2] - (dir ? 0.0 : r[11]);
    const double det = a * (f * j - g * i) - b * (d * j - g * h)
                     + c * (d * i - f * h);

    if (!(fabs(det) > 1e-9))
        return 0;
    out[0] = (float)((x * (f * j - g * i) - b * (y * j - g * z)
                      + c * (y * i - f * z)) / det);
    out[1] = (float)((a * (y * j - g * z) - x * (d * j - g * h)
                      + c * (d * z - y * h)) / det);
    out[2] = (float)((a * (f * z - y * i) - b * (d * z - y * h)
                      + x * (d * i - f * h)) / det);
    return 1;
}

/* What every pass of an effect uses: the full-screen triangle, its
 * constants (b0), the bilinear clamp sampler (s0), no culling with a
 * scissor. Made once. */
typedef struct {
    ID3D11VertexShader *vs;
    ID3D11Buffer *cb;
    ID3D11SamplerState *lin;
    ID3D11RasterizerState *rs;
    int tried, ok;
} HfxCommon;

typedef struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    UINT w, h;
    DXGI_FORMAT fmt;
} HfxTex;

/*FXDEV*/
static inline int hfx_dev(const char *name, char **txt, const char *src, FILETIME *last)
{
    char path[300]; WIN32_FILE_ATTRIBUTE_DATA a; FILE *f; long n;
    if (!getenv("FXDEV")) return 0;
    sprintf(path, "%s/%s.hlsl", getenv("FXDEV"), name);
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) {
        if ((f = fopen(path, "wb"))) { fwrite(src, 1, strlen(src), f); fclose(f); }
        return 0;
    }
    if (!memcmp(last, &a.ftLastWriteTime, sizeof *last)) return 0;
    if (!(f = fopen(path, "rb"))) return 0;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    *txt = (char *)calloc(1, n + 1); fread(*txt, 1, n, f); fclose(f);
    *last = a.ftLastWriteTime;
    return 1;
}
/*FXEND*/
static inline ID3DBlob *hfx_compile(const char *src, const char *name,
                                    const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), name, NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);

    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] %s: shader %s failed: %s%c", name, entry,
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

static inline int hfx_ps(ID3D11Device *dev, const char *src, const char *name,
                         const char *entry, ID3D11PixelShader **ps)
{
    ID3DBlob *code = hfx_compile(src, name, entry, "ps_5_0");
    HRESULT hr;

    *ps = NULL;
    if (!code)
        return 0;
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
                                        ID3D10Blob_GetBufferSize(code), NULL,
                                        ps);
    ID3D10Blob_Release(code);
    if (FAILED(hr))
        *ps = NULL;
    return *ps != NULL;
}

/* src holds HOSTFX_VIEW_HLSL (hfx_vs); cb_bytes: b0's size. */
static inline int hfx_common(ID3D11Device *dev, HfxCommon *c, const char *src,
                             const char *name, UINT cb_bytes)
{
    D3D11_BUFFER_DESC bd;
    D3D11_SAMPLER_DESC sd;
    D3D11_RASTERIZER_DESC rd;
    ID3DBlob *code;

    if (c->tried)
        return c->ok;
    c->tried = 1;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = cb_bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    code = hfx_compile(src, name, "hfx_vs", "vs_5_0");
    c->ok = code
        && SUCCEEDED(ID3D11Device_CreateVertexShader(dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &c->vs))
        && SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &c->cb))
        && SUCCEEDED(ID3D11Device_CreateSamplerState(dev, &sd, &c->lin))
        && SUCCEEDED(ID3D11Device_CreateRasterizerState(dev, &rd, &c->rs));
    if (code)
        ID3D10Blob_Release(code);
    return c->ok;
}

/* A blend state for RGB only (alpha stays the title's): source factor one,
 * the frame times dst. */
static inline int hfx_blend(ID3D11Device *dev, D3D11_BLEND dst,
                            ID3D11BlendState **bs)
{
    D3D11_BLEND_DESC d;

    memset(&d, 0, sizeof d);
    d.RenderTarget[0].BlendEnable = TRUE;
    d.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    d.RenderTarget[0].DestBlend = dst;
    d.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED
            | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    *bs = NULL;
    return SUCCEEDED(ID3D11Device_CreateBlendState(dev, &d, bs));
}

static inline void hfx_tex_free(HfxTex *t)
{
    if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
    if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
    if (t->tex) ID3D11Texture2D_Release(t->tex);
    memset(t, 0, sizeof *t);
}

/* t at w x h in fmt, made again when either changed. */
static inline int hfx_tex(ID3D11Device *dev, HfxTex *t, UINT w, UINT h,
                          DXGI_FORMAT fmt)
{
    D3D11_TEXTURE2D_DESC d;

    if (t->tex && t->w == w && t->h == h && t->fmt == fmt)
        return 1;
    hfx_tex_free(t);
    memset(&d, 0, sizeof d);
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->tex))
        || FAILED(ID3D11Device_CreateShaderResourceView(dev,
                (ID3D11Resource *)t->tex, NULL, &t->srv))
        || FAILED(ID3D11Device_CreateRenderTargetView(dev,
                (ID3D11Resource *)t->tex, NULL, &t->rtv))) {
        hfx_tex_free(t);
        return 0;
    }
    t->w = w;
    t->h = h;
    t->fmt = fmt;
    return 1;
}

static inline int hfx_fill(ID3D11DeviceContext *ctx, HfxCommon *c,
                           const void *k, size_t bytes)
{
    D3D11_MAPPED_SUBRESOURCE map;

    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)c->cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return 0;
    memcpy(map.pData, k, bytes);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)c->cb, 0);
    return 1;
}

/* One pass over x0,y0 w x h of rtv, inside the scissor sc (NULL: all of
 * it), reading the n (at most 4) views srv at t0... Sets every piece of
 * state it uses and leaves no target or view bound. bs NULL: no blending. */
static inline void hfx_pass(ID3D11DeviceContext *ctx, HfxCommon *c,
                            ID3D11PixelShader *ps, ID3D11RenderTargetView *rtv,
                            ID3D11BlendState *bs,
                            ID3D11ShaderResourceView *const *srv, UINT n,
                            UINT x0, UINT y0, UINT w, UINT h,
                            const D3D11_RECT *sc)
{
    static ID3D11ShaderResourceView *const none[4] = { NULL, NULL, NULL, NULL };
    D3D11_VIEWPORT vp;
    D3D11_RECT all;

    all.left = (LONG)x0;
    all.top = (LONG)y0;
    all.right = (LONG)(x0 + w);
    all.bottom = (LONG)(y0 + h);
    vp.TopLeftX = (float)x0;
    vp.TopLeftY = (float)y0;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    /* The target first: what is read now may still be bound as one. The
     * depth buffer is read, so no DSV. */
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, bs, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, c->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &c->cb);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &c->lin);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, n, srv);
    ID3D11DeviceContext_RSSetState(ctx, c->rs);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, sc ? sc : &all);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, n, none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
}

#endif

#endif
