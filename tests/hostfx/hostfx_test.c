/**
 * The zone ring, the sun shafts and the water reflections (ring_d3d11.c,
 * sunshafts_d3d11.c, ssr_d3d11.c) on WARP over a made-up scene: hills, a pond,
 * trees, a mill and a red figure, traced on the CPU into a colour picture, a
 * depth buffer and the water's mask. The view sits inside a bigger surface
 * whose rest is magenta, as a split screen's.
 *
 *   ring         pixels on its line are lit; one whose place on it a wall
 *                hides is not; strength 0 or a ring behind the camera changes
 *                nothing; with straight sides (an L) its line is lit and the
 *                ground inside, away from the sides, is not
 *   shafts       a view without sky, and a sun behind the camera, change
 *                nothing; a sun in the sky makes no pixel darker
 *   reflections  an empty mask changes nothing; every water pixel whose
 *                mirrored ray (traced on the CPU) ends on the red figure or
 *                a tree gets redder / greener, within a share of misses; no
 *                pixel that is not water changes
 *   always       alpha and everything outside the view untouched
 *
 *   hostfx-test [--hw] [--dump <dir>] [--times]
 *      --hw     the real GPU instead of WARP
 *      --dump   each picture as a BMP
 *      --times  only: GPU milliseconds at 1080, 1440 and 2160 lines (with --hw)
 */
#define COBJMACROS
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d11.h>

#include "hostfx_eye.h"
#include "nv2a_pb_state.h"
#include "ring_d3d11.h"
#include "ssr_d3d11.h"
#include "sunshafts_d3d11.h"

#define ZN 10.0
#define ZF 150000.0
#define ALPHA 77

static ID3D11Device *s_dev;
static ID3D11DeviceContext *s_ctx;
static const char *s_dump;
static int s_fail;
static int s_block = 1;                 /* --times: traced once per block of pixels */

