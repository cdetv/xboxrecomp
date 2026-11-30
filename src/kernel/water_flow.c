/**
 * Better water's flow map and ripple pattern (water_flow.h).
 *
 * The flow map, from one water mesh:
 *  1. Per triangle, how the swirl's coordinates lie on the ground: J =
 *     d(uv)/d(x, z) and its inverse. The swirl's motion in uv a second, through
 *     the inverse, is its direction and speed in the world (one way for a
 *     whole mesh in Conker: a flat projection).
 *  2. A top-down grid over the mesh (WFLOW_GRID cells on the longer side):
 *     which cells are water, the water's height there, the swirl's direction.
 *  3. The distance to the nearest bank (a chamfer distance over the grid; the
 *     grid's own border counts as bank). Its gradient points away from the
 *     bank, so the bank's own direction is at right angles to it; averaged
 *     over a few cells as an axis (a direction either way round: doubled
 *     angles), which also carries it across the middle of a channel.
 *  4. Each cell's preferred way: downhill where the water slopes (more than
 *     1 %, wholly from 4 %), else the swirl's own direction.
 *  5. The axis one way round. A channel (water no wider than WF_CHANNEL
 *     across: both banks near) flows one way along its whole length: the
 *     axis is passed on cell to cell from one end, and the whole channel
 *     turned round if most of it disagrees with the preference (a flat
 *     river whose swirl crosses it in a bend still flows one way there:
 *     Conker's DogFish; downhill counts more). Wide water (a lake, a sea,
 *     past an island) takes each cell's own preference where it clearly
 *     agrees or disagrees, passed on to the cells in between: it splits
 *     round an island and joins again behind it.
 *  6. The direction: along the bank near a bank (WF_BANK_NEAR), the swirl's
 *     own in open water (beyond WF_BANK_FAR: a lake or a sea keeps the
 *     title's drift), downhill where it slopes; smoothed.
 *  7. The map itself in the swirl's coordinates: each texel of each triangle
 *     looks up the grid at its spot on the ground and turns the direction,
 *     at the swirl's speed, back into uv a second through J. Texels outside
 *     the mesh take their neighbours' value. Coordinates that cover one
 *     another (a tiled layout) make no map: the swirl's own motion instead.
 */
#include "water_flow.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define WF_BANK_NEAR 400.0f             /* world units: along the bank */
#define WF_BANK_FAR  1000.0f            /* beyond: the swirl's own way */
#define WF_SLOPE_LO  0.01f              /* rise over run: no downhill below */
#define WF_SLOPE_HI  0.04f              /* downhill alone above */
#define WF_CHANNEL   2000.0f            /* world units across: a channel */
#define WF_PI 3.14159265358979323846

