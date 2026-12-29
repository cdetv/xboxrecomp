/**
 * Sun shafts drawn by the host (D3D11 back end; sunshafts_d3d11.c): a host
 * effect (NV_HOST_FX_SUNSHAFTS, nv2a_pb_state.h) a game asks for once a
 * view's 3D picture is drawn, with where its sun or moon stands: beams of
 * light past whatever stands before the sky.
 */
#ifndef SUNSHAFTS_D3D11_H
#define SUNSHAFTS_D3D11_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include "hostfx_pass.h"

typedef struct {
    float to_sun[3];            /* world direction towards it */
    float colour[3];            /* the beams' at full strength, 0..1 */
    float bright;               /* a sky this bright (0..1) counts in full */
    unsigned flags;             /* NV_HOST_SHAFTS_* */
} SunShaftsParams;

/* The beams over the eye's rectangle of colour view rtv (srv the same
 * surface to read, tw x th its size), from its depth buffer depth (the same
 * size; the sky is where it holds the far end). Writes RGB only; sets every
 * piece of state it uses and leaves no target or view bound. 1 when drawn or
 * the sun too far out of view (*drawn 0); 0 when it could not be (said
 * once). */
int sunshafts_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                   ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *srv,
                   ID3D11ShaderResourceView *depth, UINT tw, UINT th,
                   const HfxEye *eye, const SunShaftsParams *p, int *drawn);

#endif

#endif