typedef struct { double x, y, z; } V3;
static V3 v3(double x, double y, double z) { V3 r = { x, y, z }; return r; }
static V3 add(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3 mul(V3 a, double s) { return v3(a.x * s, a.y * s, a.z * s); }
static double dot3(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross3(V3 a, V3 b)
{
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
              a.x * b.y - a.y * b.x);
}
static V3 norm(V3 a) { return mul(a, 1.0 / sqrt(dot3(a, a))); }
static double sstep(double a, double b, double x)
{
    x = (x - a) / (b - a);
    x = x < 0 ? 0 : x > 1 ? 1 : x;
    return x * x * (3 - 2 * x);
}

/* ---- the scene ---------------------------------------------------------- */

static double hill(double x, double z)
{
    const double r = sqrt(x * x + z * z);
    return 70 + 28 * sin(x / 350) + 22 * cos(z / 280 + 1)
           + 260 * sstep(1800, 5200, r) - 260 * sstep(1250, 500, r);
}

static const struct { double x, z, h, r; } s_tree[] = {
    { -900, 1500, 420, 210 }, { -350, 1900, 520, 260 }, { 650, 1750, 460, 230 },
    { 1300, 1200, 380, 190 }, { -1500, 700, 420, 200 }, { 1700, -200, 400, 190 },
    { -1700, -500, 380, 170 }, { 200, 2900, 600, 300 }, { -1300, 2700, 600, 280 },
    { 1900, 2500, 640, 320 },
};
static const V3 s_figure = { 260, 95, 1210 };       /* the red one, radius 60 / 95 */
enum { H_SKY, H_GROUND, H_TREE, H_MILL, H_FIGURE };

/* Nearest hit of a ray (d not of length 1: t in its own units); 0 = sky. */
static int trace(V3 o, V3 d, double tmax, double *tout, V3 *col)
{
    double best = tmax, t, dt, last;
    int what = H_SKY, i;
    V3 n = v3(0, 1, 0), c = v3(0, 0, 0);
    const V3 sun = norm(v3(-0.39, 0.55, 0.60));

    for (i = 0; i < (int)(sizeof s_tree / sizeof s_tree[0]); i++) {
        const double base = hill(s_tree[i].x, s_tree[i].z);
        const V3 m = v3(s_tree[i].x, base + s_tree[i].h, s_tree[i].z);
        V3 q = add(o, mul(m, -1));
        double A = dot3(d, d), B = dot3(q, d), C = dot3(q, q) - s_tree[i].r * s_tree[i].r;
        double D = B * B - A * C;
        if (D > 0 && (t = (-B - sqrt(D)) / A) > 0.01 && t < best) {
            V3 p = add(o, mul(d, t));
            best = t; what = H_TREE;
            n = norm(add(p, mul(m, -1)));
            c = ((int)floor(p.x / 40) + (int)floor(p.y / 40) + (int)floor(p.z / 40)) & 1
                ? v3(0.16, 0.42, 0.12) : v3(0.22, 0.52, 0.16);
        }
        A = d.x * d.x + d.z * d.z; B = q.x * d.x + q.z * d.z;
        C = q.x * q.x + q.z * q.z - 28.0 * 28.0;
        D = B * B - A * C;
        if (A > 1e-12 && D > 0 && (t = (-B - sqrt(D)) / A) > 0.01 && t < best) {
            V3 p = add(o, mul(d, t));
            if (p.y > base - 40 && p.y < m.y) {
                best = t; what = H_TREE;
                n = norm(v3(p.x - m.x, 0, p.z - m.z));
                c = v3(0.35, 0.24, 0.14);
            }
        }
    }
    {   /* the mill: a tower and four sails in the plane z = -2300 .. */
        const V3 b0 = { -950, 0, 2300 }, b1 = { -650, 900, 2600 };
        const double lo[3] = { b0.x, b0.y, b0.z }, hi[3] = { b1.x, b1.y, b1.z };
        const double oo[3] = { o.x, o.y, o.z }, dd[3] = { d.x, d.y, d.z };
        double t0 = 0.01, t1 = best;
        int k, ax = 2;
        for (k = 0; k < 3 && t0 < t1; k++) {
            double a = (lo[k] - oo[k]) / (fabs(dd[k]) < 1e-12 ? 1e-12 : dd[k]);
            double b = (hi[k] - oo[k]) / (fabs(dd[k]) < 1e-12 ? 1e-12 : dd[k]);
            if (a > b) { double s = a; a = b; b = s; }
            if (a > t0) { t0 = a; ax = k; }
            if (b < t1) t1 = b;
        }
        if (t0 < t1 && t0 > 0.011) {
            V3 p = add(o, mul(d, t0));
            best = t0; what = H_MILL;
            n = ax == 0 ? v3(d.x > 0 ? -1 : 1, 0, 0) : ax == 1 ? v3(0, 1, 0)
                                                    : v3(0, 0, d.z > 0 ? -1 : 1);
            c = (int)floor(p.y / 90) & 1 ? v3(0.72, 0.62, 0.48) : v3(0.62, 0.50, 0.40);
        }
        if (fabs(d.z) > 1e-9 && (t = (2260 - o.z) / d.z) > 0.01 && t < best) {
            V3 p = add(o, mul(d, t));
            const double u = p.x + 800, v = p.y - 820, ca = cos(0.5), sa = sin(0.5);
            const double a = fabs(u * ca + v * sa), b = fabs(v * ca - u * sa);
            if ((a < 40 && b < 620) || (b < 40 && a < 620)) {
                best = t; what = H_MILL;
                n = v3(0, 0, d.z > 0 ? -1 : 1);
                c = v3(0.45, 0.33, 0.22);
            }
        }
    }
    {   /* the figure */
        V3 q = v3((o.x - s_figure.x) / 60, (o.y - hill(s_figure.x, s_figure.z) - 80) / 95,
                  (o.z - s_figure.z) / 60);
        V3 e = v3(d.x / 60, d.y / 95, d.z / 60);
        double A = dot3(e, e), B = dot3(q, e), C = dot3(q, q) - 1, D = B * B - A * C;
        if (D > 0 && (t = (-B - sqrt(D)) / A) > 0.01 && t < best) {
            best = t; what = H_FIGURE;
            n = norm(add(q, mul(e, t)));
            c = v3(0.85, 0.10, 0.08);
        }
    }
    last = 0;
    for (t = 0, dt = 4; t < best; t += dt, dt = dt * 1.02 > 60 ? 60 : dt * 1.02) {
        V3 p = add(o, mul(d, t));
        if (p.y > 400 && d.y >= 0)
            break;                      /* over every hill, going up */
        if (p.y < hill(p.x, p.z)) {
            double a = last, b = t;
            int k;
            for (k = 0; k < 24; k++) {
                const double m = 0.5 * (a + b);
                p = add(o, mul(d, m));
                if (p.y < hill(p.x, p.z)) b = m; else a = m;
            }
            best = b; what = H_GROUND;
            p = add(o, mul(d, b));
            n = norm(v3(hill(p.x - 2, p.z) - hill(p.x + 2, p.z), 4,
                        hill(p.x, p.z - 2) - hill(p.x, p.z + 2)));
            c = p.y < 4 ? v3(0.62, 0.55, 0.38)
                : ((int)floor(p.x / 60) + (int)floor(p.z / 60)) & 1
                  ? v3(0.33, 0.48, 0.20) : v3(0.38, 0.55, 0.24);
            break;
        }
        last = t;
    }
    if (what == H_SKY) {
        const V3 e = norm(d);
        const double cl = sstep(0.1, 0.9, 0.5 + 0.5 * sin(e.x * 7 + e.y * 9) * cos(e.z * 5 - e.y * 13));
        const double up = e.y < 0 ? 0 : e.y;
        *col = v3(0.62 - 0.35 * up + 0.3 * cl, 0.78 - 0.25 * up + 0.18 * cl, 0.95 + 0.05 * cl);
    } else {
        const double l = 0.45 + 0.55 * (dot3(n, sun) > 0 ? dot3(n, sun) : 0);
        *col = mul(c, l);
    }
    *tout = best;
    return what;
}

/* ---- the view ----------------------------------------------------------- */

typedef struct {
    int tw, th, x0, y0, w, h;           /* the surface, the view on it */
    V3 eye, r, u, f;                    /* right, up, forward */
    double m00, m11;
    HfxEye e;
    uint8_t *col, *out;                 /* BGRA, tw x th */
    float *z, *mask;                    /* depth values; RGBA */
    uint8_t *what;                      /* H_*, + 0x80 water */
    ID3D11Texture2D *ct, *zt, *mt, *rb;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv, *zsrv;
} View;

static V3 ray(const View *v, double px, double py)      /* z = 1 */
{
    const double nx = (px - v->x0) / v->w * 2 - 1, ny = 1 - (py - v->y0) / v->h * 2;
    return add(add(mul(v->r, nx / v->m00), mul(v->u, ny / v->m11)), v->f);
}

static ID3D11Texture2D *tex(int w, int h, DXGI_FORMAT f, UINT bind, const void *d, UINT pitch,
                            D3D11_USAGE use, UINT cpu)
{
    D3D11_TEXTURE2D_DESC t;
    D3D11_SUBRESOURCE_DATA s;
    ID3D11Texture2D *r = NULL;
    memset(&t, 0, sizeof t);
    t.Width = (UINT)w; t.Height = (UINT)h; t.MipLevels = t.ArraySize = 1;
    t.Format = f; t.SampleDesc.Count = 1; t.Usage = use; t.BindFlags = bind; t.CPUAccessFlags = cpu;
    s.pSysMem = d; s.SysMemPitch = pitch; s.SysMemSlicePitch = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &t, d ? &s : NULL, &r))) {
        printf("texture failed\n");
        exit(2);
    }
    return r;
}