static float smooth01(float e0, float e1, float x)
{
    float t = (x - e0) / (e1 - e0);
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    return t * t * (3.0f - 2.0f * t);
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static float median_of(float *v, uint32_t n)
{
    if (!n)
        return 0.0f;
    qsort(v, n, sizeof *v, cmp_float);
    return v[n / 2];
}

static void norm2(float *x, float *z)
{
    float l = sqrtf(*x * *x + *z * *z);
    if (l > 1e-9f) {
        *x /= l;
        *z /= l;
    } else {
        *x = *z = 0.0f;
    }
}

/* Box blur of a two-float field over the water cells, normalised by how
 * many water cells each window holds; r cells each way, passes times. */
static void blur2(float *f, const uint8_t *in, uint32_t w, uint32_t h, int r,
                  int passes, float *tmp)
{
    int p, x, y, k;
    for (p = 0; p < passes; p++) {
        for (y = 0; y < (int)h; y++)            /* along x into tmp */
            for (x = 0; x < (int)w; x++) {
                float a = 0.0f, b = 0.0f, n = 0.0f;
                for (k = -r; k <= r; k++) {
                    int xx = x + k;
                    if (xx < 0 || xx >= (int)w || !in[y * w + xx])
                        continue;
                    a += f[(y * w + xx) * 2];
                    b += f[(y * w + xx) * 2 + 1];
                    n += 1.0f;
                }
                tmp[(y * w + x) * 2] = n ? a / n : 0.0f;
                tmp[(y * w + x) * 2 + 1] = n ? b / n : 0.0f;
            }
        for (y = 0; y < (int)h; y++)            /* along y back */
            for (x = 0; x < (int)w; x++) {
                float a = 0.0f, b = 0.0f, n = 0.0f;
                if (!in[y * w + x])
                    continue;
                for (k = -r; k <= r; k++) {
                    int yy = y + k;
                    if (yy < 0 || yy >= (int)h || !in[yy * w + x])
                        continue;
                    a += tmp[(yy * w + x) * 2];
                    b += tmp[(yy * w + x) * 2 + 1];
                    n += 1.0f;
                }
                f[(y * w + x) * 2] = n ? a / n : 0.0f;
                f[(y * w + x) * 2 + 1] = n ? b / n : 0.0f;
            }
    }
}

static int fallback(const WFlowMesh *m, WFlowMap *out)
{
    free(out->v);
    out->v = (float *)malloc(2 * sizeof(float));
    if (!out->v)
        return 0;
    out->v[0] = m->swirl[0];
    out->v[1] = m->swirl[1];
    out->w = out->h = 1;
    out->uv0[0] = out->uv0[1] = 0.0f;
    out->uvk[0] = out->uvk[1] = 0.0f;
    out->fallback = 1;
    return 1;
}

void wflow_free(WFlowMap *map)
{
    free(map->v);
    map->v = NULL;
}

int wflow_build(const WFlowMesh *m, WFlowMap *out)
{
    float *jac = NULL, *spd = NULL, *til = NULL;   /* per triangle */
    uint8_t *ok = NULL, *in = NULL, *chan = NULL;
    uint32_t *queue = NULL, *comp = NULL;
    float *hgt = NULL, *hs = NULL, *dist = NULL, *gdir = NULL, *ten = NULL;
    float *dir = NULL, *tmp = NULL, *pref = NULL, *mv = NULL;
    signed char *sgn = NULL, *nsg = NULL;
    uint16_t *hits = NULL;
    uint32_t t, nok = 0, i, gw, gh, mw, mh, filled = 0, overlap = 0;
    float xmin = 1e30f, xmax = -1e30f, zmin = 1e30f, zmax = -1e30f;
    float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
    float cell, x0, z0, tu;
    int x, y, k, pass, changed, res = 0;

    memset(out, 0, sizeof *out);
    if (!m->ntri || !m->nv)
        return fallback(m, out);
    jac = (float *)calloc((size_t)m->ntri * 4, sizeof(float));
    spd = (float *)calloc(m->ntri, sizeof(float));
    til = (float *)calloc(m->ntri, sizeof(float));
    ok = (uint8_t *)calloc(m->ntri, 1);
    if (!jac || !spd || !til || !ok)
        goto done;

    /* 1. Per triangle: J = F E^-1 (uv over x, z) and the swirl in the world. */
    for (t = 0; t < m->ntri; t++) {
        const uint32_t *ix = &m->tri[t * 3];
        const float *a, *b, *c, *ua, *ub, *uc;
        float e1x, e1z, e2x, e2z, f1u, f1v, f2u, f2v, de, df, kx, kz;
        if (ix[0] >= m->nv || ix[1] >= m->nv || ix[2] >= m->nv)
            continue;
        a = m->pos[ix[0]]; b = m->pos[ix[1]]; c = m->pos[ix[2]];
        ua = m->uv[ix[0]]; ub = m->uv[ix[1]]; uc = m->uv[ix[2]];
        e1x = b[0] - a[0]; e1z = b[2] - a[2];
        e2x = c[0] - a[0]; e2z = c[2] - a[2];
        f1u = ub[0] - ua[0]; f1v = ub[1] - ua[1];
        f2u = uc[0] - ua[0]; f2v = uc[1] - ua[1];
        de = e1x * e2z - e2x * e1z;
        df = f1u * f2v - f2u * f1v;
        if (fabsf(de) < 1.0f || fabsf(df) < 1e-12f)
            continue;                   /* on edge from above, or no uv */
        /* J = F E^-1, E^-1 = [e2z -e2x; -e1z e1x] / de */
        jac[t * 4 + 0] = (f1u * e2z - f2u * e1z) / de;     /* du/dx */
        jac[t * 4 + 1] = (-f1u * e2x + f2u * e1x) / de;    /* du/dz */
        jac[t * 4 + 2] = (f1v * e2z - f2v * e1z) / de;     /* dv/dx */
        jac[t * 4 + 3] = (-f1v * e2x + f2v * e1x) / de;    /* dv/dz */
        /* the swirl in the world: E F^-1 swirl */
        {
            float iu = (f2v * m->swirl[0] - f2u * m->swirl[1]) / df;
            float iv = (-f1v * m->swirl[0] + f1u * m->swirl[1]) / df;
            kx = e1x * iu + e2x * iv;
            kz = e1z * iu + e2z * iv;
        }
        spd[nok] = sqrtf(kx * kx + kz * kz);
        til[nok] = sqrtf(fabsf(de / df));
        ok[t] = 1;
        nok++;
        if (a[0] < xmin) xmin = a[0]; if (a[0] > xmax) xmax = a[0];
        if (b[0] < xmin) xmin = b[0]; if (b[0] > xmax) xmax = b[0];
        if (c[0] < xmin) xmin = c[0]; if (c[0] > xmax) xmax = c[0];
        if (a[2] < zmin) zmin = a[2]; if (a[2] > zmax) zmax = a[2];
        if (b[2] < zmin) zmin = b[2]; if (b[2] > zmax) zmax = b[2];
        if (c[2] < zmin) zmin = c[2]; if (c[2] > zmax) zmax = c[2];
        if (ua[0] < umin) umin = ua[0]; if (ua[0] > umax) umax = ua[0];
        if (ub[0] < umin) umin = ub[0]; if (ub[0] > umax) umax = ub[0];
        if (uc[0] < umin) umin = uc[0]; if (uc[0] > umax) umax = uc[0];
        if (ua[1] < vmin) vmin = ua[1]; if (ua[1] > vmax) vmax = ua[1];
        if (ub[1] < vmin) vmin = ub[1]; if (ub[1] > vmax) vmax = ub[1];
        if (uc[1] < vmin) vmin = uc[1]; if (uc[1] > vmax) vmax = uc[1];
    }
    if (!nok || umax - umin < 1e-6f || vmax - vmin < 1e-6f) {
        res = fallback(m, out);
        goto done;
    }
    {
        float *sp2 = (float *)malloc(nok * sizeof(float));
        if (!sp2)
            goto done;
        memcpy(sp2, spd, nok * sizeof(float));
        out->speed = median_of(sp2, nok);
        memcpy(sp2, til, nok * sizeof(float));
        out->tile = median_of(sp2, nok);
        free(sp2);
    }

    /* 2. The grid: water cells, their height, the swirl's way there. */
    cell = (xmax - xmin > zmax - zmin ? xmax - xmin : zmax - zmin)
           / (float)WFLOW_GRID;
    if (cell < 1.0f)
        cell = 1.0f;
    gw = (uint32_t)ceilf((xmax - xmin) / cell) + 3;
    gh = (uint32_t)ceilf((zmax - zmin) / cell) + 3;
    x0 = xmin - cell;
    z0 = zmin - cell;
    in = (uint8_t *)calloc((size_t)gw * gh, 1);
    hgt = (float *)calloc((size_t)gw * gh, sizeof(float));
    hs = (float *)calloc((size_t)gw * gh, sizeof(float));
    dist = (float *)calloc((size_t)gw * gh, sizeof(float));
    gdir = (float *)calloc((size_t)gw * gh * 2, sizeof(float));
    ten = (float *)calloc((size_t)gw * gh * 2, sizeof(float));
    dir = (float *)calloc((size_t)gw * gh * 2, sizeof(float));
    pref = (float *)calloc((size_t)gw * gh * 2, sizeof(float));
    tmp = (float *)calloc((size_t)gw * gh * 2, sizeof(float));
    sgn = (signed char *)calloc((size_t)gw * gh, 1);
    nsg = (signed char *)calloc((size_t)gw * gh, 1);
    if (!in || !hgt || !hs || !dist || !gdir || !ten || !dir || !pref || !tmp
        || !sgn || !nsg)
        goto done;
    for (t = 0; t < m->ntri; t++) {
        const uint32_t *ix = &m->tri[t * 3];
        const float *a, *b, *c;
        float area, kx, kz;
        int cx0, cx1, cz0, cz1;
        if (!ok[t])
            continue;
        a = m->pos[ix[0]]; b = m->pos[ix[1]]; c = m->pos[ix[2]];
        area = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
        {   /* the swirl's way on this triangle (step 1 again) */
            const float *ua = m->uv[ix[0]], *ub = m->uv[ix[1]], *uc = m->uv[ix[2]];
            float f1u = ub[0] - ua[0], f1v = ub[1] - ua[1];
            float f2u = uc[0] - ua[0], f2v = uc[1] - ua[1];
            float df = f1u * f2v - f2u * f1v;
            float iu = (f2v * m->swirl[0] - f2u * m->swirl[1]) / df;
            float iv = (-f1v * m->swirl[0] + f1u * m->swirl[1]) / df;
            kx = (b[0] - a[0]) * iu + (c[0] - a[0]) * iv;
            kz = (b[2] - a[2]) * iu + (c[2] - a[2]) * iv;
            norm2(&kx, &kz);
        }
        cx0 = (int)floorf((fminf(fminf(a[0], b[0]), c[0]) - x0) / cell);
        cx1 = (int)ceilf((fmaxf(fmaxf(a[0], b[0]), c[0]) - x0) / cell);
        cz0 = (int)floorf((fminf(fminf(a[2], b[2]), c[2]) - z0) / cell);
        cz1 = (int)ceilf((fmaxf(fmaxf(a[2], b[2]), c[2]) - z0) / cell);
        if (cx0 < 0) cx0 = 0;
        if (cz0 < 0) cz0 = 0;
        if (cx1 >= (int)gw) cx1 = (int)gw - 1;
        if (cz1 >= (int)gh) cz1 = (int)gh - 1;
        for (y = cz0; y <= cz1; y++)
            for (x = cx0; x <= cx1; x++) {
                float px = x0 + ((float)x + 0.5f) * cell;
                float pz = z0 + ((float)y + 0.5f) * cell;
                float w0 = (b[0] - px) * (c[2] - pz) - (c[0] - px) * (b[2] - pz);
                float w1 = (c[0] - px) * (a[2] - pz) - (a[0] - px) * (c[2] - pz);
                float w2 = (a[0] - px) * (b[2] - pz) - (b[0] - px) * (a[2] - pz);
                uint32_t at = (uint32_t)y * gw + (uint32_t)x;
                if (area > 0.0f ? (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f)
                                : (w0 > 0.0f || w1 > 0.0f || w2 > 0.0f))
                    continue;
                hgt[at] = (w0 * a[1] + w1 * b[1] + w2 * c[1]) / area;
                gdir[at * 2] = kx;
                gdir[at * 2 + 1] = kz;
                in[at] = 1;
            }
    }
    for (i = 0; i < gw * gh; i++)
        out->cells += in[i];
    if (!out->cells) {
        res = fallback(m, out);
        goto done;
    }

    /* 3. Distance to the bank (cells; chamfer 1 / sqrt 2, two passes). */
    for (i = 0; i < gw * gh; i++)
        dist[i] = in[i] ? 1e9f : 0.0f;
    for (y = 1; y < (int)gh - 1; y++)
        for (x = 1; x < (int)gw - 1; x++) {
            float *d = &dist[y * gw + x];
            if (*d == 0.0f) continue;
            *d = fminf(*d, dist[y * gw + x - 1] + 1.0f);
            *d = fminf(*d, dist[(y - 1) * gw + x] + 1.0f);
            *d = fminf(*d, dist[(y - 1) * gw + x - 1] + 1.41421f);
            *d = fminf(*d, dist[(y - 1) * gw + x + 1] + 1.41421f);
        }
    for (y = (int)gh - 2; y >= 1; y--)
        for (x = (int)gw - 2; x >= 1; x--) {
            float *d = &dist[y * gw + x];
            if (*d == 0.0f) continue;
            *d = fminf(*d, dist[y * gw + x + 1] + 1.0f);
            *d = fminf(*d, dist[(y + 1) * gw + x] + 1.0f);
            *d = fminf(*d, dist[(y + 1) * gw + x + 1] + 1.41421f);
            *d = fminf(*d, dist[(y + 1) * gw + x - 1] + 1.41421f);
        }

    /* Height smoothed over 5 x 5 water cells. */
    for (y = 0; y < (int)gh; y++)
        for (x = 0; x < (int)gw; x++) {
            float s = 0.0f, n = 0.0f;
            int dx, dy;
            if (!in[y * gw + x]) continue;
            for (dy = -2; dy <= 2; dy++)
                for (dx = -2; dx <= 2; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= (int)gw || yy >= (int)gh
                        || !in[yy * gw + xx]) continue;
                    s += hgt[yy * gw + xx];
                    n += 1.0f;
                }
            hs[y * gw + x] = s / n;
        }

    /* The bank's axis (doubled angles of the distance's gradient turned a
     * quarter round), averaged over the cells near by. */
    for (y = 1; y < (int)gh - 1; y++)
        for (x = 1; x < (int)gw - 1; x++) {
            uint32_t at = (uint32_t)y * gw + (uint32_t)x;
            float gx, gz, ax, az;
            if (!in[at]) continue;
            gx = (dist[at + 1] - dist[at - 1]) * 0.5f;
            gz = (dist[at + gw] - dist[at - gw]) * 0.5f;
            ax = -gz;
            az = gx;
            ten[at * 2] = ax * ax - az * az;
            ten[at * 2 + 1] = 2.0f * ax * az;
        }
    blur2(ten, in, gw, gh, 3, 3, tmp);

    /* 4. Each cell's preferred way: downhill, else the swirl's. */
    for (y = 0; y < (int)gh; y++)
        for (x = 0; x < (int)gw; x++) {
            uint32_t at = (uint32_t)y * gw + (uint32_t)x;
            float sx = 0.0f, sz = 0.0f, s, ws, px, pz;
            if (!in[at]) continue;
            if (x > 0 && x < (int)gw - 1) {
                int l = in[at - 1], r = in[at + 1];
                if (l && r) sx = (hs[at + 1] - hs[at - 1]) / (2.0f * cell);
                else if (r) sx = (hs[at + 1] - hs[at]) / cell;
                else if (l) sx = (hs[at] - hs[at - 1]) / cell;
            }
            if (y > 0 && y < (int)gh - 1) {
                int l = in[at - gw], r = in[at + gw];
                if (l && r) sz = (hs[at + gw] - hs[at - gw]) / (2.0f * cell);
                else if (r) sz = (hs[at + gw] - hs[at]) / cell;
                else if (l) sz = (hs[at] - hs[at - gw]) / cell;
            }
            s = sqrtf(sx * sx + sz * sz);
            ws = smooth01(WF_SLOPE_LO, WF_SLOPE_HI, s);
            px = -sx;
            pz = -sz;
            norm2(&px, &pz);
            px = ws * px + (1.0f - ws) * gdir[at * 2];
            pz = ws * pz + (1.0f - ws) * gdir[at * 2 + 1];
            norm2(&px, &pz);
            pref[at * 2] = px;
            pref[at * 2 + 1] = pz;
            hgt[at] = ws;               /* kept for step 6 (heights done) */
            if (ws > 0.5f)
                out->sloped++;
        }

    /* 5. The axis one way round. */
    for (i = 0; i < gw * gh; i++) {
        float a;
        if (!in[i]) continue;
        a = 0.5f * atan2f(ten[i * 2 + 1], ten[i * 2]);
        dir[i * 2] = cosf(a);
        dir[i * 2 + 1] = sinf(a);
        if (fabsf(ten[i * 2]) + fabsf(ten[i * 2 + 1]) < 1e-6f) {
            dir[i * 2] = pref[i * 2];   /* no bank near enough to tell */
            dir[i * 2 + 1] = pref[i * 2 + 1];
        }
    }
    /* Channels: the half width (the distance to the bank on the middle line,
     * reached by walking uphill on the distance from this cell; a first try
     * looked a fixed way round each cell, which took a wide bend for open
     * water and a big sheet's edge for a channel) no more than half of
     * WF_CHANNEL. */
    chan = (uint8_t *)calloc((size_t)gw * gh, 1);
    queue = (uint32_t *)malloc((size_t)gw * gh * sizeof(uint32_t));
    comp = (uint32_t *)malloc((size_t)gw * gh * sizeof(uint32_t));
    if (!chan || !queue || !comp)
        goto done;
    for (i = 0; i < gw * gh; i++) {
        uint32_t c = i, steps = 0;
        if (!in[i]) continue;
        for (;;) {
            int cx = (int)(c % gw), cy = (int)(c / gw), dx, dy;
            uint32_t best = c;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int xx = cx + dx, yy = cy + dy;
                    uint32_t n;
                    if (xx < 0 || yy < 0 || xx >= (int)gw || yy >= (int)gh)
                        continue;
                    n = (uint32_t)yy * gw + (uint32_t)xx;
                    if (dist[n] > dist[best]) best = n;
                }
            if (best == c || ++steps > gw + gh)
                break;
            c = best;
        }
        chan[i] = dist[c] * cell * 2.0f <= WF_CHANNEL;
    }
    /* Each channel one way round: passed on from its most certain cell, then
     * the whole of it turned round if most of it disagrees. */
    for (i = 0; i < gw * gh; i++) {
        uint32_t nc = 0, head = 0, tail = 0, best = i, j;
        float bestc = -1.0f, vote = 0.0f;
        if (!chan[i] || sgn[i]) continue;
        comp[nc++] = i;                 /* the channel's cells (8 around) */
        sgn[i] = 2;                     /* 2: in this channel, not yet set */
        for (j = 0; j < nc; j++) {
            uint32_t c = comp[j];
            int cx = (int)(c % gw), cy = (int)(c / gw), dx, dy;
            float conf = fabsf(dir[c * 2] * pref[c * 2]
                               + dir[c * 2 + 1] * pref[c * 2 + 1]);
            if (conf > bestc) { bestc = conf; best = c; }
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int xx = cx + dx, yy = cy + dy;
                    uint32_t n;
                    if (xx < 0 || yy < 0 || xx >= (int)gw || yy >= (int)gh)
                        continue;
                    n = (uint32_t)yy * gw + (uint32_t)xx;
                    if (chan[n] && !sgn[n]) {
                        sgn[n] = 2;
                        comp[nc++] = n;
                    }
                }
        }
        sgn[best] = 1;
        queue[tail++] = best;
        while (head < tail) {
            uint32_t c = queue[head++];
            int cx = (int)(c % gw), cy = (int)(c / gw), dx, dy;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int xx = cx + dx, yy = cy + dy, ex, ey;
                    uint32_t n;
                    float mx = 0.0f, mz = 0.0f;
                    if (xx < 0 || yy < 0 || xx >= (int)gw || yy >= (int)gh)
                        continue;
                    n = (uint32_t)yy * gw + (uint32_t)xx;
                    if (sgn[n] != 2) continue;
                    for (ey = -1; ey <= 1; ey++)    /* its set neighbours */
                        for (ex = -1; ex <= 1; ex++) {
                            int x2 = xx + ex, y2 = yy + ey;
                            uint32_t q;
                            if (x2 < 0 || y2 < 0 || x2 >= (int)gw || y2 >= (int)gh)
                                continue;
                            q = (uint32_t)y2 * gw + (uint32_t)x2;
                            if (sgn[q] != 1 && sgn[q] != -1) continue;
                            mx += (float)sgn[q] * dir[q * 2];
                            mz += (float)sgn[q] * dir[q * 2 + 1];
                        }
                    sgn[n] = dir[n * 2] * mx + dir[n * 2 + 1] * mz >= 0.0f ? 1 : -1;
                    queue[tail++] = n;
                }
        }
        for (j = 0; j < nc; j++) {
            uint32_t c = comp[j];
            if (sgn[c] == 2) sgn[c] = 1;
            vote += (float)sgn[c] * (dir[c * 2] * pref[c * 2]
                                     + dir[c * 2 + 1] * pref[c * 2 + 1])
                    * (1.0f + 4.0f * hgt[c]);
        }
        if (vote < 0.0f)
            for (j = 0; j < nc; j++)
                sgn[comp[j]] = (signed char)-sgn[comp[j]];
        out->channels++;
    }
    /* Wide water: each cell's own preference where it is clear (the
     * channels already set), passed on to the cells in between. */
    for (i = 0; i < gw * gh; i++) {
        float d;
        if (!in[i] || chan[i]) continue;
        d = dir[i * 2] * pref[i * 2] + dir[i * 2 + 1] * pref[i * 2 + 1];
        sgn[i] = d >= 0.5f ? 1 : d <= -0.5f ? -1 : 0;
    }
    for (pass = 0; pass < (int)(gw + gh) * 2; pass++) {
        changed = 0;
        memcpy(nsg, sgn, (size_t)gw * gh);
        for (y = 1; y < (int)gh - 1; y++)
            for (x = 1; x < (int)gw - 1; x++) {
                uint32_t at = (uint32_t)y * gw + (uint32_t)x;
                float mx = 0.0f, mz = 0.0f, d;
                int dx, dy;
                if (!in[at] || sgn[at]) continue;
                for (dy = -1; dy <= 1; dy++)
                    for (dx = -1; dx <= 1; dx++) {
                        uint32_t n = at + (uint32_t)(dy * (int)gw + dx);
                        if (!sgn[n]) continue;
                        mx += (float)sgn[n] * dir[n * 2];
                        mz += (float)sgn[n] * dir[n * 2 + 1];
                    }
                d = dir[at * 2] * mx + dir[at * 2 + 1] * mz;
                if (fabsf(d) > 1e-3f) {
                    nsg[at] = d > 0.0f ? 1 : -1;
                    changed = 1;
                }
            }
        memcpy(sgn, nsg, (size_t)gw * gh);
        if (!changed)
            break;
    }

    /* 6. The direction: along the bank near one, the swirl's in open water,
     * downhill where it slopes. */
    for (i = 0; i < gw * gh; i++) {
        float ox, oz, wb, ws, fx, fz, d;
        if (!in[i]) continue;
        d = dir[i * 2] * pref[i * 2] + dir[i * 2 + 1] * pref[i * 2 + 1];
        if (!sgn[i])
            sgn[i] = d >= 0.0f ? 1 : -1;
        else if ((d < 0.0f) != (sgn[i] < 0) && fabsf(d) > 0.2f)
            out->flipped++;             /* turned by its channel, not its own */
        ox = (float)sgn[i] * dir[i * 2];
        oz = (float)sgn[i] * dir[i * 2 + 1];
        wb = 1.0f - smooth01(WF_BANK_NEAR, WF_BANK_FAR, dist[i] * cell);
        ws = hgt[i];
        fx = wb * ox + (1.0f - wb) * gdir[i * 2];
        fz = wb * oz + (1.0f - wb) * gdir[i * 2 + 1];
        fx = ws * pref[i * 2] + (1.0f - ws) * fx;
        fz = ws * pref[i * 2 + 1] + (1.0f - ws) * fz;
        norm2(&fx, &fz);
        dir[i * 2] = fx;
        dir[i * 2 + 1] = fz;
        if (ws <= 0.5f) {
            if (wb > 0.5f)
                out->banked++;
            else
                out->open++;
        }
    }
    blur2(dir, in, gw, gh, 2, 2, tmp);
    for (i = 0; i < gw * gh; i++)
        if (in[i])
            norm2(&dir[i * 2], &dir[i * 2 + 1]);

    /* 7. The map in the swirl's coordinates. */
    tu = (umax - umin > vmax - vmin ? umax - umin : vmax - vmin)
         / (float)WFLOW_MAP;
    mw = (uint32_t)ceilf((umax - umin) / tu) + 3;
    mh = (uint32_t)ceilf((vmax - vmin) / tu) + 3;
    out->uv0[0] = umin - tu;
    out->uv0[1] = vmin - tu;
    out->uvk[0] = 1.0f / ((float)mw * tu);
    out->uvk[1] = 1.0f / ((float)mh * tu);
    out->w = mw;
    out->h = mh;
    out->v = (float *)calloc((size_t)mw * mh * 2, sizeof(float));
    mv = (float *)calloc((size_t)mw * mh * 2, sizeof(float));
    hits = (uint16_t *)calloc((size_t)mw * mh, sizeof(uint16_t));
    if (!out->v || !mv || !hits)
        goto done;
    {
        float *wx = (float *)calloc((size_t)mw * mh * 2, sizeof(float));
        if (!wx)
            goto done;
        for (t = 0; t < m->ntri; t++) {
            const uint32_t *ix = &m->tri[t * 3];
            const float *ua, *ub, *uc, *a, *b, *c, *J;
            float area;
            int cx0, cx1, cz0, cz1;
            if (!ok[t]) continue;
            ua = m->uv[ix[0]]; ub = m->uv[ix[1]]; uc = m->uv[ix[2]];
            a = m->pos[ix[0]]; b = m->pos[ix[1]]; c = m->pos[ix[2]];
            J = &jac[t * 4];
            area = (ub[0] - ua[0]) * (uc[1] - ua[1]) - (uc[0] - ua[0]) * (ub[1] - ua[1]);
            cx0 = (int)floorf((fminf(fminf(ua[0], ub[0]), uc[0]) - out->uv0[0]) / tu);
            cx1 = (int)ceilf((fmaxf(fmaxf(ua[0], ub[0]), uc[0]) - out->uv0[0]) / tu);
            cz0 = (int)floorf((fminf(fminf(ua[1], ub[1]), uc[1]) - out->uv0[1]) / tu);
            cz1 = (int)ceilf((fmaxf(fmaxf(ua[1], ub[1]), uc[1]) - out->uv0[1]) / tu);
            if (cx0 < 0) cx0 = 0;
            if (cz0 < 0) cz0 = 0;
            if (cx1 >= (int)mw) cx1 = (int)mw - 1;
            if (cz1 >= (int)mh) cz1 = (int)mh - 1;
            for (y = cz0; y <= cz1; y++)
                for (x = cx0; x <= cx1; x++) {
                    float pu = out->uv0[0] + ((float)x + 0.5f) * tu;
                    float pv = out->uv0[1] + ((float)y + 0.5f) * tu;
                    float w0 = (ub[0] - pu) * (uc[1] - pv) - (uc[0] - pu) * (ub[1] - pv);
                    float w1 = (uc[0] - pu) * (ua[1] - pv) - (ua[0] - pu) * (uc[1] - pv);
                    float w2 = (ua[0] - pu) * (ub[1] - pv) - (ub[0] - pu) * (ua[1] - pv);
                    float gx, gz, fx, fz, dx, dz, sw = 0.0f;
                    uint32_t at = (uint32_t)y * mw + (uint32_t)x;
                    int ix0, iz0;
                    if (area > 0.0f ? (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f)
                                    : (w0 > 0.0f || w1 > 0.0f || w2 > 0.0f))
                        continue;
                    gx = (w0 * a[0] + w1 * b[0] + w2 * c[0]) / area;
                    gz = (w0 * a[2] + w1 * b[2] + w2 * c[2]) / area;
                    /* the grid's direction there, bilinear over water cells */
                    fx = (gx - x0) / cell - 0.5f;
                    fz = (gz - z0) / cell - 0.5f;
                    ix0 = (int)floorf(fx);
                    iz0 = (int)floorf(fz);
                    dx = 0.0f;
                    dz = 0.0f;
                    for (k = 0; k < 4; k++) {
                        int xx = ix0 + (k & 1), zz = iz0 + (k >> 1);
                        float wgt = ((k & 1) ? fx - (float)ix0 : 1.0f - (fx - (float)ix0))
                                  * ((k >> 1) ? fz - (float)iz0 : 1.0f - (fz - (float)iz0));
                        if (xx < 0 || zz < 0 || xx >= (int)gw || zz >= (int)gh
                            || !in[zz * gw + xx] || wgt <= 0.0f) continue;
                        dx += wgt * dir[(zz * gw + xx) * 2];
                        dz += wgt * dir[(zz * gw + xx) * 2 + 1];
                        sw += wgt;
                    }
                    if (sw <= 0.0f) {           /* off the grid's water: the swirl */
                        float f1u = ub[0] - ua[0], f1v = ub[1] - ua[1];
                        float f2u = uc[0] - ua[0], f2v = uc[1] - ua[1];
                        float df = f1u * f2v - f2u * f1v;
                        float iu = (f2v * m->swirl[0] - f2u * m->swirl[1]) / df;
                        float iv = (-f1v * m->swirl[0] + f1u * m->swirl[1]) / df;
                        dx = (b[0] - a[0]) * iu + (c[0] - a[0]) * iv;
                        dz = (b[2] - a[2]) * iu + (c[2] - a[2]) * iv;
                    }
                    norm2(&dx, &dz);
                    dx *= out->speed;
                    dz *= out->speed;
                    /* the same texel already from a far-off triangle: the
                     * coordinates cover one another */
                    if (hits[at]) {
                        float ox = wx[at * 2] / hits[at], oz = wx[at * 2 + 1] / hits[at];
                        if (fabsf(ox - gx) + fabsf(oz - gz) > 4.0f * cell)
                            overlap++;
                    } else {
                        filled++;
                    }
                    if (hits[at] < 60000) {
                        hits[at]++;
                        wx[at * 2] += gx;
                        wx[at * 2 + 1] += gz;
                        mv[at * 2] += J[0] * dx + J[1] * dz;
                        mv[at * 2 + 1] += J[2] * dx + J[3] * dz;
                    }
                }
        }
        free(wx);
    }
    if (!filled || overlap * 50u > filled) {   /* more than 2 % covered twice */
        res = fallback(m, out);
        goto done;
    }
    for (i = 0; i < mw * mh; i++)
        if (hits[i]) {
            out->v[i * 2] = mv[i * 2] / hits[i];
            out->v[i * 2 + 1] = mv[i * 2 + 1] / hits[i];
        }
    /* Texels off the mesh: their neighbours' value, ring by ring; the rest
     * (far off) the swirl's own. */
    for (pass = 0; pass < 6; pass++) {
        memset(mv, 0, (size_t)mw * mh * 2 * sizeof(float));
        for (y = 0; y < (int)mh; y++)
            for (x = 0; x < (int)mw; x++) {
                uint32_t at = (uint32_t)y * mw + (uint32_t)x;
                float sx = 0.0f, sz = 0.0f, n = 0.0f;
                int dx, dy;
                if (hits[at]) continue;
                for (dy = -1; dy <= 1; dy++)
                    for (dx = -1; dx <= 1; dx++) {
                        int xx = x + dx, yy = y + dy;
                        if (xx < 0 || yy < 0 || xx >= (int)mw || yy >= (int)mh
                            || !hits[yy * mw + xx]) continue;
                        sx += out->v[(yy * mw + xx) * 2];
                        sz += out->v[(yy * mw + xx) * 2 + 1];
                        n += 1.0f;
                    }
                if (n > 0.0f) {
                    mv[at * 2] = sx / n;
                    mv[at * 2 + 1] = sz / n;
                    hits[at] = 0xFFFF;  /* set this pass (below) */
                }
            }
        for (i = 0; i < mw * mh; i++)
            if (hits[i] == 0xFFFF) {
                out->v[i * 2] = mv[i * 2];
                out->v[i * 2 + 1] = mv[i * 2 + 1];
                hits[i] = 1;
            }
    }
    for (i = 0; i < mw * mh; i++)
        if (!hits[i]) {
            out->v[i * 2] = m->swirl[0];
            out->v[i * 2 + 1] = m->swirl[1];
        }
    res = 1;

