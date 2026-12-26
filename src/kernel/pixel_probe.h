/*
 * "What is at this pixel" (NV_HOST_FX_PROBE, nv2a_pb_state.h): a title's own debug tool. While a frame is probed, every
 * draw is done once more into nothing (no colour, no depth or stencil writes) with a scissor of one pixel and an
 * occlusion query round it: what passes there is on the list, in the order drawn, so the last solid one is what the
 * picture shows. Read back a frame or more later, without waiting for the GPU. D3D11 back end only.
 */
#ifndef XBOX_PIXEL_PROBE_H
#define XBOX_PIXEL_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_PROBE_HITS 24

typedef struct {
    uint32_t draw;              /* its place among the draws since the start mark */
    uint32_t who, num;          /* the last NV_HOST_FX_WHO before it (0, 0: none) */
    int      solid;             /* writes depth and does not blend */
    struct {
        char     src;           /* 'G' the guest's, 'S' / 'Z' a surface or depth buffer drawn before, 'M' a movie, '-' none */
        uint32_t w, h, fmt;     /* fmt: the guest's texture format byte */
        uint64_t name;          /* its name for replacement textures (tex_replace.h), 0 = none */
    } tex[4];
} XboxProbeHit;

/* The last answer, front to back (at most max, and XBOX_PROBE_HITS); *serial goes up by one with each, 0 = none yet.
 * *draws: how many draws were tried. Any thread. */
int xbox_ProbeResult(XboxProbeHit *out, int max, uint32_t *serial, uint32_t *draws);

#ifdef __cplusplus
}
#endif

#endif