/* The ripples of the made-up water: slopes along x and z. */
static void ripple(double x, double z, double k, float *sx, float *sz)
{
    *sx = (float)(k * (sin(x / 9 + z / 23) + 0.7 * sin(z / 13 - x / 31)));
    *sz = (float)(k * (cos(z / 7 - x / 29) + 0.7 * cos(x / 17 + z / 11)));
}

static View *view_make(int tw, int th, int x0, int y0, int w, int h, V3 eye, V3 at, double fov_y,
                       double rip, int water)
{
    View *v = (View *)calloc(1, sizeof *v);
    int x, y;
    v->tw = tw; v->th = th; v->x0 = x0; v->y0 = y0; v->w = w; v->h = h;
    v->eye = eye;
    v->f = norm(add(at, mul(eye, -1)));
    v->r = norm(cross3(v3(0, 1, 0), v->f));
    v->u = cross3(v->f, v->r);
    v->m11 = 1 / tan(fov_y * 3.14159265358979 / 360);
    v->m00 = v->m11 * h / w;
    v->col = (uint8_t *)malloc((size_t)tw * th * 4);
    v->out = (uint8_t *)malloc((size_t)tw * th * 4);
    v->z = (float *)malloc((size_t)tw * th * 4);
    v->mask = (float *)calloc((size_t)tw * th * 4, 4);
    v->what = (uint8_t *)calloc((size_t)tw * th, 1);
    for (y = 0; y < th; y++)
        for (x = 0; x < tw; x++) {
            const size_t i = (size_t)y * tw + x;
            uint8_t *p = v->col + i * 4;
            double t, tw_ = 1e30, d;
            V3 r, c;
            int k;
            v->z[i] = 0.5f;
            if (x < x0 || y < y0 || x >= x0 + w || y >= y0 + h) {
                p[0] = p[2] = 255; p[1] = 0; p[3] = 200;
                continue;
            }
            if (x % s_block || y % s_block) {
                const size_t b = (size_t)(y - y % s_block) * tw + (x - x % s_block);
                memcpy(p, v->col + b * 4, 4);
                memcpy(v->mask + i * 4, v->mask + b * 4, 16);
                v->z[i] = v->z[b];
                v->what[i] = v->what[b];
                continue;
            }
            r = ray(v, x + 0.5, y + 0.5);
            k = trace(eye, r, ZF, &t, &c);
            v->what[i] = (uint8_t)k;
            d = k ? (1 - ZN / t) * ZF / (ZF - ZN) : 1.0;
            v->z[i] = (float)(floor(d * 16777215 + 0.5) / 16777215);
            if (r.y < 0)
                tw_ = -eye.y / r.y;
            if (water && tw_ < t) {
                const double deep = (t - tw_) * sqrt(dot3(r, r)), f = 1 - exp(-deep / 250);
                float *m = v->mask + i * 4;
                c = add(mul(c, 1 - f), mul(v3(0.10, 0.24, 0.28), f));
                ripple(eye.x + r.x * tw_, eye.z + r.z * tw_, rip, &m[0], &m[1]);
                m[2] = (float)tw_;
                m[3] = (float)sstep(0, 6, deep);
                v->what[i] |= 0x80;
            }
            p[0] = (uint8_t)(255 * (c.z > 1 ? 1 : c.z) + 0.5);
            p[1] = (uint8_t)(255 * (c.y > 1 ? 1 : c.y) + 0.5);
            p[2] = (uint8_t)(255 * (c.x > 1 ? 1 : c.x) + 0.5);
            p[3] = ALPHA;
        }
    v->ct = tex(tw, th, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                v->col, (UINT)tw * 4, D3D11_USAGE_DEFAULT, 0);
    v->zt = tex(tw, th, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, v->z, (UINT)tw * 4,
                D3D11_USAGE_DEFAULT, 0);
    v->rb = tex(tw, th, DXGI_FORMAT_B8G8R8A8_UNORM, 0, NULL, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)v->ct, NULL, &v->rtv);
    ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)v->ct, NULL, &v->srv);
    ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)v->zt, NULL, &v->zsrv);
    {
        const V3 a[3] = { v->r, v->u, v->f };
        for (x = 0; x < 3; x++) {
            v->e.row[x] = (float)a[x].x;
            v->e.row[4 + x] = (float)a[x].y;
            v->e.row[8 + x] = (float)a[x].z;
        }
        v->e.row[3] = (float)eye.x; v->e.row[7] = (float)eye.y; v->e.row[11] = (float)eye.z;
        v->e.zn = (float)ZN; v->e.zf = (float)ZF;
        v->e.m00 = (float)v->m00; v->e.m11 = (float)v->m11;
        v->e.x0 = (float)x0; v->e.y0 = (float)y0; v->e.w = (float)w; v->e.h = (float)h;
    }
    return v;
}