done:
    if (!res && out->v) {
        free(out->v);
        out->v = NULL;
    }
    free(jac); free(spd); free(til); free(ok); free(in); free(hgt); free(hs);
    free(dist); free(gdir); free(ten); free(dir); free(pref); free(tmp);
    free(sgn); free(nsg); free(mv); free(hits); free(chan); free(queue);
    free(comp);
    return res;
}

/* A small fixed random sequence (no platform's rand: the same pattern on
 * every machine). */
static uint32_t wf_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

void wflow_ripples(int8_t *out, uint32_t size, uint32_t seed)
{
    enum { WAVES = 28 };
    float kx[WAVES], ky[WAVES], amp[WAVES], ph[WAVES], mx = 1e-9f;
    float *sl;
    uint32_t s = seed * 2654435761u + 12345u, i, x, y;
    int w;

    for (w = 0; w < WAVES; w++) {
        /* whole wave numbers, so the pattern tiles: most about 12 waves a
         * side (8-16), a few finer ones (20-36) at less height */
        float lo = w < 20 ? 8.0f : 20.0f, hi = w < 20 ? 16.0f : 36.0f;
        float k = lo + (hi - lo) * (float)(wf_rand(&s) & 0xFFFF) / 65535.0f;
        double a = (double)(wf_rand(&s) & 0xFFFF) / 65536.0 * 2.0 * WF_PI;
        kx[w] = (float)floor(k * cos(a) + 0.5);
        ky[w] = (float)floor(k * sin(a) + 0.5);
        if (kx[w] == 0.0f && ky[w] == 0.0f)
            kx[w] = lo;
        amp[w] = (w < 20 ? 1.0f : 0.35f) / sqrtf(kx[w] * kx[w] + ky[w] * ky[w]);
        ph[w] = (float)((double)(wf_rand(&s) & 0xFFFF) / 65536.0 * 2.0 * WF_PI);
    }
    sl = (float *)malloc((size_t)size * size * 2 * sizeof(float));
    if (!sl) {
        memset(out, 0, (size_t)size * size * 2);
        return;
    }
    for (y = 0; y < size; y++)
        for (x = 0; x < size; x++) {
            float gx = 0.0f, gy = 0.0f;
            for (w = 0; w < WAVES; w++) {
                float arg = (float)(2.0 * WF_PI) * (kx[w] * (float)x + ky[w] * (float)y)
                            / (float)size + ph[w];
                float c = cosf(arg) * amp[w];
                gx += c * kx[w];
                gy += c * ky[w];
            }
            i = (y * size + x) * 2;
            sl[i] = gx;
            sl[i + 1] = gy;
            if (fabsf(gx) > mx) mx = fabsf(gx);
            if (fabsf(gy) > mx) mx = fabsf(gy);
        }
    for (i = 0; i < size * size * 2; i++) {
        float v = sl[i] / mx * 127.0f;
        out[i] = (int8_t)(v > 127.0f ? 127 : v < -127.0f ? -127 : (int)lrintf(v));
    }
    free(sl);
}
