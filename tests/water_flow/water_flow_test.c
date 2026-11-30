/* water_flow.c: a winding flat river, the same river sloping, a lake, and
 * the ripple pattern's tiling. The swirl drifts towards -z everywhere (as
 * Conker's DogFish river and Windmill stream: one way for a whole mesh). */
#include "water_flow.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define PI 3.14159265358979f
static int s_fail;

#define CHECK(c, ...) do { if (!(c)) { s_fail = 1; printf("FAIL: "); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A river along x = s, z = A sin(2 pi s / P), width W, rows across every
 * step; height y = slope * s. uv = (x, z) / 900. */
typedef struct { float (*pos)[3]; float (*uv)[2]; uint32_t *tri; uint32_t nv, nt; } Mesh;

static void river(Mesh *m, float A, float P, float len, float W, float slope)
{
    const int across = 7;
    int rows = (int)(len / 60.0f) + 1, r, k;
    m->nv = (uint32_t)(rows * across);
    m->nt = (uint32_t)((rows - 1) * (across - 1) * 2);
    m->pos = malloc(m->nv * sizeof *m->pos);
    m->uv = malloc(m->nv * sizeof *m->uv);
    m->tri = malloc(m->nt * 3 * sizeof *m->tri);
    for (r = 0; r < rows; r++) {
        float s = (float)r * 60.0f, z = A * sinf(2 * PI * s / P);
        float dz = A * 2 * PI / P * cosf(2 * PI * s / P), l = sqrtf(1 + dz * dz);
        float nx = -dz / l, nz = 1.0f / l;
        for (k = 0; k < across; k++) {
            float o = ((float)k / (across - 1) - 0.5f) * W;
            uint32_t i = (uint32_t)(r * across + k);
            m->pos[i][0] = s + nx * o;
            m->pos[i][1] = slope * s;
            m->pos[i][2] = z + nz * o;
            m->uv[i][0] = m->pos[i][0] / 900.0f;
            m->uv[i][1] = m->pos[i][2] / 900.0f;
        }
    }
    {
        uint32_t t = 0;
        for (r = 0; r + 1 < rows; r++)
            for (k = 0; k + 1 < across; k++) {
                uint32_t a = (uint32_t)(r * across + k), b = a + 1;
                uint32_t c = a + across, d = c + 1;
                m->tri[t++] = a; m->tri[t++] = c; m->tri[t++] = b;
                m->tri[t++] = b; m->tri[t++] = c; m->tri[t++] = d;
            }
    }
}

static void lake(Mesh *m, float side)
{
    const int n = 41;
    int x, y;
    m->nv = n * n;
    m->nt = (n - 1) * (n - 1) * 2;
    m->pos = malloc(m->nv * sizeof *m->pos);
    m->uv = malloc(m->nv * sizeof *m->uv);
    m->tri = malloc(m->nt * 3 * sizeof *m->tri);
    for (y = 0; y < n; y++)
        for (x = 0; x < n; x++) {
            uint32_t i = (uint32_t)(y * n + x);
            m->pos[i][0] = side * x / (n - 1);
            m->pos[i][1] = 0.0f;
            m->pos[i][2] = side * y / (n - 1);
            m->uv[i][0] = m->pos[i][0] / 2000.0f;
            m->uv[i][1] = m->pos[i][2] / 2000.0f;
        }
    {
        uint32_t t = 0;
        for (y = 0; y + 1 < n; y++)
            for (x = 0; x + 1 < n; x++) {
                uint32_t a = (uint32_t)(y * n + x), b = a + 1, c = a + n, d = c + 1;
                m->tri[t++] = a; m->tri[t++] = c; m->tri[t++] = b;
                m->tri[t++] = b; m->tri[t++] = c; m->tri[t++] = d;
            }
    }
}

static void free_mesh(Mesh *m) { free(m->pos); free(m->uv); free(m->tri); }

/* The map's current at world spot (x, z) for uv = (x, z) / scale, in world
 * units a second. */
static void at(const WFlowMap *f, float x, float z, float scale, float out[2])
{
    float u = x / scale, v = z / scale;
    int tx = (int)floorf((u - f->uv0[0]) * f->uvk[0] * (float)f->w);
    int ty = (int)floorf((v - f->uv0[1]) * f->uvk[1] * (float)f->h);
    if (tx < 0) tx = 0;
    if (ty < 0) ty = 0;
    if (tx >= (int)f->w) tx = (int)f->w - 1;
    if (ty >= (int)f->h) ty = (int)f->h - 1;
    out[0] = f->v[(ty * f->w + tx) * 2] * scale;
    out[1] = f->v[(ty * f->w + tx) * 2 + 1] * scale;
}