static void view_free(View *v)
{
    ID3D11ShaderResourceView_Release(v->zsrv);
    ID3D11ShaderResourceView_Release(v->srv);
    ID3D11RenderTargetView_Release(v->rtv);
    ID3D11Texture2D_Release(v->rb);
    ID3D11Texture2D_Release(v->zt);
    ID3D11Texture2D_Release(v->ct);
    free(v->col); free(v->out); free(v->z); free(v->mask); free(v->what); free(v);
}

static void eye_bind(const View *v)
{
    static ID3D11Buffer *cb;
    float c[EYE_CB_FLOATS];
    memset(c, 0, sizeof c);
    memcpy(c, v->e.row, sizeof v->e.row);
    c[EYE_RECT] = v->e.x0; c[EYE_RECT + 1] = v->e.y0;
    c[EYE_RECT + 2] = 1 / v->e.w; c[EYE_RECT + 3] = 1 / v->e.h;
    c[EYE_PROJ] = v->e.zn; c[EYE_PROJ + 1] = v->e.zf;
    c[EYE_PROJ + 2] = 1 / v->e.m00; c[EYE_PROJ + 3] = 1 / v->e.m11;
    c[EYE_KNOWN] = 1;
    if (!cb) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof c;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &cb);
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)cb, 0, NULL, c, 0, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 7, 1, &cb);
}

/* The picture as it was traced, and the mask, back on the GPU. */
static void view_reset(View *v, int marks)
{
    static float *none;
    HfxTex *m = ssr_mask(s_dev, (UINT)v->tw, (UINT)v->th);
    ID3D11Texture2D *f;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)v->ct, 0, NULL, v->col,
                                          (UINT)v->tw * 4, 0);
    if (!none)
        none = (float *)calloc(1, 16);
    if (marks) {
        /* as half floats: through a float texture the driver cannot copy, so by hand */
        uint16_t *h = (uint16_t *)malloc((size_t)v->tw * v->th * 8);
        size_t i;
        for (i = 0; i < (size_t)v->tw * v->th * 4; i++) {
            const float a = v->mask[i], b = fabsf(a);
            int e;
            if (b < 6.2e-5f) { h[i] = 0; continue; }
            {
                const float fr = frexpf(b, &e);         /* 0.5 .. 1 */
                int q = (int)((fr * 2 - 1) * 1024 + 0.5f);
                e += 14;
                if (q == 1024) { q = 0; e++; }
                h[i] = (uint16_t)((a < 0 ? 0x8000 : 0) | e << 10 | q);
            }
        }
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)m->tex, 0, NULL, h,
                                              (UINT)v->tw * 8, 0);
        free(h);
    } else {
        const float z[4] = { 0, 0, 0, 0 };
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, m->rtv, z);
    }
    f = v->ct;
    (void)f;
    eye_bind(v);
}

static void view_read(View *v)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int y;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)v->rb, (ID3D11Resource *)v->ct);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)v->rb, 0, D3D11_MAP_READ, 0, &m)))
        exit(2);
    for (y = 0; y < v->th; y++)
        memcpy(v->out + (size_t)y * v->tw * 4, (uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)v->tw * 4);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)v->rb, 0);
}

static void dump(const View *v, const char *name, const uint8_t *px)
{
    char path[512];
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    FILE *f;
    if (!s_dump)
        return;
    snprintf(path, sizeof path, "%s/%s.bmp", s_dump, name);
    if (!(f = fopen(path, "wb")))
        return;
    memset(&fh, 0, sizeof fh);
    memset(&ih, 0, sizeof ih);
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + (DWORD)(v->tw * v->th * 4);
    ih.biSize = sizeof ih; ih.biWidth = v->tw; ih.biHeight = -v->th; ih.biPlanes = 1; ih.biBitCount = 32;
    fwrite(&fh, sizeof fh, 1, f);
    fwrite(&ih, sizeof ih, 1, f);
    fwrite(px, 4, (size_t)v->tw * v->th, f);
    fclose(f);
}

static void check(int ok, const char *what, double got)
{
    printf("%s  %s (%.3f)\n", ok ? "ok  " : "FAIL", what, got);
    s_fail += !ok;
}

/* Pixels that changed at all: outside the view or in alpha (*bad), inside. */
static int changed(const View *v, int *bad)
{
    int x, y, n = 0;
    *bad = 0;
    for (y = 0; y < v->th; y++)
        for (x = 0; x < v->tw; x++) {
            const uint8_t *a = v->col + ((size_t)y * v->tw + x) * 4, *b = v->out + ((size_t)y * v->tw + x) * 4;
            const int in = x >= v->x0 && y >= v->y0 && x < v->x0 + v->w && y < v->y0 + v->h;
            if (a[3] != b[3] || (!in && memcmp(a, b, 3)))
                ++*bad;
            else if (memcmp(a, b, 3))
                n++;
        }
    return n;
}

/* ---- the ring ----------------------------------------------------------- */

