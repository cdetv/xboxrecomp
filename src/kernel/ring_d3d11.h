/**
 * A ring of light on the ground of the world, drawn by the host (D3D11 back
 * end; ring_d3d11.c): a host effect (NV_HOST_FX_RING, nv2a_pb_state.h) a
 * game asks for once a view's 3D picture is drawn, for a zone on a map.
 */
#ifndef RING_D3D11_H
#define RING_D3D11_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include "hostfx_pass.h"

#define RING_POINTS 64
#define RING_SIDES  16

typedef struct {
    float at[3];                /* the middle, world */
    float radius;               /* world units */
    float height;               /* the wall's */
    float colour[3];            /* 0..1 */
    float strength;             /* 1 = our own */
    float time;                 /* seconds: the pulse and the drift */
    float ground[RING_POINTS];  /* the ground's height over at[1] on the
                                 * circle: point k at angle 2 pi k / 64, x cos,
                                 * z sin; with sides: k 64ths of the way
                                 * round from corner 0 */
    int sides;                  /* 0 = a circle, else 3 to RING_SIDES: straight
                                 * sides instead, radius = the farthest corner */
    float corner[RING_SIDES][2];        /* x z from the middle, in order */
} RingParams;

/* The ring over the eye's rectangle of colour view rtv, hidden behind what
 * depth (its depth buffer, the same size) holds nearer. cbuffer Eye must be
 * bound at the pixel stage's b7. Writes RGB only; sets every other piece of
 * state it uses and leaves no target or view bound. 1 when drawn or not in
 * view; 0 when it could not be (said once). */
int ring_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
              ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *depth,
              const HfxEye *eye, const RingParams *p);

#endif

#endif
