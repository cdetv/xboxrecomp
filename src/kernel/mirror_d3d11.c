/*
 * The picture mirrored left to right (NV_HOST_FX_MIRROR; mirror_d3d11.h). A game sends the effect where its 3D
 * picture is done and before its HUD: the rectangle is copied and drawn back with x turned round (pixel for
 * pixel: the same size, Load, no filtering), so everything drawn so far is mirrored and what comes after (the HUD,
 * menus) is not. A quick way to show a mirror mode; a game that wants the world itself mirrored (its 2D overlays
 * in the 3D picture placed to match) turns its projection round instead.
 */
#include <stdio.h>
#include <string.h>

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include "mirror_d3d11.h"

static const char s_hlsl[] =
"cbuffer C : register(b0) { float4 rect; };   /* x0, y0, w, h (host pixels) */\n"
"Texture2D<float4> t_src : register(t0);\n"
"struct V { float4 pos : SV_Position; };\n"
"V vs(uint id : SV_VertexID) {\n"
"    V o; float2 t = float2((id << 1) & 2, id & 2);\n"
"    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);\n"
"    return o;\n"
"}\n"
"float4 ps(V i) : SV_Target {\n"
"    int2 px = int2(i.pos.xy) - int2(rect.xy);\n"
"    return t_src.Load(int3(int(rect.z) - 1 - px.x, px.y, 0));\n"
"}\n";

static ID3D11VertexShader *s_vs;
static ID3D11PixelShader *s_ps;
static ID3D11Buffer *s_cb;
static ID3D11RasterizerState *s_rs;
static ID3D11Texture2D *s_src;
static ID3D11ShaderResourceView *s_srv;
static UINT s_w, s_h;
static DXGI_FORMAT s_fmt;
static int s_failed;

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(s_hlsl, sizeof s_hlsl - 1, "mirror_d3d11", NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] mirror: shader %s failed: %s%c", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?", 10);
        if (code)
            ID3D10Blob_Release(code);
        code = NULL;
    }
    if (err)
        ID3D10Blob_Release(err);
    return code;
}

static int setup(ID3D11Device *dev)
{
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    ID3DBlob *code;
    HRESULT hr;

    if (s_ps)
        return 1;
    if (s_failed)
        return 0;
    code = compile("vs", "vs_5_0");
    hr = code ? ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(code),
                                                ID3D10Blob_GetBufferSize(code), NULL, &s_vs) : E_FAIL;
    if (code)
        ID3D10Blob_Release(code);
    if (SUCCEEDED(hr)) {
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 16;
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
        rd.ScissorEnable = TRUE;
        hr = ID3D11Device_CreateRasterizerState(dev, &rd, &s_rs);
    }
    if (SUCCEEDED(hr)) {                /* last: its presence says everything above was made */
        code = compile("ps", "ps_5_0");
        hr = code ? ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
                                                   ID3D10Blob_GetBufferSize(code), NULL, &s_ps) : E_FAIL;
        if (code)
            ID3D10Blob_Release(code);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] mirror: could not be set up (hr %08lX); the picture is not mirrored%c",
                (unsigned long)hr, 10);
        s_failed = 1;
        return 0;
    }
    return 1;
}

/* The copy at w x h in the surface's own format (CopySubresourceRegion needs it), made again when either changed. */
static int src_need(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt)
{
    D3D11_TEXTURE2D_DESC d;

    if (s_src && s_w == w && s_h == h && s_fmt == fmt)
        return 1;
    if (s_srv)
        ID3D11ShaderResourceView_Release(s_srv);
    if (s_src)
        ID3D11Texture2D_Release(s_src);
    s_srv = NULL;
    s_src = NULL;
    memset(&d, 0, sizeof d);
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &s_src))
        || FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)s_src, NULL, &s_srv))) {
        if (s_src)
            ID3D11Texture2D_Release(s_src);
        s_src = NULL;
        return 0;
    }
    s_w = w;
    s_h = h;
    s_fmt = fmt;
    return 1;
}

int mirror_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                ID3D11RenderTargetView *rtv, UINT x0, UINT y0, UINT w, UINT h)
{
    static ID3D11ShaderResourceView *const none[1];
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    D3D11_BOX box;
    float k[4];
    static int said;

    if (!tex || !rtv || !w || !h || !setup(dev))
        return 0;
    ID3D11Texture2D_GetDesc(tex, &td);
    if (x0 + w > td.Width || y0 + h > td.Height || !src_need(dev, w, h, td.Format)) {
        if (!said++)
            fprintf(stderr, "[GPU] mirror: no copy for %ux%u at %u,%u of %ux%u; not mirrored%c", w, h, x0, y0,
                    td.Width, td.Height, 10);
        return 0;
    }
    k[0] = (float)x0;
    k[1] = (float)y0;
    k[2] = (float)w;
    k[3] = (float)h;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return 0;
    memcpy(map.pData, k, sizeof k);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)s_cb, 0);

    box.left = x0;
    box.top = y0;
    box.right = x0 + w;
    box.bottom = y0 + h;
    box.front = 0;
    box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)s_src, 0, 0, 0, 0, (ID3D11Resource *)tex,
                                              0, &box);

    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, s_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &s_srv);
    ID3D11DeviceContext_RSSetState(ctx, s_rs);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    vp.TopLeftX = (float)x0;
    vp.TopLeftY = (float)y0;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = (LONG)x0;
    sc.top = (LONG)y0;
    sc.right = (LONG)(x0 + w);
    sc.bottom = (LONG)(y0 + h);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    return 1;
}

#endif