static RingParams ring_at(double x, double z, float r, float g, float b, float time)
{
    RingParams p;
    int i;
    p.sides = 0;
    p.at[0] = (float)x; p.at[2] = (float)z;
    p.at[1] = (float)hill(x, z);
    p.radius = 300; p.height = 70; p.strength = 1; p.time = time;
    p.colour[0] = r; p.colour[1] = g; p.colour[2] = b;
    for (i = 0; i < RING_POINTS; i++) {
        const double a = i * 6.283185307179586 / RING_POINTS;
        p.ground[i] = (float)(hill(x + 300 * cos(a), z + 300 * sin(a)) - p.at[1]);
    }
    return p;
}

/* The place at the share a of the way round p's sides, from its middle. */
static void sides_at(const RingParams *p, double a, double *x, double *z)
{
    double way = 0, go;
    int i, pass;
    for (pass = 0, go = 0; pass < 2; pass++)
        for (i = 0; i < p->sides; i++) {
            const float *c = p->corner[i], *d = p->corner[(i + 1) % p->sides];
            const double l = hypot(d[0] - c[0], d[1] - c[1]);
            if (!pass)
                way += l;
            else if (go + l >= a * way || i == p->sides - 1) {
                const double u = (a * way - go) / l;
                *x = c[0] + u * (d[0] - c[0]);
                *z = c[1] + u * (d[1] - c[1]);
                return;
            } else
                go += l;
        }
}

static RingParams sides_ring(double x, double z, const float (*c)[2], int n, float time)
{
    RingParams p = ring_at(x, z, 0.10f, 1.0f, 0.25f, time);
    int i;
    p.sides = n;
    p.radius = 0;
    for (i = 0; i < n; i++) {
        const float r = (float)hypot(c[i][0], c[i][1]);
        p.corner[i][0] = c[i][0];
        p.corner[i][1] = c[i][1];
        p.radius = r > p.radius ? r : p.radius;
    }
    for (i = 0; i < RING_POINTS; i++) {
        double dx = 0, dz = 0;
        sides_at(&p, (double)i / RING_POINTS, &dx, &dz);
        p.ground[i] = (float)(hill(x + dx, z + dz) - p.at[1]);
    }
    return p;
}

static void test_sides(void)
{
    static const float L[6][2] = { { -400, -300 }, { 400, -300 }, { 400, 100 }, { 0, 100 }, { 0, 400 }, { -400, 400 } };
    const V3 at = { 900, 0, 2050 };
    RingParams p = sides_ring(at.x, at.z, L, 6, 3.0f);
    int view;

    for (view = 0; view < 2; view++) {  /* from outside over it; standing in it */
        View *v = view ? view_make(1280, 720, 0, 0, 1280, 720, v3(700, hill(700, 1950) + 130, 1950), v3(1100, hill(1100, 2100) + 20, 2100), 70, 0, 1)
                       : view_make(1344, 760, 32, 20, 1280, 720, v3(300, hill(300, 1050) + 420, 1050), v3(at.x - 40, hill(at.x, at.z), at.z), 55, 0, 1);
        int bad, n, i, on = 0, lit = 0, in = 0, in_lit = 0;
        view_reset(v, 0);
        ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
        view_read(v);
        dump(v, view ? "sides_inside" : "sides_green", v->out);
        n = changed(v, &bad);
        check(!bad, "sides: alpha and the rest of the surface untouched", bad);
        for (i = 0; i < 820; i++) {     /* 720 on the line, then 100 well inside, where the wall is not before them */
            double dx = 0, dz = 0, z, t;
            V3 w, d, c;
            int x, y, k;
            if (i < 720)
                sides_at(&p, i / 720.0, &dx, &dz);
            else {
                dx = -300 + (i - 720) % 10 * 20;
                dz = -150 + (i - 720) / 10 * 40;
            }
            w = v3(at.x + dx, 0, at.z + dz);
            w.y = hill(w.x, w.z) + 2;
            d = add(w, mul(v->eye, -1));
            z = dot3(d, v->f);
            x = (int)(v->x0 + (dot3(d, v->r) / z * v->m00 * 0.5 + 0.5) * v->w);
            y = (int)(v->y0 + (0.5 - dot3(d, v->u) / z * v->m11 * 0.5) * v->h);
            if (z < ZN || x < v->x0 || y < v->y0 || x >= v->x0 + v->w || y >= v->y0 + v->h)
                continue;
            k = trace(v->eye, mul(d, 1 / z), z + 500, &t, &c);
            if (k != H_SKY && t <= z - 8)
                continue;
            {
                const size_t q = ((size_t)y * v->tw + x) * 4;
                const int g = v->out[q + 1] - v->col[q + 1];
                if (i < 720) {
                    on++;
                    lit += g > 40 || v->out[q + 1] > 200;
                } else {
                    in++;
                    in_lit += g > 60;
                }
            }
        }
        check(on > 100 && lit > on * 97 / 100, "sides: their line is lit", (double)lit / (on ? on : 1));
        check((view || in > 10) && in_lit <= in / 4, "sides: the ground inside is not", (double)in_lit / (in ? in : 1));
        printf("      %d of 720 points on them in view, %d inside (%d bright), %d pixels changed\n", on, in, in_lit, n);
        view_free(v);
    }
}

