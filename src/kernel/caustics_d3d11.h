/**
 * Light ripples on the ground under water, drawn by the host (D3D11 back end;
 * caustics_d3d11.c): the pattern, made once by code, for better water's
 * shader (NV_HOST_FX_WATER_COPY p19-p22), and the pass for a camera under
 * water (NV_HOST_FX_CAUSTICS, nv2a_pb_state.h).
 */
#ifndef CAUSTICS_D3D11_H
#define CAUSTICS_D3D11_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

/* The two float4s hostfx_caustics.h's cau_light takes: q (1 / tile size,
 * mean, strength, 0) and v (the layers' places). */
#define CAUSTICS_FLOATS 8

/* The pattern and its sampler, once; 0: could not be made (said once). */
int caustics_setup(ID3D11Device *dev);

/* clock: the title's, seconds; strength 0..1; size: a tile's side in world
 * units; speed: 1 = our own. After caustics_setup. */
void caustics_values(float clock, float strength, float size, float speed,
                     float out[CAUSTICS_FLOATS]);

/* The pattern at t23 and its sampler at s7 for a pixel shader. */
void caustics_bind(ID3D11DeviceContext *ctx);

typedef struct {
    float q[CAUSTICS_FLOATS];           /* caustics_values */
    float line;                         /* the water's surface, world height */
    float reach;                        /* world units after which it is weakened
                                         * to a third (the murk) */
} CausticsParams;

/* The pass over the rectangle x0,y0 w x h (host pixels) of colour view rtv,
 * from its depth buffer (depth, the same size): what lies below the line and
 * faces up gets the net. cbuffer Eye must be bound at the pixel stage's b7
 * (eye_bind). Sets every other piece of state it uses, leaves no target or
 * view bound. 1 when drawn. */
int caustics_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                  ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *depth,
                  UINT x0, UINT y0, UINT w, UINT h, const CausticsParams *p);

#endif

#endif
