/**
 * The picture mirrored left to right by the host (D3D11 back end; mirror_d3d11.c): a host effect
 * (NV_HOST_FX_MIRROR, nv2a_pb_state.h) a game sends where its 3D picture is done, for a mirror mode.
 */
#ifndef MIRROR_D3D11_H
#define MIRROR_D3D11_H

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

/* The rectangle x0,y0 w x h (host pixels) of colour surface tex (its view rtv) flipped left to right, in
 * place (a copy, then one draw back). Sets every piece of pipeline state it uses and leaves no target or
 * view bound. 1 when drawn; 0 when it could not be (said once). */
int mirror_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                ID3D11RenderTargetView *rtv, UINT x0, UINT y0, UINT w, UINT h);

#endif

#endif