static void test_ring(void)
{
    const V3 at = { 900, 0, 2050 };
    View *v = view_make(1344, 760, 32, 20, 1280, 720, v3(500, hill(500, 1150) + 230, 1150),
                        v3(at.x - 40, hill(at.x, at.z) + 20, at.z), 55, 0, 1);
    RingParams p = ring_at(at.x, at.z, 0.10f, 1.0f, 0.25f, 3.0f);
    int bad, n, i, lit = 0, on = 0, hidden = 0, hid_lit = 0;

    view_reset(v, 0);
    dump(v, "scene_ring", v->col);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    dump(v, "ring_green", v->out);
    n = changed(v, &bad);
    check(!bad, "ring: alpha and the rest of the surface untouched", bad);
    for (i = 0; i < 720; i++) {         /* its line, as the camera sees it */
        const double a = i * 6.283185307179586 / 720;
        V3 w = v3(at.x + 300 * cos(a), 0, at.z + 300 * sin(a)), d, c;
        double z, t;
        int x, y, k;
        w.y = hill(w.x, w.z) + 2;
        d = add(w, mul(v->eye, -1));
        z = dot3(d, v->f);
        x = (int)(v->x0 + (dot3(d, v->r) / z * v->m00 * 0.5 + 0.5) * v->w);
        y = (int)(v->y0 + (0.5 - dot3(d, v->u) / z * v->m11 * 0.5) * v->h);
        if (z < ZN || x < v->x0 || y < v->y0 || x >= v->x0 + v->w || y >= v->y0 + v->h)
            continue;
        k = trace(v->eye, mul(d, 1 / z), z + 500, &t, &c);
        {
            const size_t q = ((size_t)y * v->tw + x) * 4;
            const int g = v->out[q + 1] - v->col[q + 1];
            if (k == H_SKY || t > z - 8) {
                on++;
                lit += g > 40 || v->out[q + 1] > 200;
            } else if (t < z - 700) {
                hidden++;
                hid_lit += g > 8;
            }
        }
    }
    check(on > 100 && lit > on * 98 / 100, "ring: its line is lit", (double)lit / (on ? on : 1));
    printf("      %d of 720 points on it in view, %d hidden, %d pixels changed\n", on, hidden, n);
    p.strength = 0;
    view_reset(v, 0);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    check(!changed(v, &bad) && !bad, "ring: strength 0 changes nothing", 0);
    p = ring_at(300, -900, 1, 1, 1, 0);
    view_reset(v, 0);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    check(!changed(v, &bad) && !bad, "ring: behind the camera changes nothing", 0);
    view_free(v);

    /* Behind the mill: the wall hides its far part. */
    v = view_make(1280, 720, 0, 0, 1280, 720, v3(-820, hill(-820, 1500) + 170, 1500),
                  v3(-800, 330, 2600), 60, 0, 1);
    p = ring_at(-800, 2750, 1.0f, 0.15f, 0.10f, 1.0f);
    view_reset(v, 0);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    dump(v, "ring_red_behind", v->out);
    for (i = hidden = hid_lit = 0; i < v->tw * v->th; i++)
        if (v->what[i] == H_MILL) {
            const double z = ZN / (1 - v->z[i] * (ZF - ZN) / ZF);
            if (z < 900) {              /* the tower's front stands before all of it */
                hidden++;
                hid_lit += memcmp(v->out + i * 4, v->col + i * 4, 3) != 0;
            }
        }
    check(hidden > 1000 && hid_lit == 0, "ring: hidden behind the mill", hid_lit);
    view_free(v);

    /* Standing in it, far away, and seen in a narrow split view. */
    v = view_make(1280, 720, 0, 0, 1280, 720, v3(900, hill(900, 2050) + 150, 1950),
                  v3(900, hill(900, 2050) + 60, 2600), 60, 0, 1);
    p = ring_at(at.x, at.z, 1.0f, 1.0f, 1.0f, 5.0f);
    view_reset(v, 0);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    dump(v, "ring_white_inside", v->out);
    view_free(v);
    v = view_make(1280, 720, 0, 360, 1280, 360, v3(-300, 700, -4200), v3(500, 150, 2000), 40, 0, 1);
    p = ring_at(at.x, at.z, 1.0f, 0.85f, 0.10f, 5.0f);
    view_reset(v, 0);
    ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
    view_read(v);
    n = changed(v, &bad);
    check(n > 30 && !bad, "ring: far away in the lower half of a split screen", n);
    dump(v, "ring_yellow_far", v->out);
    view_free(v);
}

/* ---- sun shafts --------------------------------------------------------- */

static void shafts(View *v, V3 to, float r, float g, float b, float bright, unsigned flags, const char *name,
                   int *drawn)
{
    SunShaftsParams p;
    p.to_sun[0] = (float)to.x; p.to_sun[1] = (float)to.y; p.to_sun[2] = (float)to.z;
    p.colour[0] = r; p.colour[1] = g; p.colour[2] = b;
    p.bright = bright; p.flags = flags;
    view_reset(v, 0);
    if (!sunshafts_draw(s_dev, s_ctx, v->rtv, v->srv, v->zsrv, (UINT)v->tw, (UINT)v->th, &v->e, &p, drawn))
        check(0, "shafts: could not be drawn", 0);
    view_read(v);
    if (name)
        dump(v, name, v->out);
}

