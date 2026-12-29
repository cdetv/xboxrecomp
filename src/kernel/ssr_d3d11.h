/**
 * Reflections on calm water drawn by the host (D3D11 back end; ssr_d3d11.c):
 * a host effect (NV_HOST_FX_REFLECT, nv2a_pb_state.h) a game asks for once a
 * view's 3D picture is drawn. Which pixels are water, and how it lies there,
 * is written by better water's shader while it draws (K_REFL), into the mask
 * this file keeps.
 */
#ifndef SSR_D3D11_H
#define SSR_D3D11_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include "hostfx_pass.h"

/* The mask of a surface tw x th, made when first asked for: RGBA16F, x / y
 * the water's slope (world units up per unit across, along world x and z),
 * z its distance in front of the camera, w how much it reflects (0 not
 * water, 1 calm). NULL: could not be made. */
HfxTex *ssr_mask(ID3D11Device *dev, UINT tw, UINT th);

typedef struct {
    int quality;                /* 1 low (half size, 16 steps), 2 high */
    float ripple;               /* the slopes times this (1 = as marked) */
    unsigned flags;             /* NV_HOST_REFLECT_* */
} SsrParams;

/* The reflections over the eye's rectangle of colour view rtv (srv the same
 * surface to read), from its depth buffer depth and the mask, all the same
 * size. cbuffer Eye must be bound at the pixel stage's b7. Writes RGB only;
 * sets every other piece of state it uses and leaves no target or view
 * bound. 1 when drawn; 0 when it could not be (said once). */
int ssr_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
             ID3D11RenderTargetView *rtv, ID3D11ShaderResourceView *srv,
             ID3D11ShaderResourceView *depth, const HfxEye *eye,
             const SsrParams *p);

#endif

#endif