static void river_case(const char *name, float slope, int want_sign)
{
    Mesh m;
    WFlowMesh in;
    WFlowMap f;
    const float A = 1500.0f, P = 6000.0f, len = 9000.0f;
    int n = 0, along = 0, plus = 0, minus = 0;
    float s;

    river(&m, A, P, len, 700.0f, slope);
    in.pos = (const float (*)[3])m.pos;
    in.uv = (const float (*)[2])m.uv;
    in.nv = m.nv;
    in.tri = m.tri;
    in.ntri = m.nt;
    in.swirl[0] = 0.0f;
    in.swirl[1] = -0.03f;               /* towards -z, 27 units a second */
    CHECK(wflow_build(&in, &f), "%s: built", name);
    CHECK(!f.fallback, "%s: a map, not the swirl's own", name);
    CHECK(fabsf(f.speed - 27.0f) < 1.0f, "%s: speed %.2f, want 27", name, f.speed);
    CHECK(fabsf(f.tile - 900.0f) < 5.0f, "%s: tile %.1f, want 900", name, f.tile);
    for (s = 600.0f; s <= len - 600.0f; s += 100.0f) {
        float z = A * sinf(2 * PI * s / P);
        float dz = A * 2 * PI / P * cosf(2 * PI * s / P), l = sqrtf(1 + dz * dz);
        float tx = 1.0f / l, tz = dz / l, v[2], sp, c;
        at(&f, s, z, 900.0f, v);
        sp = sqrtf(v[0] * v[0] + v[1] * v[1]);
        c = (v[0] * tx + v[1] * tz) / (sp > 1e-6f ? sp : 1.0f);
        n++;
        along += fabsf(c) > 0.9f;
        plus += c > 0.5f;
        minus += c < -0.5f;
    }
    printf("%s: %d samples, along %d, downstream (+s) %d, upstream %d; grid %u"
           " cells, %u sloped, %u by a bank, %u open, %u turned by their"
           " channel, %u channels\n", name, n, along, plus, minus, f.cells,
           f.sloped, f.banked, f.open, f.flipped, f.channels);
    CHECK(along * 10 >= n * 9, "%s: along the river %d of %d", name, along, n);
    CHECK((want_sign > 0 ? plus : want_sign < 0 ? minus
                         : (plus > minus ? plus : minus)) * 20 >= n * 19,
          "%s: one way round (+%d / -%d of %d)", name, plus, minus, n);
    wflow_free(&f);
    free_mesh(&m);
}

int main(void)
{
    river_case("flat S river", 0.0f, 0);
    river_case("sloping S river", -0.06f, 1);   /* lower towards +s */
    river_case("S river sloping back", 0.06f, -1);
    {
        Mesh m;
        WFlowMesh in;
        WFlowMap f;
        float v[2], sp;
        lake(&m, 8000.0f);
        in.pos = (const float (*)[3])m.pos;
        in.uv = (const float (*)[2])m.uv;
        in.nv = m.nv;
        in.tri = m.tri;
        in.ntri = m.nt;
        in.swirl[0] = 0.0f;
        in.swirl[1] = 0.05f;            /* towards +z, 100 units a second */
        CHECK(wflow_build(&in, &f) && !f.fallback, "lake: built");
        at(&f, 4000.0f, 4000.0f, 2000.0f, v);
        sp = sqrtf(v[0] * v[0] + v[1] * v[1]);
        printf("lake: middle %.1f, %.1f (speed %.1f), %u open cells\n", v[0],
               v[1], sp, f.open);
        CHECK(fabsf(sp - 100.0f) < 3.0f && v[1] / sp > 0.97f,
              "lake: the swirl's own way in the middle");
        wflow_free(&f);
        free_mesh(&m);
    }
    {
        /* Covering coordinates (a tiled layout): the swirl's own, 1 x 1. */
        Mesh m;
        WFlowMesh in;
        WFlowMap f;
        uint32_t i;
        lake(&m, 8000.0f);
        for (i = 0; i < m.nv; i++) {
            m.uv[i][0] = fmodf(m.uv[i][0], 1.0f);
            m.uv[i][1] = fmodf(m.uv[i][1], 1.0f);
        }
        in.pos = (const float (*)[3])m.pos;
        in.uv = (const float (*)[2])m.uv;
        in.nv = m.nv;
        in.tri = m.tri;
        in.ntri = m.nt;
        in.swirl[0] = 0.01f;
        in.swirl[1] = 0.02f;
        CHECK(wflow_build(&in, &f), "tiled: built");
        CHECK(f.fallback && f.w == 1 && f.v[0] == 0.01f && f.v[1] == 0.02f,
              "tiled: the swirl's own (fallback %d, %ux%u)", f.fallback, f.w, f.h);
        wflow_free(&f);
        free_mesh(&m);
    }
    {
        /* The ripples: full range, and they tile (the jump over the edge no
         * bigger than between neighbours inside). */
        static int8_t r[WFLOW_RIPPLES * WFLOW_RIPPLES * 2], r2[WFLOW_RIPPLES * WFLOW_RIPPLES * 2];
        const uint32_t n = WFLOW_RIPPLES;
        uint32_t y, i;
        int top = 0, inner = 0, edge = 0, same = 1;
        wflow_ripples(r, n, 1);
        wflow_ripples(r2, n, 1);
        for (i = 0; i < n * n * 2; i++) {
            if (abs(r[i]) > top) top = abs(r[i]);
            same &= r[i] == r2[i];
        }
        for (y = 0; y < n; y++) {
            int a = abs(r[(y * n + 1) * 2] - r[(y * n) * 2]);
            int b = abs(r[(y * n) * 2] - r[(y * n + n - 1) * 2]);
            if (a > inner) inner = a;
            if (b > edge) edge = b;
        }
        printf("ripples: top %d, step inside %d, over the edge %d\n", top, inner, edge);
        CHECK(top == 127, "ripples: full range");
        CHECK(edge <= inner + 2, "ripples: tile");
        CHECK(same, "ripples: the same every time");
    }
    printf(s_fail ? "water_flow: FAILED\n" : "water_flow: ok\n");
    return s_fail;
}