static void test_shafts(void)
{
    const V3 up = v3(-0.28, 0.42, 1.0);
    View *v = view_make(1344, 760, 32, 20, 1280, 720, v3(-300, 200, 300), v3(-700, 640, 2300), 60, 0, 1);
    int bad, n, i, dark = 0, drawn;

    dump(v, "scene_shafts", v->col);
    shafts(v, up, 1.0f, 0.90f, 0.70f, 0.9f, 0, "shafts_day", &drawn);
    n = changed(v, &bad);
    check(drawn && n > 1000 && !bad, "shafts: drawn, alpha and the rest untouched", n);
    for (i = 0; i < v->tw * v->th * 4; i++)
        dark += (int)v->out[i] < (int)v->col[i] - 1;
    check(!dark, "shafts: nothing darker", dark);
    shafts(v, up, 0.5f, 0.45f, 0.35f, 0.9f, NV_HOST_SHAFTS_VIEW, "shafts_half_cross", &drawn);
    shafts(v, v3(-0.28, 1.1, 1.0), 1.0f, 0.90f, 0.70f, 0.9f, 0, "shafts_above", &drawn);
    check(drawn == 1, "shafts: the sun above the picture", drawn);
    shafts(v, v3(0.2, 0.5, -1.0), 1, 1, 1, 0.9f, 0, NULL, &drawn);
    n = changed(v, &bad);
    check(!drawn && !n && !bad, "shafts: the sun behind changes nothing", n);
    view_free(v);
    v = view_make(1280, 720, 0, 0, 1280, 720, v3(0, 600, 1000), v3(100, 0, 1700), 40, 0, 1);
    shafts(v, v3(0, 0.3, 1.0), 1, 1, 1, 0.9f, 0, NULL, &drawn);
    n = changed(v, &bad);
    check(!n && !bad, "shafts: no sky, no change", n);
    view_free(v);
}

/* ---- reflections -------------------------------------------------------- */

static void reflect_(View *v, int marks, int q, unsigned flags, const char *name)
{
    SsrParams p;
    p.quality = q; p.ripple = 1; p.flags = flags;
    view_reset(v, marks);
    if (!ssr_draw(s_dev, s_ctx, v->rtv, v->srv, v->zsrv, &v->e, &p))
        check(0, "reflections: could not be drawn", 0);
    view_read(v);
    if (name)
        dump(v, name, v->out);
}

static void test_reflect(void)
{
    View *v = view_make(1344, 760, 32, 20, 1280, 720, v3(150, 190, -950), v3(60, 90, 900), 55, 0, 1);
    int bad, n, x, y, q, dry = 0;

    reflect_(v, 0, 2, 0, NULL);
    n = changed(v, &bad);
    check(!n && !bad, "reflections: an empty mask changes nothing", n);
    dump(v, "scene_reflect", v->col);
    for (q = 1; q <= 2; q++) {
        int fig = 0, fig_ok = 0, tree = 0, tree_ok = 0;
        reflect_(v, 1, q, 0, q == 1 ? "reflect_low" : "reflect_high");
        changed(v, &bad);
        for (y = v->y0; y < v->y0 + v->h; y++)
            for (x = v->x0; x < v->x0 + v->w; x++) {
                const size_t i = (size_t)y * v->tw + x;
                const uint8_t *a = v->col + i * 4, *b = v->out + i * 4;
                V3 r, p, c;
                double t;
                int k;
                if (!(v->what[i] & 0x80)) {
                    dry += memcmp(a, b, 3) != 0;
                    continue;
                }
                if ((x ^ y) & 3 || v->mask[i * 4 + 3] < 0.99f)
                    continue;
                r = ray(v, x + 0.5, y + 0.5);
                p = add(v->eye, mul(r, v->mask[i * 4 + 2]));
                p.y = 0;
                r.y = -r.y;
                k = trace(p, r, ZF, &t, &c);
                if (k == H_FIGURE) {
                    fig++;
                    fig_ok += b[2] - a[2] >= 4 && b[2] - a[2] > b[1] - a[1] + 3;
                } else if (k == H_TREE) {
                    /* the trees' heads may lie off the picture: only those in it count */
                    V3 h = add(add(p, mul(r, t)), mul(v->eye, -1));
                    const double z = dot3(h, v->f), sx = fabs(dot3(h, v->r) / z * v->m00),
                                 sy = fabs(dot3(h, v->u) / z * v->m11);
                    if (z > 0 && sx < 0.75 && sy < 0.70) {
                        const double wa = 0.02 + 0.98 * pow(1 + ray(v, x + 0.5, y + 0.5).y
                                              / sqrt(dot3(ray(v, x + 0.5, y + 0.5), ray(v, x + 0.5, y + 0.5))), 4);
                        if (wa > 0.10) {
                            tree++;
                            tree_ok += memcmp(a, b, 3) != 0;
                        }
                    }
                }
            }
        check(!bad, "reflections: alpha and the rest untouched", bad);
        check(fig > 20 && fig_ok > fig * 80 / 100, q == 1 ? "low: the red figure mirrored where it should be"
              : "high: the red figure mirrored where it should be", (double)fig_ok / (fig ? fig : 1));
        check(tree > 100 && tree_ok > tree * 85 / 100, q == 1 ? "low: the trees too" : "high: the trees too",
              (double)tree_ok / (tree ? tree : 1));
    }
    check(!dry, "reflections: only water changes", dry);
    reflect_(v, 1, 2, NV_HOST_REFLECT_ALONE, "reflect_alone");
    reflect_(v, 1, 2, NV_HOST_REFLECT_MASK, "reflect_mask");
    view_free(v);
    v = view_make(1280, 720, 0, 0, 1280, 720, v3(150, 190, -950), v3(60, 90, 900), 55, 0.012, 1);
    reflect_(v, 1, 1, 0, "reflect_ripple_low");
    reflect_(v, 1, 2, 0, "reflect_ripple_high");
    view_free(v);
    v = view_make(1280, 720, 0, 0, 1280, 720, v3(100, 900, 0), v3(60, 0, 500), 55, 0.012, 1);
    dump(v, "scene_down", v->col);
    reflect_(v, 1, 2, 0, "reflect_down");
    view_free(v);
}

