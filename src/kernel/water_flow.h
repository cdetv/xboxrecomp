/**
 * Better water's flow (Conker to-do 55, step 5): which way the ripples on a
 * water mesh drift, worked out once from the mesh itself, and the ripple
 * pattern. Plain C, no graphics: nv2a_draw_d3d11.c feeds it a water batch's
 * vertices and makes textures of the results.
 *
 * A title's water swirl scrolls its own texture coordinates at a fixed rate,
 * one direction for the whole mesh: on a winding river it runs along some
 * stretches and across (or up) others (Conker's DogFish river and Windmill
 * stream, 2026-11-28). The flow map turns that into a current that follows
 * the water: along the banks where they are near, downhill where the water
 * slopes, the swirl's own direction in open water, kept one way round along
 * a channel. It is made in the swirl's coordinates (without its scroll), so
 * the shader reads it at the coordinates it already has.
 */
#ifndef WATER_FLOW_H
#define WATER_FLOW_H

#include <stdint.h>

#define WFLOW_GRID 128u                 /* the level-space grid's longer side */
#define WFLOW_MAP  128u                 /* the flow map's longer side */
#define WFLOW_RIPPLES 256u              /* the ripple texture's side */

typedef struct {
    const float (*pos)[3];              /* vertices in world units, y up */
    const float (*uv)[2];               /* the swirl's coordinates, no scroll */
    uint32_t nv;
    const uint32_t *tri;                /* index triples into pos / uv */
    uint32_t ntri;
    float swirl[2];                     /* the swirl pattern's motion in uv a
                                         * second (minus the scroll's rate) */
} WFlowMesh;

typedef struct {
    float uv0[2];                       /* map coordinates = (uv - uv0) * uvk */
    float uvk[2];
    uint32_t w, h;                      /* the map's size in texels */
    float *v;                           /* w * h * 2: uv a second, the current */
    float tile;                         /* world units per 1.0 of uv (median) */
    float speed;                        /* the swirl's speed, world units / s */
    uint32_t cells, sloped, banked, open, flipped;  /* the grid, for the log */
    uint32_t channels;                  /* channels turned one way round */
    int fallback;                       /* 1: one value, the swirl's own
                                         * (the mesh's uv overlap, or none) */
} WFlowMap;

/* The flow map of mesh m into out (out->v allocated; wflow_free). Returns 1;
 * with out->fallback set the map is 1 x 1 and holds the swirl's own motion,
 * as the title draws it (no triangles, a degenerate layout, coordinates
 * that cover one another). Returns 0 only when out of memory. */
int wflow_build(const WFlowMesh *m, WFlowMap *out);
void wflow_free(WFlowMap *map);

/* The ripple pattern: a tiling size x size field of slopes (x, y) as signed
 * bytes, two a texel, its waves about size / 12 texels long; the same for a
 * seed every time. */
void wflow_ripples(int8_t *out, uint32_t size, uint32_t seed);

#endif