/* ---- times -------------------------------------------------------------- */

static double gpu_ms(View *v, int what)
{
    ID3D11Query *dj, *a, *b;
    D3D11_QUERY_DESC q;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d;
    UINT64 t0, t1;
    int i, dr;
    double best = 1e9;
    RingParams rp = ring_at(900, 2050, 0.1f, 1, 0.25f, 3);
    q.MiscFlags = 0;
    q.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    ID3D11Device_CreateQuery(s_dev, &q, &dj);
    q.Query = D3D11_QUERY_TIMESTAMP;
    ID3D11Device_CreateQuery(s_dev, &q, &a);
    ID3D11Device_CreateQuery(s_dev, &q, &b);
    for (i = 0; i < 12; i++) {
        view_reset(v, 1);
        ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)dj);
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)a);
        if (what == 0) {
            ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &rp);
        } else if (what == 1) {
            SunShaftsParams p = { { -0.28f, 0.42f, 1.0f }, { 1, 0.9f, 0.7f }, 0.9f, 0 };
            sunshafts_draw(s_dev, s_ctx, v->rtv, v->srv, v->zsrv, (UINT)v->tw, (UINT)v->th, &v->e, &p, &dr);
        } else {
            SsrParams p = { what - 1, 1, 0 };
            ssr_draw(s_dev, s_ctx, v->rtv, v->srv, v->zsrv, &v->e, &p);
        }
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)b);
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)dj);
        while (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)dj, &d, sizeof d, 0) != S_OK) Sleep(0);
        while (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)a, &t0, sizeof t0, 0) != S_OK) Sleep(0);
        while (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)b, &t1, sizeof t1, 0) != S_OK) Sleep(0);
        if (!d.Disjoint && i > 2 && (double)(t1 - t0) * 1000 / (double)d.Frequency < best)
            best = (double)(t1 - t0) * 1000 / (double)d.Frequency;
    }
    ID3D11Query_Release(dj); ID3D11Query_Release(a); ID3D11Query_Release(b);
    return best;
}

static void times(void)
{
    static const int size[3][2] = { { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
    static const char *const name[4] = { "ring", "shafts", "reflect low", "reflect high" };
    int i, k;
    for (i = 0; i < 3; i++) {
        const int w = size[i][0], h = size[i][1];
        for (k = 0; k < 4; k++) {
            /* the ring round the player; the sky; the pond filling the picture */
            View *v = k == 0 ? view_make(w, h, 0, 0, w, h, v3(900, hill(900, 2050) + 150, 1950),
                                         v3(900, hill(900, 2050) + 60, 2600), 60, 0, 1)
                    : k == 1 ? view_make(w, h, 0, 0, w, h, v3(-300, 200, 300), v3(-700, 640, 2300), 60, 0, 1)
                    : view_make(w, h, 0, 0, w, h, v3(60, 110, -480), v3(40, 0, 100), 55, 0.012, 1);
            printf("time  %dx%d %s: %.3f ms\n", w, h, name[k], gpu_ms(v, k));
            view_free(v);
        }
    }
}

int main(int argc, char **argv)
{
    D3D_DRIVER_TYPE type = D3D_DRIVER_TYPE_WARP;
    int i, t = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--hw")) type = D3D_DRIVER_TYPE_HARDWARE;
        else if (!strcmp(argv[i], "--times")) t = 1;
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) s_dump = argv[++i];
    }
    if (FAILED(D3D11CreateDevice(NULL, type, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx))) {
        printf("no D3D11 device\n");
        return 2;
    }
    {
        LARGE_INTEGER a, b, f;
        View *v = view_make(64, 48, 0, 0, 64, 48, v3(0, 200, -900), v3(0, 0, 0), 60, 0, 1);
        RingParams p = ring_at(0, 0, 1, 1, 1, 0);
        int d;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        view_reset(v, 1);
        ring_draw(s_dev, s_ctx, v->rtv, v->zsrv, &v->e, &p);
        QueryPerformanceCounter(&b);
        printf("made  ring %.0f ms", (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
        a = b;
        shafts(v, v3(0, 0.3, 1), 1, 1, 1, 0.9f, 0, NULL, &d);
        QueryPerformanceCounter(&b);
        printf(", shafts %.0f ms", (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
        a = b;
        reflect_(v, 1, 2, 0, NULL);
        QueryPerformanceCounter(&b);
        printf(", reflections %.0f ms (once, at first use)\n", (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
        view_free(v);
    }
    if (t) {
        s_block = 4;
        times();
        return 0;
    }
    test_ring();
    test_sides();
    test_shafts();
    test_reflect();
    printf(s_fail ? "%d FAILED\n" : "all passed\n", s_fail);
    return s_fail != 0;
}
