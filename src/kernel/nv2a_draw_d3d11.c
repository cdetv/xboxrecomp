/**
 * The D3D11 back end of the pushbuffer executor (RECOMP_GPU=d3d11).
 *
 * The software back end (nv2a_draw_sw.c) draws every pixel on the CPU, which
 * caps an in-game frame at a few per second. This one hands the same work to
 * the real GPU: the front end (nv2a_pb_exec.c) still decodes the methods and
 * keeps the state, and this turns clears, batches and flips into D3D11 calls.
 *
 * Built up in steps, each checked against the software path at the same flip
 * (docs: GPU plan in the game repo's architecture notes). Step 1: the device,
 * a swap chain on the framebuffer window, and colour clears into one GPU
 * texture per guest colour surface. Step 2: batches -- vertices still
 * transformed on the CPU by the software path's interpreter, pixels on the
 * GPU with four texture stages, the register combiners (one general shader
 * that reads them from a constant buffer, and one per setup once compiled:
 * ps_spec), alpha test, fog, blend and colour
 * mask. Step 3: a texture that is a GPU surface is sampled from the GPU
 * (render to texture); depth and stencil buffers on the GPU, read back as
 * textures there too; near-plane clipping on the CPU. Not yet: mip levels.
 *
 * Guest surfaces live on the GPU only. Nothing is written back to guest
 * memory, so a title that reads its own pixels back sees whatever was there
 * before; write-back comes with the surface cache proper.
 *
 * RECOMP_FB_DUMP + RECOMP_FB_DUMP_FLIPS dump presented frames exactly as the
 * software path does (24-bit BMPs, same numbering), read back from the GPU, so
 * scripts/compare_frames.py can put the two back ends side by side.
 *
 * RECOMP_GPU=both opens this as a shadow: the software back end keeps the
 * window and its dumps, and this one draws into its own textures only. At
 * every flip the software path dumps, this dumps the same rectangle of the
 * same surface as <RECOMP_FB_DUMP>gpu_NNNNN.bmp with the software dump's
 * number, so any frame of a run -- in-game too -- can be compared.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_pb_state.h"
#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include <emmintrin.h>
#include <dxgi1_4.h>    /* IDXGIAdapter3: video memory use */
#include "postfx_d3d11.h"
#include "dof_d3d11.h"
#include "mirror_d3d11.h"
#include "ao_d3d11.h"
#include "mblur_d3d11.h"
#include "caustics_d3d11.h"
#include "vsync_d3d11.h"
#include "hdr_d3d11.h"
#include "tex_replace.h"
#include "pixel_probe.h"
#include "water_flow.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_FramebufferWindowStart(void);
extern void *xbox_FramebufferWindowHandle(void);
extern void *xbox_FramebufferWindowGpuView(unsigned w, unsigned h);
extern void xbox_FramebufferWindowGpuOwned(int on);

extern int xbox_RenderRes(unsigned *w, unsigned *h);
extern int xbox_SetRenderRes(unsigned w, unsigned h);
extern void xbox_FramebufferWindowShapeChanged(unsigned w, unsigned h);
extern int xbox_FramebufferWindowExclusive(void);
extern void xbox_FramebufferWindowOnFrame(int on);
extern void xbox_FramebufferWindowReplace(void);
extern int xbox_HostIsWine(void);
extern int xbox_FramebufferWindowGpuViewRect(int *x, int *y, int *w, int *h);
/* The window facade (fb_present.c / fb_present_sdl3.c): no window calls here. */
extern int xbox_FramebufferWindowClientSize(void *hwnd, int *w, int *h);
extern int xbox_FramebufferWindowFocus(void *hwnd);
extern int xbox_FramebufferWindowMinimized(void *hwnd);
extern void xbox_FitAspect(int cw, int ch, int w, int h, int *x, int *y,
                           int *fw, int *fh);
extern void xbox_Nv2aIdle(DWORD ms);

/* A host overlay (a settings menu) drawn over each presented frame: called
 * on the executor thread with the back buffer bound to nothing, after the
 * frame is in it and before Present. It must leave the pipeline state as it
 * found it. Nonzero holds the flip: the executor stays at this frame,
 * presenting it again with the overlay about 60 times a second, until the
 * hook returns 0. A held GPU is a paused game -- the title soon waits for
 * the executor, as it would for a slow GPU -- and every D3D11 call stays on
 * this thread. */
typedef int (*xbox_GpuOverlayFn)(void *dev, void *ctx, void *back_rtv,
                                 unsigned w, unsigned h);
static volatile xbox_GpuOverlayFn s_overlay;

void xbox_SetGpuOverlay(xbox_GpuOverlayFn fn)
{
    s_overlay = fn;
}

/* HDR output (hdr_d3d11.c). s_hdr_out is what the swap chain puts out
 * (HDR_OUT_*; its format and colour space follow, swap_format). With the
 * HDR step on for a present (s_hdr_step: HDR out, or RECOMP_HDR=2's mask
 * view on an SDR monitor), the filter chain draws into s_hdr_in (16-bit
 * float, the back buffer's size) instead of the back buffer, the overlay
 * gets s_hdr_in for photos and s_hdr_ui (xbox_GpuOverlayTarget) to draw
 * into, and postfx_hdr maps both onto the back buffer. */
typedef struct {
    ID3D11Texture2D          *tex;
    ID3D11RenderTargetView   *rtv;
    ID3D11ShaderResourceView *srv;
    uint32_t                  w, h;
} HdrTex;
static int        s_hdr_out;         /* HDR_OUT_* */
static int        s_hdr_ever;        /* was ever HDR: colour space set back */
static int        s_hdr_failed;      /* refused: SDR from now on (said) */
static int        s_hdr_step;        /* this present */
static int        s_hdr_ui_used;     /* the overlay asked for s_hdr_ui */
static HdrMonitor s_hdr_mon;
static HdrTex     s_hdr_in, s_hdr_ui;

/* NV_HOST_FX_SCENE_END: a copy of the frame surface when the title's 3D
 * picture is done (copied only while the HDR step runs). Good for the
 * present that follows when it shows the same surface. */
static ID3D11Texture2D          *s_scene_tex;
static ID3D11ShaderResourceView *s_scene_srv;
static uint32_t s_scene_addr, s_scene_pitch;
static int      s_scene_valid;
/* Frame interpolation: a scene-end copy taken since the last NV_INTERP_SAVE
 * (each replay runs the title's stream again, NV_HOST_FX_SCENE_END too, so
 * every picture saved gets the copy it was drawn with: pic_scene_keep). */
static int      s_scene_fresh;

/* What shown_to_back drew last: the shown surface's rectangle (host
 * pixels) onto the target's rectangle; s_map_ok 0 when nothing was. */
static float s_map_src[4], s_map_dst[4];
static int   s_map_ok;

/* NV_HOST_FX_OFFSCREEN's picture (d3d_host_offscreen, below). */
typedef struct {
    int on;                             /* inside the window */
    int si, zi;                         /* the slots swapped */
    int state;                          /* 0 untried, 1 ready, -1 no shader */
    uint32_t w, h;                      /* the textures, host pixels */
    uint32_t addr;                      /* the surface it stood in for */
    int ready, show;                    /* resolved since the last present; shown now */
    ID3D11PixelShader *ps;
    ID3D11Texture2D *tex, *ztex, *out;
    ID3D11RenderTargetView *rtv, *out_rtv;
    ID3D11ShaderResourceView *srv, *zsrv, *out_srv;
    ID3D11DepthStencilView *dsv;
    /* The surface's and zeta's own, while swapped out. */
    ID3D11Texture2D *keep_tex, *keep_ztex;
    ID3D11RenderTargetView *keep_rtv;
    ID3D11ShaderResourceView *keep_srv, *keep_zsrv, *keep_ssrv;
    ID3D11DepthStencilView *keep_dsv;
} Offscreen;
static Offscreen s_off;


/* The title's frame. The swap chain is the render resolution (this size
 * when none is set); DXGI scales it to the window's aspect-keeping view. */
#define SC_W 640
#define SC_H 480

/* RECOMP_RENDER_RES (fb_present.c): the frame is drawn at s_sc_w x s_sc_h
 * host pixels instead of 640x480, each axis on its own (s_rsx, s_rsy: host
 * pixels per guest pixel; 1920x1080 is 3 x 2.25). Only "scaled" surfaces,
 * the frame and other screen-sized ones (surface_scaled_now), and their
 * depth buffers are drawn bigger. Everything the guest sees stays in its
 * own pixels: vertices arrive in guest pixels and the viewport maps them
 * onto the bigger texture, scissors and clears are scaled here, textures
 * are sampled through guest-sized coordinates, and visibility counts are
 * divided back down (d3d_poll). Off: every scale is exactly 1 and every
 * size the same as before. ponytail: assumes a 640x480 title frame.
 *
 * The size can change while the title runs (xbox_SetRenderRes): at a present
 * apply_render_res resizes the swap chain, drops the scaled depth buffers
 * and bumps s_scale_gen. Colour surfaces keep the scale they were made at
 * (GpuSurface sx, sy) until next drawn into, then are remade at the new one
 * with their picture stretched across (surface_current); a frame shown in
 * between is stretched to the new back buffer (shown_to_back).
 *
 * The render scale (RECOMP_RENDER_SCALE=<percent>, xbox_SetRenderScale)
 * draws the frame bigger or smaller than the back buffer: s_sc_w x s_sc_h
 * is the render resolution (s_bb_w x s_bb_h, the swap chain) times the
 * scale, and shown_to_back has the filter chain shrink it (supersampling)
 * or stretch it (bilinear or FSR 1) onto the back buffer. 100 % = the two
 * the same, as before. */
static int      s_scale_on;
static float    s_rsx = 1.0f, s_rsy = 1.0f;
static uint32_t s_sc_w = SC_W, s_sc_h = SC_H;
static uint32_t s_bb_w = SC_W, s_bb_h = SC_H;
static uint32_t s_scale_gen;

/* Render scale limits: a percent from 25 to 1000 is taken (a menu offers
 * fewer). The frame stays inside render_res_ok's (fb_present.c) 10240 x
 * 7680, which keeps a scaled depth buffer inside D3D11's textures, and at
 * most s_rs_max_px pixels: bigger asks are capped (draw_size). That is
 * what fits in 3/4 of the video memory budget Windows gives the process
 * (rs_cap_from_memory), measured 2026-11-07 in the field at 1080p: 800 MB
 * at 1x, 1469 MB at 2x, so ~108 bytes per frame pixel on ~580 MB; taken as
 * RS_BYTES_PX on RS_BASE_MB for a margin (other levels have more surfaces).
 * Never below RS_MIN_PIXELS (2x 1080p); RS_OLD_PIXELS (twice 4K's, the cap
 * before) when the adapter can't say. */
#define RS_MIN 25
#define RS_MAX 1000
#define RS_OLD_PIXELS (3840.0 * 2160.0 * 2.0)
#define RS_MIN_PIXELS (3840.0 * 2160.0)
#define RS_BYTES_PX 128.0
#define RS_BASE_MB 600.0
static double s_rs_max_px = RS_OLD_PIXELS;
static volatile LONG s_scale_pct = -1;  /* -1: environment not read yet */

static int render_scale_pct(void)
{
    LONG v = s_scale_pct;

    if (v < 0) {
        const char *e = getenv("RECOMP_RENDER_SCALE");
        long p = 100;
        char *end;
        if (e && *e) {
            p = strtol(e, &end, 10);
            if (*end || p < RS_MIN || p > RS_MAX) {
                fprintf(stderr, "[GPU] d3d11: RECOMP_RENDER_SCALE=%s ignored:"
                        " want a percent from %d to %d%c", e, RS_MIN, RS_MAX,
                        10);
                p = 100;
            }
        }
        /* A change made before the first read wins over the environment. */
        InterlockedCompareExchange(&s_scale_pct, (LONG)p, -1);
        v = s_scale_pct;
    }
    return (int)v;
}

/* For a settings menu: draw the frame at percent of the render resolution
 * from the next present, 100 = the same. 1 when taken. */
int xbox_SetRenderScale(int percent)
{
    if (percent < RS_MIN || percent > RS_MAX)
        return 0;
    render_scale_pct();
    InterlockedExchange(&s_scale_pct, percent);
    return 1;
}

/* The frame's size for a w x h back buffer at pct percent, capped (see
 * RS_MAX_PIXELS). */
static void draw_size(uint32_t w, uint32_t h, int pct, uint32_t *dw,
                      uint32_t *dh)
{
    double f = pct / 100.0, cap = sqrt(s_rs_max_px / ((double)w * h));

    if (f > 10240.0 / w) f = 10240.0 / w;
    if (f > 7680.0 / h) f = 7680.0 / h;
    if (f > cap) f = cap;
    *dw = (uint32_t)(w * f + 0.5);
    *dh = (uint32_t)(h * f + 0.5);
    if (*dw < 64) *dw = 64;
    if (*dh < 48) *dh = 48;
}

/* For a settings menu: the size the frame is drawn at with the render
 * resolution and scale set now (it follows at the next present), and the
 * percent that is: below the one set when it was capped. */
int xbox_RenderScaleSize(unsigned *w, unsigned *h)
{
    unsigned bw = 0, bh = 0;
    uint32_t dw, dh;

    if (!xbox_RenderRes(&bw, &bh) || !bw || !bh) {
        bw = SC_W;
        bh = SC_H;
    }
    draw_size(bw, bh, render_scale_pct(), &dw, &dh);
    *w = dw;
    *h = dh;
    return (int)(100.0 * dw / bw + 0.5);
}

/* The size the frame would be drawn at with a render scale of percent, which
 * may be above what xbox_SetRenderScale takes (it is cut to that). *limit says
 * what held it below percent: 0 nothing, 1 the largest texture Direct3D 11
 * makes, 2 the video memory, 3 the render scale's own end. The percent it is.
 * Changes nothing. */
int xbox_RenderScaleSizeAt(int percent, unsigned *w, unsigned *h, int *limit)
{
    unsigned bw = 0, bh = 0;
    uint32_t dw, dh;
    double want = percent / 100.0, tex, mem;

    if (!xbox_RenderRes(&bw, &bh) || !bw || !bh) {
        bw = SC_W;
        bh = SC_H;
    }
    draw_size(bw, bh, percent < RS_MIN ? RS_MIN : percent > RS_MAX ? RS_MAX
                                                                   : percent,
              &dw, &dh);
    *w = dw;
    *h = dh;
    if (limit) {
        tex = 10240.0 / bw < 7680.0 / bh ? 10240.0 / bw : 7680.0 / bh;
        mem = sqrt(s_rs_max_px / ((double)bw * bh));
        *limit = (double)dw / bw > want * 0.995 ? 0
               : RS_MAX / 100.0 <= tex && RS_MAX / 100.0 <= mem ? 3
               : mem < tex ? 2 : 1;
    }
    return (int)(100.0 * dw / bw + 0.5);
}

/* The render scale for a w x h picture (0 x 0: the title's own size). */
static void set_render_scale(uint32_t w, uint32_t h)
{
    if (!w || !h) {
        w = SC_W;
        h = SC_H;
    }
    s_scale_on = w != SC_W || h != SC_H;
    s_sc_w = w;
    s_sc_h = h;
    s_rsx = (float)w / (float)SC_W;
    s_rsy = (float)h / (float)SC_H;
}

/* A guest-pixel coordinate on a surface of scale s, in host pixels. Edges
 * round to the nearest, so rectangles that touch in the guest still touch. */
static uint32_t to_host(uint32_t v, float s)
{
    return s == 1.0f ? v : (uint32_t)floorf((float)v * s + 0.5f);
}

static ID3D11Device         *s_dev;
static ID3D11DeviceContext  *s_ctx;
static ID3D11DeviceContext1 *s_ctx1;    /* ClearView: clears a rectangle */
static IDXGIFactory2        *s_factory;
static IDXGIAdapter3        *s_adapter3;    /* video memory use; may be NULL */
static uint64_t              s_vram_total;  /* dedicated video memory */
static UINT                  s_swap_flags;  /* vsync_swap_flags */
static int                   s_swap_flags_read;
static IDXGISwapChain1      *s_swap;
static ID3D11RenderTargetView *s_back_rtv;
static int                   s_swap_failed;
static int                   s_swap_made;   /* one was made before */
static int                   s_swap_tries;  /* failed remakes in a row */

/* Exclusive full screen (xbox_FramebufferWindowExclusive, fb_present.c):
 * the swap chain moves from the GPU view to the frame window, at the
 * window's size (the monitor's, s_out_w x s_out_h, viewed by s_out_rtv),
 * and takes the monitor with SetFullscreenState at the desktop's own mode.
 * The frame is still drawn at the render resolution, into s_canvas
 * (s_back_rtv's texture, s_bb_w x s_bb_h), and fitted onto the monitor on
 * black at each present (canvas_to_out), where the hidden GPU view would
 * show it, so a host overlay's mouse mapping holds. With RECOMP_PRESENT_ON_
 * WINDOW (present_on_window, on under Wine) the swap chain is on the frame
 * window this way in every display mode; exclusive full screen then only
 * takes the monitor. */
static int                   s_excl;        /* swap chain on the frame window */
static int                   s_excl_on;     /* and holding the monitor */
static int                   s_excl_broken; /* could not be made: never again */

/* RECOMP_PRESENT_ON_WINDOW=1|0 (default 1 under Wine, 0 on Windows): the
 * swap chain on the frame window itself, the picture fitted on black as in
 * exclusive full screen, not on the aspect-keeping child view. Wine draws a
 * child window's Vulkan picture offscreen and copies it into its toplevel
 * (winex11 needs_offscreen_rendering: "child window, needs compositing"),
 * with _WINE_ALLOW_FLIP = 0 on it, so gamescope (the Steam Deck's Game
 * Mode) never takes those frames directly: Steam's frame limit did not hold
 * them back (40 set, 60 drawn, 40 shown), FIFO followed Xwayland's own
 * 59.81 Hz, and the copy cost ~3 W at 60 fps. On the toplevel the limit
 * holds (a steady 40.00, the Deck 12.4 W instead of 22.6; Conker to-do 271,
 * 2026-11-21). 1 on Windows: the same path there, for tests. */
static int present_on_window(void)
{
    static int on = -1;

    if (on < 0) {
#if defined(_WIN32)
        const char *e = getenv("RECOMP_PRESENT_ON_WINDOW");
        int wine = xbox_HostIsWine();
        on = e && *e ? atoi(e) != 0 : wine;
        fprintf(stderr, "[GPU] d3d11: swap chain on %s (RECOMP_PRESENT_ON_"
                "WINDOW=%d, %s)%c", on ? "the frame window, the picture"
                " fitted on black" : "the picture's view", on,
                e && *e ? "set" : wine ? "Wine" : "Windows", 10);
#else
        /* Linux: the SDL3 window has no child view (fb_present_sdl3.c), so
         * the swap chain is always on the window itself. */
        on = 1;
        fprintf(stderr, "[GPU] d3d11: swap chain on the window, the picture"
                " fitted on black (Linux: no child view)%c", 10);
#endif
    }
    return on;
}
static ULONGLONG             s_excl_retry;  /* no SetFullscreenState before */
static ID3D11Texture2D      *s_canvas;
static ID3D11RenderTargetView *s_out_rtv;
static uint32_t              s_out_w, s_out_h;
static int                   s_shadow;  /* RECOMP_GPU=both: no window */

/* One GPU texture per guest colour surface, found by its resolved address
 * and pitch. ponytail: always B8G8R8A8 whatever the guest format; a 16-bit
 * surface keeps its alpha at 1 by never writing it (see blend_state), which
 * is what reading it back as R5G6B5 gives the software path.
 * Never smaller than ZETA_W x ZETA_H: D3D11 binds a depth buffer only with
 * colour targets of its own size, and one depth buffer serves every colour
 * surface drawn with it, as one host buffer does in the software path. */
typedef struct {
    uint32_t addr, pitch;
    uint32_t w, h;                      /* in guest pixels */
    uint32_t tw, th;                    /* the texture, in host pixels */
    uint32_t scaled;                    /* drawn at the render scale */
    uint32_t boost;                     /* or 2/4/8: xbox_SetSurfaceBoost */
    float    sx, sy;                    /* host pixels per guest pixel */
    uint32_t gen;                       /* s_scale_gen when made */
    uint32_t bpp, swz;                  /* guest pixel size, swizzled */
    uint32_t used;                      /* s_surf_tick at the last use */
    uint32_t drawn_flip;                /* g_pb.flips when last drawn on */
    ID3D11Texture2D        *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;      /* made at the first direct read */
} GpuSurface;

/* Conker's 3D menu room renders into 39 small targets plus the frame: with
 * 32 slots it threw out and remade ~13 surfaces a frame, and textures read
 * from a thrown-out one came from guest memory. Each slot is at least
 * ZETA_W x ZETA_H x 4 bytes (4 MB) once used, so 128 is 512 MB at most. */
#define GPU_SURFACES 128
/* The software path's depth buffer size (NV_ZBUF_W/H): it draws nothing
 * with depth past it, and the GPU's depth buffers are the same. */
#define ZETA_W 1024
#define ZETA_H 1024
static GpuSurface s_surf[GPU_SURFACES];
static uint32_t   s_surf_tick;

/* Which addresses may have a surface: one bit per address hash, set when a
 * surface takes an address, made again from the table once a flip (bits of
 * thrown-out surfaces go). Every texture bind looks for a surface first,
 * and nearly all are not one: the 128-slot scan was ~0.7 % of the executor
 * (2026-11-03). A clear bit = no surface there; a set one = scan. */
static uint64_t   s_surf_bloom[4];
static uint32_t   s_surf_bloom_flip = (uint32_t)-1;

static uint32_t surf_bloom_bit(uint32_t addr)
{
    return ((addr & 0x0FFFFFFFu) * 2654435761u) >> 24;     /* 0..255 */
}

static void surf_bloom_add(uint32_t addr)
{
    uint32_t b = surf_bloom_bit(addr);
    s_surf_bloom[b >> 6] |= 1ull << (b & 63);
}

static int surf_bloom_may(uint32_t addr)
{
    uint32_t b = surf_bloom_bit(addr);
    return (int)((s_surf_bloom[b >> 6] >> (b & 63)) & 1);
}

static float surf_sx(int i) { return s_surf[i].sx; }
static float surf_sy(int i) { return s_surf[i].sy; }

/* Whether a surface made now for the current colour target is drawn at the
 * render scale: a linear one at least as wide as the frame (640 pixels), so
 * the frame and any screen-sized copy of it. Swizzled and narrower targets
 * -- shadow maps, glow buffers, Conker's 32x32 menu-room targets -- keep
 * their own size: every surface is padded to its depth buffer's size, and
 * scaling dozens of them would cost gigabytes at 4K for no visible gain. */
static int surface_scaled_now(void)
{
    uint32_t bpp = pb_surface_bpp();
    return s_scale_on && ((g_pb.format >> 8) & 0xF) != 2
           && bpp && g_pb.pitch / bpp >= SC_W;
}

/* Small render targets a title wants drawn bigger (Conker's shadow
 * pictures, 128x128: xbox_SetSurfaceBoost). The title's function names, for
 * a colour surface about to be drawn into, how many host pixels each guest
 * pixel gets on both axes: 2, 4, 8 or 16 (anything else: 1, as before). Its
 * guest size is padded to ZETA_W / k instead of ZETA_W, so up to ZETA_W host
 * pixels it keeps the texture every surface already has (ZETA_W x ZETA_H,
 * see GpuSurface) and costs no more memory; bigger (a 128-pixel target at
 * 16x: 2048) it is its own size, up to BOOST_MAX_HOST a side, and a target
 * too big for that at k gets the next smaller factor. Its depth buffers are
 * its own (GpuZeta boost), the size of its texture. Everything
 * else follows the per-surface scale (sx, sy) the render scale already
 * uses: viewport, scissors, clears, copies and direct reads as a texture
 * (coordinates stay in guest units), visibility counts. Never for a surface
 * at the render scale. The function runs on the executor thread; setting
 * one (also the same one again, after its answers changed) has every
 * surface remade at its new factor when next drawn into, picture kept
 * (s_scale_gen). NULL: none, every surface as before. */
typedef unsigned (*xbox_SurfaceBoostFn)(uint32_t addr, uint32_t format,
                                        uint32_t pitch, uint32_t w,
                                        uint32_t h);
static volatile xbox_SurfaceBoostFn s_boost_fn;
static volatile LONG s_boost_gen;       /* bumped by every set */
static LONG          s_boost_seen;      /* the one applied (executor) */

void xbox_SetSurfaceBoost(xbox_SurfaceBoostFn fn)
{
    s_boost_fn = fn;
    InterlockedIncrement(&s_boost_gen);
}

/* The biggest side of a boosted surface's texture, host pixels: 16 MB of
 * B8G8R8A8 (and as much depth) at most per surface. */
#define BOOST_MAX_HOST 2048u

/* Softness for boosted surfaces blurred in place (xbox_SetSurfaceBoostBlur;
 * Conker's shadow pictures): a Gaussian of s_boost_blur guest pixels
 * (sigma) laid over the fill's box (RECOMP_BOOST_FILL, fill_blur), so the
 * picture is softer by the same amount at any factor; 0 = none, the title's
 * own blur only. A picture blurred that much has no detail a bigger one
 * would show, so a boosted surface is drawn at most at the factor where the
 * sigma is BOOST_BLUR_HOST host pixels (never below 2x): soft at 16x costs
 * what soft at 4x does and looks the same. Each draw asks the factor afresh
 * (surface_boost_now), so a change remakes the surfaces at their next draw.
 * Only for titles whose boosted surfaces are all blurred in place: the cap
 * applies to every boosted surface. */
static volatile float s_boost_blur;
#define BOOST_BLUR_HOST 4.0f
#define BOOST_BLUR_MAX  8.0f            /* guest pixels */

void xbox_SetSurfaceBoostBlur(float sigma)
{
    if (!(sigma > 0.0f))                /* NaN too */
        sigma = 0.0f;
    s_boost_blur = sigma < BOOST_BLUR_MAX ? sigma : BOOST_BLUR_MAX;
}

/* The factor for the current colour target at addr, its drawn extent w x h
 * guest pixels (before padding): 0 = none. */
static uint32_t surface_boost_now(uint32_t addr, uint32_t w, uint32_t h)
{
    xbox_SurfaceBoostFn fn = s_boost_fn;
    float blur = s_boost_blur;
    uint32_t k;

    if (!fn || surface_scaled_now())
        return 0;
    k = fn(addr, g_pb.format, g_pb.pitch, w, h);
    if (k != 2 && k != 4 && k != 8 && k != 16)
        return 0;
    while (k > 1 && (w * k > BOOST_MAX_HOST || h * k > BOOST_MAX_HOST))
        k >>= 1;
    while (k > 2 && blur * (float)k > BOOST_BLUR_HOST)
        k >>= 1;
    return k > 1 ? k : 0;
}

/* The surface to present: the biggest one cleared since the last flip, as
 * note_drawn picks the drawn one in the software path (a title also clears
 * small render targets, often after the main one). */
static int      s_shown = -1, s_shown_stale = 1;
static uint32_t s_shown_x, s_shown_y, s_shown_w, s_shown_h;

static struct {
    uint32_t clears, clears_skipped, batches, presents, surfaces;
    uint32_t shadow_dumps, shadow_no_surface;
    /* Batches: drawn, and the reasons the rest were not. */
    uint32_t drawn, tris, skip_program, skip_not_screen, skip_surface;
    uint32_t verts_need_clip, tris_clipped, tris_behind, combined, tris_culled;
    uint32_t textured, tex_uploads, tex_reused, tex_unreadable, tex_made;
    uint32_t tex_bc;                    /* uploads kept compressed (BC1-3) */
    uint32_t boosted;                   /* surfaces made boosted */
    uint32_t rtt_filled;                /* RTT_FILL stage binds */
    uint32_t tex_smooth;                /* stages read smoothly */
    uint32_t lm_deep;                   /* light maps read with a depth */
    uint32_t lm_mixed;                  /*   mixed with the picture before */
    uint32_t movie_43;                  /* movie batches drawn in 4:3 */
    uint32_t movie_fill;                /* movie batches zoomed to the window's width */
    uint32_t movie_part;                /* movie batches in part of the frame,
                                         * left as the title draws them */
    uint32_t movie_made, movie_reused;  /* upscaled movie frames (movie_stage) */
    uint32_t movie_paired;              /*   of them with chroma rows in pairs */
    uint32_t layout_draws;              /* NV_HOST_FX_LAYOUT squeezes */
    uint32_t near_draws;                /* receiver_draw's two-pass draws */
    uint32_t shine_draws;               /* lit draws with a wet shine */
    uint32_t caus_draws;                /* water batches with light ripples */
    uint32_t caus_passes, caus_skipped; /* NV_HOST_FX_CAUSTICS */
    uint32_t eyes, rim_draws;           /* NV_HOST_FX_EYE; lit draws that
                                         * could take a rim light */
    uint32_t lit_draws, lit_waits;      /* per-pixel lit; lit programs drawn
                                         * per vertex (a shader not ready) */
    uint32_t rtt_binds, rtt_unhandled, rtt_made;
    uint64_t rtt_px;                    /* host pixels those binds copied */
    uint32_t rtt_rects;                 /* of them only the part read */
    uint32_t rtt_direct;                /* surfaces read as they are, no copy */
    uint32_t zeta_clears, zeta_made, zeta_draws, zeta_too_big;
    uint32_t cutout_draws;              /* RECOMP_CUTOUT_DEPTH second draws */
    uint32_t cutout_tiny;               /*   left out: stage 0 under CUT_MIN_SIDE */
    uint32_t dof_drawn, dof_skipped;    /* host depth of field (dof_d3d11.c) */
    uint32_t off_drawn, off_skipped;    /* NV_HOST_FX_OFFSCREEN windows */
    uint32_t ao_drawn, ao_skipped;      /* host ambient occlusion (ao_d3d11.c) */
    uint32_t mblur_drawn, mblur_skipped; /* host motion blur (mblur_d3d11.c) */
    uint32_t water_copies, water_skipped;   /* NV_HOST_FX_WATER_COPY */
    uint32_t water_held, water_late;    /* held marks; copies taken late */
    uint32_t water_passes, water_pass_nocopy;   /* NV_HOST_FX_WATER_PASS */
    uint32_t water_batches[4];          /* by kind; [0] other batches in it */
    uint32_t water_masked;              /* drawn tinted (NV_HOST_WATER_MASK) */
    uint32_t water_drawn, water_waits;  /* clear by s_hlsl_water; its shader
                                         * not ready yet (drawn as the title's) */
    uint32_t water_fluids;              /* of water_drawn: coloured fluids */
    uint32_t water_flow;                /* of water_drawn: with ripples */
    uint32_t water_rings;               /* of water_drawn: with the rings */
    uint32_t rip_steps, rip_rings;      /* ring sheet steps; rings taken */
    uint32_t rip_resets, rip_idle;      /* sheets cleared; marks, no water */
    uint32_t zeta_reads, zeta_unhandled;
    uint32_t stale_reads, rtt_old, rtt_twin;
    uint32_t evictions, evicted_reads;
    uint32_t cube_binds, cube_drawn;
    uint32_t mip_binds, mip_unused;
    /* RECOMP_VSH_GPU: program batches drawn with the program on the GPU;
     * on the CPU while its shader compiled, kept there (vsh_gpu_begin), or
     * with inputs too big for the ring. */
    uint32_t vsh_gpu, vsh_cpu_waiting, vsh_cpu_kept, vsh_cpu_inputs;
} s_stat;

/* Diagnostic: addresses of surfaces thrown out of the table, so a texture
 * read later from one is counted. Its GPU copy is gone and guest memory,
 * which this back end never writes, is read instead. First 1024 kept. */
#define EVICTED_MAX 1024
static uint32_t s_evicted[EVICTED_MAX];
static int      s_nevicted;

static int was_evicted(uint32_t addr)
{
    int k;
    for (k = 0; k < s_nevicted; k++)
        if (s_evicted[k] == addr)
            return 1;
    return 0;
}

static void note_evicted(uint32_t addr)
{
    addr &= 0x0FFFFFFFu;
    s_stat.evictions++;
    if (s_nevicted < EVICTED_MAX && !was_evicted(addr))
        s_evicted[s_nevicted++] = addr;
}

/* RECOMP_GPU_CALL_TIMES=1: wall time spent in each group of D3D11 calls,
 * reported with the [GPU] lines. A sampling profile shows the executor
 * sleeping and reading the clock inside the driver, called from d3d_draw
 * (run 205); this says which call the driver is making it wait in. */
enum { CT_TEXTURES, CT_VB, CT_IB, CT_CB, CT_DRAW, CT_PRESENT, CT_INPUTS,
       CT_TCLAMP, CT_N };
static const char *const CT_NAME[CT_N] = {
    "textures+samplers", "vertex Map", "index Map", "constants Map",
    "state+DrawIndexed", "Present",
    /* The GPU path's vertex inputs (spans hashed and copied into the ring,
     * the fetch rows) and the vertex program's constants, and cbuffer D:
     * untimed until the executor's cheap wins (step 1). */
    "inputs+program constants", "cbuffer D"
};
static int s_ct_on = -1;
static uint64_t s_ct_ticks[CT_N], s_ct_count[CT_N];

static uint64_t ct_now(void)
{
    LARGE_INTEGER t;
    if (s_ct_on < 0)
        s_ct_on = getenv("RECOMP_GPU_CALL_TIMES") != NULL;
    if (!s_ct_on)
        return 0;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}

/* What the last ring Map did (ring_put), named when that Map is slow. */
static char s_ct_ring_note[96];

/* Any one call group of 50 ms or more is also reported on its own: a level
 * load holds D3D's GPU DPC for seconds while the executor waits in a driver
 * call (2026-10-11), and the per-report totals hide which call and why. */
static void ct_add(int which, uint64_t t0)
{
    if (s_ct_on > 0) {
        uint64_t d = ct_now() - t0;
        LARGE_INTEGER f;
        s_ct_ticks[which] += d;
        s_ct_count[which]++;
        QueryPerformanceFrequency(&f);
        if (d * 20 >= (uint64_t)f.QuadPart)
            fprintf(stderr, "[GPU] d3d11: slow %s: %.0f ms%s%s%c", CT_NAME[which],
                    (double)d * 1000.0 / (double)f.QuadPart,
                    (which == CT_VB || which == CT_IB) ? " " : "",
                    (which == CT_VB || which == CT_IB) ? s_ct_ring_note : "", 10);
    }
}

static void ct_report(void)
{
    static uint64_t last_ticks[CT_N], last_count[CT_N];
    LARGE_INTEGER f;
    int i;

    if (s_ct_on <= 0)
        return;
    QueryPerformanceFrequency(&f);
    fprintf(stderr, "[GPU] d3d11 call times since last report:");
    for (i = 0; i < CT_N; i++) {
        uint64_t n = s_ct_count[i] - last_count[i];
        double ms = (double)(s_ct_ticks[i] - last_ticks[i]) * 1000.0
                  / (double)f.QuadPart;
        fprintf(stderr, " %s %.0f ms (%llu x %.1f us);", CT_NAME[i], ms,
                (unsigned long long)n, n ? ms * 1000.0 / (double)n : 0.0);
        last_ticks[i] = s_ct_ticks[i];
        last_count[i] = s_ct_count[i];
    }
    fprintf(stderr, "%c", 10);
}

/* RECOMP_GPU_TIMES=1: GPU time per frame by kind of work, and the draws
 * that take the most, from D3D11 timestamps: one after each draw, copy,
 * clear and effect, so the time since the one before is that step's
 * (roughly: the GPU overlaps neighbours). Read back GT_FRAMES frames later,
 * reported with the [GPU] lines as [GPUTIME]. For frames the graphics card
 * makes slow: a big render size, see which draws fill the most. */
enum { GT_OPAQUE, GT_BLEND, GT_COPY, GT_ZCOPY, GT_CLEAR, GT_DOF, GT_AO,
       GT_MBLUR, GT_POST, GT_OVERLAY, GT_MOVIE, GT_WATER, GT_WATERDRAW,
       GT_RINGS, GT_N };
static const char *const GT_NAME[GT_N] = {
    "opaque draws", "blended draws", "surface copies", "depth reads",
    "clears", "depth of field", "ambient occlusion", "motion blur",
    "frame to screen (filters)", "menus", "movie upscaling",
    "water copies", "clear water draws", "water ring steps"
};
#define GT_FRAMES 4
#define GT_MARKS  4096
#define GT_KEYS   256
typedef struct {
    uint32_t target, tex0, tex1, blend, cw, ch, tw, th;
} GtKey;
static int s_gt_on = -1;
/* xbox_SetGpuFrameTiming (a title's "what's limiting me" view): only the
 * frame's first and last timestamps, read back without waiting; their span
 * summed for xbox_GpuFrameMs. Works beside RECOMP_GPU_TIMES too. */
static int s_gt_light;
static double s_gt_light_ms;
static uint32_t s_gt_light_n;
static struct {
    ID3D11Query *disjoint, *ts[GT_MARKS];
    uint8_t cat[GT_MARKS];
    uint16_t key[GT_MARKS];
    uint32_t n;
    int open;
} s_gt[GT_FRAMES];
static int s_gt_cur;
static GtKey s_gt_keys[GT_KEYS];
static uint32_t s_gt_nkeys;
static double s_gt_key_ms[GT_KEYS], s_gt_cat_ms[GT_N], s_gt_total_ms;
static uint32_t s_gt_key_n[GT_KEYS], s_gt_frames, s_gt_lost;

static int gt_full(void)
{
    if (s_gt_on < 0) {
        const char *e = getenv("RECOMP_GPU_TIMES");
        s_gt_on = e && *e && *e != '0';
    }
    return s_gt_on;
}

static int gt_on(void)
{
    return gt_full() || s_gt_light;
}

/* A timestamp now for a step of kind cat (key: GT_KEYS for none). */
static void gt_mark(int cat, uint32_t key)
{
    D3D11_QUERY_DESC qd;
    int f = s_gt_cur;
    uint32_t i;

    if (!gt_on() || !s_gt[f].open || s_gt[f].n >= GT_MARKS)
        return;
    /* Light mode: the start and the end (the menus' mark) only. */
    if (!gt_full() && s_gt[f].n && cat != GT_OVERLAY)
        return;
    i = s_gt[f].n;
    if (!s_gt[f].ts[i]) {
        qd.Query = D3D11_QUERY_TIMESTAMP;
        qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_gt[f].ts[i])))
            return;
    }
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_gt[f].ts[i]);
    s_gt[f].cat[i] = (uint8_t)cat;
    s_gt[f].key[i] = (uint16_t)key;
    s_gt[f].n++;
}

/* The key of the draw being made: its target, first two textures, blend. */
static uint32_t gt_draw_key(void)
{
    GtKey k;
    uint32_t i;

    memset(&k, 0, sizeof k);
    k.target = g_pb.color_offset;
    k.tex0 = g_pb.texs[0].valid ? g_pb.texs[0].offset : 0;
    k.tex1 = g_pb.texs[1].valid ? g_pb.texs[1].offset : 0;
    k.blend = g_pb.blend_enable
              ? (g_pb.blend_sfactor & 0xFFFF) << 16 | (g_pb.blend_dfactor & 0xFFFF)
              : 0;
    k.cw = g_pb.clip_w;
    k.ch = g_pb.clip_h;
    k.tw = g_pb.texs[0].valid ? g_pb.texs[0].width : 0;
    k.th = g_pb.texs[0].valid ? g_pb.texs[0].height : 0;
    for (i = 0; i < s_gt_nkeys; i++)
        if (!memcmp(&s_gt_keys[i], &k, sizeof k))
            return i;
    if (s_gt_nkeys == GT_KEYS)
        return GT_KEYS;
    s_gt_keys[s_gt_nkeys] = k;
    return s_gt_nkeys++;
}

/* Reads frame slot old's timestamps into the totals, waiting up to wait ms
 * for the GPU to finish it. 0 = not done yet and left for later (light mode
 * only, wait 0); 1 = read, or lost (then counted in s_gt_lost); either way
 * the slot is free again. */
static int gt_read(int old, ULONGLONG wait)
{
    int full = gt_full();
    uint32_t i;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 t, prev = 0, first = 0;

    if (!s_gt[old].disjoint || !s_gt[old].n)
        return 1;
    /* The GPU may run that far behind (pacing lets it fall 100 ms back):
     * waited for here, up to 200 ms, which slows only RECOMP_GPU_TIMES. The
     * disjoint query ends after the last timestamp: once it is done, all
     * are. */
    {
        ULONGLONG t0 = GetTickCount64();
        HRESULT hr;
        while ((hr = ID3D11DeviceContext_GetData(s_ctx,
                    (ID3D11Asynchronous *)s_gt[old].disjoint, &dj,
                    sizeof dj, 0)) == S_FALSE
               && GetTickCount64() - t0 < wait)
            SwitchToThread();
        if (hr == S_FALSE && !wait)
            return 0;
        if (hr != S_OK || dj.Disjoint || !dj.Frequency) {
            s_gt_lost++;
            s_gt[old].n = 0;
            return 1;
        }
    }
    for (i = 0; i < s_gt[old].n; i++) {
        ULONGLONG t0 = GetTickCount64();
        HRESULT hr;
        while ((hr = ID3D11DeviceContext_GetData(s_ctx,
                    (ID3D11Asynchronous *)s_gt[old].ts[i], &t, sizeof t,
                    0)) == S_FALSE && GetTickCount64() - t0 < wait)
            SwitchToThread();
        /* Seen under a heavy GPU load: the disjoint query done before the
         * frame's last timestamp. Light mode: later, as above. */
        if (hr == S_FALSE && !wait)
            return 0;
        if (hr != S_OK) {
            s_gt_lost++;
            break;
        }
        if (!i)
            first = t;
        if (i == s_gt[old].n - 1 && i && s_gt_light) {
            s_gt_light_ms += (double)(t - first) * 1000.0
                           / (double)dj.Frequency;
            s_gt_light_n++;
        }
        if (i && full) {
            double ms = (double)(t - prev) * 1000.0 / (double)dj.Frequency;
            uint32_t k = s_gt[old].key[i];
            s_gt_cat_ms[s_gt[old].cat[i]] += ms;
            s_gt_total_ms += ms;
            if (k < GT_KEYS) {
                s_gt_key_ms[k] += ms;
                s_gt_key_n[k]++;
            }
        }
        prev = t;
    }
    s_gt[old].n = 0;
    if (full)
        s_gt_frames++;
    return 1;
}

/* The frame's timestamps begin (after a present) or end (before it). In
 * light mode a slot whose frame the GPU has not finished yet (it can run
 * several frames behind) is not reused: this frame goes unmeasured, and the
 * slot is tried again at the next one. */
static void gt_frame_begin(void)
{
    D3D11_QUERY_DESC qd;
    int f = s_gt_cur;

    if (!gt_on() || !s_dev || s_gt[f].open)
        return;
    if (s_gt[f].n && !gt_read(f, gt_full() ? 200 : 0))
        return;
    if (!s_gt[f].disjoint) {
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_gt[f].disjoint)))
            return;
    }
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_gt[f].disjoint);
    s_gt[f].n = 0;
    s_gt[f].open = 1;
    gt_mark(GT_OVERLAY, GT_KEYS);       /* the start; its own time unused */
}

static void gt_frame_end(void)
{
    int f = s_gt_cur;

    if (!s_gt[f].open)
        return;
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_gt[f].disjoint);
    s_gt[f].open = 0;
    s_gt_cur = (f + 1) % GT_FRAMES;
    /* The oldest frame, GT_FRAMES - 1 presents ago: read when it is done
     * (light mode: if it is; else at that slot's next begin). */
    gt_read(s_gt_cur, gt_full() ? 200 : 0);
}

/* For a title's own view (from its overlay hook, the executor thread):
 * on = the GPU time of each frame measured, from its first timestamp to its
 * last (so it includes the GPU idling between commands: a frame the CPU
 * side feeds slowly looks long too). */
void xbox_SetGpuFrameTiming(int on)
{
    s_gt_light = on != 0;
    if (!on) {
        s_gt_light_ms = 0.0;
        s_gt_light_n = 0;
    }
}

/* The mean GPU ms a frame since the last call, and how many frames that
 * was (frames): -1 when none were read. */
double xbox_GpuFrameMs(unsigned *frames)
{
    double ms = s_gt_light_n ? s_gt_light_ms / s_gt_light_n : -1.0;
    if (frames)
        *frames = s_gt_light_n;
    s_gt_light_ms = 0.0;
    s_gt_light_n = 0;
    return ms;
}

static void gt_report(void)
{
    uint32_t i, j, top[12], ntop = 0;
    double f;

    if (s_gt_on <= 0 || !s_gt_frames)
        return;
    f = (double)s_gt_frames;
    fprintf(stderr, "[GPUTIME] %u frames: %.2f ms a frame on the GPU:",
            s_gt_frames, s_gt_total_ms / f);
    for (i = 0; i < GT_N; i++)
        fprintf(stderr, " %s %.2f;", GT_NAME[i], s_gt_cat_ms[i] / f);
    fprintf(stderr, " (%u frames not read)%c", s_gt_lost, 10);
    /* The draws that took the most. */
    for (j = 0; j < 12; j++) {
        int best = -1;
        for (i = 0; i < s_gt_nkeys; i++) {
            uint32_t q;
            for (q = 0; q < ntop && top[q] != i; q++)
                ;
            if (q == ntop && (best < 0 || s_gt_key_ms[i] > s_gt_key_ms[best]))
                best = (int)i;
        }
        if (best < 0 || s_gt_key_ms[best] / f < 0.05)
            break;
        top[ntop++] = (uint32_t)best;
        fprintf(stderr, "[GPUTIME]   %.2f ms a frame, %.1f draws: target %08X"
                " clip %ux%u, tex0 %08X %ux%u, tex1 %08X, blend %08X%c",
                s_gt_key_ms[best] / f, s_gt_key_n[best] / f,
                s_gt_keys[best].target, s_gt_keys[best].cw,
                s_gt_keys[best].ch, s_gt_keys[best].tex0, s_gt_keys[best].tw,
                s_gt_keys[best].th, s_gt_keys[best].tex1,
                s_gt_keys[best].blend, 10);
    }
    memset(s_gt_cat_ms, 0, sizeof s_gt_cat_ms);
    memset(s_gt_key_ms, 0, sizeof s_gt_key_ms);
    memset(s_gt_key_n, 0, sizeof s_gt_key_n);
    s_gt_total_ms = 0.0;
    s_gt_frames = 0;
    s_gt_lost = 0;
    if (s_gt_nkeys > GT_KEYS * 3 / 4) {
        /* Start the table over; frames still in flight point into it. */
        for (i = 0; i < GT_FRAMES; i++)
            if (!s_gt[i].open)
                s_gt[i].n = 0;
        s_gt_nkeys = 0;
    }
}

static void fail(const char *what, HRESULT hr)
{
    fprintf(stderr, "[GPU] d3d11: %s failed (hr 0x%08lX)%c", what,
            (unsigned long)hr, 10);
}

static int blit_stretch(ID3D11Texture2D *src, float sx0, float sy0, float sw,
                        float sh, ID3D11RenderTargetView *dst, float dx0,
                        float dy0, float dw, float dh);

/* The texture the frame is drawn into (s_back_rtv's), with a reference:
 * the swap chain's back buffer, or in exclusive mode the canvas. */
static ID3D11Texture2D *back_tex(void)
{
    ID3D11Texture2D *t = NULL;

    if (s_excl) {
        if (s_canvas)
            ID3D11Texture2D_AddRef(s_canvas);
        return s_canvas;
    }
    if (FAILED(IDXGISwapChain1_GetBuffer(s_swap, 0, &IID_ID3D11Texture2D,
                                         (void **)&t)))
        return NULL;
    return t;
}

/* The swap chain's format (and the exclusive canvas's) for s_hdr_out. */
static DXGI_FORMAT swap_format(void)
{
    return s_hdr_out == HDR_OUT_PQ ? DXGI_FORMAT_R10G10B10A2_UNORM
         : s_hdr_out == HDR_OUT_SCRGB ? DXGI_FORMAT_R16G16B16A16_FLOAT
         : DXGI_FORMAT_B8G8R8A8_UNORM;
}

/* The swap chain's colour space for s_hdr_out, after every new or resized
 * swap chain (DXGI may reset it): HDR10 (PQ, BT.2020), scRGB (linear
 * BT.709) or plain sRGB. Not asked for while the swap chain has never been
 * HDR, so an SDR one stays exactly as before. 1 when set (or not needed). */
static int hdr_colour_space(void)
{
    IDXGISwapChain3 *s3 = NULL;
    DXGI_COLOR_SPACE_TYPE cs = s_hdr_out == HDR_OUT_PQ
                               ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                             : s_hdr_out == HDR_OUT_SCRGB
                               ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                             : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT sup = 0;
    int ok = 0;

    if (s_hdr_out == HDR_OUT_SDR && !s_hdr_ever)
        return 1;
    if (!s_swap || FAILED(IDXGISwapChain1_QueryInterface(s_swap,
            &IID_IDXGISwapChain3, (void **)&s3)))
        return 0;
    if (SUCCEEDED(IDXGISwapChain3_CheckColorSpaceSupport(s3, cs, &sup))
        && (sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
        && SUCCEEDED(IDXGISwapChain3_SetColorSpace1(s3, cs)))
        ok = 1;
    IDXGISwapChain3_Release(s3);
    return ok;
}

/* A view on the swap chain's buffer, just made or resized: the back
 * buffer's own, or in exclusive mode the monitor's (s_out_rtv, its size
 * read back). */
static int swap_view(void)
{
    ID3D11Texture2D *buf = NULL;
    HRESULT hr;

    hr = IDXGISwapChain1_GetBuffer(s_swap, 0, &IID_ID3D11Texture2D,
                                   (void **)&buf);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)buf,
                NULL, s_excl ? &s_out_rtv : &s_back_rtv);
    if (buf) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(buf, &d);
        if (s_excl) {
            s_out_w = d.Width;
            s_out_h = d.Height;
        }
        ID3D11Texture2D_Release(buf);
    }
    if (FAILED(hr)) {
        fail("back buffer view", hr);
        return 0;
    }
    if (!hdr_colour_space() && s_hdr_out != HDR_OUT_SDR)
        fprintf(stderr, "[HDR] the swap chain did not take its colour"
                " space%c", 10);
    return 1;
}

/* Exclusive mode: the s_bb_w x s_bb_h texture the frame is drawn into, in
 * the swap chain's format (canvas_to_out copies it there). */
static int make_canvas(void)
{
    D3D11_TEXTURE2D_DESC td;
    HRESULT hr;

    memset(&td, 0, sizeof td);
    td.Width = s_bb_w;
    td.Height = s_bb_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = swap_format();
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_canvas);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)s_canvas, NULL, &s_back_rtv);
    if (FAILED(hr)) {
        fail("full screen canvas", hr);
        return 0;
    }
    return 1;
}

/* Every view on the swap chain and the canvas let go, for a resize or a
 * new swap chain. The flush lets a released swap chain really go: a
 * window takes a new flip-model one only once its last is gone. */
static void drop_views(void)
{
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (s_back_rtv) {
        ID3D11RenderTargetView_Release(s_back_rtv);
        s_back_rtv = NULL;
    }
    if (s_out_rtv) {
        ID3D11RenderTargetView_Release(s_out_rtv);
        s_out_rtv = NULL;
    }
    if (s_canvas) {
        ID3D11Texture2D_Release(s_canvas);
        s_canvas = NULL;
    }
    ID3D11DeviceContext_Flush(s_ctx);
}

static void drop_swap_chain(void)
{
    if (s_excl_on) {
        IDXGISwapChain1_SetFullscreenState(s_swap, FALSE, NULL);
        s_excl_on = 0;
    }
    drop_views();
    IDXGISwapChain1_Release(s_swap);
    s_swap = NULL;
    ID3D11DeviceContext_Flush(s_ctx);
}

/* The swap chain, once the window exists. The window opens on its own thread
 * a moment after xbox_FramebufferWindowStart, so this is retried at every
 * present until it is there (or never, without RECOMP_FB_WINDOW). Remade
 * when exclusive full screen comes or goes (apply_display_mode); a remake
 * that fails is retried for a while, as a window takes a new swap chain
 * only once its old one is gone. */
static int ensure_swap_chain(void)
{
    DXGI_SWAP_CHAIN_DESC1 d;
    HWND hwnd, view;
    HRESULT hr;
    int frame;

    if (s_swap)
        return 1;
    if (s_swap_failed)
        return 0;
    hwnd = (HWND)xbox_FramebufferWindowHandle();
    if (!hwnd)
        return 0;
    /* The swap chain goes on the window's aspect-keeping child view, so a
     * resized window scales the picture without stretching it; on the
     * window itself in exclusive full screen or with RECOMP_PRESENT_ON_
     * WINDOW (the view hidden then: told before it is made). */
    frame = !s_excl_broken && (xbox_FramebufferWindowExclusive()
                               || present_on_window());
    xbox_FramebufferWindowOnFrame(frame);
    view = (HWND)xbox_FramebufferWindowGpuView(s_bb_w, s_bb_h);
    if (!view)
        view = hwnd;
#if defined(_WIN32)
    s_excl = frame && view != hwnd;
#else
    s_excl = frame;             /* no child view: the window is the frame */
#endif

    memset(&d, 0, sizeof d);
    d.Width = s_bb_w;
    d.Height = s_bb_h;
    if (s_excl) {
        int cw, ch;
        if (xbox_FramebufferWindowClientSize(hwnd, &cw, &ch) && cw > 0
            && ch > 0) {
            d.Width = (UINT)cw;
            d.Height = (UINT)ch;
        }
    }
    d.Format = swap_format();
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (!s_swap_flags_read) {
        s_swap_flags = vsync_swap_flags(s_factory);
        s_swap_flags_read = 1;
    }
    d.Flags = s_swap_flags;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(s_factory, (IUnknown *)s_dev,
                                              s_excl ? hwnd : view, &d, NULL,
                                              NULL, &s_swap);
    if (SUCCEEDED(hr)) {
        IDXGIFactory2_MakeWindowAssociation(s_factory, hwnd,
                                            DXGI_MWA_NO_ALT_ENTER);
        if (!swap_view() || (s_excl && !make_canvas())) {
            drop_views();
            IDXGISwapChain1_Release(s_swap);
            s_swap = NULL;
            hr = E_FAIL;
        }
    } else {
        fail(s_excl ? "CreateSwapChainForHwnd (frame window)"
                    : "CreateSwapChainForHwnd", hr);
    }
    if (FAILED(hr)) {
        if (s_excl) {
            /* Shown in the view (as borderless) instead. */
            fprintf(stderr, "[GPU] d3d11: swap chain on the frame window"
                    " not available: on the view (exclusive full screen"
                    " as borderless)%c", 10);
            s_excl_broken = 1;
            s_excl = 0;
            return ensure_swap_chain();
        }
        if (s_swap_made && ++s_swap_tries < 120)
            return 0;
        s_swap_failed = 1;
        return 0;
    }
    s_swap_made = 1;
    s_swap_tries = 0;
    /* From here on the window is ours; GDI would draw over every frame. */
    xbox_FramebufferWindowGpuOwned(1);
    if (s_excl)
        fprintf(stderr, "[GPU] d3d11: swap chain on the frame window %s"
                " (%ux%u, the frame %ux%u)%c",
                xbox_FramebufferWindowExclusive() ? "for exclusive full screen"
                : "(RECOMP_PRESENT_ON_WINDOW)", s_out_w, s_out_h, s_bb_w,
                s_bb_h, 10);
    else
        fprintf(stderr, "[GPU] d3d11: swap chain on the framebuffer window"
                " (%ux%u)%c", s_bb_w, s_bb_h, 10);
    return 1;
}

/* Exclusive mode: the swap chain's buffer at the window's size again (the
 * monitor's: after taking it or losing it, or on another monitor). */
static void resize_out(void)
{
    HRESULT hr;

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (s_out_rtv) {
        ID3D11RenderTargetView_Release(s_out_rtv);
        s_out_rtv = NULL;
    }
    ID3D11DeviceContext_Flush(s_ctx);
    hr = IDXGISwapChain1_ResizeBuffers(s_swap, 0, 0, 0, DXGI_FORMAT_UNKNOWN,
                                       s_swap_flags);
    if (FAILED(hr))
        fail("ResizeBuffers (full screen)", hr);
    swap_view();
}

/* Exclusive full screen as the window asks (fb_present.c): the swap chain
 * remade on the right window when it comes or goes (with RECOMP_PRESENT_ON_
 * WINDOW it stays on the frame window, and only the monitor is let go);
 * while it is wanted, the monitor taken whenever the window has the focus
 * (Windows lets go of it when another window gets the focus: Alt+Tab, a
 * message box), retried every 2 s when refused. Before each present.
 *
 * RECOMP_EXCLUSIVE_ANYFOCUS=1 (debug): also while no window has the focus
 * at all, as on a PC nobody is at (a test run started from a script). */
static void apply_display_mode(void)
{
    static int anyfocus = -1;
    int excl = !s_excl_broken && xbox_FramebufferWindowExclusive();
    int frame = !s_excl_broken && (excl || present_on_window());
    HWND hwnd = (HWND)xbox_FramebufferWindowHandle();
    int focus, cw, ch;
    BOOL fs = FALSE;

    if (anyfocus < 0)
        anyfocus = getenv("RECOMP_EXCLUSIVE_ANYFOCUS")
                   && atoi(getenv("RECOMP_EXCLUSIVE_ANYFOCUS"));

    if (s_shadow || !s_swap || !hwnd)
        return;
    if (frame != s_excl) {
        int was = s_excl_on;
        drop_swap_chain();
        s_excl_retry = 0;
        if (!ensure_swap_chain())
            return;
        /* DXGI put the window back where it was when it took the
         * monitor; the window places itself as its mode says. */
        if (was)
            xbox_FramebufferWindowReplace();
        if (!s_excl)
            xbox_FramebufferWindowShapeChanged(s_bb_w, s_bb_h);
    }
    if (!s_excl)
        return;
    if (!excl) {
        /* On the frame window without exclusive full screen: let go of
         * the monitor if it was held, and follow the window's size. */
        if (s_excl_on) {
            IDXGISwapChain1_SetFullscreenState(s_swap, FALSE, NULL);
            s_excl_on = 0;
            fprintf(stderr, "[GPU] d3d11: exclusive full screen off (the"
                    " swap chain stays on the frame window)%c", 10);
            resize_out();
            xbox_FramebufferWindowReplace();
        }
        if (xbox_FramebufferWindowClientSize(hwnd, &cw, &ch) && cw > 0
            && ch > 0 && ((uint32_t)cw != s_out_w || (uint32_t)ch != s_out_h))
            resize_out();
        return;
    }
    if (FAILED(IDXGISwapChain1_GetFullscreenState(s_swap, &fs, NULL)))
        fs = FALSE;
    if (s_excl_on && !fs) {
        fprintf(stderr, "[GPU] d3d11: exclusive full screen let go (the"
                " window lost the focus)%c", 10);
        s_excl_on = 0;
        resize_out();
    }
    focus = xbox_FramebufferWindowFocus(hwnd);
    if (!s_excl_on && (focus > 0 || (anyfocus && focus < 0))
        && !xbox_FramebufferWindowMinimized(hwnd)
        && GetTickCount64() >= s_excl_retry) {
        HRESULT hr = IDXGISwapChain1_SetFullscreenState(s_swap, TRUE, NULL);
        if (SUCCEEDED(hr)) {
            s_excl_on = 1;
            resize_out();
            fprintf(stderr, "[GPU] d3d11: exclusive full screen on (%ux%u)%c",
                    s_out_w, s_out_h, 10);
        } else {
            static int said;
            if (said++ < 5)
                fail("SetFullscreenState", hr);
            s_excl_retry = GetTickCount64() + 2000;
        }
    }
    /* Taken or not, the buffer follows the window (moved to another
     * monitor while windowed by Windows). */
    if (xbox_FramebufferWindowClientSize(hwnd, &cw, &ch) && cw > 0 && ch > 0
        && ((uint32_t)cw != s_out_w || (uint32_t)ch != s_out_h))
        resize_out();
}

/* Exclusive mode: the canvas onto the monitor's buffer, on black, where
 * the hidden GPU view is laid out (the picture's aspect ratio, centred). */
static void canvas_to_out(void)
{
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    int x, y, w, h, cw, ch;
    HWND hwnd = (HWND)xbox_FramebufferWindowHandle();

    if (!s_out_rtv || !s_canvas)
        return;
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_out_rtv, black);
    if (xbox_FramebufferWindowGpuViewRect(&x, &y, &w, &h) && hwnd
        && xbox_FramebufferWindowClientSize(hwnd, &cw, &ch) && cw > 0
        && ch > 0) {
        /* Client pixels to buffer pixels: the same while they match. */
        x = (int)((long long)x * s_out_w / cw);
        w = (int)((long long)w * s_out_w / cw);
        y = (int)((long long)y * s_out_h / ch);
        h = (int)((long long)h * s_out_h / ch);
    } else {
        xbox_FitAspect((int)s_out_w, (int)s_out_h, (int)s_bb_w, (int)s_bb_h,
                       &x, &y, &w, &h);
    }
    if (w == (int)s_bb_w && h == (int)s_bb_h && x >= 0 && y >= 0) {
        ID3D11Texture2D *out = NULL;
        if (SUCCEEDED(IDXGISwapChain1_GetBuffer(s_swap, 0,
                &IID_ID3D11Texture2D, (void **)&out))) {
            ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                    (ID3D11Resource *)out, 0, (UINT)x, (UINT)y, 0,
                    (ID3D11Resource *)s_canvas, 0, NULL);
            ID3D11Texture2D_Release(out);
        }
    } else {
        blit_stretch(s_canvas, 0.0f, 0.0f, (float)s_bb_w, (float)s_bb_h,
                     s_out_rtv, (float)x, (float)y, (float)w, (float)h);
    }
}

/* Surface i is not at the scale a surface made for the current target now
 * would get: boosted by another factor (boost: surface_boost_now's), or made
 * before the render scale last changed and at another one. */
static int surface_stale(int i, uint32_t boost)
{
    float want_x, want_y;
    if (s_surf[i].boost != boost)
        return 1;
    if (s_surf[i].gen == s_scale_gen)
        return 0;
    want_x = boost ? (float)boost : surface_scaled_now() ? s_rsx : 1.0f;
    want_y = boost ? (float)boost : surface_scaled_now() ? s_rsy : 1.0f;
    return s_surf[i].sx != want_x || s_surf[i].sy != want_y;
}

static void carry_add(int i, const char *why);  /* frame interpolation */
static void carry_add_zeta(int zi);
static int s_clearing;                  /* surface_current from d3d_clear */

/* The GPU texture for the current colour surface, made or grown to cover the
 * current clip: its index, or -1 when there is no surface to speak of. */
static int surface_current(void)
{
    uint32_t addr, w, h, scaled, boost;
    int i, stale;

    if (!g_pb.color_offset || !g_pb.pitch || !g_pb.clip_w || !g_pb.clip_h)
        return -1;
    if (s_boost_seen != s_boost_gen) {
        /* xbox_SetSurfaceBoost: surfaces remade at their next draw. */
        s_boost_seen = s_boost_gen;
        s_scale_gen++;
    }
    addr = pb_dma_resolve(g_pb.color_offset);
    w = g_pb.clip_x + g_pb.clip_w;
    h = g_pb.clip_y + g_pb.clip_h;
    if (((g_pb.format >> 8) & 0xF) == 2) {        /* swizzled: size in format */
        uint32_t sw = 1u << ((g_pb.format >> 16) & 0xF);
        uint32_t sh = 1u << ((g_pb.format >> 24) & 0xF);
        if (w > sw) w = sw;
        if (h > sh) h = sh;
    }
    /* Padded to the depth buffer's size: ZETA_W x ZETA_H host pixels. */
    boost = surface_boost_now(addr, w, h);
    if (w < ZETA_W / (boost ? boost : 1)) w = ZETA_W / (boost ? boost : 1);
    if (h < ZETA_H / (boost ? boost : 1)) h = ZETA_H / (boost ? boost : 1);
    if (w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
        || h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return -1;

    s_surf_tick++;
    for (i = 0; i < GPU_SURFACES; i++)
        if (s_surf[i].tex && s_surf[i].addr == addr
            && s_surf[i].pitch == g_pb.pitch)
            break;
    stale = i < GPU_SURFACES && surface_stale(i, boost);
    if (stale && s_surf[i].boost != boost) {
        static int said;
        if (said++ < 16)
            fprintf(stderr, "[GPU] d3d11: surface 0x%08X pitch %u remade"
                    " boosted x%u -> x%u (fmt 0x%X clip %ux%u)%c", addr,
                    g_pb.pitch, s_surf[i].boost, boost, g_pb.format,
                    g_pb.clip_w, g_pb.clip_h, 10);
    }
    if (i < GPU_SURFACES && s_surf[i].w >= w && s_surf[i].h >= h && !stale) {
        /* Drawn on before anything cleared it this frame: what it shows
         * builds on an earlier frame's picture (frame interpolation keeps
         * it for replays). A clear starts it afresh (over its clip: Conker's
         * second back buffer clears 638x480+2, and only that is shown). */
        if (s_surf[i].drawn_flip != g_pb.flips && !s_clearing)
            carry_add(i, "drawn over");
        s_surf[i].bpp = pb_surface_bpp();
        s_surf[i].swz = ((g_pb.format >> 8) & 0xF) == 2;
        s_surf[i].used = s_surf_tick;
        s_surf[i].drawn_flip = g_pb.flips;
        s_surf[i].gen = s_scale_gen;
        return i;
    }
    /* A grown surface keeps the scale it was made with; one made at an old
     * render scale is remade at the current one. */
    scaled = i < GPU_SURFACES && !stale ? s_surf[i].scaled
                                        : (uint32_t)surface_scaled_now();
    if (boost) {
        scaled = 0;
        s_stat.boosted++;
    }
    if (i == GPU_SURFACES) {
        /* An empty slot, or the one unused longest. Conker's menu room
         * draws into new render-target addresses every frame; a round
         * robin threw the frame itself out mid-frame (run 169: 2510
         * surfaces made, every few frames only the glow left on black). */
        int k;
        for (i = 0, k = 1; k < GPU_SURFACES && s_surf[i].tex; k++)
            if (!s_surf[k].tex || s_surf[k].used < s_surf[i].used)
                i = k;
        if (s_surf[i].tex)
            note_evicted(s_surf[i].addr);
        if (s_stat.surfaces++ < 48) {
            char bt[24] = "";
            if (boost)
                snprintf(bt, sizeof bt, ", boosted x%u", boost);
            fprintf(stderr, "[GPU] d3d11: surface %u: 0x%08X pitch %u"
                    " clip %ux%u+%u+%u fmt 0x%X (slot %d%s%s%s)%c",
                    s_stat.surfaces, addr, g_pb.pitch, g_pb.clip_w,
                    g_pb.clip_h, g_pb.clip_x, g_pb.clip_y, g_pb.format, i,
                    s_surf[i].tex ? ", evicting" : "",
                    scaled ? ", scaled" : "", bt, 10);
        }
    } else if (s_surf[i].boost == boost) {
        /* Grow: keep the larger of old and new in each direction (a
         * boosted one remade at another factor is padded anew). */
        if (s_surf[i].w > w) w = s_surf[i].w;
        if (s_surf[i].h > h) h = s_surf[i].h;
    }
    {
        /* A grown surface keeps what was drawn on it: a title can widen its
         * clip partway through a frame, and starting over empty lost the
         * part already drawn. */
        GpuSurface old = s_surf[i];
        D3D11_TEXTURE2D_DESC d;
        HRESULT hr;
        int shown = s_shown == i;
        float sx = boost ? (float)boost : scaled ? s_rsx : 1.0f;
        float sy = boost ? (float)boost : scaled ? s_rsy : 1.0f;
        memset(&s_surf[i], 0, sizeof s_surf[i]);
        memset(&d, 0, sizeof d);
        d.Width = to_host(w, sx);
        d.Height = to_host(h, sy);
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        hr = ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &s_surf[i].tex);
        if (SUCCEEDED(hr))
            hr = ID3D11Device_CreateRenderTargetView(s_dev,
                    (ID3D11Resource *)s_surf[i].tex, NULL, &s_surf[i].rtv);
        if (SUCCEEDED(hr) && old.tex && old.addr == addr
            && old.pitch == g_pb.pitch) {
            if (old.sx == sx && old.sy == sy)
                ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                        (ID3D11Resource *)s_surf[i].tex, 0, 0, 0, 0,
                        (ID3D11Resource *)old.tex, 0, NULL);
            else        /* the render scale changed: the picture stretched */
                blit_stretch(old.tex, 0.0f, 0.0f, (float)old.tw,
                             (float)old.th, s_surf[i].rtv, 0.0f, 0.0f,
                             (float)to_host(old.w, sx),
                             (float)to_host(old.h, sy));
        }
        if (old.srv) ID3D11ShaderResourceView_Release(old.srv);
        if (old.rtv) ID3D11RenderTargetView_Release(old.rtv);
        if (old.tex) ID3D11Texture2D_Release(old.tex);
        if (FAILED(hr)) {
            static int said;
            if (!said++)
                fail("surface texture", hr);
            if (s_surf[i].tex) ID3D11Texture2D_Release(s_surf[i].tex);
            memset(&s_surf[i], 0, sizeof s_surf[i]);
            if (shown)
                s_shown = -1;
            return -1;
        }
        /* Replaced by a different surface: it is no longer the one shown. */
        if (shown && old.addr != addr)
            s_shown = -1;
        s_surf[i].tw = d.Width;
        s_surf[i].th = d.Height;
        s_surf[i].sx = sx;
        s_surf[i].sy = sy;
    }
    s_surf[i].addr = addr;
    surf_bloom_add(addr);
    s_surf[i].pitch = g_pb.pitch;
    s_surf[i].w = w;
    s_surf[i].h = h;
    s_surf[i].scaled = scaled;
    s_surf[i].boost = boost;
    s_surf[i].bpp = pb_surface_bpp();
    s_surf[i].swz = ((g_pb.format >> 8) & 0xF) == 2;
    s_surf[i].used = s_surf_tick;
    s_surf[i].drawn_flip = g_pb.flips;
    s_surf[i].gen = s_scale_gen;
    return i;
}

/* Surface i was cleared or drawn over the current clip: it is the one to
 * present if it is the first since the flip or the biggest so far, as
 * note_drawn decides in the software path. */
static void note_shown(int i)
{
    if (s_shown_stale || s_shown < 0
        || g_pb.clip_w * g_pb.clip_h >= s_shown_w * s_shown_h) {
        s_shown = i;
        s_shown_stale = 0;
        s_shown_x = g_pb.clip_x; s_shown_y = g_pb.clip_y;
        s_shown_w = g_pb.clip_w; s_shown_h = g_pb.clip_h;
    }
}

/* The clear value is in the surface's own pixel format (see clear_surface in
 * nv2a_draw_sw.c): a 16-bit surface takes its low half as R5G6B5. */
static void clear_rgba(float c[4])
{
    uint32_t v = g_pb.clear_color;

    switch (pb_surface_bpp()) {
    case 2:
        c[0] = (float)((v >> 11) & 0x1F) / 31.0f;
        c[1] = (float)((v >>  5) & 0x3F) / 63.0f;
        c[2] = (float)( v        & 0x1F) / 31.0f;
        c[3] = 1.0f;
        break;
    case 1:
        c[0] = c[1] = c[2] = (float)(v & 0xFF) / 255.0f;
        c[3] = 1.0f;
        break;
    default:
        c[0] = (float)((v >> 16) & 0xFF) / 255.0f;
        c[1] = (float)((v >>  8) & 0xFF) / 255.0f;
        c[2] = (float)( v        & 0xFF) / 255.0f;
        c[3] = (float)( v >> 24        ) / 255.0f;
        break;
    }
}

/* ── Depth and stencil ─────────────────────────────────────────────────────
 *
 * One D24S8 texture per zeta surface, found by SURFACE_ZETA_OFFSET as the
 * software path finds its host buffers (zbuf_slot), ZETA_W x ZETA_H like
 * them. Depth arrives in the zeta format's units, as the clear value does
 * (0..0xFFFFFF for Z24, 0..0xFFFF for Z16), and is stored as 0..1.
 * Typeless, so the zeta copy pass (texture_from_zeta) can read it back. */

typedef struct {
    uint32_t offset;                    /* SURFACE_ZETA_OFFSET, as written */
    uint32_t zf;                        /* zeta format: 1 Z16, 2 Z24S8 */
    uint32_t scaled;                    /* for scaled colour surfaces */
    uint32_t boost;                     /* for boosted ones: their factor */
    uint32_t tw, th;                    /* the texture, in host pixels */
    uint32_t used;                      /* s_zeta_tick at the last draw */
    uint32_t clear_flip, draw_flip;     /* g_pb.flips at the last full clear
                                         * (depth and stencil), last draw */
    ID3D11Texture2D          *tex;
    ID3D11DepthStencilView   *dsv;
    ID3D11ShaderResourceView *srv_z, *srv_s;
} GpuZeta;

/* With RECOMP_RENDER_RES a zeta surface can have two buffers, one per
 * colour-surface scale: D3D11 binds a depth buffer only with targets of its
 * own size. A clear clears both; a title drawing the same zeta under a
 * scaled and an unscaled target would see two depth buffers where it has
 * one, which Conker does not do (its depth-tested passes all go to the
 * frame). */
#define GPU_ZETAS 8
static GpuZeta  s_zeta[GPU_ZETAS];
static int      s_zeta_next;
static uint32_t s_zeta_tick;

/* SURFACE_FORMAT bits 4-7, the zeta format: 1 is Z16, 2 is Z24S8. */
static uint32_t zeta_format(void)
{
    return (g_pb.format >> 4) & 0xF;
}

/* Guest depth units to the 0..1 the depth buffer holds. */
static float zeta_scale(void)
{
    return zeta_format() == 1 ? 1.0f / 65535.0f : 1.0f / 16777215.0f;
}

/* Host pixels per guest pixel of depth buffer i. */
static float zeta_sx(int i)
{
    return s_zeta[i].boost ? (float)s_zeta[i].boost
                           : s_zeta[i].scaled ? s_rsx : 1.0f;
}

static float zeta_sy(int i)
{
    return s_zeta[i].boost ? (float)s_zeta[i].boost
                           : s_zeta[i].scaled ? s_rsy : 1.0f;
}

/* The depth buffer of the current zeta surface for colour surfaces of the
 * given scale (scaled, or boosted by boost), made (depth 1, stencil 0, as
 * zbuf_slot fills its new buffers: farther than anything) when there is
 * none and create is set: its index, or -1. A boosted surface's buffer is
 * the size of its texture, bw x bh host pixels (ignored when not boosted).
 * ponytail: one made for a boosted surface after the guest cleared the
 * zeta surface starts at depth 1 rather than the clear value (Conker's
 * boosted shadow pictures draw without depth). */
static int zeta_current(int create, uint32_t scaled, uint32_t boost,
                        uint32_t bw, uint32_t bh)
{
    D3D11_TEXTURE2D_DESC d;
    D3D11_DEPTH_STENCIL_VIEW_DESC dv;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    GpuZeta *z;
    HRESULT hr;
    int i;

    for (i = 0; i < GPU_ZETAS; i++)
        if (s_zeta[i].tex && s_zeta[i].offset == g_pb.zeta_offset
            && s_zeta[i].scaled == scaled && s_zeta[i].boost == boost
            && (!boost || (s_zeta[i].tw == bw && s_zeta[i].th == bh))) {
            s_zeta[i].zf = zeta_format();
            return i;
        }
    if (!create)
        return -1;
    i = s_zeta_next++ % GPU_ZETAS;
    z = &s_zeta[i];
    if (z->srv_s) ID3D11ShaderResourceView_Release(z->srv_s);
    if (z->srv_z) ID3D11ShaderResourceView_Release(z->srv_z);
    if (z->dsv) ID3D11DepthStencilView_Release(z->dsv);
    if (z->tex) ID3D11Texture2D_Release(z->tex);
    memset(z, 0, sizeof *z);

    memset(&d, 0, sizeof d);
    d.Width = boost ? bw : to_host(ZETA_W, scaled ? s_rsx : 1.0f);
    d.Height = boost ? bh : to_host(ZETA_H, scaled ? s_rsy : 1.0f);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R24G8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    hr = ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &z->tex);
    if (SUCCEEDED(hr)) {
        memset(&dv, 0, sizeof dv);
        dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        hr = ID3D11Device_CreateDepthStencilView(s_dev,
                (ID3D11Resource *)z->tex, &dv, &z->dsv);
    }
    memset(&sv, 0, sizeof sv);
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (SUCCEEDED(hr)) {
        sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        hr = ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)z->tex, &sv, &z->srv_z);
    }
    if (SUCCEEDED(hr)) {
        sv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        hr = ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)z->tex, &sv, &z->srv_s);
    }
    if (FAILED(hr)) {
        static int said;
        if (!said++)
            fail("depth buffer", hr);
        if (z->srv_z) ID3D11ShaderResourceView_Release(z->srv_z);
        if (z->dsv) ID3D11DepthStencilView_Release(z->dsv);
        if (z->tex) ID3D11Texture2D_Release(z->tex);
        memset(z, 0, sizeof *z);
        return -1;
    }
    ID3D11DeviceContext_ClearDepthStencilView(s_ctx, z->dsv,
            D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    z->offset = g_pb.zeta_offset;
    z->zf = zeta_format();
    z->scaled = scaled;
    z->boost = boost;
    z->tw = d.Width;
    z->th = d.Height;
    s_stat.zeta_made++;
    return i;
}

/* Depth (bit 0) and stencil (bit 1) clears: the whole buffer whatever the
 * clip, as zbuf_clear and sbuf_clear do, to the value in ZSTENCIL_CLEAR.
 * Every buffer of this zeta surface, scaled or not; when there is none yet,
 * one for the current colour target's scale. */
static void zeta_clear(uint32_t param)
{
    UINT flags = 0;
    float z;
    int i, n = 0;

    if (param & 0x01) flags |= D3D11_CLEAR_DEPTH;
    if (param & 0x02) flags |= D3D11_CLEAR_STENCIL;
    z = zeta_format() == 1 ? (float)(g_pb.zstencil_clear & 0xFFFF)
                           : (float)(g_pb.zstencil_clear >> 8);
    z *= zeta_scale();
    for (i = 0; i < GPU_ZETAS; i++)
        if (s_zeta[i].tex && s_zeta[i].offset == g_pb.zeta_offset)
            break;
    if (i == GPU_ZETAS)
        zeta_current(1, (uint32_t)surface_scaled_now(), 0, 0, 0);
    for (i = 0; i < GPU_ZETAS; i++)
        if (s_zeta[i].tex && s_zeta[i].offset == g_pb.zeta_offset) {
            s_zeta[i].zf = zeta_format();
            if ((param & 3) == 3)
                s_zeta[i].clear_flip = g_pb.flips;
            ID3D11DeviceContext_ClearDepthStencilView(s_ctx, s_zeta[i].dsv,
                    flags, z > 1.0f ? 1.0f : z,
                    (UINT8)(g_pb.zstencil_clear & 0xFF));
            n++;
        }
    if (n)
        s_stat.zeta_clears++;
}

/* ponytail: all four colour channels whatever the mask bits say. */
/* Frame interpolation's underlay (d3d_interp, NV_INTERP_UNDER). */
static int s_main_zi = -1;              /* the zeta last drawn with into s_shown */
static int s_under_on;
static ID3D11Texture2D *s_under;
static ID3D11Texture2D *s_under_for;    /* the surface texture it stands in */

static void d3d_clear(uint32_t param)
{
    D3D11_RECT r;
    float c[4];
    int i;

    /* The window opens on the first clear, as in the software path. */
    xbox_FramebufferWindowStart();
    if (param & 0x03)
        zeta_clear(param);
    if (!(param & NV097_CLEAR_COLOR_MASK))
        return;
    s_clearing = 1;
    i = surface_current();
    s_clearing = 0;
    if (i < 0) {
        s_stat.clears_skipped++;
        return;
    }
    clear_rgba(c);
    {
        /* RECOMP_GPU_CLEAR_TEST: every colour clear is red, then green,
         * then blue, a second each. A title that clears to black shows
         * nothing either way; this proves the clear reaches the window and
         * the dumps, in the right channel order. By the clock, not the flip
         * count: with nothing drawn a title's flips come in bursts. */
        static int test = -1;
        if (test < 0)
            test = getenv("RECOMP_GPU_CLEAR_TEST") != NULL;
        if (test) {
            uint32_t phase = (uint32_t)((GetTickCount64() / 1000) % 3);
            c[0] = phase == 0 ? 1.0f : 0.0f;
            c[1] = phase == 1 ? 1.0f : 0.0f;
            c[2] = phase == 2 ? 1.0f : 0.0f;
            c[3] = 1.0f;
        }
    }
    r.left = (LONG)to_host(g_pb.clip_x, surf_sx(i));
    r.top = (LONG)to_host(g_pb.clip_y, surf_sy(i));
    r.right = (LONG)to_host(g_pb.clip_x + g_pb.clip_w, surf_sx(i));
    r.bottom = (LONG)to_host(g_pb.clip_y + g_pb.clip_h, surf_sy(i));
    if (s_under_on && s_under && s_surf[i].tex == s_under_for) {
        D3D11_TEXTURE2D_DESC d;
        D3D11_BOX b;
        ID3D11Texture2D_GetDesc(s_under, &d);
        b.left = (UINT)r.left; b.top = (UINT)r.top; b.front = 0;
        b.right = (UINT)r.right; b.bottom = (UINT)r.bottom; b.back = 1;
        if (b.right > d.Width)
            b.right = d.Width;
        if (b.bottom > d.Height)
            b.bottom = d.Height;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                (ID3D11Resource *)s_surf[i].tex, 0, b.left, b.top, 0,
                (ID3D11Resource *)s_under, 0, &b);
    } else {
        ID3D11DeviceContext1_ClearView(s_ctx1, (ID3D11View *)s_surf[i].rtv,
                                       c, &r, 1);
    }
    gt_frame_begin();
    gt_mark(GT_CLEAR, GT_KEYS);
    s_stat.clears++;
    note_shown(i);
}

/* ── Batches ───────────────────────────────────────────────────────────────
 *
 * Vertices come out of the CPU, pixels out of the GPU. A batch that runs a
 * vertex program -- every batch Conker draws, 2D ones included, since Xbox
 * D3D puts even pre-transformed vertices through a pass-through program --
 * is transformed by the software path's interpreter (pb_transform_batch);
 * a fixed-function batch whose positions are already pixels is read through
 * the same helpers raster_batch uses (pb_fixed_vertex with the combiners,
 * the flat-path fetches without). Either way each vertex ends up as an
 * Nv2aVshOutput, which is also the GPU vertex: the batch goes up as it is,
 * with an index list that cuts its primitive into triangles the way
 * raster_batch cuts it. The shaders are in nv2a_draw_d3d11_hlsl.h. A
 * triangle reaching behind the eye or the near plane is clipped on the CPU
 * (clip_triangle, as raster_xf_clipped does). */

#include "nv2a_draw_d3d11_hlsl.h"
#include "nv2a_vsh_gpu.h"
#include "shader_pack.h"
#include "nv2a_vsh_hlsl.h"
#include "nv2a_vsh_lit.h"

#define NV_CLIP_W 1e-3f                 /* as in nv2a_draw_sw.c */
enum { BV_OK = 1, BV_CLIP = 2 };        /* s_bv_ok; 0: not usable */

static Nv2aVshOutput s_bv[NV_MAX_INDICES];          /* fixed-function batches */
static uint8_t       s_bv_ok[NV_MAX_INDICES];       /* vertex usable */
/* The triangle list: at most one triangle per vertex, and a clipped one
 * fans into at most three. */
static uint32_t      s_ib[9 * NV_MAX_INDICES];
static uint32_t      s_part_out[NV_MAX_INDICES / 3];  /* build_triangles */

static ID3D11VertexShader *s_vs;
static ID3D11PixelShader  *s_ps;
static ID3D11InputLayout  *s_layout;
static ID3D11Buffer       *s_cb;
/* The pixel shader's second constant buffer (cbuffer D): per stage, the
 * last texel centre a surface read as it is may sample (RECOMP_RTT_DIRECT),
 * 0 for the others. Apart from cbuffer C so the vertex programs' shaders
 * (and their cache) stay as they are; uploaded only when it changes. */
static ID3D11Buffer       *s_cb1;
static struct {
    float tclamp[4][4];
    float tfill[4][4];                  /* RECOMP_BOOST_FILL, see rtt_fill */
    float tsmooth[4][4];                /* the title's light maps: stage_lightmap */
    float tnear[4];                     /* x y receiver_draw's passes,
                                         * z w stage_lightmap's ambient */
    uint32_t tdot[4];                   /* x: SET_DOT_RGBMAPPING, y: dot-product
                                         * modes drawn (pb_dot_modes_on) */
} s_cbd;
/* Per stage reading a surface as it is: coordinate scale x y, clamp x y
 * (texture_from_surface, RECOMP_RTT_DIRECT). */
static float s_rtt_direct[4][4];
/* Per stage reading a boosted surface in a pass drawing into it: the
 * shader's tfill (texture_from_surface, rtt_fill). */
static float s_rtt_fill[4][4];
static ID3D11RasterizerState *s_rs;        /* depth clamped to 0..1 */
static ID3D11RasterizerState *s_rs_zcull;  /* outside 0..1 dropped */

/* The shader's constant buffer; see the cbuffer in nv2a_draw_d3d11_hlsl.h. */
enum { PATH_FLAT = 0, PATH_MODULATE = 1, PATH_COMBINERS = 2 };
typedef struct {
    float    rt[4];
    float    tscale[4][4];
    uint32_t mode[4];                   /* path, bound stages, alpha func, ref */
    uint32_t stage[4];                  /* stage program, clip planes, control, fog */
    uint32_t icw[8][4];
    float    cf0[8][4], cf1[8][4];
    uint32_t fin[4];
    float    fc0[4], fc1[4], fogc[4], fogp[4];
    float    zsc[4];                    /* depth units to 0..1 */
    float    bmat[4][4];                /* per stage: BUMP_ENV_MAT 00 01 10 11 */
    float    bsc[4][4];                 /* per stage: bump scale, offset, input stage */
} GpuConsts;

/* The zeta copy pass (texture_from_zeta): its shaders and constants. */
static ID3D11VertexShader *s_zvs;
static ID3D11PixelShader  *s_zps;
static ID3D11Buffer       *s_zcb;

/* fill_blur's constants (s_hlsl_fill's cbuffer Xc): one pass of up to
 * FILL_TAPS bilinear taps along one axis. */
#define FILL_TAPS 64u
typedef struct {
    float inv[2];                       /* 1 / the source's size */
    float dir[2];                       /* the pass's axis: (1,0) or (0,1) */
    float lo[2], hi[2];                 /* first and last texel centre read */
    float taps, pad[3];                 /* how many of tw are used */
    float tw[FILL_TAPS][2];             /* per tap: offset (texels), weight */
} FillConsts;

/* The stretch copy pass (blit_stretch): its pixel shader, constants and
 * bilinear sampler; the vertex shader is the zeta pass's. */
static ID3D11PixelShader  *s_bps;
static ID3D11PixelShader  *s_xps;       /* fill_blur's pass (s_hlsl_fill) */
static ID3D11Buffer       *s_xcb;       /* its constants, FillConsts */
static ID3D11Buffer       *s_bcb;
static ID3D11SamplerState *s_bsamp;

/* The shaders below are compiled at the first draw, and the combiner shader
 * ("ps") took ~3 s: the executor stops answering the title's vblank DPC for
 * that long, so nothing is shown (Conker's boot loading screen never
 * appeared, 2026-10-30). The bytecode is kept beside the vertex-program
 * shaders (RECOMP_VSH_GPU_CACHE) as <key>.cso, key = hash of the source as
 * the preprocessor leaves it (src_hash), entry, target and flags, so it
 * compiles once per machine; a later start packs those files into one
 * (shader_pack.h). Unset: no cache.
 * shader_path: that file's name (0 without a cache). */
#define FNV_PRIME 0x100000001B3ull
static volatile LONG s_names_pp, s_names_raw;  /* shader_path's names: from
                                                * the preprocessed source;
                                                * the raw one (it failed) */
static volatile LONG64 s_names_us;             /* preprocessing them */

/* A line D3DPreprocess left only to keep line numbers: #line N "name" (or
 * # N "name"). s: its first character that is not a space. */
static int line_mark(const char *s, const char *e)
{
    if (s >= e || *s != '#')
        return 0;
    for (s++; s < e && (*s == ' ' || *s == '\t'); s++)
        ;
    return (s < e && *s >= '0' && *s <= '9')
           || (e - s >= 4 && !memcmp(s, "line", 4));
}

/* src hashed into h as the preprocessor leaves it: comments, code behind
 * conditions it does not meet and macro names are gone, so a combiner
 * setup's name changes only when text it compiles changes, and a feature
 * behind an #if on K_ words a setup does not meet leaves that setup's name
 * as it was (Conker to-do 284: any edit of the shared text renamed every
 * setup, so every player's pixel shaders were made again after an
 * update). Line marks, blank lines and runs of spaces are left out too:
 * the bytecode has no line numbers (no debug information). The raw src
 * when preprocessing fails. */
static uint64_t src_hash(const char *src, uint64_t h)
{
    ID3DBlob *out = NULL, *err = NULL;
    LARGE_INTEGER t0, t1, fq;
    const char *s, *e, *end;
    HRESULT hr;

    QueryPerformanceCounter(&t0);
    hr = D3DPreprocess(src, strlen(src), "nv2a_draw_d3d11", NULL, NULL,
                       &out, &err);
    if (err)
        ID3D10Blob_Release(err);
    if (FAILED(hr) || !out) {
        if (out)
            ID3D10Blob_Release(out);
        InterlockedIncrement(&s_names_raw);
        for (s = src;; s++) {
            h = (h ^ (uint8_t)*s) * FNV_PRIME;
            if (!*s)
                return h;
        }
    }
    s = (const char *)ID3D10Blob_GetBufferPointer(out);
    end = s + ID3D10Blob_GetBufferSize(out);
    while (s < end && *s) {
        int any = 0, gap = 0;
        for (e = s; e < end && *e && *e != '\n'; e++)
            ;
        while (s < e && (*s == ' ' || *s == '\t' || *s == '\r'))
            s++;
        if (!line_mark(s, e)) {
            for (; s < e; s++) {
                if (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\v'
                    || *s == '\f') {
                    gap = 1;
                    continue;
                }
                if (gap && any)
                    h = (h ^ ' ') * FNV_PRIME;
                h = (h ^ (uint8_t)*s) * FNV_PRIME;
                any = 1;
                gap = 0;
            }
            if (any)
                h = (h ^ '\n') * FNV_PRIME;
        }
        s = e < end && *e == '\n' ? e + 1 : e;
    }
    ID3D10Blob_Release(out);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    InterlockedIncrement(&s_names_pp);
    InterlockedAdd64(&s_names_us, (LONG64)((t1.QuadPart - t0.QuadPart)
                                           * 1000000 / fq.QuadPart));
    return h;
}

static int shader_path(const char *src, const char *entry,
                       const char *target, char *path, size_t cap)
{
    const char *dir = getenv("RECOMP_VSH_GPU_CACHE");
    uint64_t h = 0xCBF29CE484222325ull;
    const char *parts[2];
    size_t i, n;
    int p;

    if (!dir || !dir[0] || !strcmp(dir, "0") || strlen(dir) > MAX_PATH)
        return 0;
    h = src_hash(src, h);
    parts[0] = entry;
    parts[1] = target;
    for (p = 0; p < 2; p++)
        for (i = 0, n = strlen(parts[p]) + 1; i < n; i++)
            h = (h ^ (uint8_t)parts[p][i]) * FNV_PRIME;
    h = (h ^ D3DCOMPILE_OPTIMIZATION_LEVEL3) * FNV_PRIME;
#if !defined(_WIN32)
    {
        /* Native Linux: the compiler in the key, as nv2a_vsh_gpu.c src_key. */
        const char *c = xbox_ShaderCompilerId();
        for (; *c; c++)
            h = (h ^ (uint8_t)*c) * FNV_PRIME;
    }
#endif
    snprintf(path, cap, "%s\\%016llX.cso", dir, (unsigned long long)h);
    return 1;
}

/* compile_src_ex's flags. CS_NO_TOUCH: a load is not a use (no touch: the
 * combiner setups made ahead, RECOMP_PS_PRELOAD). CS_LOAD_ONLY: NULL when
 * it is not in the cache (RECOMP_PS_PRELOAD=2). */
enum { CS_NO_TOUCH = 1, CS_LOAD_ONLY = 2 };

/* src compiled (or loaded from the cache); *loaded (may be NULL) says it
 * came from the cache. quiet: no line for a compile that worked. flags:
 * CS_*. */
static ID3DBlob *compile_src_ex(const char *src, const char *entry,
                                const char *target, int quiet, int *loaded,
                                int flags)
{
    ID3DBlob *code = NULL, *err = NULL;
    char path[MAX_PATH + 32] = "", tmp[MAX_PATH + 48];
    LARGE_INTEGER t0, t1, fq;
    FILE *f = NULL;
    uint64_t key;
    size_t pn;
    void *packed;
    int kind;
    HRESULT hr;

    if (loaded)
        *loaded = 0;
    if (!shader_path(src, entry, target, path, sizeof path))
        path[0] = 0;
    if (path[0] && shader_pack_parse(path, &kind, &key)
        && (packed = shader_pack_get(kind, key, &pn)) != NULL) {
        if (SUCCEEDED(D3DCreateBlob((SIZE_T)pn, &code)))
            memcpy(ID3D10Blob_GetBufferPointer(code), packed, pn);
        else
            code = NULL;
        free(packed);
        if (code) {
            if (loaded)
                *loaded = 1;
            if (!(flags & CS_NO_TOUCH))
                nv2a_vsh_gpu_cache_touch(path);
            return code;
        }
    }
    if (path[0]) {
        CreateDirectoryA(getenv("RECOMP_VSH_GPU_CACHE"), NULL);
        if (fopen_s(&f, path, "rb"))
            f = NULL;
    }

    if (f) {
        long n;
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)n, &code))
            && fread(ID3D10Blob_GetBufferPointer(code), 1, (size_t)n, f)
               != (size_t)n) {
            ID3D10Blob_Release(code);
            code = NULL;
        }
        fclose(f);
        if (code) {
            if (loaded)
                *loaded = 1;
            if (!(flags & CS_NO_TOUCH))
                nv2a_vsh_gpu_cache_touch(path);   /* a pre-compile pass: used */
            return code;
        }
    }
    if (flags & CS_LOAD_ONLY)
        return NULL;
    QueryPerformanceCounter(&t0);
    hr = D3DCompile(src, strlen(src), "nv2a_draw_d3d11",
                    NULL, NULL, entry, target,
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] d3d11: shader %s failed: %s%c", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?", 10);
        if (code) ID3D10Blob_Release(code);
        code = NULL;
    } else {
        if (!quiet)
            fprintf(stderr, "[GPU] d3d11: shader %s compiled in %.0f ms%c",
                    entry, (double)(t1.QuadPart - t0.QuadPart) * 1000.0
                           / fq.QuadPart, 10);
        /* Written beside its name and renamed, so a run that stops halfway
         * never leaves a short file to be loaded next time. */
        if (path[0]) {
            snprintf(tmp, sizeof tmp, "%s.%lu", path,
                     (unsigned long)GetCurrentThreadId());
            if (!fopen_s(&f, tmp, "wb") && f) {
                size_t n = ID3D10Blob_GetBufferSize(code);
                int ok = fwrite(ID3D10Blob_GetBufferPointer(code), 1, n, f) == n;
                ok = !fclose(f) && ok;
                if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
                    DeleteFileA(tmp);
            }
        }
    }
    if (err)
        ID3D10Blob_Release(err);
    return code;
}

static ID3DBlob *compile_src(const char *src, const char *entry,
                             const char *target, int quiet, int *loaded)
{
    return compile_src_ex(src, entry, target, quiet, loaded, 0);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    return compile_src(s_hlsl, entry, target, 0, NULL);
}

/* RECOMP_PS_SPEC (on; =0 off, =2 on even frames only, for the held-picture
 * check as RECOMP_DRAW_MERGE=2): a pixel shader per combiner setup. The
 * one combiner shader reads the setup from the constant buffer, so every
 * pixel walks up to eight stages through switches on the register numbers:
 * ~3700 instruction slots. At a big render size that is the GPU's limit
 * (It's War's beach at 200 % of 1080p: 22.6 ms a frame, 2026-11-04). The
 * same source with one setup's words defined as literals (the K_ macros at
 * its top) folds down to what that setup does: the beach's water quad, 75
 * slots. Compiled on a worker thread, ~70 ms each, and kept in the shader
 * cache with the others; a batch draws with the one shader until its own is
 * ready. Values (factors, fog, texture flags, alpha test) stay in the
 * constant buffer, so one shader serves every draw of its setup. */
typedef struct {
    uint32_t bound, prog, clip, ctrl, fin[2], icw[8][4];
} PsKey;

/* RECOMP_PS_PRELOAD (on; =0 off; =2 load only): the setups this machine
 * has drawn are listed in the shader cache folder (ps_setups.bin: a
 * header, then one PsKey each, appended when a draw's setup gets its
 * shader), and at the first draw every listed setup's shader is made
 * ahead on the workers, behind any setup a draw is waiting for. A level's
 * setups are then ready before its first frame. Under Proton each
 * CreatePixelShader took ~35 ms (DXVK translating it; the Steam Deck,
 * 2026-11-20; Windows ~0) and the intro's walk-in met 49 setups new to
 * the run: 0.13-1.1 s frames, drawn meanwhile with the one shader, which
 * the Deck's GPU runs at ~16 fps. Loaded ahead: one 247 ms frame.
 * A listed setup not in the cache (a toolkit whose shader text changed
 * renames them all, a pre-compile pass deleted it) is compiled there and
 * then (Conker to-do 284: the 0.6.0 build's first menu on the Deck, 189
 * of 190 setups made when drawn, ~0.8 s of a compile thread each); =2
 * leaves it to be made when drawn, as before.
 * Off during a pre-compile pass (RECOMP_SHADER_CACHE_TOUCH): the pass
 * needs to see which files its levels use. There the listed setups' files
 * are only marked used (write time now, nv2a_vsh_gpu_cache_touch), so the
 * pass's clean-up keeps them: setups only real play draws (an intro the
 * pass skips, say) were deleted before, and the next run, finding them
 * listed but gone, made them mid-level again. A file of an older source
 * (another name) is not marked and still goes. */
#define PS_SPEC_MAX 2048                /* setups kept; past it, the one shader */
#define PS_LIST_MAGIC 0x314B5350u       /* "PSK1" */
/* Better water's setups (ps_spec_source_water) are listed in a file of their
 * own, ps_water.bin: a header, then a PsKey and its water word each. Kept
 * apart so ps_setups.bin keeps its layout (a build before them reads it
 * as it was, and does not start it again) and is never asked to hold a
 * record it cannot read. */
#define PS_WLIST_MAGIC 0x31575350u      /* "PSW1" */
/* A water word (K_WATER): bits 0-1 the stage that reads the title's copy,
 * then these. */
#define WATER_W_ON    0x10u             /* better water's shader */
#define WATER_W_FLUID 0x20u             /* a coloured fluid (K_FLUID) */
#define WATER_W_DOT   0x40u             /* its copy read through DOT_ST */
#define WATER_W_FLOW  0x80u             /* clear water's ripples (K_FLOW) */
#define WATER_W_RING  0x100u            /* the rings' wave sheet (K_RING) */
#define WATER_W_CAUS  0x200u            /* light ripples on the bed (K_CAUS) */
typedef struct {
    PsKey key;
    uint32_t lit;                       /* a lit program's variant
                                         * (nv2a_vsh_lit_word; 0: ps) */
    uint32_t water;                     /* better water's variant (K_WATER,
                                         * ps_spec_source_water; 0: none) */
    uint64_t h;
    volatile LONG state;                /* PS_* */
    volatile LONG taken;                /* a worker has it (it can be queued
                                         * twice: made ahead, then drawn) */
    volatile LONG listed;               /* in ps_setups.bin */
    uint8_t seen, bumped;               /* executor only: drawn this run;
                                         * queued for a draw while listed */
    ID3D11PixelShader *ps;
} PsSpec;
/* PS_IDLE: listed but not made this run (RECOMP_PS_PRELOAD off, or =2 and
 * not in the cache): queued when a draw needs it. */
enum { PS_EMPTY, PS_QUEUED, PS_READY, PS_FAILED, PS_IDLE };

static PsSpec s_pss[PS_SPEC_MAX];
static uint32_t s_pss_n, s_pss_seen;    /* table entries; drawn this run */
static int s_pss_on = -1;
static CRITICAL_SECTION s_pss_cs, s_pss_fcs;   /* queues; the list file */
static CONDITION_VARIABLE s_pss_cv;
/* Under s_pss_cs: the draws' queue (first), the setups made ahead. */
static uint32_t s_pss_q[PS_SPEC_MAX], s_pss_qh, s_pss_qt;
static uint32_t s_pss_pq[PS_SPEC_MAX], s_pss_pqh, s_pss_pqt;
static volatile LONG s_pss_compiled, s_pss_loaded, s_pss_failed;
static volatile LONG s_pss_busy;        /* draws' jobs not finished */
static volatile LONG64 s_pss_us;        /* compile time, microseconds */
static uint64_t s_pss_draws, s_pss_waits;  /* drawn with their own, not yet */
static uint32_t s_pss_listed;           /* read from the list at the start */
static volatile LONG s_pss_pre_left, s_pss_pre_loaded, s_pss_pre_compiled,
                     s_pss_pre_missing, s_pss_pre_failed,
                     s_pss_pre_drawn;   /* made ahead: from the cache,
                                         * compiled; not in the cache (=2);
                                         * failed; a draw's job got there
                                         * first */
static int s_pss_pre_flags;             /* compile_src_ex's, CS_* */
static volatile LONG64 s_pss_pre_us;
static LARGE_INTEGER s_pss_pre_t0;

/* The setup the shader branches on, as the K_ macros read it from k; words
 * no stage of this setup reads are left 0, so they do not split setups. */
static void ps_key(const GpuConsts *k, PsKey *o)
{
    uint32_t n = k->stage[2] & 0xFF, s, st, clip = 0;

    memset(o, 0, sizeof *o);
    o->bound = k->mode[1];
    o->prog = k->stage[0];
    o->ctrl = k->stage[2];
    o->fin[0] = k->fin[0];
    o->fin[1] = k->fin[1];
    for (s = 0; s < n && s < 8; s++)
        memcpy(o->icw[s], k->icw[s], sizeof o->icw[s]);
    for (st = 0; st < 4; st++)
        if (((k->stage[0] >> (st * 5)) & 31) == 5)
            clip = 1;
    o->clip = clip ? k->stage[1] : 0;
}

/* The source for one setup: the K_ macros as its literals, then s_hlsl. */
static char *ps_spec_source(const PsKey *k)
{
    size_t n = sizeof s_hlsl + 1024;
    char *src = (char *)malloc(n);
    int at, s;

    if (!src)
        return NULL;
    at = snprintf(src, n,
                  "#define PS_SPEC\n#define K_PATH 2u\n#define K_BOUND 0x%Xu\n"
                  "#define K_PROG 0x%Xu\n#define K_CLIP 0x%Xu\n"
                  "#define K_CTRL 0x%Xu\n#define K_FIN uint2(0x%Xu, 0x%Xu)\n"
                  "#define K_LOOP [unroll]\n#define K_ICW(s) k_icw[s]\n"
                  "static const uint4 k_icw[8] = {", k->bound, k->prog,
                  k->clip, k->ctrl, k->fin[0], k->fin[1]);
    for (s = 0; s < 8; s++)
        at += snprintf(src + at, n - at, "%suint4(0x%Xu, 0x%Xu, 0x%Xu, 0x%Xu)",
                       s ? ", " : "", k->icw[s][0], k->icw[s][1],
                       k->icw[s][2], k->icw[s][3]);
    at += snprintf(src + at, n - at, "};\n");
    memcpy(src + at, s_hlsl, sizeof s_hlsl);
    return src;
}

/* A lit program's variant of one setup (per-pixel lighting, to-do 51 of
 * Conker): K_LIT (nv2a_vsh_lit_word) and the title's rows ahead of the
 * setup's source, then the entry ps_lit (s_hlsl_lit). lit 0: the plain
 * source, byte for byte (the shader cache keys on it). */
static char *ps_spec_source_lit(const PsKey *k, uint32_t lit)
{
    const Nv2aLitRegs *r = nv2a_vsh_lit_regs();
    char *base, *src;
    size_t bn, n;
    int at;

    if (!lit)
        return ps_spec_source(k);
    if (!r || !(base = ps_spec_source(k)))
        return NULL;
    bn = strlen(base);
    n = bn + sizeof s_hlsl_lit + 512;
    if (!(src = (char *)malloc(n))) {
        free(base);
        return NULL;
    }
    at = snprintf(src, n, "#define K_LIT 0x%Xu\n#define K_LIT_KEY %du\n"
                  "#define K_LIT_COLOUR %du\n#define K_LIT_AMB %du\n"
                  "#define K_LIT_BLOBS %du\n", lit,
                  r->key_dir > 0 ? r->key_dir : 0,
                  r->key_col > 0 ? r->key_col : 0,
                  r->amb_first > 0 ? r->amb_first : 0,
                  r->blob_first > 0 ? r->blob_first : 0);
    memcpy(src + at, base, bn);
    memcpy(src + at + bn, s_hlsl_lit, sizeof s_hlsl_lit);
    free(base);
    return src;
}

/* Better water's variant of one setup: K_WATER ahead of the setup's source,
 * then the entry ps_water (s_hlsl_water). Only water setups have it, so
 * the plain source (and every cached shader's name) is untouched. A
 * coloured fluid's word (WATER_W_FLUID) adds K_FLUID, one that reads the
 * copy through DOT_ST (WATER_W_DOT) K_WDOT, clear water with ripples
 * (WATER_W_FLOW) K_FLOW, any of them with the rings' wave sheet
 * (WATER_W_RING) K_RING, clear water with light ripples on its bed
 * (WATER_W_CAUS) K_CAUS: their code sits behind those, so clear water's
 * text, as the preprocessor leaves it, and its shaders' names stay as they
 * were. */
static char *ps_spec_source_water(const PsKey *k, uint32_t water)
{
    char *base = ps_spec_source(k), *src;
    size_t bn, n;
    int at;

    if (!base)
        return NULL;
    bn = strlen(base);
    n = bn + sizeof s_hlsl_water + 200;
    if (!(src = (char *)malloc(n))) {
        free(base);
        return NULL;
    }
    at = snprintf(src, n, "#define K_WATER 0x%Xu\n%s%s%s%s%s", water,
                  (water & WATER_W_FLUID) ? "#define K_FLUID 1\n" : "",
                  (water & WATER_W_DOT) ? "#define K_WDOT 1\n" : "",
                  (water & WATER_W_FLOW) ? "#define K_FLOW 1\n" : "",
                  (water & WATER_W_RING) ? "#define K_RING 1\n" : "",
                  (water & WATER_W_CAUS) ? "#define K_CAUS 1\n" : "");
    memcpy(src + at, base, bn);
    memcpy(src + at + bn, s_hlsl_water, sizeof s_hlsl_water);
    free(base);
    return src;
}

/* The source and entry of a table entry's shader. */
#define PS_W_TINT 0x80000000u           /* a table entry's water word: no water, NV_HOST_FX_TINT's variant */

static char *ps_spec_source_tint(const PsKey *k)
{
    char *base = ps_spec_source(k), *src;
    const size_t bn = base ? strlen(base) : 0;

    src = base ? (char *)malloc(bn + sizeof s_hlsl_tint) : NULL;
    if (src) {
        memcpy(src, base, bn);
        memcpy(src + bn, s_hlsl_tint, sizeof s_hlsl_tint);
    }
    free(base);
    return src;
}

static char *ps_entry_source(const PsKey *k, uint32_t lit, uint32_t water,
                             const char **entry)
{
    if (water == PS_W_TINT) {
        *entry = "ps_tint";
        return ps_spec_source_tint(k);
    }
    *entry = water ? "ps_water" : lit ? "ps_lit" : "ps";
    return water ? ps_spec_source_water(k, water) : ps_spec_source_lit(k, lit);
}

/* <cache folder>\<name> (ps_setups.bin, ps_water.bin), or 0 without a
 * cache. */
static int ps_cache_file(const char *name, char *path, size_t cap)
{
    const char *dir = getenv("RECOMP_VSH_GPU_CACHE");
    if (!dir || !dir[0] || !strcmp(dir, "0") || strlen(dir) > MAX_PATH)
        return 0;
    snprintf(path, cap, "%s\\%s", dir, name);
    return 1;
}

static int ps_list_path(char *path, size_t cap)
{
    return ps_cache_file("ps_setups.bin", path, cap);
}

/* A draw's setup got its shader: listed for the next run. Workers; one
 * record at a time, so a run stopped halfway loses nothing. */
static void ps_list_add(const PsKey *k)
{
    char path[MAX_PATH + 32];
    FILE *f;

    if (!ps_list_path(path, sizeof path))
        return;
    EnterCriticalSection(&s_pss_fcs);
    if (!fopen_s(&f, path, "ab") && f) {
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0) {
            uint32_t hdr[2] = { PS_LIST_MAGIC, (uint32_t)sizeof *k };
            fwrite(hdr, sizeof hdr, 1, f);
        }
        fwrite(k, sizeof *k, 1, f);
        fclose(f);
    }
    LeaveCriticalSection(&s_pss_fcs);
}

/* A water setup got its shader: listed in ps_water.bin (PS_WLIST_MAGIC). */
static void ps_wlist_add(const PsKey *k, uint32_t water)
{
    char path[MAX_PATH + 32];
    FILE *f;

    if (!ps_cache_file("ps_water.bin", path, sizeof path))
        return;
    EnterCriticalSection(&s_pss_fcs);
    if (!fopen_s(&f, path, "ab") && f) {
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0) {
            uint32_t hdr[2] = { PS_WLIST_MAGIC, (uint32_t)sizeof *k + 4u };
            fwrite(hdr, sizeof hdr, 1, f);
        }
        fwrite(k, sizeof *k, 1, f);
        fwrite(&water, sizeof water, 1, f);
        fclose(f);
    }
    LeaveCriticalSection(&s_pss_fcs);
}

/* One job of the setups made ahead done: kind 1 loaded, 2 not in the
 * cache (=2: made when drawn), 3 compiled, 4 failed, 0 a draw's job had
 * it first. The last one says how it went. */
enum { PRE_DRAWN, PRE_LOADED, PRE_MISSING, PRE_COMPILED, PRE_FAILED };

static void ps_pre_done(int kind)
{
    static volatile LONG *const n[] = {
        &s_pss_pre_drawn, &s_pss_pre_loaded, &s_pss_pre_missing,
        &s_pss_pre_compiled, &s_pss_pre_failed,
    };
    InterlockedIncrement(n[kind]);
    if (InterlockedDecrement(&s_pss_pre_left) == 0) {
        LARGE_INTEGER t, fq;
        QueryPerformanceCounter(&t);
        QueryPerformanceFrequency(&fq);
        fprintf(stderr, "[GPU] d3d11: combiner setups loaded ahead"
                " (RECOMP_PS_PRELOAD): %ld of %u in %.0f ms (%.1f s of the"
                " compile threads), %ld of them compiled (not in the cache),"
                " %ld first wanted by a draw, %ld not in the cache (made"
                " when drawn), %ld failed%c",
                (long)(s_pss_pre_loaded + s_pss_pre_compiled), s_pss_listed,
                (double)(t.QuadPart - s_pss_pre_t0.QuadPart) * 1000.0
                / fq.QuadPart, (double)s_pss_pre_us / 1e6,
                (long)s_pss_pre_compiled, (long)s_pss_pre_drawn,
                (long)s_pss_pre_missing, (long)s_pss_pre_failed, 10);
    }
}

static DWORD WINAPI ps_spec_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        PsSpec *e;
        char *src;
        ID3DBlob *code;
        LARGE_INTEGER t0, t1, fq;
        LONG64 us;
        int loaded = 0, pre;

        EnterCriticalSection(&s_pss_cs);
        while (s_pss_qh == s_pss_qt && s_pss_pqh == s_pss_pqt)
            SleepConditionVariableCS(&s_pss_cv, &s_pss_cs, INFINITE);
        pre = s_pss_qh == s_pss_qt;     /* a draw's setup first */
        e = &s_pss[pre ? s_pss_pq[s_pss_pqh++ % PS_SPEC_MAX]
                       : s_pss_q[s_pss_qh++ % PS_SPEC_MAX]];
        LeaveCriticalSection(&s_pss_cs);
        if (InterlockedExchange(&e->taken, 1)) {
            /* Its other job has it (or had it). */
            if (pre)
                ps_pre_done(0);
            else
                InterlockedDecrement(&s_pss_busy);
            continue;
        }
        QueryPerformanceCounter(&t0);
        {
            const char *entry;
            src = ps_entry_source(&e->key, e->lit, e->water, &entry);
            code = src ? compile_src_ex(src, entry, "ps_4_0", 1, &loaded,
                                        pre ? s_pss_pre_flags : 0)
                       : NULL;
        }
        free(src);
        if (code && FAILED(ID3D11Device_CreatePixelShader(s_dev,
                    ID3D10Blob_GetBufferPointer(code),
                    ID3D10Blob_GetBufferSize(code), NULL, &e->ps)))
            e->ps = NULL;
        if (code)
            ID3D10Blob_Release(code);
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        us = (LONG64)((t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart);
        if (pre) {
            /* Load only (=2) and not in the cache: made when a draw needs
             * it. A compile that failed would fail for a draw too. */
            int idle = !code && (s_pss_pre_flags & CS_LOAD_ONLY);
            InterlockedAdd64(&s_pss_pre_us, us);
            InterlockedExchange(&e->state, e->ps ? PS_READY
                                           : idle ? PS_IDLE : PS_FAILED);
            ps_pre_done(e->ps ? (loaded ? PRE_LOADED : PRE_COMPILED)
                              : idle ? PRE_MISSING : PRE_FAILED);
            continue;
        }
        InterlockedAdd64(&s_pss_us, us);
        InterlockedIncrement(e->ps ? (loaded ? &s_pss_loaded : &s_pss_compiled)
                                   : &s_pss_failed);
        /* (A lit variant is not listed: the list holds setups only. A water
         * variant goes in its own list.) */
        if (e->ps && !e->lit && !InterlockedExchange(&e->listed, 1)) {
            if (e->water)
                ps_wlist_add(&e->key, e->water);
            else
                ps_list_add(&e->key);
        }
        InterlockedExchange(&e->state, e->ps ? PS_READY : PS_FAILED);
        InterlockedDecrement(&s_pss_busy);
    }
}

static uint64_t ps_hash(const PsKey *key)
{
    const uint8_t *b = (const uint8_t *)key;
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t i;
    for (i = 0; i < sizeof *key; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

/* key's entry (lit: a lit program's variant, 0 the plain one); with add, a
 * new one when absent (*fresh = 1: the caller sets its state at once, as a
 * probe stops at the first PS_EMPTY). NULL: absent and not added (the
 * table stays half empty at most, so a probe always ends). Executor thread
 * only. */
static uint64_t ps_hash_of(const PsKey *key, uint32_t lit, uint32_t water)
{
    return ps_hash(key) ^ ((uint64_t)lit << 32)
           ^ ((uint64_t)water * 0x9E3779B97F4A7C15ull);
}

static PsSpec *ps_find(const PsKey *key, uint32_t lit, uint32_t water,
                       uint64_t h, int add, int *fresh)
{
    uint32_t i, at;

    *fresh = 0;
    for (i = 0, at = (uint32_t)h % PS_SPEC_MAX; i < PS_SPEC_MAX;
         i++, at = (at + 1) % PS_SPEC_MAX) {
        if (s_pss[at].state == PS_EMPTY)
            break;
        if (s_pss[at].h == h && s_pss[at].lit == lit
            && s_pss[at].water == water
            && !memcmp(&s_pss[at].key, key, sizeof *key))
            return &s_pss[at];
    }
    if (!add || i == PS_SPEC_MAX || s_pss_n >= PS_SPEC_MAX / 2)
        return NULL;
    s_pss[at].key = *key;
    s_pss[at].lit = lit;
    s_pss[at].water = water;
    s_pss[at].h = h;
    s_pss_n++;
    *fresh = 1;
    return &s_pss[at];
}

/* e onto the draws' queue. Executor thread only. */
static void ps_queue(PsSpec *e)
{
    InterlockedIncrement(&s_pss_busy);
    EnterCriticalSection(&s_pss_cs);
    s_pss_q[s_pss_qt++ % PS_SPEC_MAX] = (uint32_t)(e - s_pss);
    LeaveCriticalSection(&s_pss_cs);
    WakeConditionVariable(&s_pss_cv);
}

/* One listed setup (water: its water word, 0 a plain one) into the table:
 * queued to be made ahead (pre: onto *t), or PS_IDLE; with touch (a
 * pre-compile pass) its file marked used, counted in *kept. 1 added, 0 a
 * repeat, -1 the table's half is full. */
static int ps_list_entry(const PsKey *k, uint32_t water, int pre, int touch,
                         uint32_t *t, uint32_t *kept)
{
    int fresh;
    PsSpec *e = ps_find(k, 0, water, ps_hash_of(k, 0, water), 1, &fresh);

    if (!e)
        return -1;
    if (!fresh)
        return 0;
    e->listed = 1;
    s_pss_listed++;
    if (touch) {
        /* A pre-compile pass: its file counts as used (kept). */
        char cso[MAX_PATH + 32];
        const char *entry;
        char *src = ps_entry_source(k, 0, water, &entry);
        if (src && shader_path(src, entry, "ps_4_0", cso, sizeof cso)
            && nv2a_vsh_gpu_cache_touch(cso))
            (*kept)++;
        free(src);
    }
    if (pre) {
        e->state = PS_QUEUED;
        s_pss_pq[(*t)++ % PS_SPEC_MAX] = (uint32_t)(e - s_pss);
    } else {
        e->state = PS_IDLE;
    }
    return 1;
}

/* ps_water.bin into the table (ps_list_entry); a file of another layout is
 * started again. How many it added. */
static uint32_t ps_wlist_load(int pre, int touch, uint32_t *t, uint32_t *kept)
{
    char path[MAX_PATH + 32];
    uint32_t hdr[2], water, n = 0;
    PsKey k;
    FILE *f;

    if (!ps_cache_file("ps_water.bin", path, sizeof path)
        || fopen_s(&f, path, "rb") || !f)
        return 0;
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != PS_WLIST_MAGIC
        || hdr[1] != sizeof k + 4u) {
        fclose(f);
        if (!fopen_s(&f, path, "wb") && f) {
            hdr[0] = PS_WLIST_MAGIC;
            hdr[1] = (uint32_t)sizeof k + 4u;
            fwrite(hdr, sizeof hdr, 1, f);
            fclose(f);
        }
        fprintf(stderr, "[GPU] d3d11: better water's setups list of another"
                " layout: started again%c", 10);
        return 0;
    }
    while (fread(&k, sizeof k, 1, f) == 1
           && fread(&water, sizeof water, 1, f) == 1) {
        int r = water ? ps_list_entry(&k, water, pre, touch, t, kept) : 0;
        if (r < 0)
            break;
        n += r > 0;
    }
    fclose(f);
    return n;
}

/* The lists into the table, at the first draw (executor thread): queued to
 * be made ahead, or PS_IDLE (made when drawn) without the preload. */
static void ps_list_load(void)
{
    const char *pv = getenv("RECOMP_PS_PRELOAD");
    const char *tv = getenv("RECOMP_SHADER_CACHE_TOUCH");
    int touch = tv && atoi(tv) != 0;
    int pre = !(pv && pv[0] == '0') && !touch;
    char path[MAX_PATH + 32];
    uint32_t hdr[2], t = s_pss_pqt, dup = 0, kept = 0, wn;
    PsKey k;
    FILE *f;

    s_pss_pre_flags = CS_NO_TOUCH | (pv && pv[0] == '2' ? CS_LOAD_ONLY : 0);
    if (!ps_list_path(path, sizeof path))
        return;
    if (fopen_s(&f, path, "rb") || !f) {
        fprintf(stderr, "[GPU] d3d11: combiner setups listed in the shader"
                " cache: none yet%c", 10);
        return;
    }
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != PS_LIST_MAGIC
        || hdr[1] != sizeof k) {
        fclose(f);
        /* Another layout (or cut short): started again. */
        if (!fopen_s(&f, path, "wb") && f) {
            hdr[0] = PS_LIST_MAGIC;
            hdr[1] = (uint32_t)sizeof k;
            fwrite(hdr, sizeof hdr, 1, f);
            fclose(f);
        }
        fprintf(stderr, "[GPU] d3d11: combiner setups list of another"
                " layout: started again%c", 10);
        return;
    }
    QueryPerformanceCounter(&s_pss_pre_t0);
    while (fread(&k, sizeof k, 1, f) == 1) {
        int r = ps_list_entry(&k, 0, pre, touch, &t, &kept);
        if (r < 0)
            break;                      /* the table's half is full */
        dup += r == 0;                  /* two games appended it */
    }
    fclose(f);
    wn = ps_wlist_load(pre, touch, &t, &kept);
    fprintf(stderr, "[GPU] d3d11: combiner setups listed in the shader"
            " cache: %u%s (%u of them better water's), %s%c", s_pss_listed,
            dup ? " (and repeats)" : "", wn,
            pre ? (s_pss_pre_flags & CS_LOAD_ONLY
                   ? "loading them ahead (RECOMP_PS_PRELOAD=2: load only)"
                   : "making them ahead (RECOMP_PS_PRELOAD)")
                : touch ? "made when drawn (a pre-compile pass)"
                        : "made when drawn (RECOMP_PS_PRELOAD=0)", 10);
    if (touch)
        fprintf(stderr, "[GPU] d3d11: pre-compile pass: %u of the %u listed"
                " setups' shaders in the cache, marked used (kept)%c", kept,
                s_pss_listed, 10);
    if (pre && s_pss_listed) {
        /* Workers read the entries below the tail, published last. */
        s_pss_pre_left = (LONG)s_pss_listed;
        EnterCriticalSection(&s_pss_cs);
        s_pss_pqt = t;
        LeaveCriticalSection(&s_pss_cs);
        WakeAllConditionVariable(&s_pss_cv);
    }
}

/* The pixel shader of k's setup when it is ready; NULL: the one shader
 * (off, not compiled yet, failed, table full). lit: a lit program's
 * variant (ps_spec_source_lit), 0 the plain one; *last remembers the
 * caller's last entry. Executor thread only. */
static ID3D11PixelShader *ps_spec_for(const GpuConsts *k, uint32_t lit,
                                      uint32_t water, PsSpec **lastp);

static ID3D11PixelShader *ps_spec(const GpuConsts *k)
{
    static PsSpec *last;
    return ps_spec_for(k, 0, 0, &last);
}

static ID3D11PixelShader *ps_spec_lit(const GpuConsts *k, uint32_t lit)
{
    static PsSpec *last;
    return lit ? ps_spec_for(k, lit, 0, &last) : NULL;
}

/* Better water's variant of k's setup (K_WATER word water), when ready. */
static ID3D11PixelShader *ps_spec_water(const GpuConsts *k, uint32_t water)
{
    static PsSpec *last;
    return water ? ps_spec_for(k, 0, water, &last) : NULL;
}

/* NV_HOST_FX_TINT's variant of k's setup, when ready. */
static ID3D11PixelShader *ps_spec_tint(const GpuConsts *k)
{
    static PsSpec *last;
    return ps_spec_for(k, 0, PS_W_TINT, &last);
}

static ID3D11PixelShader *ps_spec_for(const GpuConsts *k, uint32_t lit,
                                      uint32_t water, PsSpec **lastp)
{
    PsSpec *last = *lastp;
    PsKey key;
    PsSpec *e;
    int fresh;

    if (s_pss_on < 0) {
        const char *v = getenv("RECOMP_PS_SPEC");
        int t, want = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) / 4;
        s_pss_on = !(v && v[0] == '0') ? 1 + (v && v[0] == '2') : 0;
        if (s_pss_on) {
            InitializeCriticalSection(&s_pss_cs);
            InitializeCriticalSection(&s_pss_fcs);
            InitializeConditionVariable(&s_pss_cv);
            if (want < 1) want = 1;
            if (want > 4) want = 4;
            for (t = 0; t < want; t++) {
                HANDLE th = CreateThread(NULL, 0, ps_spec_worker, NULL, 0, NULL);
                if (!th)
                    break;
                SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
                CloseHandle(th);
            }
            if (!t)
                s_pss_on = 0;
            fprintf(stderr, "[GPU] d3d11: a pixel shader per combiner setup"
                    " (RECOMP_PS_SPEC=%d), %d compile thread%s%c", s_pss_on,
                    t, t == 1 ? "" : "s", 10);
            if (s_pss_on)
                ps_list_load();
        }
    }
    if (!s_pss_on || k->mode[0] != PATH_COMBINERS
        || (s_pss_on == 2 && (g_pb.flips & 1)))
        return NULL;
    ps_key(k, &key);
    if (last && last->lit == lit && last->water == water
        && !memcmp(&last->key, &key, sizeof key)) {
        e = last;
    } else {
        e = ps_find(&key, lit, water, ps_hash_of(&key, lit, water), 1,
                    &fresh);
        if (!e)
            return NULL;
        if (fresh) {
            e->state = PS_QUEUED;       /* new: queued for a worker */
            ps_queue(e);
        }
        if (!e->seen) {
            e->seen = 1;
            s_pss_seen++;
        }
        *lastp = e;
    }
    if (e->state != PS_READY) {
        if (e->state == PS_IDLE) {
            /* Listed, not made yet: now. */
            InterlockedExchange(&e->taken, 0);
            InterlockedExchange(&e->state, PS_QUEUED);
            e->bumped = 1;
            ps_queue(e);
        } else if (e->state == PS_QUEUED && e->listed && !e->bumped) {
            /* Waiting among the setups made ahead: a draw's job too. */
            e->bumped = 1;
            ps_queue(e);
        }
        s_pss_waits++;
        return NULL;
    }
    s_pss_draws++;
    return e->ps;
}

/* Combiner setups drawn whose shader is not ready yet (queued or being
 * made or loaded for a draw; the setups made ahead do not count); 0 with
 * RECOMP_PS_SPEC off. compiled (may be NULL): how many were compiled this
 * run (not loaded from the cache). Any thread, a moment's count: a title's
 * shader pre-compile pass waits for 0 before it moves on (Conker's
 * --precompile-shaders). */
uint32_t nv2a_d3d11_ps_spec_pending(uint32_t *compiled)
{
    LONG busy = s_pss_busy;
    if (compiled)
        *compiled = (uint32_t)s_pss_compiled;
    return busy > 0 ? (uint32_t)busy : 0;
}

/* The fixed pipeline objects. 0 when they cannot be made; batches are then
 * counted and skipped as before. */
static void cr_init(void);              /* the constant buffer ring, below */

static int draw_setup(void)
{
#define EL(name, idx, off) { name, idx, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, \
                             off, D3D11_INPUT_PER_VERTEX_DATA, 0 }
    static const D3D11_INPUT_ELEMENT_DESC el[] = {   /* Nv2aVshOutput */
        EL("POSITION", 0, 0), EL("COLOR", 0, 16), EL("COLOR", 1, 32),
        EL("TEXCOORD", 4, 48), EL("TEXCOORD", 0, 64), EL("TEXCOORD", 1, 80),
        EL("TEXCOORD", 2, 96), EL("TEXCOORD", 3, 112),
    };
#undef EL
    ID3DBlob *vs = compile("vs", "vs_4_0"), *ps = compile("ps", "ps_4_0");
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    HRESULT hr = vs && ps ? S_OK : E_FAIL;

    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs),
                NULL, &s_vs);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreatePixelShader(s_dev,
                ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps),
                NULL, &s_ps);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateInputLayout(s_dev, el,
                (UINT)(sizeof el / sizeof el[0]),
                ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs),
                &s_layout);
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (SUCCEEDED(hr)) {
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof(GpuConsts);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb);
        if (SUCCEEDED(hr)) {
            bd.ByteWidth = sizeof s_cbd;
            hr = ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb1);
        }
        if (SUCCEEDED(hr))
            cr_init();                  /* optional: failing leaves the old path */
    }
    if (SUCCEEDED(hr)) {
        /* The zeta copy pass. Without it a zeta surface read as a texture
         * comes from guest memory, as before. */
        ID3DBlob *zvs = compile("zvs", "vs_4_0"), *zps = compile("zps", "ps_4_0");
        HRESULT zh = zvs && zps ? S_OK : E_FAIL;
        if (SUCCEEDED(zh))
            zh = ID3D11Device_CreateVertexShader(s_dev,
                    ID3D10Blob_GetBufferPointer(zvs),
                    ID3D10Blob_GetBufferSize(zvs), NULL, &s_zvs);
        if (SUCCEEDED(zh))
            zh = ID3D11Device_CreatePixelShader(s_dev,
                    ID3D10Blob_GetBufferPointer(zps),
                    ID3D10Blob_GetBufferSize(zps), NULL, &s_zps);
        if (SUCCEEDED(zh)) {
            bd.ByteWidth = 16;
            zh = ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_zcb);
        }
        if (zvs) ID3D10Blob_Release(zvs);
        if (zps) ID3D10Blob_Release(zps);
        if (FAILED(zh)) {
            fail("zeta copy pass", zh);
            s_zcb = NULL;
        }
    }
    if (SUCCEEDED(hr) && s_zvs) {
        /* The stretch copy (blit_stretch), on the zeta pass's vertex
         * shader. Without it a render-scale change shows a frame or two
         * of a surface at its old size. */
        ID3DBlob *bps = compile("bps", "ps_4_0");
        D3D11_SAMPLER_DESC sd;
        HRESULT bh = bps ? S_OK : E_FAIL;
        if (SUCCEEDED(bh))
            bh = ID3D11Device_CreatePixelShader(s_dev,
                    ID3D10Blob_GetBufferPointer(bps),
                    ID3D10Blob_GetBufferSize(bps), NULL, &s_bps);
        if (SUCCEEDED(bh)) {
            bd.ByteWidth = 32;
            bh = ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_bcb);
        }
        if (SUCCEEDED(bh)) {
            memset(&sd, 0, sizeof sd);
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW
                        = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            bh = ID3D11Device_CreateSamplerState(s_dev, &sd, &s_bsamp);
        }
        if (bps) ID3D10Blob_Release(bps);
        if (FAILED(bh)) {
            fail("stretch copy pass", bh);
            if (s_bps) { ID3D11PixelShader_Release(s_bps); s_bps = NULL; }
        } else {
            /* fill_blur's pass (RECOMP_BOOST_FILL), on the same sampler,
             * its own source (a change to it re-keys no other shader) and
             * constants; without it fills are not made. */
            ID3DBlob *xps = compile_src(s_hlsl_fill, "xps", "ps_4_0", 0,
                                        NULL);
            if (!xps || FAILED(ID3D11Device_CreatePixelShader(s_dev,
                    ID3D10Blob_GetBufferPointer(xps),
                    ID3D10Blob_GetBufferSize(xps), NULL, &s_xps)))
                s_xps = NULL;
            if (s_xps) {
                bd.ByteWidth = (UINT)sizeof(FillConsts);
                if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL,
                                                     &s_xcb))) {
                    ID3D11PixelShader_Release(s_xps);
                    s_xps = NULL;
                    s_xcb = NULL;
                }
            }
            if (xps) ID3D10Blob_Release(xps);
        }
    }
    if (SUCCEEDED(hr)) {
        /* No culling here: build_triangles drops culled faces on the CPU
         * (pb_cull_tri), as the software path does. */
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        rd.DepthClipEnable = FALSE;
        hr = ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs);
        if (SUCCEEDED(hr)) {
            rd.DepthClipEnable = TRUE;
            hr = ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs_zcull);
        }
    }
    if (FAILED(hr)) {
        fail("draw pipeline", hr);
        return 0;
    }
    return 1;
}

/* Copy `bytes` into dynamic buffer b, discarding what it held. */
static int buf_fill(ID3D11Buffer *b, const void *src, size_t bytes)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)b, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return 0;
    memcpy(m.pData, src, bytes);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)b, 0);
    return 1;
}

/* ── The constant buffer ring (executor cheaper wins, step 3) ──────────────
 *
 * Every batch put its GpuConsts (cbuffer C) and, on the GPU path, its fetch
 * rows into buffers of their own with MAP_WRITE_DISCARD (the driver renames
 * the buffer each time) and cbuffer D when it changed. Now one constant
 * buffer is appended to with MAP_WRITE_NO_OVERWRITE, in 256-byte pieces, and
 * each draw binds its piece with VSSetConstantBuffers1 / PSSetConstantBuffers1
 * (offsets in 16-byte constants, multiples of 16); only a wrap discards. A
 * piece whose bytes equal the same stream's last one in this lap is not
 * written at all: the draw binds the old one (consecutive draws of a merged
 * run, repeated combiner setups, an unchanged cbuffer D).
 * D3D11.1 only: ConstantBufferOffsetting and MapNoOverwriteOnDynamicConstant
 * Buffer must both be reported, else the old path stays (RECOMP_CB_RING=0
 * forces it; =2 uses the ring in even flips only, for the held-picture
 * check: neighbouring frames must be identical). */
#define CR_BYTES     (4u << 20)
#define CR_UNIT      256u
#define CR_LAST_MAX  1024u
typedef struct {
    int      valid;
    uint32_t lap, first, num, bytes;
    uint8_t  data[CR_LAST_MAX];
} CrLast;
static ID3D11Buffer *s_cr;
static int      s_cr_on = -1;           /* 0 off, 1 on, 2 even flips only */
static uint32_t s_cr_at, s_cr_lap = 1;
static CrLast   s_cr_last[NV2A_CRING_STREAMS];
static uint64_t s_cr_puts, s_cr_hits, s_cr_wraps, s_cr_bytes;

static void cr_init(void)
{
    const char *e = getenv("RECOMP_CB_RING");
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt;
    D3D11_BUFFER_DESC bd;
    const char *why = NULL;

    /* Off unless asked for: measured neutral on the AMD card (a DISCARD
     * Map of a constant buffer costs ~0.13 us there, the ring's offset
     * binds cost about as much), 2026-11-22. =1 on, =2 even flips only. */
    s_cr_on = e && e[0] == '1' ? 1 : e && e[0] == '2' ? 2 : 0;
    if (!s_cr_on) {
        why = e ? "RECOMP_CB_RING=0" : "off by default";
    } else {
        memset(&opt, 0, sizeof opt);
        if (!s_ctx1 || FAILED(ID3D11Device_CheckFeatureSupport(s_dev,
                D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof opt)))
            why = "no D3D11.1 options";
        else if (!opt.ConstantBufferOffsetting)
            why = "ConstantBufferOffsetting not supported";
        else if (!opt.MapNoOverwriteOnDynamicConstantBuffer)
            why = "NO_OVERWRITE on a constant buffer not supported";
    }
    if (!why) {
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = CR_BYTES;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cr)))
            why = "the buffer could not be made";
    }
    if (why)
        s_cr_on = 0;
    fprintf(stderr, "[GPU] d3d11: constant buffer ring %s%s%s%c",
            s_cr_on == 2 ? "on in even flips only (=2)" : s_cr_on ? "on"
            : "off", why ? ": " : "", why ? why : "", 10);
}

int nv2a_cring_use(void)
{
    return s_cr && (s_cr_on == 1 || (s_cr_on == 2 && !(g_pb.flips & 1)));
}

/* The start of every draw: when less than CR_RESERVE (room for all the
 * pieces one draw can put, with the receiver passes and the cut-out depth
 * pass) is left, start the ring again now, before the draw has put or
 * bound anything. The discard maps and unmaps without writing. */
#define CR_RESERVE 4096u

void nv2a_cring_draw_begin(void)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (!nv2a_cring_use() || s_cr_at + CR_RESERVE <= CR_BYTES)
        return;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cr, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;                         /* puts fail at the end: old path */
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cr, 0);
    s_cr_at = 0;
    s_cr_lap = s_cr_lap + 1 ? s_cr_lap + 1 : 1;
    s_cr_wraps++;
}

int nv2a_cring_put(int stream, const void *src, uint32_t bytes,
                   uint32_t *first, uint32_t *num)
{
    CrLast *l;
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
    uint32_t n;

    if (!s_cr || stream < 0 || stream >= NV2A_CRING_STREAMS || !bytes
        || bytes > CR_LAST_MAX)
        return 0;
    l = &s_cr_last[stream];
    s_cr_puts++;
    if (l->valid && l->lap == s_cr_lap && l->bytes == bytes
        && !memcmp(l->data, src, bytes)) {
        *first = l->first;
        *num = l->num;
        s_cr_hits++;
        return 1;
    }
    n = (bytes + CR_UNIT - 1) / CR_UNIT * CR_UNIT;
    /* Never wraps here: a DISCARD inside a draw would leave that draw's
     * earlier pieces, already bound, in memory the discard replaced
     * (undefined contents: one draw with garbage constants every lap, seen
     * in the held-picture check). Wraps are nv2a_cring_draw_begin's, which
     * keeps room for a whole draw; past that the caller uses the old path. */
    if (s_cr_at + n > CR_BYTES)
        return 0;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cr, 0,
                                       how, 0, &m)))
        return 0;
    memcpy((uint8_t *)m.pData + s_cr_at, src, bytes);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cr, 0);
    l->valid = 1;
    l->lap = s_cr_lap;
    l->bytes = bytes;
    l->first = s_cr_at / 16u;
    l->num = n / 16u;
    memcpy(l->data, src, bytes);
    *first = l->first;
    *num = l->num;
    s_cr_at += n;
    s_cr_bytes += n;
    return 1;
}

void nv2a_cring_bind_vs(uint32_t slot, uint32_t first, uint32_t num)
{
    ID3D11DeviceContext1_VSSetConstantBuffers1(s_ctx1, slot, 1, &s_cr, &first,
                                               &num);
}

/* Where the last batch's cbuffer C went, so a draw that rebinds it (the
 * cut-out passes) binds the same piece: the ring's range, or s_cb. */
static struct { int ring; uint32_t first, num; } s_kb;

/* GpuConsts for the next draw: into the ring, else into s_cb. 0 on failure. */
static int consts_put(const GpuConsts *k)
{
    uint32_t first, num;

    if (nv2a_cring_use()
        && nv2a_cring_put(NV2A_CRING_CONSTS, k, sizeof *k, &first, &num)) {
        s_kb.ring = 1;
        s_kb.first = first;
        s_kb.num = num;
        return 1;
    }
    s_kb.ring = 0;
    return buf_fill(s_cb, k, sizeof *k);
}

static void consts_bind_vs(void)
{
    if (s_kb.ring)
        ID3D11DeviceContext1_VSSetConstantBuffers1(s_ctx1, 0, 1, &s_cr,
                                                   &s_kb.first, &s_kb.num);
    else
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
}

static void consts_bind_ps(void)
{
    if (s_kb.ring)
        ID3D11DeviceContext1_PSSetConstantBuffers1(s_ctx1, 0, 1, &s_cr,
                                                   &s_kb.first, &s_kb.num);
    else
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
}

/* Stage st reads its surface as it is (RTT_DIRECT): coordinates scaled into
 * the texture's part of it, and the clamp for the shader. */
static void tclamp_stage(GpuConsts *k, int st)
{
    k->tscale[st][0] *= s_rtt_direct[st][0];
    k->tscale[st][1] *= s_rtt_direct[st][1];
    s_cbd.tclamp[st][0] = s_rtt_direct[st][2];
    s_cbd.tclamp[st][1] = s_rtt_direct[st][3];
}

/* Whether cbuffer D (pixel shader slot 1) is bound from the ring: set by
 * tclamp_upload, which then binds it itself; else s_cb1 is bound by the
 * draw (d3d_draw), as before the ring. */
static int s_cbd_ring;

/* cbuffer D up to date for this draw; 0 when it could not be written. */
static int tclamp_upload(void)
{
    static float last[sizeof s_cbd / sizeof(float)];
    static int valid;
    uint32_t first, num;
    if (!s_cb1)
        return 0;
    if (nv2a_cring_use()
        && nv2a_cring_put(NV2A_CRING_CBD, &s_cbd, sizeof s_cbd, &first,
                          &num)) {
        s_cbd_ring = 1;
        ID3D11DeviceContext1_PSSetConstantBuffers1(s_ctx1, 1, 1, &s_cr,
                                                   &first, &num);
        return 1;
    }
    s_cbd_ring = 0;
    if (valid && !memcmp(last, &s_cbd, sizeof last))
        return 1;
    if (!buf_fill(s_cb1, &s_cbd, sizeof s_cbd))
        return 0;
    memcpy(last, &s_cbd, sizeof last);
    valid = 1;
    return 1;
}

/* The rectangle sx0,sy0 sw x sh (host pixels) of texture src, sampled
 * bilinearly over the rectangle dx0,dy0 dw x dh of target dst: a surface
 * made at an old render scale onto its remade texture or the back buffer.
 * Only around a render-scale change. Leaves no target or view bound; every
 * batch sets the rest of the state it uses. 1 when drawn. */
static int blit_stretch(ID3D11Texture2D *src, float sx0, float sy0, float sw,
                        float sh, ID3D11RenderTargetView *dst, float dx0,
                        float dy0, float dw, float dh)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11ShaderResourceView *srv = NULL, *none = NULL;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    float bk[8];

    if (!s_bps || !s_bcb || !s_bsamp || !src || !dst || dw < 1.0f
        || dh < 1.0f || sw <= 0.0f || sh <= 0.0f)
        return 0;
    ID3D11Texture2D_GetDesc(src, &td);
    if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
            (ID3D11Resource *)src, NULL, &srv)))
        return 0;
    bk[0] = sw / (dw * (float)td.Width);
    bk[1] = sh / (dh * (float)td.Height);
    bk[2] = sx0 / (float)td.Width;
    bk[3] = sy0 / (float)td.Height;
    bk[4] = dx0;
    bk[5] = dy0;
    bk[6] = bk[7] = 0.0f;
    if (!buf_fill(s_bcb, bk, sizeof bk)) {
        ID3D11ShaderResourceView_Release(srv);
        return 0;
    }
    vp.TopLeftX = dx0;
    vp.TopLeftY = dy0;
    vp.Width = dw;
    vp.Height = dh;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = (LONG)dx0;
    sc.top = (LONG)dy0;
    sc.right = (LONG)(dx0 + dw + 0.5f);
    sc.bottom = (LONG)(dy0 + dh + 0.5f);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &dst, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_zvs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_bps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 2, 1, &s_bcb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 4, 1, &s_bsamp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    ID3D11ShaderResourceView_Release(srv);
    return 1;
}

/* A dynamic buffer filled as a ring: each batch is appended after the last
 * with MAP_WRITE_NO_OVERWRITE and drawn from its own offset; only a wrap
 * discards. A discard per batch made the driver hand out a fresh copy of the
 * whole buffer every draw (60-130 us each on AMD, ~60% of the executor). */
typedef struct {
    ID3D11Buffer *b;
    uint32_t      bytes, pos, wraps;
} Ring;

#define RING_MIN_BYTES (16u << 20)

/* RECOMP_GPU_CALL_TIMES: before a wrap's discard, how long the GPU takes to
 * finish everything queued so far (an event query, flushed). Tells a GPU
 * that is really busy from a driver that holds the discard back. -1 when
 * the query could not be made. */
static ID3D11Query *s_ct_idle_q;
static double ct_gpu_idle_ms = -1.0;

static double ct_wait_gpu_idle(void)
{
    D3D11_QUERY_DESC qd;
    LARGE_INTEGER f, t0, t1;
    BOOL done = FALSE;

    if (!s_ct_idle_q) {
        qd.Query = D3D11_QUERY_EVENT;
        qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_ct_idle_q)))
            return -1.0;
    }
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ct_idle_q);
    while (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ct_idle_q,
                                       &done, sizeof done, 0) != S_OK)
        SwitchToThread();
    QueryPerformanceCounter(&t1);
    return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
}

static Ring s_vb, s_ib_ring;            /* the batches' vertices, indices */

/* Append pieces a and c back to back; *at gets their byte offset. */
static int ring_put(Ring *r, UINT bind, const void *a, size_t na,
                    const void *c, size_t nc, uint32_t *at)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
    const char *what = "append";
    uint32_t need = (uint32_t)(na + nc);
    uint32_t pos = (r->pos + 15u) & ~15u;

    if (!r->b || need > r->bytes / 2) {         /* (re)made big enough */
        D3D11_BUFFER_DESC bd;
        uint32_t want = r->bytes ? r->bytes : RING_MIN_BYTES;
        while (want < need * 2)
            want *= 2;
        if (r->b)
            ID3D11Buffer_Release(r->b);
        r->b = NULL;
        r->bytes = 0;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = want;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = bind;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &r->b)))
            return 0;
        r->bytes = want;
        how = D3D11_MAP_WRITE_DISCARD;
        what = "new buffer";
        pos = 0;
    } else if (pos + need > r->bytes) {
        how = D3D11_MAP_WRITE_DISCARD;
        pos = 0;
        r->wraps++;
        what = "wrap discard";
        if (s_ct_on > 0)
            ct_gpu_idle_ms = ct_wait_gpu_idle();
    }
    if (s_ct_on > 0)
        snprintf(s_ct_ring_note, sizeof s_ct_ring_note,
                 "(%s at %u of %u MB, %u bytes, wraps %u; GPU idle after %.0f ms)",
                 what,
                 pos, r->bytes >> 20, need, r->wraps, ct_gpu_idle_ms);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)r->b, 0,
                                       how, 0, &m)))
        return 0;
    memcpy((uint8_t *)m.pData + pos, a, na);
    if (nc)
        memcpy((uint8_t *)m.pData + pos + na, c, nc);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)r->b, 0);
    *at = pos;
    r->pos = pos + need;
    return 1;
}

/* ── Blend ── GL factors and equations (what the NV2A takes) to D3D11's. */

static D3D11_BLEND blend_factor(uint32_t f, int alpha)
{
    switch (f) {
    case 0x0000: return D3D11_BLEND_ZERO;
    case 0x0001: return D3D11_BLEND_ONE;
    case 0x0300: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D11_BLEND_INV_SRC_ALPHA
                              : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D11_BLEND_DEST_ALPHA;
    case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D11_BLEND_INV_DEST_ALPHA
                              : D3D11_BLEND_INV_DEST_COLOR;
    /* SRC_ALPHA_SATURATE is 1 for alpha, as in blend_factor (sw). */
    case 0x0308: return alpha ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return f ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
    }
}

static D3D11_BLEND_OP blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

/* Blend states by what they were made from; a title uses a handful. */
#define GPU_BLENDS 32
static struct {
    uint32_t key[4];
    ID3D11BlendState *bs;
} s_blend[GPU_BLENDS];
static int s_blend_next;

static ID3D11BlendState *blend_state(uint32_t bpp)
{
    D3D11_BLEND_DESC d;
    D3D11_RENDER_TARGET_BLEND_DESC *rt = &d.RenderTarget[0];
    uint32_t on = g_pb.blend_enable
                  && !(g_pb.blend_sfactor == 1 && g_pb.blend_dfactor == 0);
    uint32_t mask = 0, key[4];
    int i;

    if (g_pb.color_mask & 0x00010000u) mask |= D3D11_COLOR_WRITE_ENABLE_RED;
    if (g_pb.color_mask & 0x00000100u) mask |= D3D11_COLOR_WRITE_ENABLE_GREEN;
    if (g_pb.color_mask & 0x00000001u) mask |= D3D11_COLOR_WRITE_ENABLE_BLUE;
    if ((g_pb.color_mask & 0x01000000u) && bpp == 4)
        mask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    key[0] = on | mask << 1;
    key[1] = on ? g_pb.blend_sfactor : 0;
    key[2] = on ? g_pb.blend_dfactor : 0;
    key[3] = on ? g_pb.blend_equation : 0;
    for (i = 0; i < GPU_BLENDS; i++)
        if (s_blend[i].bs && !memcmp(s_blend[i].key, key, sizeof key))
            return s_blend[i].bs;

    memset(&d, 0, sizeof d);
    rt->BlendEnable = on ? TRUE : FALSE;
    rt->SrcBlend = blend_factor(g_pb.blend_sfactor, 0);
    rt->DestBlend = blend_factor(g_pb.blend_dfactor, 0);
    rt->BlendOp = blend_op(g_pb.blend_equation);
    rt->SrcBlendAlpha = blend_factor(g_pb.blend_sfactor, 1);
    rt->DestBlendAlpha = blend_factor(g_pb.blend_dfactor, 1);
    rt->BlendOpAlpha = rt->BlendOp;
    rt->RenderTargetWriteMask = (UINT8)mask;
    i = s_blend_next++ % GPU_BLENDS;
    if (s_blend[i].bs)
        ID3D11BlendState_Release(s_blend[i].bs);
    s_blend[i].bs = NULL;
    if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_blend[i].bs)))
        return NULL;
    memcpy(s_blend[i].key, key, sizeof key);
    return s_blend[i].bs;
}

/* The constant blend colour; CONSTANT_ALPHA factors take its alpha in all
 * four channels.
 * ponytail: one batch mixing CONSTANT_COLOR and CONSTANT_ALPHA gets alpha. */
static void blend_constant(float f[4])
{
    uint32_t c = g_pb.blend_color;
    int k;

    for (k = 0; k < 4; k++)
        f[k] = (float)((c >> (k == 3 ? 24 : 16 - 8 * k)) & 0xFF) / 255.0f;
    if (g_pb.blend_sfactor == 0x8003 || g_pb.blend_sfactor == 0x8004
        || g_pb.blend_dfactor == 0x8003 || g_pb.blend_dfactor == 0x8004)
        f[0] = f[1] = f[2] = f[3];
}

/* ── Depth-stencil states ── GL functions and ops (what the NV2A takes) to
 * D3D11's, as depth_pass, stencil_pass and stencil_apply read them: the
 * comparisons are "new OP stored" and "ref OP stored" in both. */

static D3D11_COMPARISON_FUNC cmp_func(uint32_t f)
{
    switch (f) {
    case 0x200: return D3D11_COMPARISON_NEVER;
    case 0x201: return D3D11_COMPARISON_LESS;
    case 0x202: return D3D11_COMPARISON_EQUAL;
    case 0x203: return D3D11_COMPARISON_LESS_EQUAL;
    case 0x204: return D3D11_COMPARISON_GREATER;
    case 0x205: return D3D11_COMPARISON_NOT_EQUAL;
    case 0x206: return D3D11_COMPARISON_GREATER_EQUAL;
    default:    return D3D11_COMPARISON_ALWAYS;
    }
}

static D3D11_STENCIL_OP stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;          /* INCR_WRAP */
    case 0x8508: return D3D11_STENCIL_OP_DECR;          /* DECR_WRAP */
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

/* Depth-stencil states by what they were made from. Depth writes with the
 * test off are a test that always passes: D3D11 writes no depth with depth
 * off, the software path does (xf_rows writes whenever DEPTH_MASK is set). */
#define GPU_DSS 32
static struct {
    uint32_t key[8];
    ID3D11DepthStencilState *ds;
} s_dss[GPU_DSS];
static int s_dss_next;

static ID3D11DepthStencilState *ds_state(void)
{
    D3D11_DEPTH_STENCIL_DESC d;
    /* Depth written only with the test on (pb_depth_write; Conker to-do 309:
     * the overhead icons' boxes). With the old way (RECOMP_ZWRITE_NO_TEST=1) a
     * write with the test off is a test of ALWAYS. */
    uint32_t zwrite = (uint32_t)pb_depth_write();
    uint32_t key[8], zon = g_pb.depth_test || zwrite;
    uint32_t son = g_pb.stencil_test != 0;
    int i;

    memset(key, 0, sizeof key);
    key[0] = zon | son << 1 | (zwrite ? 4u : 0u);
    key[1] = g_pb.depth_test ? g_pb.depth_func : 0x207;
    if (son) {
        key[2] = g_pb.stencil_func;
        key[3] = g_pb.stencil_rmask & 0xFF;
        key[4] = g_pb.stencil_wmask & 0xFF;
        key[5] = g_pb.stencil_op_fail;
        key[6] = g_pb.stencil_op_zfail;
        key[7] = g_pb.stencil_op_zpass;
    }
    for (i = 0; i < GPU_DSS; i++)
        if (s_dss[i].ds && !memcmp(s_dss[i].key, key, sizeof key))
            return s_dss[i].ds;

    memset(&d, 0, sizeof d);
    d.DepthEnable = zon ? TRUE : FALSE;
    d.DepthWriteMask = zwrite ? D3D11_DEPTH_WRITE_MASK_ALL
                              : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = cmp_func(key[1]);
    d.StencilEnable = son ? TRUE : FALSE;
    d.StencilReadMask = (UINT8)key[3];
    d.StencilWriteMask = (UINT8)key[4];
    d.FrontFace.StencilFunc = cmp_func(son ? key[2] : 0x207);
    d.FrontFace.StencilFailOp = stencil_op(key[5]);
    d.FrontFace.StencilDepthFailOp = stencil_op(key[6]);
    d.FrontFace.StencilPassOp = stencil_op(key[7]);
    d.BackFace = d.FrontFace;           /* one-sided, as the software path */
    i = s_dss_next++ % GPU_DSS;
    if (s_dss[i].ds)
        ID3D11DepthStencilState_Release(s_dss[i].ds);
    s_dss[i].ds = NULL;
    if (FAILED(ID3D11Device_CreateDepthStencilState(s_dev, &d, &s_dss[i].ds)))
        return NULL;
    memcpy(s_dss[i].key, key, sizeof key);
    return s_dss[i].ds;
}

/* ── Textures ──────────────────────────────────────────────────────────────
 *
 * A stage's level 0, decoded on the CPU through the software sampler
 * (pb_tex_texel: swizzled, DXT, palette, YUV all read one way) into a
 * B8G8R8A8 texture, which is 0xAARRGGBB in memory. Cached by address,
 * format, size, pitch and palette, and re-decoded when the guest bytes
 * change: a movie keeps one address and rewrites it every frame, and a
 * render target sampled later is rewritten in place.
 * A cube map is its six faces as a Texture2DArray (slices +X -X +Y -Y +Z
 * -Z); the shader picks the face as rc_stage_fetch does (TEX_CUBE).
 * A swizzled/DXT 2D texture brings its whole mip chain (FORMAT's level
 * count, pb_tex_level), and the shader samples with the coordinates'
 * screen derivatives, so a minified texture reads a smaller level instead
 * of shimmering; which levels and how is the sampler's (sampler_stage).
 * A DXT1/3/5 2D texture or cube map (sides a multiple of 4) skips the decode: its
 * blocks go up as they are, as BC1/BC2/BC3, which have the same layout,
 * and the GPU decodes them (as xemu does). Decoding texel by texel took
 * 300+ ms for a frame that brought a few big new ones (Conker's "It's War"
 * cutscene, 2026-10-18). RECOMP_TEX_BC=0 decodes them as before, for A/B.
 * ponytail: cube maps and volumes are level 0 only. A cube map is read
 * from guest memory only: faces the GPU drew (a title rendering its own
 * reflections) would read stale; logged once per address. Only level 0 is
 * hashed: a title that rewrote a smaller level alone would keep the old one.
 * ponytail: the bytes are hashed once a flip (hash_fast), a full read of
 * every bound texture per frame; a dirty-page scheme would avoid it.
 * hash_bytes of the same bytes names replacement textures (tex_replace.h),
 * taken only for new or changed bytes: when new bytes
 * match a PNG in RECOMP_TEX_REPLACE, the PNG goes up instead, at its own size
 * (replaced_tex); 2D textures only. A PNG bigger than the guest's texture
 * gets a full mip chain even when the guest has one level, and sampler_stage
 * moves the guest's level range down by log2 of the ratio: drawn small, a
 * 4x picture blends down to the guest's own size instead of shimmering
 * (RECOMP_TEX_REPLACE_MIPS=0 = level 0 only, as before). */

/* Enough for a whole scene. With 128, Conker's first field evicted textures
 * it bound again the same frame and re-decoded ~30 a second while standing
 * still. Found through s_tex_head (by address); a full scan only picks the
 * entry to evict, on a miss. */
#define GPU_TEXTURES 1024
#define TEX_BUCKETS  1024
typedef struct {
    uint32_t addr, fmt, w, h, pitch, palette;
    uint32_t d;                         /* slices uploaded: 1, a volume's depth, 6 a cube */
    uint32_t cube;                      /* d slices are cube faces (Texture2DArray) */
    uint32_t lv;                        /* mip levels uploaded (2D only) */
    uint32_t replaced;                  /* a replacement PNG (tex_replace.h): its levels */
    uint32_t rep_shift;                 /* how much bigger the PNG is, log2, 1/16 levels */
    uint32_t list;                      /* s_tex_list when it was made: the pack list it was looked up in */
    uint32_t rep_seen;                  /* TEX_REP_*: whether it was looked up there */
    uint64_t rep_name, rep_id;          /* its name in the packs, the picture found (tex_replace_id) */
    uint32_t sgn;                       /* channels uploaded signed (tex_signed_mask) */
    uint64_t hash;
    uint32_t used;                      /* s_tex_tick at the last bind */
    uint32_t hashed_flip;               /* g_pb.flips when hash was taken */
    uint32_t sample_ok;                 /* sample matches the bytes of hash */
    uint64_t sample;                    /* tex_sample_hash at the last full hash */
    LONGLONG calm_at;                   /* QPC of the last upload (a change) */
    LONGLONG full_due;                  /* QPC by which a full hash is due again */
    ID3D11Resource *tex;                /* Texture2D, Texture3D when d > 1 (not cube) */
    ID3D11ShaderResourceView *srv;
} GpuTexture;
static GpuTexture s_tex[GPU_TEXTURES];
static uint16_t   s_tex_head[TEX_BUCKETS];  /* entry index + 1, 0 = none */
static uint16_t   s_tex_next[GPU_TEXTURES]; /* same, next in the bucket */
static uint32_t   s_tex_tick;
static uint32_t   s_tex_list;           /* one more for every new pack list (tex_replace_reload) */
enum { TEX_REP_UNKNOWN, TEX_REP_NEVER, TEX_REP_LOOKED };        /* no packs then; a kind packs can't change; rep_id */

/* t's row length as the cache knows it: 0 for a swizzled or compressed
 * texture. Its rows have no pitch, the title leaves the last linear
 * texture's in the register, so the same texture came with 2560 in one draw
 * and 256 in the next and was made (and kept) twice: a third of all in a new
 * level of Conker's. */
static uint32_t tex_key_pitch(const Texture *t)
{
    return tex_size_from_format(t->color) ? 0 : t->pitch;
}

static uint32_t tex_bucket(uint32_t addr)
{
    return (addr * 2654435761u) >> 22;      /* top 10 bits: TEX_BUCKETS */
}

static void tex_unlink(int i)
{
    uint16_t *p = &s_tex_head[tex_bucket(s_tex[i].addr)];
    while (*p && *p != i + 1)
        p = &s_tex_next[*p - 1];
    if (*p)
        *p = s_tex_next[i];
    s_tex_next[i] = 0;
}

/* Entry e unlinked, its texture released, emptied. */
static void tex_drop(GpuTexture *e)
{
    if (e->tex)
        tex_unlink((int)(e - s_tex));
    if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex) ID3D11Resource_Release(e->tex);
    memset(e, 0, sizeof *e);
}

/* The entry for a new texture: an empty one, else the least recently used,
 * dropped. Linked (tex_link) once its addr is set. */
static int s_tex_drop_due;              /* a new pack list was taken up mid-frame: drop the textures at the present */

static GpuTexture *tex_take(void)               /* its pack list is set here, once for every maker */
{
    int i, lru = 0;
    for (i = 0; i < GPU_TEXTURES; i++)
        if (!s_tex[i].tex
            || (s_tex[lru].tex && s_tex[i].used < s_tex[lru].used))
            lru = i;
    tex_drop(&s_tex[lru]);
    s_tex[lru].list = s_tex_list;
    return &s_tex[lru];
}

static void tex_link(GpuTexture *e)
{
    int i = (int)(e - s_tex);
    s_tex_next[i] = s_tex_head[tex_bucket(e->addr)];
    s_tex_head[tex_bucket(e->addr)] = (uint16_t)(i + 1);
}

/* A new pack list was taken up (tex_replace_reload): the textures whose
 * picture it doesn't change move on to it. The others are made again from
 * the guest's bytes at their next bind and looked up in the new list. */
static void tex_relisted(void)
{
    int i;
    s_tex_list++;
    s_tex_drop_due = 1;
    for (i = 0; i < GPU_TEXTURES; i++) {
        GpuTexture *e = &s_tex[i];
        if (e->tex && e->list == s_tex_list - 1
            && (e->rep_seen == TEX_REP_NEVER
                || (e->rep_seen == TEX_REP_LOOKED && e->rep_id != TEX_REPLACE_ID_LAYERED
                    && tex_replace_id(e->rep_name) == e->rep_id)))
            e->list = s_tex_list;
    }
}

/* A new level (tex_replace_moved_on): the replacements of the one before
 * leave the GPU, or a pack of big pictures fills the whole cache with levels
 * left long ago (9 GB with every texture four times as big). Not at once: the last frames
 * of the old level may still be drawn. What was not bound between a mark
 * 100 ms on and a present 150 ms later goes. Between two frames. */
static void tex_level_change(void)
{
    static ULONGLONG at;
    static uint32_t mark;
    static int step;
    const ULONGLONG ms = GetTickCount64() - at;
    int i, n = 0;

    if (tex_replace_moved_on()) {
        step = 1;
        at = GetTickCount64();
        return;
    }
    if (!step)
        return;
    if (step == 1) {
        if (ms >= 100) {
            mark = s_tex_tick;
            step = 2;
        }
        return;
    }
    if (ms < 250)
        return;
    step = 0;
    for (i = 0; i < GPU_TEXTURES; i++)
        if (s_tex[i].tex && s_tex[i].replaced && s_tex[i].used <= mark) {
            tex_drop(&s_tex[i]);
            n++;
        }
    if (n)
        fprintf(stderr, "[GPU] d3d11: a new level: %d replacement texture(s) of the last one"
                " let go%c", n, 10);
}

/* The textures of an older list dropped, between two frames. One still bound
 * to the context keeps its own reference until it is unbound. */
static void tex_drop_old(void)
{
    int i, n = 0, kept = 0;
    for (i = 0; i < GPU_TEXTURES; i++)
        if (s_tex[i].tex) {
            if (s_tex[i].list == s_tex_list) {
                kept++;
                continue;
            }
            tex_drop(&s_tex[i]);
            n++;
        }
    fprintf(stderr, "[GPU] d3d11: the replacement textures changed: %d texture(s)"
            " dropped, made again at their next draw; %d the same%c", n, kept, 10);
}
static uint32_t  *s_texels;             /* decode scratch */
static size_t     s_texels_cap;

static uint64_t hash_bytes(const uint8_t *p, size_t n, uint64_t h)
{
    size_t i;
    for (i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

/* The texture cache's change check (GpuTexture.hash), SSE2, 64 bytes a
 * round: each 64-bit lane adds (lo32 x hi32) of its word xor a key, as
 * XXH3's accumulate does, plus the word itself; the keys move on every round
 * so the same bytes at another offset add something else (a texture whose
 * rows trade places still changes its hash). One multiply chain
 * (hash_bytes, ~6 cycles per 8 bytes) was ~17 % of the executor at 120 fps
 * in Conker's first field (2026-11-03), four scalar lanes still ~8 %. Only
 * compared in memory, never stored: any mixing will do. Replacement names
 * (tex_replace.h) stay hash_bytes: they are on disk. RECOMP_HASH_SCALAR=1:
 * the four-lane scalar version, for A/B. */
static uint64_t hash_fast_scalar(const uint8_t *p, size_t n, uint64_t h)
{
    uint64_t a = h, b = h ^ 0x9E3779B97F4A7C15ull;
    uint64_t c = h ^ 0xC2B2AE3D27D4EB4Full, d = h ^ 0x165667B19E3779F9ull;
    size_t i;
    for (i = 0; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8);
        memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x100000001B3ull; a ^= a >> 29;
        b = (b ^ w1) * 0x100000001B3ull; b ^= b >> 29;
        c = (c ^ w2) * 0x100000001B3ull; c ^= c >> 29;
        d = (d ^ w3) * 0x100000001B3ull; d ^= d >> 29;
    }
    h = (a ^ b * 0x9E3779B97F4A7C15ull) ^ (c * 0xC2B2AE3D27D4EB4Full)
        ^ (d * 0x165667B19E3779F9ull) ^ (uint64_t)n;
    return hash_bytes(p + i, n - i, h);
}

static uint64_t hash_fast(const uint8_t *p, size_t n, uint64_t h)
{
    static int scalar = -1;
    __m128i acc[4], key[4], step;
    uint64_t lane[8];
    size_t i;
    int j;

    if (scalar < 0)
        scalar = getenv("RECOMP_HASH_SCALAR") != NULL;
    if (scalar)
        return hash_fast_scalar(p, n, h);
    step = _mm_set_epi64x((long long)0xC2B2AE3D27D4EB4Full,
                          (long long)0x9E3779B97F4A7C15ull);
    for (j = 0; j < 4; j++) {
        acc[j] = _mm_set_epi64x((long long)(h ^ (0x165667B19E3779F9ull * (2 * j + 2))),
                                (long long)(h ^ (0x27D4EB2F165667C5ull * (2 * j + 1))));
        key[j] = _mm_set_epi64x((long long)(0x85EBCA77C2B2AE63ull * (2 * j + 2)),
                                (long long)(0x9FB21C651E98DF25ull * (2 * j + 1)));
    }
    for (i = 0; i + 64 <= n; i += 64) {
        for (j = 0; j < 4; j++) {
            __m128i d = _mm_loadu_si128((const __m128i *)(p + i + 16 * j));
            __m128i k = _mm_xor_si128(d, key[j]);
            acc[j] = _mm_add_epi64(acc[j],
                    _mm_mul_epu32(k, _mm_srli_epi64(k, 32)));
            acc[j] = _mm_add_epi64(acc[j], d);
            key[j] = _mm_add_epi64(key[j], step);
        }
    }
    memcpy(lane, acc, sizeof lane);
    for (j = 0; j < 8; j++) {
        h = (h ^ lane[j]) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    h ^= (uint64_t)n;
    return hash_bytes(p + i, n - i, h);
}

/* For nv2a_vsh_gpu.c's input cache. */
uint64_t nv2a_hash_fast(const void *p, size_t n, uint64_t h)
{
    return hash_fast((const uint8_t *)p, n, h);
}

/* ── Sampled texture checks (Conker to-do 208a) ─────────────────────────────
 *
 * Hashing every bound texture's bytes once a flip was ~8 % of the executor at
 * 120-240 fps (memory-bound). Guest memory is a file mapping (mirror views),
 * so Windows' write watch cannot tell which pages were written. Instead, a
 * texture unchanged for TEX_CALM_MS gets a sample hash (one 64-byte line per
 * KB, the last line and the palette) on most flips, and its full hash only
 * every 17-33 ms (spread per texture). A title that rewrites a texture
 * changes the sample at once; a small change outside the sampled lines shows
 * at the next full check, at most ~1/30 s late. Any change found, or a new
 * upload, puts the texture back on a full hash every flip.
 * RECOMP_TEX_SAMPLE: 1 on (default), 0 = a full hash every flip (as before),
 * 2 = check: the full hash as well, counting changes the sample missed (the
 * picture stays exact), in the [GPU] report's "texture checks" line. */
#define TEX_SAMPLE_STRIDE 1024u
#define TEX_SAMPLE_LINE   64u
#define TEX_SAMPLE_MIN    4096u         /* smaller: a full hash costs little */
#define TEX_CALM_MS       500
/* A texture unchanged for TEX_LONG_CALM_MS gets its periodic full hash every
 * 83-100 ms (TEX_LONG_FULL_MS less a per-address spread) instead of every
 * 17-33 ms. RECOMP_TEX_LONG_CALM (on; =0 the 17-33 ms for all). */
#define TEX_LONG_CALM_MS  2000
#define TEX_LONG_FULL_MS  100

static int s_tex_sample = -1;
static int s_tex_long = -1;
static LONGLONG s_tex_qpf, s_tex_now;
static uint32_t s_tex_now_flip = ~0u;
static uint32_t s_tex_sampled, s_tex_full, s_tex_missed;

/* What the texture checks do and cost (RECOMP_EXEC_STATS=1 prints these per
 * 10 s, exec_stats_tick; executor cheap wins, step 1). Counting only: nothing
 * here changes a check. A bind reaches guest memory unless the texture is a
 * GPU surface; it is answered by the flip's earlier check (flip_hit), by a
 * sample hash, or by a full hash, and the full hash is counted by why it
 * was taken. */
typedef struct {
    uint64_t binds;                     /* texture_stage calls on guest memory */
    uint64_t flip_hit;                  /* already checked this flip */
    uint64_t why[6];                    /* full hashes by why they were taken: */
    /* 0 no entry yet, 1 under 4 KB or sampling off, 2 not calm 0.5 s yet
     * (or no sample), 3 calm and the periodic full check was due, 4 the
     * sample changed, 5 check mode: the sample missed a change */
    uint64_t due_long, missed_long;     /* of why[3] / why[5]: textures calm 2 s+ */
    uint64_t full_n, full_bytes;        /* full hashes and the bytes in them */
    uint64_t full_same, full_changed;   /* their result, for a known texture */
    uint64_t samp_n, samp_bytes;        /* sample hashes and their bytes */
    uint64_t check_n, check_bytes;      /* check mode's extra full hashes */
    uint64_t upload_bytes;              /* guest bytes read for uploads */
} TexStats;     /* all uint64_t: exec_stats_tick diffs it as an array */
static TexStats s_tx;

static int tex_sample_mode(void)
{
    if (s_tex_sample < 0) {
        const char *e = getenv("RECOMP_TEX_SAMPLE");
        LARGE_INTEGER f;
        s_tex_sample = e ? atoi(e) : 1;
        if (s_tex_sample < 0 || s_tex_sample > 2)
            s_tex_sample = 1;
        QueryPerformanceFrequency(&f);
        s_tex_qpf = f.QuadPart;
    }
    return s_tex_sample;
}

static int tex_long_calm(void)
{
    if (s_tex_long < 0) {
        const char *e = getenv("RECOMP_TEX_LONG_CALM");
        s_tex_long = !(e && e[0] == '0');
    }
    return s_tex_long;
}

/* The clock, read once a flip. */
static LONGLONG tex_now(void)
{
    if (s_tex_now_flip != g_pb.flips) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        s_tex_now = q.QuadPart;
        s_tex_now_flip = g_pb.flips;
    }
    return s_tex_now;
}

static uint64_t tex_sample_hash(const uint8_t *p, size_t n, const uint8_t *pal)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    size_t o;

    for (o = 0; o + TEX_SAMPLE_LINE <= n; o += TEX_SAMPLE_STRIDE)
        h = hash_fast(p + o, TEX_SAMPLE_LINE, h);
    h = hash_fast(p + n - TEX_SAMPLE_LINE, TEX_SAMPLE_LINE, h);
    if (pal)
        h = hash_fast(pal, 256 * 4, h);
    s_tx.samp_n++;
    s_tx.samp_bytes += (o / TEX_SAMPLE_STRIDE + 1) * TEX_SAMPLE_LINE
                       + (pal ? 256 * 4 : 0);
    return h;
}

/* ── Render to texture ─────────────────────────────────────────────────────
 *
 * A title draws into a surface and then samples it: Conker's bloom
 * downsamples the frame into small targets and blurs them back. On this back
 * end those pixels exist only on the GPU, so a stage whose texture starts
 * where a GPU surface does takes that surface instead of guest memory.
 *
 * The surface is copied into a texture of the stage's own size, one per
 * stage, at every bind: the current render target cannot be sampled while
 * it is drawn into, and a copy the texture's size keeps clamp and wrap at the
 * texture's edges rather than the (often larger) surface's. A copy is a
 * GPU-side blit, cheap next to hashing the guest bytes, which this path skips.
 *
 * The surface texture holds B8G8R8A8, i.e. A8R8G8B8 as the guest stores it;
 * other readings of the same pixels are shader flags (tscale[st].z: alpha
 * reads 1; .w: red and blue swap). A reading not handled here (e.g. a
 * surface read as R8G8B8A8) falls back to guest memory and is counted.
 * ponytail: matched by address alone (pitch too when linear), however old
 * the surface: memory a title frees and refills with a CPU-made texture
 * would still read the old surface. Not seen in Conker yet. */

#define RTT_ALPHA_ONE 1u
#define RTT_SWAP_RB   2u
#define TEX_VOLUME    4u    /* a Texture3D view: bind it to the stage's 3D slot */
#define TEX_CUBE      8u    /* a cube map's faces: bind to the stage's cube slot */
#define RTT_DIRECT   16u    /* the surface itself: coordinates by s_rtt_direct */
#define RTT_FILL     32u    /* taps filled in: s_rtt_fill (rtt_fill) */

/* Frame trace (RECOMP_FRAME_TRACE): where each stage's texture came from,
 * 'S' a GPU surface (slot s_tex_slot), 'Z' a zeta buffer, 'G' guest memory,
 * '-' nothing bound. Set by texture_stage. */
static char s_tex_src[4];
static int  s_tex_slot[4];
/* Mip levels of each stage's texture as bound (1 for a surface or zeta
 * copy), for sampler_stage. Set by texture_stage. */
static uint32_t s_tex_levels[4];
/* A replacement bigger than the guest texture: log2 of how much bigger, in
 * 1/16 levels (0 = none or not bigger), for sampler_stage. Set by
 * texture_stage. */
static uint32_t s_tex_shift[4];
/* Signed channels of each stage's texture as uploaded (FILTER bits 28-31:
 * 1 alpha, 2 red, 4 green, 8 blue), for the shader's bsc[st].w; 0 = none
 * or not a decoded guest texture. Set by texture_stage. */
static uint32_t s_tex_sgn[4];
static int  s_rtt_slot;

/* Signed filtering (FILTER bits 28-31): the NV2A filters a channel marked
 * signed as a two's-complement byte, so -1 and +1 blend through 0. Read as
 * unsigned bytes, a bilinear tap between 0x02 and 0xFE gives 0x80, the most
 * negative value: every zero crossing of a du/dv map became a jagged dark
 * line on the water, ripple rings, lens drops and heat haze. A decoded
 * texture whose stage marks channels signed goes up with those channels
 * XOR 0x80 (offset binary, which blends like the signed value), and the
 * shader turns them back (stage_fetch). RECOMP_SIGNED_FILTER=0 = as before. */
static uint32_t tex_signed_mask(const Texture *t)
{
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("RECOMP_SIGNED_FILTER");
        off = e && !strcmp(e, "0");
        if (off)
            fprintf(stderr, "[GPU] d3d11: signed filtering off"
                    " (RECOMP_SIGNED_FILTER=0)%c", 10);
    }
    return off ? 0u : (t->filter >> 28) & 0xFu;
}

static uint32_t tex_signed_xor(uint32_t sgn)
{
    return (sgn & 1 ? 0x80000000u : 0) | (sgn & 2 ? 0x00800000u : 0)
         | (sgn & 4 ? 0x00008000u : 0) | (sgn & 8 ? 0x00000080u : 0);
}

/* A stage's copies of GPU surfaces it reads, one per size, the least
 * recently used one remade. With one a stage, Conker's field remade it
 * several times a frame (the glow chain reads surfaces of different sizes
 * on the same stage), and making textures was ~5% of the executor. */
#define RTT_SIZES 6
static struct {
    uint32_t w, h, used;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;        /* made by fill_blur when needed */
} s_rtt[4][RTT_SIZES];
static uint32_t s_rtt_tick;

/* RECOMP_RTT_LOG=1: the surface copies of each report by kind (copy size,
 * the stage's program mode, how the batch's vertices were made and how many
 * indices it has, whether it reads the surface it draws into), so the ones
 * that cost the most at a big render size show. s_rtt_vk / s_rtt_n: the
 * batch being drawn, set by d3d_draw. */
#define RTT_KINDS 24
static int s_rtt_log = -1;
static char s_rtt_vk = '-';
static uint32_t s_rtt_n;
static struct {
    uint32_t tw, th, gw, gh, m, n;
    char vk, self;
    uint32_t count;
    uint64_t px;
} s_rtt_kind[RTT_KINDS];
static int s_rtt_nkinds;
static uint32_t s_rtt_kind_other;

static void rtt_kind_note(int st, int i, uint32_t tw, uint32_t th,
                          uint64_t px)
{
    const Texture *t = &g_pb.texs[st];
    uint32_t m = (g_pb.rc.stage_program >> (st * 5)) & 0x1F;
    uint32_t n = s_rtt_n <= 6 ? 6 : s_rtt_n <= 64 ? 64 : 65;
    char self = (s_surf[i].addr & 0x0FFFFFFFu)
                == (g_pb.color_offset & 0x0FFFFFFFu) ? 'y' : 'n';
    int k;

    if (s_rtt_log < 0) {
        const char *e = getenv("RECOMP_RTT_LOG");
        s_rtt_log = e && *e && *e != '0';
    }
    if (!s_rtt_log)
        return;
    for (k = 0; k < s_rtt_nkinds; k++)
        if (s_rtt_kind[k].tw == tw && s_rtt_kind[k].th == th
            && s_rtt_kind[k].gw == t->width && s_rtt_kind[k].gh == t->height
            && s_rtt_kind[k].m == m && s_rtt_kind[k].n == n
            && s_rtt_kind[k].vk == s_rtt_vk && s_rtt_kind[k].self == self)
            break;
    if (k == s_rtt_nkinds) {
        if (k == RTT_KINDS) {
            s_rtt_kind_other++;
            return;
        }
        memset(&s_rtt_kind[k], 0, sizeof s_rtt_kind[k]);
        s_rtt_kind[k].tw = tw;
        s_rtt_kind[k].th = th;
        s_rtt_kind[k].gw = t->width;
        s_rtt_kind[k].gh = t->height;
        s_rtt_kind[k].m = m;
        s_rtt_kind[k].n = n;
        s_rtt_kind[k].vk = s_rtt_vk;
        s_rtt_kind[k].self = self;
        s_rtt_nkinds++;
    }
    s_rtt_kind[k].count++;
    s_rtt_kind[k].px += px;
}

static void rtt_kind_report(uint32_t flips)
{
    int k;
    if (s_rtt_log <= 0 || !flips)
        return;
    for (k = 0; k < s_rtt_nkinds; k++)
        fprintf(stderr, "[RTT] copy %ux%u (texture %ux%u) mode %u, %c verts,"
                " %s%u indices, reads its own target %c: %.1f a frame,"
                " %.1f Mpx a frame%c", s_rtt_kind[k].tw, s_rtt_kind[k].th,
                s_rtt_kind[k].gw, s_rtt_kind[k].gh, s_rtt_kind[k].m,
                s_rtt_kind[k].vk, s_rtt_kind[k].n > 64 ? ">" : "<=",
                s_rtt_kind[k].n > 64 ? 64 : s_rtt_kind[k].n,
                s_rtt_kind[k].self, (double)s_rtt_kind[k].count / flips,
                (double)s_rtt_kind[k].px / flips / 1e6, 10);
    if (s_rtt_kind_other)
        fprintf(stderr, "[RTT] +%u copies of further kinds%c",
                s_rtt_kind_other, 10);
    s_rtt_nkinds = 0;
    s_rtt_kind_other = 0;
}

/* RECOMP_RTT_RECT (on; =0 off, =2 on even frames only, for the held-picture
 * check as RECOMP_DRAW_MERGE=2): a surface copy covers only what the batch
 * can sample, from its vertices' texture coordinates, instead of the whole
 * texture. It's War's beach reads the frame ~80 times a frame (rain
 * ripples, drops on the screen: small bump-env sprites), and at 200 % of
 * 1080p each whole copy was 3840x2160. The rest of the copy keeps what it
 * held, which nothing samples. s_rtt_verts / s_rtt_path: the batch's
 * vertices (NULL: on the GPU, transformed here when the batch is small)
 * and path, set by d3d_draw. */
#define RTT_RECT_VERTS 64
static int s_rr_on = -1;
static const Nv2aVshOutput *s_rtt_verts;
static int s_rtt_path;

/* The copy rectangle [*x0, *x1) x [*y0, *y1) of a w x h copy (tw x th the
 * texture's whole host size) that stage st reads; 0 when not known. */
static int rtt_read_rect(int st, uint32_t tw, uint32_t th, uint32_t w,
                         uint32_t h, uint32_t *x0, uint32_t *y0,
                         uint32_t *x1, uint32_t *y1, float sx, float sy)
{
    const Texture *t = &g_pb.texs[st];
    const Nv2aVshOutput *v = s_rtt_verts;
    uint32_t n = s_rtt_n, i, m = 0;
    float kx, ky, u0 = 3e38f, v0 = 3e38f, u1 = -3e38f, v1 = -3e38f;
    float mu = 0.0f, mv = 0.0f, q0 = 0.0f;
    int proj = 0, pos = 0, neg = 0, zero = 0;
    double hx0, hy0, hx1, hy1, pad_x, pad_y;

    if (s_rr_on < 0) {
        const char *e = getenv("RECOMP_RTT_RECT");
        s_rr_on = !(e && e[0] == '0') ? 1 + (e && e[0] == '2') : 0;
    }
    if (!s_rr_on || (s_rr_on == 2 && (g_pb.flips & 1)) || !n)
        return 0;
    if (!v && s_rtt_vk == 'G' && n <= RTT_RECT_VERTS)
        v = s_rtt_verts = pb_transform_batch();
    if (!v)
        return 0;
    /* Where stage_fetch / texel (the HLSL) take the coordinates from. */
    if (s_rtt_path == PATH_COMBINERS) {
        m = (g_pb.rc.stage_program >> (st * 5)) & 0x1F;
        if (m == 1 || m == 2)
            proj = 1;                   /* xy / q */
        else if ((m == 6 || m == 7) && st > 0) {
            /* xy + bump_mat x (du, dv), |du|, |dv| <= 128/127 (sign3) */
            mu = (fabsf(t->bump_mat[0]) + fabsf(t->bump_mat[2])) * 1.008f;
            mv = (fabsf(t->bump_mat[1]) + fabsf(t->bump_mat[3])) * 1.008f;
        } else if (m != 3)
            return 0;
    } else if (st != 0)
        return 0;
    for (i = 0; i < n; i++) {
        float s = v[i].tex[st][0], u = v[i].tex[st][1], q = v[i].tex[st][3];
        if (proj) {
            if (q > 0.0f) pos = 1;
            else if (q < 0.0f) neg = 1;
            else zero = 1;
            if (i == 0)
                q0 = q;
            if (q != 0.0f) {
                s /= q;
                u /= q;
            }
        }
        if (!(fabsf(s) < 1e30f) || !(fabsf(u) < 1e30f))
            return 0;
        if (s < u0) u0 = s;
        if (s > u1) u1 = s;
        if (u < v0) v0 = u;
        if (u > v1) v1 = u;
    }
    /* Projective: the pixels' s/q lie between the vertices' only when every
     * q has one sign (or all are 0: q = 1 everywhere). */
    if (proj && (pos + neg + zero > 1 || (neg && q0 == 0.0f)))
        return 0;
    kx = tex_size_from_format(t->color) ? 1.0f : 1.0f / (float)t->width;
    ky = tex_size_from_format(t->color) ? 1.0f : 1.0f / (float)t->height;
    /* Host pixels; a bilinear tap reaches one past the coordinate, and a
     * guest texel of slack for the GPU's own vertex maths. */
    pad_x = 2.0 + sx;
    pad_y = 2.0 + sy;
    hx0 = floor(((double)u0 - mu) * kx * tw - pad_x);
    hx1 = ceil(((double)u1 + mu) * kx * tw + pad_x);
    hy0 = floor(((double)v0 - mv) * ky * th - pad_y);
    hy1 = ceil(((double)v1 + mv) * ky * th + pad_y);
    /* Wrap and mirror bring in the other side: only when wholly inside. */
    if ((t->addr_u == 1 || t->addr_u == 2) && (hx0 < 0.0 || hx1 > (double)tw))
        return 0;
    if ((t->addr_v == 1 || t->addr_v == 2) && (hy0 < 0.0 || hy1 > (double)th))
        return 0;
    /* Clamped: past an edge reads the edge. */
    if (hx0 > (double)w - 1.0) hx0 = (double)w - 1.0;
    if (hy0 > (double)h - 1.0) hy0 = (double)h - 1.0;
    if (hx0 < 0.0) hx0 = 0.0;
    if (hy0 < 0.0) hy0 = 0.0;
    if (hx1 > (double)w) hx1 = (double)w;
    if (hy1 > (double)h) hy1 = (double)h;
    if (hx1 < hx0 + 1.0) hx1 = hx0 + 1.0;
    if (hy1 < hy0 + 1.0) hy1 = hy0 + 1.0;
    *x0 = (uint32_t)hx0;
    *y0 = (uint32_t)hy0;
    *x1 = (uint32_t)hx1;
    *y1 = (uint32_t)hy1;
    return 1;
}

/* RECOMP_RTT_DIRECT (on; =0 off, =2 on even frames only, for the
 * held-picture check as RECOMP_DRAW_MERGE=2): a surface that is not the
 * batch's own target is bound as it is instead of copied. The copies left
 * after RECOMP_RTT_RECT were mostly whole frames read by full-screen quads
 * (glow, haze): 17 of 3840x2160 a frame on It's War's beach at 200 % of
 * 1080p, 1.5 of its 7.6 ms GPU a frame (2026-11-05). A surface is padded to
 * at least ZETA_W x ZETA_H guest pixels, so the texture's rectangle is only
 * its top-left part: the coordinates are scaled into it (s_rtt_direct xy)
 * and, as the copy's edge clamps, held to its last texel centre (zw, the
 * shader's tclamp): bilinear or point, clamp-to-edge at that edge reads the
 * same. Wrap, mirror and border colour reach past the edge into more
 * surface, so those stages still copy, as does a surface smaller than the
 * texture (the copy keeps old texels past it). s_rtt_target: the batch's
 * target slot, set by d3d_draw. */
static int s_rd_on = -1;
static int s_rtt_target = -1;

static int rtt_direct_ok(int st, int i, uint32_t tw, uint32_t th)
{
    const Texture *t = &g_pb.texs[st];

    if (s_rd_on < 0) {
        const char *e = getenv("RECOMP_RTT_DIRECT");
        s_rd_on = !(e && e[0] == '0') ? 1 + (e && e[0] == '2') : 0;
    }
    if (!s_rd_on || (s_rd_on == 2 && (g_pb.flips & 1)) || i == s_rtt_target)
        return 0;
    if (s_surf[i].tw < tw || s_surf[i].th < th)
        return 0;
    if (t->addr_u == 1 || t->addr_u == 2 || t->addr_v == 1 || t->addr_v == 2)
        return 0;
    if (t->border_from_color && (t->addr_u == 4 || t->addr_v == 4))
        return 0;
    return 1;
}

/* RECOMP_BOOST_FILL (on; =0 off): a boosted surface (xbox_SetSurfaceBoost)
 * read by a pass that draws into it -- a blur in place, Conker's shadow
 * pictures -- has each tap fill the area between the pixel and it. The
 * guest's taps are texture coordinates: half a texel out, a bilinear tap
 * averaged the 2x2 texels between the pixel and it; at k times the size
 * the same tap is k/2 texels out with nothing between, and the blurred edge
 * came out as flat steps, a band (8x, 2026-11-06). Filled, it is a smooth
 * ramp as wide as before. For the half-texel taps the area is the d x d
 * square (d = k/2 host texels) between the pixel and the tap, so the copy
 * is box-blurred d x d once (fill_blur, two passes, shared by the batch's
 * stages that read the same copy) and each tap reads it at the square's
 * centre, (pixel + tap) / 2: one sample a tap. (Sampling the square in the
 * shader, n x n taps, cost 0.8 ms a picture at 16x.) For copy-read stages
 * (a target is never read as it is): the copy's texel (x, y) is the
 * target's pixel (x, y). ponytail: a tap not on a diagonal reads the same
 * d x d square round its midpoint, not the line between. */
static int s_fill_on = -1;
static uint32_t s_draw_seq;             /* d3d_draw's batches, for sharing */
static struct {
    uint32_t seq, tw, th;
    int slot;
    D3D11_BOX box;
    ID3D11ShaderResourceView *srv;
} s_fill_share;
static struct {
    uint32_t w, h;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
} s_fill_tmp;

static int rtt_fill(int st, int i, uint32_t tw, uint32_t th)
{
    if (s_fill_on < 0) {
        const char *e = getenv("RECOMP_BOOST_FILL");
        s_fill_on = !(e && e[0] == '0');
    }
    if (!s_fill_on || i != s_rtt_target || !s_surf[i].boost || !tw || !th)
        return 0;
    s_rtt_fill[st][0] = 1.0f;
    s_rtt_fill[st][1] = 1.0f / (float)tw;
    s_rtt_fill[st][2] = 1.0f / (float)th;
    s_rtt_fill[st][3] = 0.0f;
    return 1;
}

/* The 1D kernel of fill_blur's passes, in s_fill_k (taps, offsets and
 * weights; the rest of FillConsts per pass): the fill's box of d texels
 * (the texels -d/2 .. d/2 - 1 round the pixel's; d < 2: the pixel's own,
 * the midpoint's bilinear read is the box then) with a Gaussian of sigma
 * texels laid over it (xbox_SetSurfaceBoostBlur; cut at 3 sigma, or where
 * FILL_TAPS ends), as bilinear taps: two neighbouring texels' weights in
 * one read between them. 0 when there is nothing to blur. */
static FillConsts s_fill_k;
static uint32_t s_fill_k_d = ~0u;
static float    s_fill_k_sigma = -1.0f;

static uint32_t fill_kernel(uint32_t d, float sigma)
{
    float g[2 * FILL_TAPS + 1], w[2 * FILL_TAPS], sum = 0.0f;
    int bn = d >= 2 ? (int)d : 1, b0 = d >= 2 ? -(int)(d / 2u) : 0;
    int r = sigma >= 0.3f ? (int)ceilf(3.0f * sigma) : 0, len, t, n;

    if (bn < 2 && !r)
        return 0;
    if (d == s_fill_k_d && sigma == s_fill_k_sigma)
        return (uint32_t)s_fill_k.taps;
    if (bn + 2 * r > (int)(2 * FILL_TAPS))
        r = ((int)(2 * FILL_TAPS) - bn) / 2;
    for (t = -r; t <= r; t++) {
        g[t + r] = r ? expf(-(float)(t * t) / (2.0f * sigma * sigma)) : 1.0f;
        sum += g[t + r];
    }
    len = bn + 2 * r;
    for (t = 0; t < len; t++) {
        int b;
        w[t] = 0.0f;
        for (b = 0; b < bn; b++)
            if (t - b >= 0 && t - b <= 2 * r)
                w[t] += g[t - b];
        w[t] /= sum * (float)bn;
    }
    for (t = 0, n = 0; t < len; t += 2) {
        float wa = w[t], wb = t + 1 < len ? w[t + 1] : 0.0f;
        if (wa + wb <= 0.0f)
            continue;
        s_fill_k.tw[n][0] = (float)(b0 - r + t) + wb / (wa + wb);
        s_fill_k.tw[n][1] = wa + wb;
        n++;
    }
    s_fill_k.taps = (float)n;
    s_fill_k_d = d;
    s_fill_k_sigma = sigma;
    return (uint32_t)n;
}

/* One pass of s_fill_k along (dx, dy) of src (sw x sh) into dst over
 * w x h pixels, reading no texel of src outside box (edge texels stand in:
 * the rest of a copy is another picture's). */
static void fill_pass(ID3D11ShaderResourceView *src, uint32_t sw, uint32_t sh,
                      ID3D11RenderTargetView *dst, uint32_t w, uint32_t h,
                      int dx, int dy, const D3D11_BOX *box)
{
    ID3D11ShaderResourceView *none = NULL;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;

    s_fill_k.inv[0] = 1.0f / (float)sw;
    s_fill_k.inv[1] = 1.0f / (float)sh;
    s_fill_k.dir[0] = (float)dx;
    s_fill_k.dir[1] = (float)dy;
    s_fill_k.lo[0] = ((float)box->left + 0.5f) / (float)sw;
    s_fill_k.lo[1] = ((float)box->top + 0.5f) / (float)sh;
    s_fill_k.hi[0] = ((float)box->right - 0.5f) / (float)sw;
    s_fill_k.hi[1] = ((float)box->bottom - 0.5f) / (float)sh;
    if (!buf_fill(s_xcb, &s_fill_k, sizeof s_fill_k))
        return;
    vp.TopLeftX = vp.TopLeftY = 0.0f;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = sc.top = 0;
    sc.right = (LONG)w;
    sc.bottom = (LONG)h;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &dst, NULL);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &src);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
}

/* Copy c of stage st, a surface boosted k times, blurred in place (through
 * s_fill_tmp) for RECOMP_BOOST_FILL: the d x d box (d = k/2; d < 2 needs
 * none, the midpoint's bilinear sample is the 2 x 2 square) and the
 * softness of xbox_SetSurfaceBoostBlur, sigma guest pixels = sigma x k
 * texels. Only the copied box is read. 1 when the copy is ready to be read
 * filled. */
static int fill_blur(int st, int c, uint32_t k, const D3D11_BOX *box)
{
    uint32_t w = s_rtt[st][c].w, h = s_rtt[st][c].h;
    ID3D11ShaderResourceView *none = NULL;

    if (!fill_kernel(k / 2u, s_boost_blur * (float)k))
        return 1;
    if (!s_xps || !s_xcb || !s_bsamp)
        return 0;
    if (!s_rtt[st][c].rtv
        && FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)s_rtt[st][c].tex, NULL, &s_rtt[st][c].rtv)))
        return 0;
    if (!s_fill_tmp.tex || s_fill_tmp.w < w || s_fill_tmp.h < h) {
        D3D11_TEXTURE2D_DESC td;
        uint32_t nw = w > s_fill_tmp.w ? w : s_fill_tmp.w;
        uint32_t nh = h > s_fill_tmp.h ? h : s_fill_tmp.h;
        if (s_fill_tmp.srv) ID3D11ShaderResourceView_Release(s_fill_tmp.srv);
        if (s_fill_tmp.rtv) ID3D11RenderTargetView_Release(s_fill_tmp.rtv);
        if (s_fill_tmp.tex) ID3D11Texture2D_Release(s_fill_tmp.tex);
        memset(&s_fill_tmp, 0, sizeof s_fill_tmp);
        memset(&td, 0, sizeof td);
        td.Width = nw;
        td.Height = nh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL,
                                                &s_fill_tmp.tex))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                    (ID3D11Resource *)s_fill_tmp.tex, NULL, &s_fill_tmp.rtv))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_fill_tmp.tex, NULL, &s_fill_tmp.srv))) {
            if (s_fill_tmp.rtv) ID3D11RenderTargetView_Release(s_fill_tmp.rtv);
            if (s_fill_tmp.tex) ID3D11Texture2D_Release(s_fill_tmp.tex);
            memset(&s_fill_tmp, 0, sizeof s_fill_tmp);
            return 0;
        }
        s_fill_tmp.w = nw;
        s_fill_tmp.h = nh;
    }
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_zvs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_xps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 2, 1, &s_xcb);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 4, 1, &s_bsamp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    fill_pass(s_rtt[st][c].srv, w, h, s_fill_tmp.rtv, w, h, 1, 0, box);
    fill_pass(s_fill_tmp.srv, s_fill_tmp.w, s_fill_tmp.h, s_rtt[st][c].rtv,
              w, h, 0, 1, box);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    gt_mark(GT_COPY, GT_KEYS);
    return 1;
}

/* How texture format fmt reads a surface of bpp bytes a pixel: RTT_* flags,
 * or -1 when that reading is not handled. */
static int rtt_reading(uint32_t fmt, uint32_t bpp)
{
    if (bpp == 4)
        switch (fmt) {
        case 0x06: case 0x12: return 0;                     /* A8R8G8B8 */
        case 0x07: case 0x1E: return RTT_ALPHA_ONE;         /* X8R8G8B8 */
        case 0x3F:            return RTT_SWAP_RB;           /* LIN_A8B8G8R8 */
        default:              return -1;
        }
    if (bpp == 2)
        switch (fmt) {
        /* The GPU keeps a 16-bit surface at 8 bits a channel; its alpha is
         * never written (blend_state), so it reads 1 anyway. */
        case 0x05: case 0x11: return RTT_ALPHA_ONE;         /* R5G6B5 */
        default:              return -1;
        }
    return -1;
}

/* Stage st's texture as a copy of the GPU surface it starts at, with its
 * reading in *flags; NULL when no GPU surface is there (or one is, read in a
 * way not handled: counted, and guest memory is used as before). */
/* Frame interpolation (NV_INTERP_KEEP / _PUT): the surfaces a frame read
 * as a texture before drawing on them in that frame, so what it read was
 * left from an earlier frame. A replay has to find them as the real frame
 * did, not as the real frame (or another replay) left them. */
extern int nv2a_interp_replaying(void);  /* nv2a_interp.c */
extern int nv2a_interp_n(void);
#define CARRY_MAX 64
#define CARRY_GENS 3
static struct {
    uint32_t addr, pitch;               /* zeta: offset, and scaled | boost << 8 */
    int zeta;                           /* a depth buffer (s_zeta) */
    uint32_t tw, th;                    /* zeta: its texture's size */
    uint32_t seen;                      /* g_pb.flips when last read so */
    ID3D11Texture2D *keep[CARRY_GENS];  /* the copies */
    ID3D11Texture2D *from[CARRY_GENS];  /* the surface texture each is of */
} s_carry[CARRY_MAX];
static int s_ncarry;
static uint32_t s_carry_puts;

static void carry_add(int i, const char *why)
{
    int k, g;

    if (nv2a_interp_replaying() || nv2a_interp_n() < 2)
        return;
    for (k = 0; k < s_ncarry; k++)
        if (!s_carry[k].zeta && s_carry[k].addr == s_surf[i].addr
            && s_carry[k].pitch == s_surf[i].pitch)
            break;
    if (k == s_ncarry) {
        if (s_ncarry < CARRY_MAX) {
            s_ncarry++;
        } else {                        /* the one read longest ago goes */
            int o;
            for (o = k = 0; o < CARRY_MAX; o++)
                if (s_carry[o].seen < s_carry[k].seen)
                    k = o;
            for (g = 0; g < CARRY_GENS; g++)
                if (s_carry[k].keep[g])
                    ID3D11Texture2D_Release(s_carry[k].keep[g]);
        }
        memset(&s_carry[k], 0, sizeof s_carry[k]);
        s_carry[k].addr = s_surf[i].addr;
        s_carry[k].pitch = s_surf[i].pitch;
        fprintf(stderr, "[ICARRY] surface 0x%08X pitch %u (%ux%u, %ux%u on"
                " the GPU) %s, last drawn %u flips ago: kept for replays"
                " (flip %u)%c", s_surf[i].addr, s_surf[i].pitch, s_surf[i].w,
                s_surf[i].h, s_surf[i].tw, s_surf[i].th, why,
                g_pb.flips - s_surf[i].drawn_flip, g_pb.flips, 10);
    }
    s_carry[k].seen = g_pb.flips;
}

static void carry_note(int i)
{
    if (s_surf[i].drawn_flip != g_pb.flips)
        carry_add(i, "read before drawn");
}

static void carry_add_zeta(int zi)
{
    int k;
    uint32_t key = s_zeta[zi].scaled | s_zeta[zi].boost << 8;

    if (nv2a_interp_replaying() || nv2a_interp_n() < 2)
        return;
    for (k = 0; k < s_ncarry; k++)
        if (s_carry[k].zeta && s_carry[k].addr == s_zeta[zi].offset
            && s_carry[k].pitch == key && s_carry[k].tw == s_zeta[zi].tw
            && s_carry[k].th == s_zeta[zi].th)
            break;
    if (k == s_ncarry) {
        int g;
        if (s_ncarry < CARRY_MAX) {
            s_ncarry++;
        } else {
            int o;
            for (o = k = 0; o < CARRY_MAX; o++)
                if (s_carry[o].seen < s_carry[k].seen)
                    k = o;
            for (g = 0; g < CARRY_GENS; g++)
                if (s_carry[k].keep[g])
                    ID3D11Texture2D_Release(s_carry[k].keep[g]);
        }
        memset(&s_carry[k], 0, sizeof s_carry[k]);
        s_carry[k].zeta = 1;
        s_carry[k].addr = s_zeta[zi].offset;
        s_carry[k].pitch = key;
        s_carry[k].tw = s_zeta[zi].tw;
        s_carry[k].th = s_zeta[zi].th;
        fprintf(stderr, "[ICARRY] depth buffer 0x%08X (%ux%u%s) drawn with"
                " before a full clear, last cleared %u flips ago: kept for"
                " replays (flip %u)%c", s_zeta[zi].offset, s_zeta[zi].tw,
                s_zeta[zi].th, s_zeta[zi].boost ? ", boosted" : "",
                g_pb.flips - s_zeta[zi].clear_flip, g_pb.flips, 10);
    }
    s_carry[k].seen = g_pb.flips;
}

/* The texture of carried entry k as it is now, or NULL. */
static ID3D11Texture2D *carry_tex(int k)
{
    int i;
    if (s_carry[k].zeta) {
        for (i = 0; i < GPU_ZETAS; i++)
            if (s_zeta[i].tex && s_zeta[i].offset == s_carry[k].addr
                && (s_zeta[i].scaled | s_zeta[i].boost << 8) == s_carry[k].pitch
                && s_zeta[i].tw == s_carry[k].tw && s_zeta[i].th == s_carry[k].th)
                return s_zeta[i].tex;
        return NULL;
    }
    for (i = 0; i < GPU_SURFACES; i++)
        if (s_surf[i].tex && s_surf[i].addr == s_carry[k].addr
            && s_surf[i].pitch == s_carry[k].pitch)
            return s_surf[i].tex;
    return NULL;
}

/* Flips since carried entry k's surface or depth buffer was last drawn on
 * (a replay's draws count too); 0 = this flip, or not found. */
static uint32_t carry_age(int k)
{
    int i;
    if (s_carry[k].zeta) {
        for (i = 0; i < GPU_ZETAS; i++)
            if (s_zeta[i].tex && s_zeta[i].offset == s_carry[k].addr
                && (s_zeta[i].scaled | s_zeta[i].boost << 8) == s_carry[k].pitch
                && s_zeta[i].tw == s_carry[k].tw && s_zeta[i].th == s_carry[k].th)
                return g_pb.flips - s_zeta[i].draw_flip;
        return 0;
    }
    for (i = 0; i < GPU_SURFACES; i++)
        if (s_surf[i].tex && s_surf[i].addr == s_carry[k].addr
            && s_surf[i].pitch == s_carry[k].pitch)
            return g_pb.flips - s_surf[i].drawn_flip;
    return 0;
}

#define CARRY_STILL   (CARRY_GENS + 2)  /* not drawn on for longer: no copy */
#define CARRY_RELEASE 30                /* ... and its copies go after this */

static int interp_mem_ok(const D3D11_TEXTURE2D_DESC *d);   /* below */

static void carry_keep(int g)
{
    int k;

    for (k = 0; k < s_ncarry; k++) {
        D3D11_TEXTURE2D_DESC d, h;
        ID3D11Texture2D *src;
        uint32_t age;
        s_carry[k].from[g] = NULL;
        if (g_pb.flips - s_carry[k].seen > 300 || !(src = carry_tex(k)))
            continue;
        /* Night 5: a surface nobody drew on in the generations kept is the
         * same for every frame and replay, so they read it as it is: no copy
         * and nothing put back. Its copies go after CARRY_RELEASE flips (66
         * such render targets, read every frame but drawn on once, took ~0.8
         * GB in three generations of 1024x1024 copies). */
        /* OFF by default (RECOMP_INTERP_CARRY_STILL=1): wrong the moment the
         * surface is drawn on again, since a replay of the older frame then
         * needs its content from before, which was not kept (a walk at Windy
         * cp 25 showed the ground relit for one picture). A single shared
         * copy for the still generations would be right and save 2/3. */
        static int still_on = -1;
        if (still_on < 0) {
            const char *e = getenv("RECOMP_INTERP_CARRY_STILL");
            still_on = e && atoi(e) != 0;
        }
        age = still_on ? carry_age(k) : 0;
        if (age > CARRY_STILL) {
            if (age > CARRY_RELEASE) {
                int gg;
                for (gg = 0; gg < CARRY_GENS; gg++) {
                    if (s_carry[k].keep[gg])
                        ID3D11Texture2D_Release(s_carry[k].keep[gg]);
                    s_carry[k].keep[gg] = NULL;
                    s_carry[k].from[gg] = NULL;
                }
            }
            continue;
        }
        ID3D11Texture2D_GetDesc(src, &d);
        if (s_carry[k].keep[g]) {
            ID3D11Texture2D_GetDesc(s_carry[k].keep[g], &h);
            if (h.Width != d.Width || h.Height != d.Height
                || h.Format != d.Format) {
                ID3D11Texture2D_Release(s_carry[k].keep[g]);
                s_carry[k].keep[g] = NULL;
            }
        }
        if (!s_carry[k].keep[g]) {
            /* Same bindings as the original: D3D copies a depth buffer
             * only into another depth buffer. */
            d.MiscFlags = 0;
            if (!interp_mem_ok(&d) || FAILED(ID3D11Device_CreateTexture2D(
                    s_dev, &d, NULL, &s_carry[k].keep[g]))) {
                s_carry[k].keep[g] = NULL;
                continue;
            }
        }
        ID3D11DeviceContext_CopyResource(s_ctx,
                (ID3D11Resource *)s_carry[k].keep[g], (ID3D11Resource *)src);
        s_carry[k].from[g] = src;
    }
}

static void carry_put(int g)
{
    int k;

    for (k = 0; k < s_ncarry; k++) {
        ID3D11Texture2D *dst;
        if (!s_carry[k].from[g] || !(dst = carry_tex(k))
            || dst != s_carry[k].from[g])
            continue;
        /* A depth buffer must not be bound while it is copied into. */
        if (s_carry[k].zeta)
            ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)dst,
                                         (ID3D11Resource *)s_carry[k].keep[g]);
        s_carry_puts++;
    }
}

static ID3D11ShaderResourceView *texture_from_surface(int st, uint32_t *flags)
{
    const Texture *t = &g_pb.texs[st];
    uint32_t swz = d3d8_format_is_swizzled(t->color) ? 1u : 0u, tw, th;
    D3D11_BOX box;
    int i, r, c, old, fill;

    if (d3d8_format_dxt_block_bytes(t->color))
        return NULL;
    if (s_surf_bloom_flip != g_pb.flips) {
        s_surf_bloom_flip = g_pb.flips;
        memset(s_surf_bloom, 0, sizeof s_surf_bloom);
        for (i = 0; i < GPU_SURFACES; i++)
            if (s_surf[i].tex)
                surf_bloom_add(s_surf[i].addr);
    }
    if (!surf_bloom_may(t->offset))
        return NULL;
    for (i = 0; i < GPU_SURFACES; i++)
        if (s_surf[i].tex
            && (s_surf[i].addr & 0x0FFFFFFFu) == (t->offset & 0x0FFFFFFFu)
            && s_surf[i].swz == swz
            && (swz || s_surf[i].pitch == t->pitch))
            break;
    if (i == GPU_SURFACES)
        return NULL;
    carry_note(i);
    {
        /* Diagnostic: a surface not drawn on this flip or the last, or a
         * second surface at the same address (another pitch) that the
         * lookup above did not pick. Logged once per address and kind. */
        static struct { uint32_t addr, kind; } seen[128];
        static int nseen;
        uint32_t age = g_pb.flips - s_surf[i].drawn_flip, kind = 0;
        int k, twin = -1;
        for (k = i + 1; k < GPU_SURFACES; k++)
            if (s_surf[k].tex
                && (s_surf[k].addr & 0x0FFFFFFFu) == (t->offset & 0x0FFFFFFFu))
                twin = k;
        if (age > 1) {
            s_stat.rtt_old++;
            kind |= 1;
        }
        if (twin >= 0) {
            s_stat.rtt_twin++;
            kind |= 2;
        }
        for (k = 0; kind && k < nseen; k++)
            if (seen[k].addr == t->offset && seen[k].kind == kind)
                kind = 0;
        if (kind && nseen < 128) {
            seen[nseen].addr = t->offset;
            seen[nseen++].kind = kind;
            fprintf(stderr, "[GPU] d3d11: rtt stage %d texture 0x%08X fmt"
                    " 0x%02X %ux%u: surface slot %d 0x%08X pitch %u%s last"
                    " drawn %u flips ago", st, t->offset, t->color,
                    t->width, t->height, i, s_surf[i].addr, s_surf[i].pitch,
                    s_surf[i].swz ? " swizzled" : "", age);
            if (twin >= 0)
                fprintf(stderr, "; twin slot %d pitch %u drawn %u flips ago",
                        twin, s_surf[twin].pitch,
                        g_pb.flips - s_surf[twin].drawn_flip);
            fprintf(stderr, " (flip %u)%c", g_pb.flips, 10);
        }
    }
    r = rtt_reading(t->color, s_surf[i].bpp);
    if (r < 0) {
        if (s_stat.rtt_unhandled++ < 8)
            fprintf(stderr, "[GPU] d3d11: texture 0x%08X fmt 0x%02X %ux%u"
                    " is a GPU surface (%u bpp) read in a way not handled;"
                    " read from guest memory%c", t->offset, t->color,
                    t->width, t->height, s_surf[i].bpp, 10);
        return NULL;
    }

    /* The copy is the texture's rectangle at the surface's scale: a frame
     * drawn at 1920x1080 is read back at 1920x1080. Texture coordinates
     * stay in the guest's units (tscale in d3d_draw), so they still land on
     * the same place in it. */
    tw = to_host(t->width, surf_sx(i));
    th = to_host(t->height, surf_sy(i));
    if (rtt_direct_ok(st, i, tw, th)
        && (s_surf[i].srv
            || SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_surf[i].tex, NULL, &s_surf[i].srv)))) {
        float sw = (float)s_surf[i].tw, sh = (float)s_surf[i].th;
        s_rtt_direct[st][0] = (float)tw / sw;
        s_rtt_direct[st][1] = (float)th / sh;
        s_rtt_direct[st][2] = ((float)tw - 0.5f) / sw;
        s_rtt_direct[st][3] = ((float)th - 0.5f) / sh;
        *flags = (uint32_t)r | RTT_DIRECT;
        s_surf[i].used = ++s_surf_tick;
        s_stat.rtt_binds++;
        s_stat.rtt_direct++;
        s_rtt_slot = i;
        return s_surf[i].srv;
    }
    /* What the surface has of the texture's rectangle, or of the part the
     * batch reads (rtt_read_rect); past it the copy keeps whatever it
     * held. */
    box.left = 0; box.top = 0; box.front = 0;
    box.right = tw < s_surf[i].tw ? tw : s_surf[i].tw;
    box.bottom = th < s_surf[i].th ? th : s_surf[i].th;
    box.back = 1;
    {
        uint32_t x0, y0, x1, y1;
        if (rtt_read_rect(st, tw, th, box.right, box.bottom, &x0, &y0, &x1,
                          &y1, surf_sx(i), surf_sy(i))) {
            box.left = x0;
            box.top = y0;
            box.right = x1;
            box.bottom = y1;
            s_stat.rtt_rects++;
        }
    }
    fill = rtt_fill(st, i, tw, th);
    if (fill && s_fill_share.srv && s_fill_share.seq == s_draw_seq
        && s_fill_share.slot == i && s_fill_share.tw == tw
        && s_fill_share.th == th
        && !memcmp(&s_fill_share.box, &box, sizeof box)) {
        /* An earlier stage of this batch made the same filled copy. */
        *flags = (uint32_t)r | RTT_FILL;
        s_stat.rtt_filled++;
        s_stat.rtt_binds++;
        s_surf[i].used = ++s_surf_tick;
        s_rtt_slot = i;
        return s_fill_share.srv;
    }
    for (c = 0, old = 0; c < RTT_SIZES; c++) {
        if (s_rtt[st][c].tex && s_rtt[st][c].w == tw && s_rtt[st][c].h == th)
            break;
        if (s_rtt[st][c].used < s_rtt[st][old].used)
            old = c;
    }
    if (c == RTT_SIZES) {
        D3D11_TEXTURE2D_DESC d;
        c = old;
        if (s_rtt[st][c].rtv) ID3D11RenderTargetView_Release(s_rtt[st][c].rtv);
        if (s_rtt[st][c].srv) ID3D11ShaderResourceView_Release(s_rtt[st][c].srv);
        if (s_rtt[st][c].tex) ID3D11Texture2D_Release(s_rtt[st][c].tex);
        memset(&s_rtt[st][c], 0, sizeof s_rtt[st][c]);
        memset(&d, 0, sizeof d);
        d.Width = tw;
        d.Height = th;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        /* A target too, for fill_blur. */
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL,
                                                &s_rtt[st][c].tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_rtt[st][c].tex, NULL,
                    &s_rtt[st][c].srv))) {
            if (s_rtt[st][c].tex) ID3D11Texture2D_Release(s_rtt[st][c].tex);
            memset(&s_rtt[st][c], 0, sizeof s_rtt[st][c]);
            return NULL;
        }
        s_rtt[st][c].w = tw;
        s_rtt[st][c].h = th;
        s_stat.rtt_made++;
    }
    s_rtt[st][c].used = ++s_rtt_tick;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
            (ID3D11Resource *)s_rtt[st][c].tex, 0, box.left, box.top, 0,
            (ID3D11Resource *)s_surf[i].tex, 0, &box);
    gt_mark(GT_COPY, GT_KEYS);
    *flags = (uint32_t)r;
    if (fill && fill_blur(st, c, s_surf[i].boost, &box)) {
        *flags |= RTT_FILL;
        s_stat.rtt_filled++;
        s_fill_share.seq = s_draw_seq;
        s_fill_share.slot = i;
        s_fill_share.tw = tw;
        s_fill_share.th = th;
        s_fill_share.box = box;
        s_fill_share.srv = s_rtt[st][c].srv;
    }
    s_surf[i].used = ++s_surf_tick;
    s_stat.rtt_binds++;
    s_stat.rtt_px += (uint64_t)(box.right - box.left) * (box.bottom - box.top);
    rtt_kind_note(st, i, tw, th,
                  (uint64_t)(box.right - box.left) * (box.bottom - box.top));
    s_rtt_slot = i;
    return s_rtt[st][c].srv;
}

/* A zeta surface read as a texture: Conker's glow bright pass samples its
 * Z24S8 buffer as LIN_R8G8B8A8 (stencil byte = alpha) and alpha-tests it,
 * and another pass reads it as LIN_A8B8G8R8 (alpha = depth's top byte).
 * The software path writes the buffer into guest memory first
 * (zeta_readback); here a pass draws the same dwords, decoded in the
 * texture's format, into a colour texture of the texture's size, one per
 * stage. Linear 32-bit readings of a Z24S8 buffer only, as zeta_readback
 * writes only linear textures; anything else is counted and read from guest
 * memory, which nothing writes. */
static struct {
    uint32_t w, h;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
} s_zcopy[4];

/* RECOMP_FTRACE_DUMP=<prefix>: while a frame is traced (RECOMP_FRAME_TRACE),
 * textures and targets of interest are written as <prefix>NNNN_<what>.bmp
 * and named in an [FTRACE] line: a zeta surface read as a texture (its
 * alpha as grey, then its colour), and after a draw its target when that is
 * a small one (draws within 256x256 pixels or fewer), read a zeta surface, or adds to a big
 * one (dfactor ONE; also dumped before). For following a post-effect chain
 * such as Conker's glare. mode 1: alpha as grey. */
static int s_ftdump_zeta;
static int s_ftdump_big;    /* RECOMP_FTRACE_DUMP_BIG: this batch is big */

static void ftdump_tex(const char *what, ID3D11Texture2D *tex, uint32_t w,
                       uint32_t h, int mode)
{
    static int seq;
    const char *pre;
    D3D11_TEXTURE2D_DESC d;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *staging = NULL;
    uint32_t row_bytes, pad, filesz, r, c;
    uint8_t hdr[54], px[3], zero[3] = {0, 0, 0};
    char path[512];
    FILE *f;

    /* Traced frames only: every zeta read calls this, so getenv comes after. */
    if (g_pb_ftrace != 2)
        return;
    pre = getenv("RECOMP_FTRACE_DUMP");
    if (!pre || !tex || !w || !h)
        return;
    ID3D11Texture2D_GetDesc(tex, &d);
    if (w > d.Width) w = d.Width;
    if (h > d.Height) h = d.Height;
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM
        || FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &staging)))
        return;
    {
        D3D11_BOX box = {0, 0, 0, w, h, 1};
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                (ID3D11Resource *)staging, 0, 0, 0, 0,
                (ID3D11Resource *)tex, 0, &box);
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)staging, 0,
                                       D3D11_MAP_READ, 0, &m))) {
        ID3D11Texture2D_Release(staging);
        return;
    }
    snprintf(path, sizeof path, "%s%04d_%s.bmp", pre, seq++, what);
    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;
    f = fopen(path, "wb");
    if (f) {
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M';
        memcpy(hdr + 2, &filesz, 4);
        hdr[10] = 54;
        hdr[14] = 40;
        memcpy(hdr + 18, &w, 4);
        memcpy(hdr + 22, &h, 4);
        hdr[26] = 1;
        hdr[28] = 24;
        fwrite(hdr, 1, sizeof hdr, f);
        for (r = h; r-- > 0; ) {
            const uint8_t *row = (const uint8_t *)m.pData
                                 + (size_t)r * m.RowPitch;
            for (c = 0; c < w; c++) {
                if (mode == 1)
                    px[0] = px[1] = px[2] = row[c * 4 + 3];
                else
                    memcpy(px, row + c * 4, 3);
                fwrite(px, 1, 3, f);
            }
            if (pad)
                fwrite(zero, 1, pad, f);
        }
        fclose(f);
        fprintf(stderr, "[FTRACE]     dumped %s (%ux%u)%c", path, w, h, 10);
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)staging, 0);
    ID3D11Texture2D_Release(staging);
}

static ID3D11ShaderResourceView *texture_from_zeta(int st)
{
    const Texture *t = &g_pb.texs[st];
    ID3D11ShaderResourceView *srv[2];
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    uint32_t zk[4], tw, th;
    int i, k;

    /* Of a zeta surface's buffers (one per scale), the one drawn last. */
    for (i = -1, k = 0; k < GPU_ZETAS; k++)
        if (s_zeta[k].tex
            && (s_zeta[k].offset & 0x0FFFFFFFu) == (t->offset & 0x0FFFFFFFu)
            && (i < 0 || s_zeta[k].used > s_zeta[i].used))
            i = k;
    if (i < 0)
        return NULL;
    if (!s_zcb || s_zeta[i].zf == 1 || tex_size_from_format(t->color)
        || !(t->color == 0x12 || t->color == 0x1E || t->color == 0x3F
             || t->color == 0x40 || t->color == 0x41)) {
        if (s_stat.zeta_unhandled++ < 8)
            fprintf(stderr, "[GPU] d3d11: texture 0x%08X fmt 0x%02X %ux%u"
                    " is a zeta surface (format %u) read in a way not"
                    " handled; read from guest memory%c", t->offset,
                    t->color, t->width, t->height, s_zeta[i].zf, 10);
        return NULL;
    }

    /* At the buffer's scale, pixel for pixel, as texture_from_surface. */
    tw = to_host(t->width, zeta_sx(i));
    th = to_host(t->height, zeta_sy(i));
    if (!s_zcopy[st].tex || s_zcopy[st].w != tw || s_zcopy[st].h != th) {
        D3D11_TEXTURE2D_DESC d;
        if (s_zcopy[st].srv) ID3D11ShaderResourceView_Release(s_zcopy[st].srv);
        if (s_zcopy[st].rtv) ID3D11RenderTargetView_Release(s_zcopy[st].rtv);
        if (s_zcopy[st].tex) ID3D11Texture2D_Release(s_zcopy[st].tex);
        memset(&s_zcopy[st], 0, sizeof s_zcopy[st]);
        memset(&d, 0, sizeof d);
        d.Width = tw;
        d.Height = th;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL,
                                                &s_zcopy[st].tex))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                    (ID3D11Resource *)s_zcopy[st].tex, NULL, &s_zcopy[st].rtv))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_zcopy[st].tex, NULL,
                    &s_zcopy[st].srv))) {
            if (s_zcopy[st].rtv) ID3D11RenderTargetView_Release(s_zcopy[st].rtv);
            if (s_zcopy[st].tex) ID3D11Texture2D_Release(s_zcopy[st].tex);
            memset(&s_zcopy[st], 0, sizeof s_zcopy[st]);
            return NULL;
        }
        s_zcopy[st].w = tw;
        s_zcopy[st].h = th;
    }

    zk[0] = t->color;
    zk[1] = s_zeta[i].tw;
    zk[2] = s_zeta[i].th;
    zk[3] = 0;
    if (!buf_fill(s_zcb, zk, sizeof zk))
        return NULL;
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)tw;
    vp.Height = (float)th;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = 0;
    sc.top = 0;
    sc.right = (LONG)tw;
    sc.bottom = (LONG)th;
    /* The target first: it unbinds the depth buffer from the batch before,
     * which D3D would otherwise refuse to let the shader read. */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_zcopy[st].rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_zvs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_zps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_zcb);
    srv[0] = s_zeta[i].srv_z;
    srv[1] = s_zeta[i].srv_s;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 2, srv);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    gt_mark(GT_ZCOPY, GT_KEYS);
    /* Unbound again, so the depth buffer can be a target once more and the
     * copy can be read: D3D drops a shader view of a bound target. */
    srv[0] = srv[1] = NULL;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 2, srv);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    s_stat.zeta_reads++;
    ftdump_tex("zeta_alpha", s_zcopy[st].tex, tw, th, 1);
    ftdump_tex("zeta_rgb", s_zcopy[st].tex, tw, th, 0);
    s_ftdump_zeta = 1;
    return s_zcopy[st].srv;
}

/* A texture read from guest memory although its bytes overlap a GPU colour
 * surface or zeta buffer. This back end writes neither back to guest memory,
 * so such a read sees whatever was there before. In RECOMP_GPU=both the
 * software path has written those bytes first, which hides it. Counted
 * always; each address/format/size logged once (first 256), with the surface
 * it overlaps. Surfaces are taken as pitch x their (padded) height, zeta
 * buffers as 4 MB: generous on purpose, the log says which overlap is real. */
static void note_stale_read(int st, uint32_t bytes)
{
    static struct { uint32_t addr, fmt, wh; } seen[256];
    static int nseen;
    const Texture *t = &g_pb.texs[st];
    uint32_t a = t->offset & 0x0FFFFFFFu, b = a + bytes;
    uint32_t key = (t->width << 16) | t->height;
    int i, k;

    for (i = 0; i < GPU_SURFACES; i++) {
        uint32_t s = s_surf[i].addr & 0x0FFFFFFFu;
        if (s_surf[i].tex && a < s + s_surf[i].pitch * s_surf[i].h && s < b)
            break;
    }
    for (k = 0; i == GPU_SURFACES && k < GPU_ZETAS; k++) {
        uint32_t s = s_zeta[k].offset & 0x0FFFFFFFu;
        if (s_zeta[k].tex && a < s + (4u << 20) && s < b)
            break;
    }
    if (i == GPU_SURFACES && k == GPU_ZETAS)
        return;
    s_stat.stale_reads++;
    for (k = 0; k < nseen; k++)
        if (seen[k].addr == a && seen[k].fmt == t->color && seen[k].wh == key)
            return;
    if (nseen == 256)
        return;
    seen[nseen].addr = a;
    seen[nseen].fmt = t->color;
    seen[nseen++].wh = key;
    if (i < GPU_SURFACES)
        fprintf(stderr, "[GPU] d3d11: stale read: stage %d texture 0x%08X"
                " fmt 0x%02X %ux%u pitch %u (%u bytes) overlaps GPU surface"
                " 0x%08X pitch %u %ux%u%s at +0x%X (flip %u)%c", st, a,
                t->color, t->width, t->height, t->pitch, bytes,
                s_surf[i].addr, s_surf[i].pitch, s_surf[i].w, s_surf[i].h,
                s_surf[i].swz ? " swizzled" : "",
                a - (s_surf[i].addr & 0x0FFFFFFFu), g_pb.flips, 10);
    else
        for (k = 0; k < GPU_ZETAS; k++) {
            uint32_t s = s_zeta[k].offset & 0x0FFFFFFFu;
            if (s_zeta[k].tex && a < s + (4u << 20) && s < b) {
                fprintf(stderr, "[GPU] d3d11: stale read: stage %d texture"
                        " 0x%08X fmt 0x%02X %ux%u pitch %u (%u bytes)"
                        " overlaps zeta 0x%08X (format %u) at %+d (flip %u)%c",
                        st, a, t->color, t->width, t->height, t->pitch,
                        bytes, s_zeta[k].offset, s_zeta[k].zf,
                        (int)(a - s), g_pb.flips, 10);
                break;
            }
        }
}

/* Diagnostic for the cube-map ponytail (Textures, above): a face that starts
 * where a GPU surface does was drawn by the GPU, and guest memory, which is
 * what the faces are read from, does not have those pixels. Logged once per
 * cube address. */
static void cube_surface_check(const Texture *t, uint32_t face_stride)
{
    static uint32_t seen[64];
    static int nseen;
    uint32_t f;
    int i, k;

    for (k = 0; k < nseen; k++)
        if (seen[k] == t->offset)
            return;
    if (nseen < 64)
        seen[nseen++] = t->offset;
    for (f = 0; f < 6; f++) {
        uint32_t a = (t->offset + f * face_stride) & 0x0FFFFFFFu;
        for (i = 0; i < GPU_SURFACES; i++)
            if (s_surf[i].tex && (s_surf[i].addr & 0x0FFFFFFFu) == a) {
                s_stat.cube_drawn++;
                fprintf(stderr, "[GPU] d3d11: cube map 0x%08X fmt 0x%02X %ux%u"
                        " face %u is GPU surface slot %d: read from guest"
                        " memory, which the GPU did not write (flip %u)%c",
                        t->offset, t->color, t->width, t->height, f, i,
                        g_pb.flips, 10);
                return;
            }
    }
}

/* A shader view of stage st's texture as it is now, or NULL when it cannot
 * be read; RTT_* / TEX_VOLUME / TEX_CUBE flags in *flags. `volume`: the
 * stage samples in 3D (PROJECT3D) and its texture is a volume, so upload
 * every slice as a Texture3D; otherwise a volume is read as its slice 0, as
 * before. A cube map always comes as its six faces (TEX_CUBE). */
/* The BC format a DXT 2D texture goes up as, unchanged, or UNKNOWN (0) when
 * it is decoded instead: not DXT1/3/5, a side that is not a multiple of 4
 * (D3D11 wants whole blocks at level 0), or RECOMP_TEX_BC=0. */
static DXGI_FORMAT tex_bc_format(const Texture *t)
{
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("RECOMP_TEX_BC");
        off = e && !strcmp(e, "0");
    }
    if (off || (t->width & 3) || (t->height & 3))
        return DXGI_FORMAT_UNKNOWN;
    switch (t->color) {
    case 0x0C: return DXGI_FORMAT_BC1_UNORM;
    case 0x0E: return DXGI_FORMAT_BC2_UNORM;
    case 0x0F: return DXGI_FORMAT_BC3_UNORM;
    default:   return DXGI_FORMAT_UNKNOWN;
    }
}

/* RECOMP_TEX_HASH_DUMP: level 0 of guest texture t, decoded, as the PNG a
 * replacement for hash would replace (tex_replace.h). */
static uint32_t *guest_tex_px(const Texture *t)
{
    uint32_t *px, x, y;
    if (!pb_tex_texel(t, 0, 0, &x))
        return NULL;                    /* a format the sampler cannot read */
    px = (uint32_t *)malloc((size_t)t->width * t->height * 4);
    if (!px)
        return NULL;
    for (y = 0; y < t->height; y++)
        for (x = 0; x < t->width; x++)
            if (!pb_tex_texel(t, x, y, &px[(size_t)y * t->width + x]))
                px[(size_t)y * t->width + x] = 0xFFFFFFFFu;
    return px;
}

static void dump_guest_tex(const Texture *t, uint64_t hash)
{
    uint32_t *px = guest_tex_px(t);
    if (!px)
        return;
    tex_replace_dump(hash, px, t->width, t->height, t->color & 0xFF);
    free(px);
}

/* Layers for texture t (tex_replace_set_layers): its picture with them over
 * it, or px (a replacement, *w x *h; NULL for none) when there is none. The
 * picture under the layers is px, else t's own level 0. */
static const uint32_t *layered_px(const Texture *t, uint64_t name, const uint32_t *px,
                                  uint32_t *w, uint32_t *h)
{
    uint32_t lw, lh;
    const uint32_t *out = tex_replace_layers_over(name, NULL, 0, 0, &lw, &lh);
    if (!out) {
        uint32_t *own = px ? NULL : guest_tex_px(t);
        if (px)
            out = tex_replace_layers_over(name, px, *w, *h, &lw, &lh);
        else if (own)
            out = tex_replace_layers_over(name, own, t->width, t->height, &lw, &lh);
        free(own);
    }
    if (!out)
        return px;
    *w = lw;
    *h = lh;
    return out;
}

/* Stage st's texture t (hash, palette, lv levels in the guest) drawn as the
 * replacement px (w x h): a texture of its own size, with a full mip chain
 * when the guest's has levels or px is bigger than the guest's texture
 * (tex_replace_mips below). The cache entry keeps the guest's key, so the
 * same bytes find it again; e (the entry those bytes had, or NULL) goes. */
/* Levels for replacements bigger than the guest texture (default on;
 * RECOMP_TEX_REPLACE_MIPS=0 = level 0 only when the guest has one level, as
 * before, for A/B). A 4x font sheet drawn at about its guest size is shrunk
 * 2-4x on screen: with one level, bilinear skips texels and the letters'
 * edges come out jagged (Conker to-do 53). */
static int tex_replace_mips(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TEX_REPLACE_MIPS");
        on = !(v && v[0] == '0');
    }
    return on;
}

/* A replacement's smaller levels are averages of the picture (GenerateMips),
 * which loses two things the title's own texture does with distance:
 *
 * MIPS_FADE: a detail overlay (sand, mud, paint) whose own levels get more
 * see-through step by step, so it is gone far away. Averaged it never fades
 * and tiles over the ground. Known by the title's levels alone: each one's
 * alpha is the averaged level 0's times one factor over the whole picture
 * (its mean and its most opaque tenth fall by the same share), never rising,
 * down to 0.6 or less. Of the 853 textures with alpha and levels in Conker
 * 21 do, and none comes near the line by chance. Ours then get the factor of
 * the title's level of the same size.
 *
 * MIPS_CUT: a cut-out (alpha test, depth written) with one level: thin parts
 * of the picture (barbed wire) sink under the test in the averages. Each
 * level's alpha is raised until as much of it passes as of the full picture
 * (coverage), measured between the texels too: a line raised only just above
 * the test breaks up in the bilinear filter. Blended pictures (text, buttons, the HUD) never write depth,
 * so they stay averages. RECOMP_TEX_DISTANCE=0 = averages for all. */
enum { MIPS_PLAIN, MIPS_FADE, MIPS_CUT };
#define FADE_LEVELS 13

static uint32_t guest_alpha(const Texture *t, uint32_t x, uint32_t y)
{
    uint32_t c;
    return pb_tex_texel(t, x, y, &c) ? c >> 24 : 255u;
}

/* Mean of a, and of its most opaque tenth. */
static void alpha_means(const float *a, uint32_t n, float *mean, float *top)
{
    uint32_t hist[256] = { 0 }, i, k = n / 10 ? n / 10 : 1, left = k;
    double sum = 0.0, high = 0.0;
    for (i = 0; i < n; i++) {
        sum += a[i];
        hist[(uint32_t)(a[i] + 0.5f) & 255u]++;
    }
    for (i = 256; i-- && left;) {
        uint32_t c = hist[i] < left ? hist[i] : left;
        high += (double)c * i;
        left -= c;
    }
    *mean = (float)(sum / n);
    *top = (float)(high / k);
}

/* t's levels fade out: f[k] = level k's share of level 0's alpha. */
static int guest_fades(const Texture *t, uint32_t lv, float *f)
{
    Texture m;
    uint32_t k, last = 0, x, y, w = t->width, h = t->height;
    float *a, m0 = 0.0f, ms = 0.0f, mean, top, gm, gt;

    for (k = 1; k < lv && k < FADE_LEVELS && (w >> k) >= 4 && (h >> k) >= 4; k++)
        last = k;
    if (!last || !pb_tex_level(t, last, &m))
        return 0;
    /* Most textures leave here: the smallest level against a few texels. */
    for (y = 0; y < m.height; y++)
        for (x = 0; x < m.width; x++)
            ms += (float)guest_alpha(&m, x, y);
    ms /= (float)(m.width * m.height);
    if (ms >= 254.5f)
        return 0;
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++)
            m0 += (float)guest_alpha(t, (x * 2 + 1) * w / 64, (y * 2 + 1) * h / 64);
    m0 /= 1024.0f;
    if (m0 < 8.0f || ms > m0 * 0.7f)
        return 0;
    if (!(a = (float *)malloc((size_t)w * h * 2 * sizeof *a)))
        return 0;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            a[(size_t)y * w + x] = (float)guest_alpha(t, x, y);
    f[0] = 1.0f;
    for (k = 1; k <= last; k++) {
        float *own = a + (size_t)t->width * t->height;
        uint32_t nw = w / 2, nh = h / 2;
        for (y = 0; y < nh; y++)            /* level 0 averaged down, in place */
            for (x = 0; x < nw; x++) {
                const float *r = a + (size_t)y * 2 * w + x * 2;
                a[(size_t)y * nw + x] = (r[0] + r[1] + r[w] + r[w + 1]) * 0.25f;
            }
        w = nw;
        h = nh;
        if (!pb_tex_level(t, k, &m) || m.width != w || m.height != h)
            break;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                own[(size_t)y * w + x] = (float)guest_alpha(&m, x, y);
        alpha_means(a, w * h, &mean, &top);
        alpha_means(own, w * h, &gm, &gt);
        if (mean < 2.0f || top < 2.0f)
            break;
        f[k] = gm / mean;
        if (fabsf(f[k] - gt / top) > 0.05f || f[k] > f[k - 1] + 0.02f)
            break;
    }
    free(a);
    if (k <= last || f[last] > 0.6f)
        return 0;
    for (k = last + 1; k < FADE_LEVELS; k++)
        f[k] = f[last];
    return 1;
}

static int rep_mips_kind(const Texture *t, uint32_t lv, uint32_t shift, float *f)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TEX_DISTANCE");
        on = !(v && v[0] == '0');
    }
    if (!on)
        return MIPS_PLAIN;
    if (lv > 1)
        return guest_fades(t, lv, f) ? MIPS_FADE : MIPS_PLAIN;
    return shift && g_pb.alpha_test && (g_pb.alpha_func == 0x204 || g_pb.alpha_func == 0x206)
           && (g_pb.alpha_ref & 0xFFu) >= 32 && g_pb.depth_test && g_pb.depth_mask
           ? MIPS_CUT : MIPS_PLAIN;
}

/* The share of a (w x h) that a bilinear sampler sees pass, alpha times
 * (pass + 1) / den: four points between each four texels, wrapped. At most
 * some 60,000 texels are looked at, whole rows evenly over the picture. */
static double cut_cover(const uint32_t *a, uint32_t w, uint32_t h, uint32_t pass, uint32_t den)
{
    const uint32_t step = (w * h) / 60000u + 1, lim = pass * 16u;
    uint32_t up[256], x, y, i, rows = 0;
    size_t n = 0;

    for (i = 0; i < 256; i++) {
        up[i] = i * (pass + 1) / den;
        if (up[i] > 255u)
            up[i] = 255u;
    }
    for (y = 0; y < h; y += step, rows++) {
        const uint32_t *r = a + (size_t)y * w, *s = a + (size_t)((y + 1) % h) * w;
        uint32_t p = up[r[0] >> 24], q = up[s[0] >> 24];
        for (x = 0; x < w; x++) {
            const uint32_t x1 = x + 1 < w ? x + 1 : 0, p1 = up[r[x1] >> 24], q1 = up[s[x1] >> 24];
            if (p | q | p1 | q1)
                n += (9 * p + 3 * p1 + 3 * q + q1 > lim) + (3 * p + 9 * p1 + q + 3 * q1 > lim)
                     + (3 * p + p1 + 9 * q + 3 * q1 > lim) + (p + 3 * p1 + 3 * q + 9 * q1 > lim);
            p = p1;
            q = q1;
        }
    }
    return (double)n / (4.0 * w * rows);
}

/* Levels 1.. of px (w x h) made here and put into tex. */
static void rep_mips(ID3D11Resource *tex, const uint32_t *px, uint32_t w, uint32_t h,
                     uint32_t levels, uint32_t shift, int kind, const float *f)
{
    const uint32_t pass = (g_pb.alpha_ref & 0xFFu) - (g_pb.alpha_func == 0x206); /* alpha above it is drawn */
    const size_t most = (size_t)(w > 1 ? w / 2 : 1) * (h > 1 ? h / 2 : 1);      /* level 1's texels */
    uint32_t *a = (uint32_t *)malloc(most * 2 * sizeof *a), *out, l, x, y, c;
    const uint32_t *src = px;
    double want = 0.0;

    if (!a)
        return;
    out = a + most;
    if (kind == MIPS_CUT)
        want = cut_cover(px, w, h, pass, pass + 1);
    for (l = 1; l < levels; l++) {
        uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        uint32_t dx = w > 1, dy = h > 1 ? w : 0, num = 256, den = 256;
        size_t n = (size_t)nw * nh, i;
        for (y = 0; y < nh; y++)
            for (x = 0; x < nw; x++) {
                const uint32_t *r = src + (size_t)y * (h > 1 ? 2 : 1) * w + x * (w > 1 ? 2 : 1);
                uint32_t p[4], k, v, sa = 0;
                p[0] = r[0]; p[1] = r[dx]; p[2] = r[dy]; p[3] = r[dy + dx];
                for (k = 0; k < 4; k++)
                    sa += p[k] >> 24;
                v = (sa + 2) / 4 << 24;
                for (c = 0; c < 24; c += 8) {
                    uint32_t sc = 0;
                    /* A cut-out's colour from its visible texels: raised,
                     * its rim would show what lies under the clear ones. */
                    for (k = 0; k < 4; k++)
                        sc += ((p[k] >> c) & 255u) * (kind == MIPS_CUT ? (p[k] >> 24) * 4 + 1 : 1);
                    k = kind == MIPS_CUT ? sa * 4 + 4 : 4;
                    v |= (sc + k / 2) / k << c;
                }
                a[(size_t)y * nw + x] = v;
            }
        if (kind == MIPS_CUT) {
            uint32_t lo = 1, hi = pass + 1;     /* the least raise that keeps it */
            while (lo < hi) {
                uint32_t mid = (lo + hi + 1) / 2;
                if (cut_cover(a, nw, nh, pass, mid) >= want)
                    lo = mid;
                else
                    hi = mid - 1;
            }
            num = pass + 1;
            den = lo;
        } else {
            double g = (double)l - (double)shift / 16.0, fr;
            uint32_t k = g > 0.0 ? (uint32_t)g : 0;
            fr = g > 0.0 ? g - k : 0.0;
            if (k > FADE_LEVELS - 2) {
                k = FADE_LEVELS - 2;
                fr = 1.0;
            }
            num = (uint32_t)((f[k] + (f[k + 1] - f[k]) * fr) * 256.0 + 0.5);
        }
        for (i = 0; i < n; i++) {
            uint32_t v = ((a[i] >> 24) * num + (kind == MIPS_CUT ? 0 : den / 2)) / den;
            out[i] = (a[i] & 0xFFFFFFu) | (v > 255u ? 255u : v) << 24;
        }
        ID3D11DeviceContext_UpdateSubresource(s_ctx, tex, l, NULL, out, nw * 4, nw * nh * 4);
        src = a;                        /* the averages, not what was drawn from them */
        w = nw;
        h = nh;
    }
    free(a);
}

static ID3D11ShaderResourceView *replaced_tex(int st, const Texture *t,
                                              GpuTexture *e, uint64_t hash,
                                              uint32_t palette, uint32_t lv,
                                              const uint32_t *px, uint32_t w,
                                              uint32_t h)
{
    D3D11_TEXTURE2D_DESC d;
    uint32_t levels = 1, shift = 0;
    float fade[FADE_LEVELS];
    int kind;
    double ratio = (double)w / t->width > (double)h / t->height
                   ? (double)w / t->width : (double)h / t->height;

    if (e)
        tex_drop(e);
    e = tex_take();
    /* Bigger than the guest's: sampler_stage reads its levels shifted by
     * log2(ratio), so the guest's level 0 is ours at `shift` (3x: 1.58). */
    if (ratio > 1.0 && tex_replace_mips())
        shift = (uint32_t)(log2(ratio) * 16.0 + 0.5);
    if (lv > 1 || shift)
        while ((1u << levels) <= (w > h ? w : h))
            levels++;
    memset(&d, 0, sizeof d);
    d.Width = w;
    d.Height = h;
    d.MipLevels = levels;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE
                  | (levels > 1 ? D3D11_BIND_RENDER_TARGET : 0);
    d.MiscFlags = levels > 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL,
                                            (ID3D11Texture2D **)&e->tex))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, e->tex, NULL,
                                                        &e->srv))) {
        if (e->tex) ID3D11Resource_Release(e->tex);
        memset(e, 0, sizeof *e);
        return NULL;
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, 0, NULL, px, w * 4,
                                          w * h * 4);
    kind = levels > 1 ? rep_mips_kind(t, lv, shift, fade) : MIPS_PLAIN;
    if (kind != MIPS_PLAIN) {
        rep_mips(e->tex, px, w, h, levels, shift, kind, fade);
        fprintf(stderr, "[TEXREP] a %s at 0x%08X (%ux%u for %ux%u): its smaller sizes %s%c",
                kind == MIPS_FADE ? "texture that fades out" : "cut-out", t->offset, w, h, t->width, t->height,
                kind == MIPS_FADE ? "fade as the title's own" : "keep its thin parts", 10);
    } else if (levels > 1) {
        ID3D11DeviceContext_GenerateMips(s_ctx, e->srv);
    }
    e->addr = t->offset;
    e->fmt = t->color;
    e->w = t->width;
    e->h = t->height;
    e->pitch = tex_key_pitch(t);
    e->palette = palette;
    e->d = 1;
    e->lv = lv;
    e->replaced = levels;
    e->rep_shift = shift;
    e->hash = hash;
    e->hashed_flip = g_pb.flips;
    e->sample_ok = 0;                   /* new bytes: full hashes until calm */
    e->calm_at = tex_now();
    e->used = s_tex_tick;
    tex_link(e);
    s_stat.tex_made++;
    s_stat.tex_uploads++;
    s_tex_levels[st] = levels;
    s_tex_shift[st] = shift;
    return e->srv;
}

/* Movie upscaling (xbox_SetMovieUpscale; RECOMP_MOVIE_UPSCALE=original or 0
 * off, fsr or 1 on, the default, 2 on even frames only, for the
 * held-picture check). A movie
 * frame (batch_is_movie's textures: YUY2 / UYVY, 320 wide and up) goes up
 * as its raw 4:2:2 words, an R8G8B8A8_UINT texture with one texel per pixel
 * pair, instead of being decoded texel by texel on the CPU. postfx_movie
 * turns it into colour with interpolated chroma (across, and down the rows
 * too when its chroma comes in row pairs: movie_rows_paired), then FSR 1
 * stretches it
 * (EASU, then RCAS at RECOMP_MOVIE_SHARPEN percent, 0 = none) to the size
 * its quad covers on the surface being drawn: the texture's own size in
 * guest pixels times the surface's scale, across by the y scale when the
 * movie is squeezed to 4:3 (movie_stretch; d3d_draw's movie43). The quad
 * then samples that texture by the same coordinates: a linear texture is
 * read by coordinates normalised by its guest size (tscale), so a bigger
 * texture needs nothing else. Made once per new frame (hashed once a flip,
 * as texture_stage does) and per size: at a high frame rate the title
 * draws one movie frame over several flips. A surface no bigger than the
 * frame gets the colour pass alone. A failure falls back to the texel-by-
 * texel path for the rest of the run (said once).
 * The quad is taken to show the texture at its own size in guest pixels
 * (Conker's movies: 640x480 over the 640x480 frame). One drawn smaller
 * (Conker's multiplayer menus show movies in small screens) must not read
 * the big texture's texels sparsely (shimmer): the output gets a mip chain
 * and the stage reads it as a bigger replacement texture is read
 * (replaced_tex, s_tex_shift): trilinear down to the guest's own size.
 * ponytail: a title that stretches a smaller movie over its screen gets
 * EASU to the texture's scaled size and the quad's bilinear stretch for
 * the rest. */
#define MOVIE_SLOTS        2            /* the title's two frame surfaces */
#define MOVIE_SHARPEN_DEF  50.0f        /* percent; RECOMP_MOVIE_SHARPEN (Conker
                                         * user's pick 2026-11-27) */
static volatile LONG s_movie_up = -1;
static int s_movie_up_broken;
static float s_movie_sharp = -1.0f;
typedef struct {
    uint32_t addr, fmt, w, h, pitch;    /* the guest texture */
    uint32_t ow, oh;                    /* made at this size */
    uint32_t levels, shift;             /* mip levels; how much bigger, as
                                         * replaced_tex's (1/16 levels) */
    uint64_t hash;
    uint32_t hashed_flip, used;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
} MovieTex;
static MovieTex s_mv[MOVIE_SLOTS];
static uint32_t s_mv_tick;
static ID3D11Texture2D *s_mv_raw;       /* the raw words, w / 2 x h */
static ID3D11ShaderResourceView *s_mv_raw_srv;
static uint32_t s_mv_raw_w, s_mv_raw_h;

void xbox_SetMovieUpscale(int on)
{
    InterlockedExchange(&s_movie_up, on ? 1 : 0);
}

static int movie_upscale(void)
{
    if (s_movie_up < 0) {
        const char *e = getenv("RECOMP_MOVIE_UPSCALE");
        LONG v = !e || !*e ? 1 : *e == '2' ? 2
               : *e == '0' || !_stricmp(e, "original") || !_stricmp(e, "off")
                 ? 0 : 1;
        InterlockedCompareExchange(&s_movie_up, v, -1);
    }
    if (s_movie_up_broken)
        return 0;
    return s_movie_up == 2 ? !(g_pb.flips & 1) : (int)s_movie_up;
}

static float movie_sharpen(void)
{
    if (s_movie_sharp < 0.0f) {
        const char *e = getenv("RECOMP_MOVIE_SHARPEN");
        float f = e && *e ? strtof(e, NULL) : MOVIE_SHARPEN_DEF;
        s_movie_sharp = f < 0.0f ? 0.0f : f > 100.0f ? 100.0f : f;
    }
    return s_movie_sharp;
}

static void movie_tex_free(MovieTex *m)
{
    if (m->srv) ID3D11ShaderResourceView_Release(m->srv);
    if (m->rtv) ID3D11RenderTargetView_Release(m->rtv);
    if (m->tex) ID3D11Texture2D_Release(m->tex);
    memset(m, 0, sizeof *m);
}

/* t's raw words in s_mv_raw (made again for another size). */
static int movie_raw_put(const Texture *t, const uint8_t *src)
{
    uint32_t w = t->width / 2u;

    if (!s_mv_raw || s_mv_raw_w != w || s_mv_raw_h != t->height) {
        D3D11_TEXTURE2D_DESC d;
        if (s_mv_raw_srv) ID3D11ShaderResourceView_Release(s_mv_raw_srv);
        if (s_mv_raw) ID3D11Texture2D_Release(s_mv_raw);
        s_mv_raw = NULL;
        s_mv_raw_srv = NULL;
        memset(&d, 0, sizeof d);
        d.Width = w;
        d.Height = t->height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &s_mv_raw))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_mv_raw, NULL, &s_mv_raw_srv))) {
            if (s_mv_raw) ID3D11Texture2D_Release(s_mv_raw);
            s_mv_raw = NULL;
            return 0;
        }
        s_mv_raw_w = w;
        s_mv_raw_h = t->height;
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_mv_raw,
                                          0, NULL, src, t->pitch,
                                          t->pitch * t->height);
    return 1;
}

/* m's output texture at ow x oh for a w x h frame (made again for another
 * size): bigger than the frame, a full mip chain, read shifted by how much
 * bigger (replaced_tex's rule). */
static int movie_out_fit(MovieTex *m, uint32_t ow, uint32_t oh, uint32_t w,
                         uint32_t h)
{
    D3D11_TEXTURE2D_DESC d;
    double ratio = (double)ow / w > (double)oh / h ? (double)ow / w
                                                   : (double)oh / h;
    uint32_t levels = 1, shift = 0;

    if (m->tex && m->ow == ow && m->oh == oh)
        return 1;
    movie_tex_free(m);
    if (ratio > 1.0) {
        shift = (uint32_t)(log2(ratio) * 16.0 + 0.5);
        while ((1u << levels) <= (ow > oh ? ow : oh))
            levels++;
    }
    memset(&d, 0, sizeof d);
    d.Width = ow;
    d.Height = oh;
    d.MipLevels = levels;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = levels > 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &m->tex))
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)m->tex, NULL, &m->rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)m->tex, NULL, &m->srv))) {
        movie_tex_free(m);
        return 0;
    }
    m->ow = ow;
    m->oh = oh;
    m->levels = levels;
    m->shift = shift;
    fprintf(stderr, "[GPU] d3d11: movie upscaling: %ux%u frames to %ux%u"
            " (%u levels, sharpen %g %%)%c", w, h, ow, oh, levels,
            (double)movie_sharpen(), 10);
    return 1;
}

/* Whether frame p's chroma comes in row pairs (lines 2j and 2j+1 the same:
 * a 4:2:0 source written out as 4:2:2, as Conker's XMV decoder does),
 * from every 8th pair; postfx_movie then blends it down the rows too. A
 * frame of one flat colour passes, harmlessly (blending equal rows). */
static int movie_rows_paired(const Texture *t, const uint8_t *p)
{
    uint32_t j, x, c0 = t->color == 0x24u ? 1u : 0u;   /* YUY2: Y U Y V */

    for (j = 0; j + 1 < t->height; j += 16) {
        const uint8_t *a = p + (size_t)j * t->pitch, *b = a + t->pitch;
        for (x = c0; x < t->width * 2u; x += 2)
            if (a[x] != b[x])
                return 0;
    }
    return 1;
}

static int movie_stretch(void);
static int movie_fill(void);

/* Whether this movie batch fills its clip (a full-screen movie): its
 * vertices' screen box covers at least 90 % of the clip both ways. Only
 * such a movie is squeezed to 4:3 with bars (movie_stretch); one drawn in
 * a panel of a menu (Conker's multiplayer Mission Brief) is drawn as the
 * menu round it is, or the bars would blank the menu at both sides. The
 * vertices: the CPU's (s_rtt_verts), or for a batch on the GPU the
 * program run on the CPU for its few vertices (pb_transform_batch, once
 * per batch, as rtt_read_rect does). Not known: full, as before. The
 * first box of each kind is logged once. */
static int movie_fills_clip(void)
{
    static int said[2];
    const Nv2aVshOutput *v = s_rtt_verts;
    uint32_t i, n = s_rtt_n;
    float x0 = 3e38f, x1 = -3e38f, y0 = 3e38f, y1 = -3e38f;
    int full;

    if (!v && s_rtt_vk == 'G' && n && n <= RTT_RECT_VERTS)
        v = s_rtt_verts = pb_transform_batch();
    if (!v || !n || !g_pb.clip_w || !g_pb.clip_h)
        return 1;
    for (i = 0; i < n; i++) {
        float x = v[i].pos[0], y = v[i].pos[1];
        if (!(x == x) || !(y == y))
            continue;                   /* NaN */
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    if (x1 < x0 || y1 < y0)
        return 1;
    full = x1 - x0 >= 0.9f * (float)g_pb.clip_w
           && y1 - y0 >= 0.9f * (float)g_pb.clip_h;
    if (!said[full]++)
        fprintf(stderr, "[GPU] d3d11: a movie drawn %s: box x %.0f..%.0f y"
                " %.0f..%.0f of clip %ux%u%s%c", full ? "full screen"
                : "in part of the frame", (double)x0, (double)x1,
                (double)y0, (double)y1, g_pb.clip_w, g_pb.clip_h,
                full ? "" : " (kept with the menu round it: no 4:3 squeeze)",
                10);
    return full;
}

/* m's texture for stage st: its levels and shift for sampler_stage. */
static ID3D11ShaderResourceView *movie_bind(int st, MovieTex *m)
{
    m->used = ++s_mv_tick;
    s_tex_levels[st] = m->levels;
    s_tex_shift[st] = m->shift;
    return m->srv;
}

/* The upscaled frame for stage st's movie texture t (bytes long), or NULL:
 * not a movie, upscaling off, or a failure (texture_stage then decodes it
 * as before). */
static ID3D11ShaderResourceView *movie_stage(int st, const Texture *t,
                                             uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int si = s_rtt_target, i, paired;
    float sx, sy, xs, ys;
    uint32_t ow, oh;
    uint64_t hash;
    MovieTex *m = NULL;

    if ((t->color != 0x24u && t->color != 0x25u) || t->width < 320u
        || (t->width & 1u) || t->pitch < t->width * 2u || si < 0
        || !movie_upscale())
        return NULL;
    sx = surf_sx(si);
    sy = surf_sy(si);
    xs = sy < sx * 0.999f && !movie_stretch() && !movie_fill()
         && movie_fills_clip() ? sy : sx;
    ys = sy < sx * 0.999f && !movie_stretch() && movie_fill()
         && movie_fills_clip() ? sx : sy;   /* zoomed: as tall as it is wide */
    ow = (uint32_t)((float)t->width * xs + 0.5f);
    oh = (uint32_t)((float)t->height * ys + 0.5f);
    if (ow < t->width)
        ow = t->width;
    if (oh < t->height)
        oh = t->height;
    if (ow > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        ow = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    if (oh > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        oh = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;

    for (i = 0; i < MOVIE_SLOTS; i++)
        if (s_mv[i].srv && s_mv[i].addr == t->offset
            && s_mv[i].fmt == t->color && s_mv[i].w == t->width
            && s_mv[i].h == t->height && s_mv[i].pitch == t->pitch) {
            m = &s_mv[i];
            break;
        }
    if (m && m->hashed_flip == g_pb.flips && m->ow == ow && m->oh == oh) {
        s_stat.movie_reused++;
        return movie_bind(st, m);
    }
    hash = hash_fast(mem + t->offset, bytes, 0xCBF29CE484222325ull);
    if (m && m->hash == hash && m->ow == ow && m->oh == oh) {
        m->hashed_flip = g_pb.flips;
        s_stat.movie_reused++;
        return movie_bind(st, m);
    }
    if (!m) {                           /* an empty slot, else the older */
        m = &s_mv[0];
        for (i = 1; i < MOVIE_SLOTS; i++)
            if (!s_mv[i].srv || (m->srv && s_mv[i].used < m->used))
                m = &s_mv[i];
        movie_tex_free(m);
    }
    paired = movie_rows_paired(t, mem + t->offset);
    if (!movie_raw_put(t, mem + t->offset)
        || !movie_out_fit(m, ow, oh, t->width, t->height)
        || !postfx_movie(s_dev, s_ctx, s_mv_raw_srv,
                         (t->color == 0x25u ? POSTFX_MOVIE_UYVY : 0u)
                         | (paired ? POSTFX_MOVIE_ROW_PAIRS : 0u),
                         t->width, t->height, m->rtv, ow, oh,
                         movie_sharpen())) {
        fprintf(stderr, "[GPU] d3d11: movie upscaling failed (%ux%u to"
                " %ux%u); movies decoded as before from now on%c", t->width,
                t->height, ow, oh, 10);
        s_movie_up_broken = 1;
        movie_tex_free(m);
        return NULL;
    }
    if (m->levels > 1)
        ID3D11DeviceContext_GenerateMips(s_ctx, m->srv);
    m->addr = t->offset;
    m->fmt = t->color;
    m->w = t->width;
    m->h = t->height;
    m->pitch = t->pitch;
    m->hash = hash;
    m->hashed_flip = g_pb.flips;
    s_stat.movie_made++;
    gt_mark(GT_MOVIE, GT_KEYS);
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     movie frame 0x%08X %ux%u upscaled to"
                " %ux%u (sharpen %g %%, chroma rows %s)%c", t->offset,
                t->width, t->height, ow, oh, (double)movie_sharpen(),
                paired ? "in pairs" : "each its own", 10);
    if (paired)
        s_stat.movie_paired++;
    return movie_bind(st, m);
}

static ID3D11ShaderResourceView *texture_stage(int st, uint32_t *flags,
                                               int volume)
{
    const Texture *t = &g_pb.texs[st];
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes, x, y, palette;
    uint64_t hash;
    GpuTexture *e = NULL;
    ID3D11ShaderResourceView *rtt;
    int i, sampling, why;               /* why: index into s_tx.why */
    int lcalm = 0;                      /* calm for TEX_LONG_CALM_MS (counters) */
    uint32_t cube = t->cube ? 1u : 0u, face_stride = 0;
    uint32_t d3 = cube ? 6u : volume && t->depth > 1 ? t->depth : 1, z;
    size_t slice = (size_t)t->width * t->height;

    uint32_t lv = 1, total, sgn;
    uint32_t rep_seen = TEX_REP_UNKNOWN;
    uint64_t rep_name = 0, rep_id = 0;
    DXGI_FORMAT bc;

    *flags = 0;
    s_tex_src[st] = '-';
    s_tex_levels[st] = 1;
    s_tex_shift[st] = 0;
    s_tex_sgn[st] = 0;
    if (!t->valid || !t->offset || !t->width || !t->height
        || t->width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
        || t->height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return NULL;
    if (cube) {
        face_stride = pb_tex_face_stride(t);
        cube_surface_check(t, face_stride);
        goto guest;
    }
    rtt = texture_from_zeta(st);
    if (rtt) {
        s_tex_src[st] = 'Z';
        return rtt;
    }
    rtt = texture_from_surface(st, flags);
    if (rtt) {
        s_tex_src[st] = 'S';
        s_tex_slot[st] = s_rtt_slot;
        return rtt;
    }
guest:
    s_tex_src[st] = 'G';
    bytes = pb_tex_bytes(t);
    if (!bytes)
        return NULL;
    if (!cube && d3 == 1) {
        ID3D11ShaderResourceView *mv = movie_stage(st, t, bytes);
        if (mv) {
            s_tex_src[st] = 'M';
            return mv;
        }
    }
    if (cube)
        bytes += 5 * face_stride;       /* all six faces, mips between */
    if (!cube && d3 == 1 && t->levels > 1 && tex_size_from_format(t->color)) {
        uint32_t big = t->width > t->height ? t->width : t->height;
        while ((1u << lv) <= big && lv < t->levels)
            lv++;                       /* down to 1x1 at most */
    }
    if (s_nevicted && was_evicted(t->offset & 0x0FFFFFFFu)
        && s_stat.evicted_reads++ < 8)
        fprintf(stderr, "[GPU] d3d11: stage %d texture 0x%08X fmt 0x%02X"
                " %ux%u is a surface evicted from the table; read from"
                " guest memory (flip %u)%c", st, t->offset, t->color,
                t->width, t->height, g_pb.flips, 10);
    palette = t->color == 0x0B ? t->palette : 0;
    /* Signed channels go up as offset binary (tex_signed_mask); DXT goes up
     * as it is, so never. Part of the key: the same bytes read unsigned by
     * another stage keep their own entry. */
    sgn = tex_signed_mask(t);
    if (sgn && (d3 == 1 || cube) && tex_bc_format(t))
        sgn = 0;
    s_tex_sgn[st] = sgn;

    s_tex_tick++;
    /* A new pack list is taken up here, not only after a present: a title that switches packs for a picture it
     * draws once and then leaves on screen (a loading screen's) gets that picture from the new list. Before the
     * cache is asked: the picture may have been drawn already with the old list (a menu's button), so an entry
     * made from an older list is made again below. The rest are dropped at the present, as ever. A flag's test
     * when there is no new list. */
    if (tex_replace_reload())
        tex_relisted();
    for (i = s_tex_head[tex_bucket(t->offset)]; i; i = s_tex_next[i - 1]) {
        GpuTexture *c = &s_tex[i - 1];
        if (c->addr == t->offset && c->fmt == t->color
            && c->w == t->width && c->h == t->height && c->pitch == tex_key_pitch(t)
            && c->palette == palette && c->d == d3 && c->cube == cube
            && c->lv == lv && c->sgn == sgn) {
            e = c;
            break;
        }
    }
    if (e && e->list != s_tex_list) {
        tex_drop(e);
        e = NULL;
    }
    /* Hashed once a frame, not once a bind. A busy scene binds the same few
     * hundred textures thousands of times a frame, and hashing every byte of
     * each one each time was a quarter of the executor's time (Conker's first
     * field). ponytail: a texture the title rewrites between two binds in
     * the same frame keeps the first bind's contents until the next flip. */
    if (e && d3 > 1)
        *flags |= cube ? TEX_CUBE : TEX_VOLUME;
    if (e) {
        s_tex_levels[st] = e->replaced ? e->replaced : lv;
        s_tex_shift[st] = e->replaced ? e->rep_shift : 0;
    }
    s_tx.binds++;
    if (e && e->hashed_flip == g_pb.flips) {
        s_tx.flip_hit++;
        e->used = s_tex_tick;
        s_stat.tex_reused++;
        return e->srv;
    }
    /* Once per texture per flip, as the hash: checking every bind against
     * all GPU_SURFACES surfaces was ~9% of the executor in It's War
     * (~15,000 batches a frame, 2026-10-20). */
    if (!cube)
        note_stale_read(st, bytes);
    sampling = e && bytes >= TEX_SAMPLE_MIN && tex_sample_mode();
    why = !e ? 0 : !sampling ? 1 : 2;
    if (sampling) {
        LONGLONG now = tex_now();
        /* The same test as one && chain, read in steps for the counters:
         * calm (2: not yet), then not due for a full hash (3: due), then
         * the sample unchanged (4: it changed). */
        if (e->sample_ok && now - e->calm_at >= s_tex_qpf * TEX_CALM_MS / 1000) {
            why = 3;
            lcalm = now - e->calm_at >= s_tex_qpf * TEX_LONG_CALM_MS / 1000;
            if (now < e->full_due) {
                why = 4;
                if (tex_sample_hash(mem + t->offset, bytes,
                                    palette ? mem + palette : NULL)
                    == e->sample) {
                    int trust = 1;
                    if (s_tex_sample == 2) { /* check mode: same full hash? */
                        uint64_t full = hash_fast(mem + t->offset, bytes,
                                                  0xCBF29CE484222325ull);
                        if (palette)
                            full = hash_fast(mem + palette, 256 * 4, full);
                        s_tx.check_n++;
                        s_tx.check_bytes += bytes + (palette ? 256 * 4 : 0);
                        if (full != e->hash) {
                            s_tex_missed++;
                            trust = 0;
                            why = 5;
                            s_tx.missed_long += lcalm;
                        }
                    }
                    if (trust) {
                        s_tex_sampled++;
                        e->hashed_flip = g_pb.flips;
                        e->used = s_tex_tick;
                        s_stat.tex_reused++;
                        return e->srv;
                    }
                }
            }
        }
        s_tex_full++;
    }
    hash = hash_fast(mem + t->offset, bytes, 0xCBF29CE484222325ull);
    if (palette)
        hash = hash_fast(mem + palette, 256 * 4, hash);
    s_tx.full_n++;
    s_tx.full_bytes += bytes + (palette ? 256 * 4 : 0);
    s_tx.why[why]++;
    if (why == 3)
        s_tx.due_long += lcalm;
    if (e) {
        if (e->hash == hash)
            s_tx.full_same++;
        else
            s_tx.full_changed++;
    }
    if (e && e->hash == hash) {
        if (sampling) {
            /* The next full hash 17-33 ms on, spread by address; for a
             * texture unchanged for TEX_LONG_CALM_MS, 83-100 ms on
             * (RECOMP_TEX_LONG_CALM, executor cheaper wins step 4: user
             * 2026-11-22, a CPU-written texture that changes only between
             * the sampled lines shows stale for up to 100 ms, not 33). */
            LONGLONG now = tex_now();
            LONGLONG spread = s_tex_qpf / 60
                            * ((e->addr * 2654435761u) >> 24) / 256;
            if (tex_long_calm() && now - e->calm_at
                    >= s_tex_qpf * TEX_LONG_CALM_MS / 1000)
                e->full_due = now + s_tex_qpf * TEX_LONG_FULL_MS / 1000
                            - spread;
            else
                e->full_due = now + s_tex_qpf / 60 + spread;
            e->sample = tex_sample_hash(mem + t->offset, bytes,
                                        palette ? mem + palette : NULL);
            e->sample_ok = 1;
        }
        e->hashed_flip = g_pb.flips;
        e->used = s_tex_tick;
        s_stat.tex_reused++;
        return e->srv;
    }

    /* New or changed: a replacement PNG for these bytes goes up instead. */
    if (d3 != 1 || cube || sgn) {
        rep_seen = TEX_REP_NEVER;
    } else if (tex_replace_active()) {
        uint32_t rw, rh;
        const uint32_t *px;
        uint64_t name = hash_bytes(mem + t->offset, bytes,
                                   0xCBF29CE484222325ull);
        if (palette)
            name = hash_bytes(mem + palette, 256 * 4, name);
        if (tex_replace_dumping() && tex_replace_dump_new(name))
            dump_guest_tex(t, name);
        rep_seen = TEX_REP_LOOKED;
        rep_name = name;
        rep_id = tex_replace_id(name);
        px = tex_replace_find(name, &rw, &rh);
        if (tex_replace_layered(name))
            px = layered_px(t, name, px, &rw, &rh);
        if (px) {
            ID3D11ShaderResourceView *v = replaced_tex(st, t, e, hash, palette, lv, px, rw, rh);
            GpuTexture *m = v ? &s_tex[s_tex_head[tex_bucket(t->offset)] - 1] : NULL;
            if (m) {                    /* the one just linked: the bucket's first */
                m->rep_seen = rep_seen;
                m->rep_name = rep_name;
                m->rep_id = rep_id;
            }
            return v;
        }
    }
    if (e && e->replaced) {
        tex_drop(e);                    /* its texture is the PNG's size */
        e = NULL;
    }

    /* New or changed. DXT goes up as it is (tex_bc_format): only check
     * which levels are there. */
    bc = d3 > 1 && !cube ? DXGI_FORMAT_UNKNOWN : tex_bc_format(t);
    if (bc) {
        Texture m;
        for (z = 1; z < lv; z++)
            if (!pb_tex_level(t, z, &m)) {
                lv = z;
                break;
            }
        goto make;
    }
    /* Otherwise decode level 0. A format the sampler cannot read
     * comes out NULL, as the software sampler's fallback. */
    total = (uint32_t)(slice * d3);
    for (z = 1; z < lv; z++) {
        uint32_t w = t->width >> z, h = t->height >> z;
        total += (w ? w : 1) * (h ? h : 1);
    }
    if (total > s_texels_cap) {
        free(s_texels);
        s_texels_cap = total;
        s_texels = (uint32_t *)malloc(s_texels_cap * 4);
        if (!s_texels) {
            s_texels_cap = 0;
            return NULL;
        }
    }
    if (!pb_tex_texel(t, 0, 0, &s_texels[0])) {
        /* Once per format: which one the sampler is missing (it draws as
         * white, so a missing grime/detail layer just looks clean). */
        static uint32_t seen[8];
        uint32_t f = t->color & 0xFF;
        if (!(seen[f >> 5] & (1u << (f & 31)))) {
            seen[f >> 5] |= 1u << (f & 31);
            fprintf(stderr, "[GPU] d3d11: texture format 0x%02X unreadable (first: stage %d,"
                    " %ux%u depth %u, at 0x%08X, pitch %u, flip %u)%c", f, st, t->width,
                    t->height, t->depth, t->offset, t->pitch, g_pb.flips, 10);
        }
        s_stat.tex_unreadable++;
        return NULL;
    }
    for (z = 0; z < d3; z++)
        for (y = 0; y < t->height; y++)
            for (x = 0; x < t->width; x++) {
                uint32_t *o = &s_texels[z * slice + (size_t)y * t->width + x];
                if (!(cube ? pb_tex_face_texel(t, z, x, y, o)
                           : pb_tex_texel3(t, x, y, z, o)))
                    *o = 0xFFFFFFFFu;
            }
    {
        uint32_t *o = s_texels + slice, l;
        for (l = 1; l < lv; l++) {
            Texture m;
            if (!pb_tex_level(t, l, &m)) {
                lv = l;                 /* not there after all: stop here */
                break;
            }
            for (y = 0; y < m.height; y++)
                for (x = 0; x < m.width; x++, o++)
                    if (!pb_tex_texel(&m, x, y, o))
                        *o = 0xFFFFFFFFu;
        }
    }
    if (sgn) {
        uint32_t xm = tex_signed_xor(sgn), n;
        for (n = 0; n < total; n++)
            s_texels[n] ^= xm;
    }

make:
    if (!e) {
        D3D11_TEXTURE2D_DESC d;
        D3D11_TEXTURE3D_DESC d3d;
        HRESULT hr;
        e = tex_take();
        if (d3 > 1 && !cube) {
            memset(&d3d, 0, sizeof d3d);
            d3d.Width = t->width;
            d3d.Height = t->height;
            d3d.Depth = d3;
            d3d.MipLevels = 1;
            d3d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d3d.Usage = D3D11_USAGE_DEFAULT;
            d3d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = ID3D11Device_CreateTexture3D(s_dev, &d3d, NULL,
                                              (ID3D11Texture3D **)&e->tex);
        } else {
            memset(&d, 0, sizeof d);
            d.Width = t->width;
            d.Height = t->height;
            d.MipLevels = lv;
            d.ArraySize = d3;           /* 6 for a cube: a Texture2DArray view */
            d.Format = bc ? bc : DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = ID3D11Device_CreateTexture2D(s_dev, &d, NULL,
                                              (ID3D11Texture2D **)&e->tex);
        }
        if (FAILED(hr)
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    e->tex, NULL, &e->srv))) {
            if (e->tex) ID3D11Resource_Release(e->tex);
            memset(e, 0, sizeof *e);
            return NULL;
        }
        e->addr = t->offset;
        e->fmt = t->color;
        e->w = t->width;
        e->h = t->height;
        e->pitch = tex_key_pitch(t);
        e->palette = palette;
        e->d = d3;
        e->cube = cube;
        e->lv = lv;
        e->sgn = sgn;
        if (d3 > 1)
            *flags |= cube ? TEX_CUBE : TEX_VOLUME;
        tex_link(e);
        s_stat.tex_made++;
    }
    if (cube && bc) {
        /* Each face's level 0, face_stride apart. */
        uint32_t row = ((t->width + 3) / 4) * d3d8_format_dxt_block_bytes(t->color);
        for (z = 0; z < 6; z++)
            ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, z, NULL,
                                                  mem + t->offset + z * face_stride,
                                                  row,
                                                  row * ((t->height + 3) / 4));
        s_stat.tex_bc++;
    } else if (cube)
        for (z = 0; z < 6; z++)
            ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, z, NULL,
                                                  s_texels + z * slice,
                                                  t->width * 4,
                                                  (UINT)(slice * 4));
    else if (bc) {
        /* Straight from guest memory: the levels' blocks in BC order. */
        uint32_t l, bb = d3d8_format_dxt_block_bytes(t->color);
        for (l = 0; l < e->lv && l < lv; l++) {
            Texture m;
            uint32_t row;
            if (!pb_tex_level(t, l, &m))
                break;
            row = ((m.width + 3) / 4) * bb;
            ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, l, NULL,
                                                  mem + m.offset, row,
                                                  row * ((m.height + 3) / 4));
        }
        s_stat.tex_bc++;
    } else {
        const uint32_t *src = s_texels;
        uint32_t l, w = t->width, h = t->height;
        for (l = 0; l < e->lv && l < lv; l++) {
            ID3D11DeviceContext_UpdateSubresource(s_ctx, e->tex, l, NULL, src,
                                                  w * 4, (UINT)(w * h * 4));
            src += l ? (size_t)w * h : slice * d3;
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
    }
    e->hash = hash;
    e->rep_seen = rep_seen;
    e->rep_name = rep_name;
    e->rep_id = rep_id;
    e->hashed_flip = g_pb.flips;
    e->sample_ok = 0;                   /* new bytes: full hashes until calm */
    e->calm_at = tex_now();
    e->used = s_tex_tick;
    s_stat.tex_uploads++;
    s_tx.upload_bytes += bytes;
    s_tex_levels[st] = e->lv;
    s_tex_shift[st] = 0;
    return e->srv;
}

/* Sampler states: point or bilinear, wrap, clamp or border per axis, and
 * the stage's mip settings, as xemu reads them (texture.c):
 *  - FILTER bits 16-23, the minification filter: 1/2/7 read level 0 only,
 *    3/4 the nearest level, 5/6 a blend of the two nearest;
 *  - FILTER bits 0-12, the LOD bias, signed with 8 fraction bits;
 *  - CONTROL0 MIN/MAX_LOD_CLAMP (bits 18-29 / 6-17, 4.8 fixed point): the
 *    first and last level used, whole levels (xemu: >> 8).
 * Point or bilinear within a level follows the software path (rc_texel):
 * bilinear only in the combiner path, when the title asks for a tent.
 *
 * Border mode (address 4 with FORMAT's border-from-colour bit), as the
 * software sampler does it: outside the image the texture reads the border
 * colour. Conker projects its room light maps with a white border, so a
 * character outside the map is fully lit; clamped, it took the map's edge
 * texels and came out darker.
 *
 * Few distinct states exist, so they are cached by their description in a
 * short list, searched from the front. */
/* Texture filtering, the player's choice (settings.ini texture_filter, the
 * F2 menu; RECOMP_TEX_FILTER): 0 off = level 0 only, as before mip levels
 * (sharpest, shimmers in the distance); 1 original = the title's own mip
 * settings, as on the Xbox; 2/4/8/16 = original plus anisotropic filtering
 * of that degree, where the title blends inside a level and has levels
 * (sharp at a grazing angle without the shimmer). Read from the environment
 * once, then changed only by xbox_SetTextureFilter (no getenv per draw);
 * the sampler cache keys on it, so a change applies from the next draw. */
static volatile LONG s_tex_filter = -1;

static LONG tex_filter_parse(const char *v)
{
    if (!v || !*v || !_stricmp(v, "original"))
        return 1;
    if (!_stricmp(v, "off"))
        return 0;
    if (!_stricmp(v, "aniso2"))  return 2;
    if (!_stricmp(v, "aniso4"))  return 4;
    if (!_stricmp(v, "aniso8"))  return 8;
    if (!_stricmp(v, "aniso16")) return 16;
    fprintf(stderr, "[GPU] d3d11: RECOMP_TEX_FILTER=%s not known (off, original,"
            " aniso2/4/8/16); original%c", v, 10);
    return 1;
}

static int tex_filter(void)
{
    if (s_tex_filter < 0)
        InterlockedCompareExchange(&s_tex_filter,
                tex_filter_parse(getenv("RECOMP_TEX_FILTER")), -1);
    return (int)s_tex_filter;
}

/* For a settings menu: 0, 1, 2, 4, 8 or 16 as above. 1 on success. */
int xbox_SetTextureFilter(int mode)
{
    if (mode != 0 && mode != 1 && mode != 2 && mode != 4 && mode != 8
        && mode != 16)
        return 0;
    InterlockedExchange(&s_tex_filter, mode);
    if (mode > 1)
        fprintf(stderr, "[GPU] d3d11: texture filtering anisotropic x%d%c",
                mode, 10);
    else
        fprintf(stderr, "[GPU] d3d11: texture filtering %s%c",
                mode ? "original" : "off", 10);
    return 1;
}

typedef struct {
    uint32_t key;                       /* lin, address modes, mip mode,
                                         * anisotropy */
    uint32_t bias;                      /* FILTER bits 0-12 */
    uint32_t lods;                      /* min level | max level << 8 */
    uint32_t color;                     /* border colour, when bordered */
    ID3D11SamplerState *s;
} SampEntry;
#define SAMP_CACHE 64
static SampEntry s_samp[SAMP_CACHE];
static int s_nsamp;

/* A title's baked light maps (xbox_SetLightmaps): low-resolution pictures
 * of the light stretched over a whole level. fn(addr, format, w, h, clock,
 * prev, share) is asked for each 2D or volume texture a combiner stage
 * reads from guest memory (addr: the stage's offset as programmed, format
 * the NV097 colour code, w x h level 0) and answers bits (LIGHTMAP_*):
 *   1  it is a light map: xbox_SetLightmapDepth applies to it;
 *   2  read it smoothly, where the title reads it with bilinear
 *      magnification: as a cubic B-spline over the 4 x 4 texels round the
 *      point (four bilinear reads, shader bspline) instead of one bilinear
 *      read, which shows the texel grid as steps along every shadow edge
 *      (Conker's fence shadows, to-do 106). A little softer than bilinear,
 *      no steps or overshoot;
 *   4  it is the characters' light map: white where the key light reaches a
 *      character, so its neutral value is 1, and the ambient goes with it.
 * clock: the title's clock (-1: not known); *prev, *share: another picture
 * of the same light map to mix in and its share (0..1), left alone for
 * none. Runs on the executor thread, per draw and stage; NULL (default):
 * no light maps, every stage as the title reads it. RECOMP_TEX_SMOOTH=2:
 * on even frames only, for the held-picture check (as RECOMP_DRAW_MERGE=2:
 * photo mode's held picture, RECOMP_FB_DUMP, neighbours differ only by
 * this). */
enum { LIGHTMAP_IS = 1, LIGHTMAP_SMOOTH = 2, LIGHTMAP_CHARACTERS = 4 };
typedef int (*xbox_LightmapFn)(uint32_t addr, uint32_t format, uint32_t w,
                               uint32_t h, float clock, uint32_t *prev,
                               float *share);
static volatile xbox_LightmapFn s_lightmap_fn;
static int s_smooth_alt = -1;
static float s_title_clock = -1.0f;     /* seconds; -1 = not known
                                         * (NV_HOST_FX_CLOCK) */

void xbox_SetLightmaps(xbox_LightmapFn fn)
{
    s_lightmap_fn = fn;
}

/* How deep the light maps' shade is drawn: an exponent on the part below
 * the neutral value (shader lm_curve). 1 (default) = as it is, nothing is
 * worked out; 2 = a half shade becomes a quarter, 0.5 the other way. */
static volatile float s_lightmap_depth = 1.0f;

void xbox_SetLightmapDepth(float depth)
{
    if (!(depth >= 0.25f && depth <= 4.0f))
        depth = 1.0f;
    s_lightmap_depth = depth;
}

/* Movies in 4:3 (xbox_SetMovieStretch). A full-motion video frame is a
 * YUY2 / UYVY texture (format 0x24 / 0x25) the title's decoder fills and
 * draws over the screen; nothing else a title draws uses those formats at a
 * movie's size (320 wide and up). On a surface scaled wider than tall (a
 * wide window: x scale above the y scale), its batch is drawn squeezed to
 * the guest frame's own shape round the clip's middle, and the clip's two
 * side strips are cleared to black first; only a movie that fills the clip
 * (movie_fills_clip): one in a menu's panel is drawn as the menu round it
 * is (the bars would blank the menu). 1 = stretched to the window as
 * the surface is (the old look); RECOMP_STRETCH_FMV=1 the same from the
 * start. Executor thread; a change applies at the next movie batch. */
static volatile int s_movie_stretch = -1;

void xbox_SetMovieStretch(int on)
{
    s_movie_stretch = on != 0;
}

static int movie_stretch(void)
{
    if (s_movie_stretch < 0) {
        const char *e = getenv("RECOMP_STRETCH_FMV");
        s_movie_stretch = e && *e == '1';
    }
    return s_movie_stretch;
}

/* A movie that fills the clip zoomed instead of squeezed (xbox_SetMovieFill):
 * scaled up to the window's width about the clip's middle, keeping its shape,
 * its top and bottom cut by the scissor; no bars. For a screen the title builds
 * on a movie (a menu's or a results screen's moving backdrop), where bars at the
 * sides would show while everything over it fills the window. The title sets it
 * while such a screen is up; "Stretch FMV" (xbox_SetMovieStretch) wins.
 * Executor thread reads it; a change applies at the next movie batch. */
static volatile int s_movie_fill;

void xbox_SetMovieFill(int on)
{
    s_movie_fill = on != 0;
}

static int movie_fill(void)
{
    return s_movie_fill;
}

/* NV_HOST_FX_LAYOUT (nv2a_pb_state.h): while on, draws on a surface drawn
 * wider than the guest's shape are squeezed back to it round the anchor
 * (d3d_draw). Off again at every present, so a lost "off" never reaches the
 * next frame. */
static int s_layout_on, s_layout_abs, s_layout_box;

/* NV_HOST_FX_TINT: on, the wanted colour and the title's (cbuffer Tint, b8,
 * made and written when a draw wants it). */
static int s_tint_on, s_tint_new;
static float s_tint[8];
static ID3D11Buffer *s_tint_cb;

static int tint_bind(void)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (!s_tint_cb) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof s_tint;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_tint_cb))) {
            s_tint_cb = NULL;
            return 0;
        }
        s_tint_new = 1;
    }
    if (s_tint_new) {
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_tint_cb,
                                           0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return 0;
        memcpy(m.pData, s_tint, sizeof s_tint);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_tint_cb, 0);
        s_tint_new = 0;
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 8, 1, &s_tint_cb);
    return 1;
}
static float s_layout_x;               /* share of the clip, or a guest x */

/* Whether this batch samples a movie frame: a bound stage with a YUY2 /
 * UYVY texture at least 320 wide. */
static int batch_is_movie(uint32_t bound)
{
    int st;

    for (st = 0; st < 4; st++) {
        const Texture *t = &g_pb.texs[st];
        if ((bound >> st) & 1u && (t->color == 0x24u || t->color == 0x25u)
            && t->width >= 320u)
            return 1;
    }
    return 0;
}

/* NV_HOST_FX_WATER_COPY / _PASS (nv2a_pb_state.h): the title's water bends
 * a copy of the frame it took before drawing the water. At its copy the
 * back end makes its own of the view's rectangle -- the part the title's
 * copy holds: its water maps the view's screen spots 0..1 onto it -- in
 * one pass (water_take, s_hlsl_wshrink): the colour (the bed, sharp: the
 * title's is a small blurred one) and, from the depth buffer, the distance
 * in front of the camera (a water batch draws with that buffer bound for
 * its depth test, and D3D11 reads a bound depth buffer as nothing). At
 * full size or half (NV_HOST_WATER_HALF: a quarter of the pixels written
 * and read again), and only the view, not the whole surface (Conker's
 * frame is 640 of its 1024-wide surface). Inside the water window that
 * follows it tells water batches by the copy texture they read; clear
 * water draws with better water's shader (s_hlsl_water) on the two.
 * Taken again at every copy mark; forgotten at the present. */
typedef struct {
    ID3D11Texture2D *tex, *ztex;        /* colour and distance twins */
    ID3D11RenderTargetView *rtv, *zrtv;
    ID3D11ShaderResourceView *srv, *zsrv;
    DXGI_FORMAT fmt;                    /* the colour twin's */
    uint32_t tw, th;                    /* the twins' size */
    ID3D11Buffer *cb;                   /* cbuffer W (s_hlsl_water) */
    ID3D11Buffer *scb;                  /* cbuffer WS (s_hlsl_wshrink) */
    ID3D11VertexShader *svs;            /* the copy pass's */
    ID3D11PixelShader *sps;
    int setup_tried;
    uint32_t p[NV_HOST_PARAMS];         /* the last copy mark's */
    uint32_t copy_addr;                 /* p0: the title's copy texture */
    uint32_t surf_addr;                 /* the colour surface copied */
    int valid;                          /* copied this frame */
    int pending;                        /* a copy mark held (pend_*) */
    int pend_si, pend_zi;
    uint32_t pend_addr;                 /* s_surf[pend_si].addr then */
    uint32_t pend_clip[4];              /* g_pb.clip_* then */
    int open;                           /* inside the water window */
    uint32_t pass_batches;              /* water batches in this window */
    uint32_t presents;                  /* counted at each present */
    uint32_t seen_at;                   /* presents at the last water batch */
} WaterState;
static WaterState s_water;
static ID3D11PixelShader *s_wmask_ps[4];   /* by kind; [0] unused */
static int s_wmask_tried;
/* Presents without a water batch after which a copy mark is held until a
 * water batch needs it (d3d_host_water_copy). */
#define WATER_IDLE 120u
/* cbuffer W's floats (s_hlsl_water): wr wc wk wt wu, then wf (fluids), wq
 * and wv (light ripples). */
#define WATER_CB_FLOATS 32u
#define WATER_CB_CAUS   24u
/* The view from under water (wu.w): the eye counts as below the surface
 * only when more than this many world units below it (and the pixel's spot
 * as many above the eye), so the eye at the surface's height keeps one look. */
#define WATER_UNDER_MARGIN 1.0f

static float host_float(uint32_t bits);

/* The copy pass's shaders and the two constant buffers, once. */
static int water_setup(void)
{
    D3D11_BUFFER_DESC bd;
    ID3DBlob *vs, *ps;

    if (s_water.setup_tried)
        return s_water.sps != NULL;
    s_water.setup_tried = 1;
    vs = compile_src(s_hlsl_wshrink, "hfx_vs", "vs_4_0", 1, NULL);
    ps = compile_src(s_hlsl_wshrink, "ws_ps", "ps_4_0", 1, NULL);
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = 64;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (!vs || !ps
        || FAILED(ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs),
                NULL, &s_water.svs))
        || FAILED(ID3D11Device_CreatePixelShader(s_dev,
                ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps),
                NULL, &s_water.sps))
        || FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_water.scb))
        || (bd.ByteWidth = WATER_CB_FLOATS * 4u,
            FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_water.cb)))) {
        if (s_water.sps)
            ID3D11PixelShader_Release(s_water.sps);
        s_water.sps = NULL;
    }
    if (vs)
        ID3D10Blob_Release(vs);
    if (ps)
        ID3D10Blob_Release(ps);
    fprintf(stderr, "[GPU] d3d11: better water's copy pass %s%c",
            s_water.sps ? "ready" : "failed (water drawn as the title's)", 10);
    return s_water.sps != NULL;
}

/* One twin: a w x h texture of format fmt, drawn into and read. */
static int water_twin(ID3D11Texture2D **tex, ID3D11RenderTargetView **rtv,
                      ID3D11ShaderResourceView **srv, DXGI_FORMAT fmt,
                      uint32_t w, uint32_t h)
{
    D3D11_TEXTURE2D_DESC td;

    if (*rtv) ID3D11RenderTargetView_Release(*rtv);
    if (*srv) ID3D11ShaderResourceView_Release(*srv);
    if (*tex) ID3D11Texture2D_Release(*tex);
    *rtv = NULL;
    *srv = NULL;
    *tex = NULL;
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, tex))) {
        *tex = NULL;
        return 0;
    }
    if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
            (ID3D11Resource *)*tex, NULL, rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
            (ID3D11Resource *)*tex, NULL, srv))) {
        if (*rtv) ID3D11RenderTargetView_Release(*rtv);
        ID3D11Texture2D_Release(*tex);
        *rtv = NULL;
        *srv = NULL;
        *tex = NULL;
        return 0;
    }
    return 1;
}

/* The water copy taken (s_hlsl_wshrink): the rectangle clip (guest pixels:
 * x, y, w, h) of colour surface si and depth buffer zi into the twins, and
 * cbuffer W filled for the water batches (late: at the window's first
 * water batch, the mark held). Leaves no target or view bound; every batch
 * sets the rest of the state it uses. */
static void water_take(int si, int zi, const uint32_t clip[4], int late)
{
    static uint32_t said_addr, said_n;
    static ID3D11ShaderResourceView *const none[2] = { NULL, NULL };
    const float zn = host_float(s_water.p[2]), zf = host_float(s_water.p[3]);
    const float m00 = host_float(s_water.p[4]), m11 = host_float(s_water.p[5]);
    float x0, y0, w, h, scale, sk[8], wk[WATER_CB_FLOATS], len, least;
    float fd, fl;
    uint32_t tw, th;
    D3D11_TEXTURE2D_DESC sd;
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    ID3D11RenderTargetView *rtv[2];
    ID3D11ShaderResourceView *srv[2];

    x0 = (float)to_host(clip[0], surf_sx(si));
    y0 = (float)to_host(clip[1], surf_sy(si));
    w = (float)to_host(clip[0] + clip[2], surf_sx(si)) - x0;
    h = (float)to_host(clip[1] + clip[3], surf_sy(si)) - y0;
    scale = (s_water.p[1] & NV_HOST_WATER_HALF) ? 0.5f : 1.0f;
    tw = (uint32_t)ceilf(w * scale);
    th = (uint32_t)ceilf(h * scale);
    ID3D11Texture2D_GetDesc(s_surf[si].tex, &sd);
    if (w < 16.0f || h < 16.0f || zn <= 0.0f || zf <= zn || m00 == 0.0f
        || m11 == 0.0f || !s_bsamp || !water_setup()
        || (!s_surf[si].srv
            && FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_surf[si].tex, NULL, &s_surf[si].srv)))) {
        s_stat.water_skipped++;
        return;
    }
    if (tw != s_water.tw || th != s_water.th || sd.Format != s_water.fmt
        || !s_water.tex || !s_water.ztex) {
        if (!water_twin(&s_water.tex, &s_water.rtv, &s_water.srv, sd.Format,
                        tw, th)
            || !water_twin(&s_water.ztex, &s_water.zrtv, &s_water.zsrv,
                           DXGI_FORMAT_R32_FLOAT, tw, th)) {
            s_water.tw = s_water.th = 0;
            s_stat.water_skipped++;
            return;
        }
        s_water.tw = tw;
        s_water.th = th;
        s_water.fmt = sd.Format;
    }

    sk[0] = x0; sk[1] = y0; sk[2] = 1.0f / scale; sk[3] = 0.0f;
    sk[4] = 1.0f / (float)sd.Width; sk[5] = 1.0f / (float)sd.Height;
    sk[6] = zn; sk[7] = zf;
    if (!buf_fill(s_water.scb, sk, sizeof sk)) {
        s_stat.water_skipped++;
        return;
    }
    rtv[0] = s_water.rtv;
    rtv[1] = s_water.zrtv;
    srv[0] = s_surf[si].srv;
    srv[1] = s_zeta[zi].srv_z;
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)tw;
    vp.Height = (float)th;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = 0;
    sc.top = 0;
    sc.right = (LONG)tw;
    sc.bottom = (LONG)th;
    /* The targets first: the surface and its depth buffer leave the output
     * stage before they are read. */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 2, rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_water.svs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_water.sps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 2, 1, &s_water.scb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_bsamp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    /* A traced frame with RECOMP_FTRACE_DUMP: the copy and the frame it
     * came from, side by side with the title's copy's dump. */
    ftdump_tex("water_copy", s_water.tex, tw, th, 0);
    ftdump_tex("water_frame", s_surf[si].tex, (uint32_t)(x0 + w),
               (uint32_t)(y0 + h), 0);

    /* cbuffer W: the rectangle, the camera, the tuning, the twins. */
    len = host_float(s_water.p[7]);
    least = host_float(s_water.p[8]);
    if (!(len > 0.0f))
        len = 250.0f;
    least = least > 0.0f ? (least < 1.0f ? least : 1.0f) : 0.0f;
    wk[0] = x0; wk[1] = y0; wk[2] = w; wk[3] = h;
    wk[4] = zn; wk[5] = zf;
    wk[6] = 1.0f / fabsf(m00); wk[7] = 1.0f / fabsf(m11);
    wk[8] = 1.0f / len; wk[9] = least;
    wk[10] = 0.8f * zf; wk[11] = 0.95f * zf;
    wk[12] = (float)tw; wk[13] = (float)th; wk[14] = scale;
    wk[15] = (float)(s_water.p[9] & 3u);
    /* The world's up in camera space (p16-p18; all 0: not known, no guard)
     * and the margin: where the eye is below the surface the title's look is
     * kept (ps_water's w_below). */
    wk[16] = host_float(s_water.p[16]);
    wk[17] = host_float(s_water.p[17]);
    wk[18] = host_float(s_water.p[18]);
    if (!(wk[16] == wk[16]) || !(wk[17] == wk[17]) || !(wk[18] == wk[18]))
        wk[16] = wk[17] = wk[18] = 0.0f;
    wk[19] = WATER_UNDER_MARGIN;
    /* Coloured fluids (p10 depth, p11 least; water_word draws none while
     * p10 is 0). */
    fd = host_float(s_water.p[10]);
    fl = host_float(s_water.p[11]);
    wk[20] = fd > 0.0f ? 1.0f / fd : 0.0f;
    wk[21] = fl > 0.0f ? (fl < 1.0f ? fl : 1.0f) : 0.0f;
    wk[22] = wk[23] = 0.0f;
    /* Light ripples on the bed (p19-p22; water_caus). */
    memset(wk + WATER_CB_CAUS, 0, CAUSTICS_FLOATS * sizeof wk[0]);
    if (host_float(s_water.p[19]) > 0.0f && caustics_setup(s_dev)) {
        caustics_values(host_float(s_water.p[6]), host_float(s_water.p[19]),
                        host_float(s_water.p[20]), host_float(s_water.p[21]),
                        wk + WATER_CB_CAUS);
        wk[WATER_CB_CAUS + 3u] = (s_water.p[22] & 1u) ? 1.0f : 0.0f;
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_water.cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        s_stat.water_skipped++;
        return;
    }
    memcpy(map.pData, wk, sizeof wk);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_water.cb, 0);

    s_water.surf_addr = s_surf[si].addr;
    s_water.valid = 1;
    s_stat.water_copies++;
    if (late)
        s_stat.water_late++;
    gt_mark(GT_WATER, GT_KEYS);
    if (s_water.copy_addr != said_addr && said_n < 40) {
        said_addr = s_water.copy_addr;
        said_n++;
        fprintf(stderr, "[GPU] d3d11: water: the title's copy texture is %08X;"
                " surface %08X, the view %.0f,%.0f %.0fx%.0f kept at %ux%u"
                " (flags %u, kind %u, depth scale %g, least %g; fluids depth"
                " %g, least %g)%c",
                s_water.copy_addr, s_surf[si].addr, (double)x0, (double)y0,
                (double)w, (double)h, tw, th, s_water.p[1], s_water.p[15],
                (double)len, (double)least, (double)fd, (double)fl, 10);
    }
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host water copy%s on %08X: the view"
                " %.0f,%.0f %.0fx%.0f kept at %ux%u, for the title's copy %08X,"
                " flags %u%c", late ? " (held, taken now)" : "",
                s_surf[si].addr, (double)x0, (double)y0, (double)w, (double)h,
                tw, th, s_water.copy_addr, s_water.p[1], 10);
}

/* A water batch inside the window: water is in view (copies are taken at
 * the mark again), and a held copy is taken now. */
static void water_seen(void)
{
    s_water.seen_at = s_water.presents ? s_water.presents : 1u;
    if (s_water.pending) {
        s_water.pending = 0;
        if (s_surf[s_water.pend_si].addr == s_water.pend_addr)
            water_take(s_water.pend_si, s_water.pend_zi, s_water.pend_clip, 1);
        else
            s_stat.water_skipped++;
    }
}

/* Texture shader modes (NV097_SET_SHADER_STAGE_PROGRAM) that read a
 * stage's texture at coordinates bent by an earlier stage. */
#define TSM_2D       1u
#define TSM_BUMP     6u
#define TSM_BUMP_LUM 7u
#define TSM_DOT_ST   9u

/* Clear water or a coloured fluid drawn by better water's shader
 * (s_hlsl_water) for this batch: its K_WATER word (WATER_W_*), or 0 (drawn
 * as the title's: no copy this frame, not asked for, a copy stage the
 * shader does not take). cs: the stage that reads the title's copy.
 * Clear water reads it through bump-env; a fluid (only while p10 asks for
 * fluids) through bump-env or DOT_ST (the slime). */
static uint32_t water_word(uint32_t kind, int cs, uint32_t prog)
{
    uint32_t m = cs > 0 && cs < 4 ? (prog >> (cs * 5)) & 31u : 0u;

    if (!s_water.valid || !(s_water.p[1] & NV_HOST_WATER_CLEAR)
        || (s_water.p[1] & NV_HOST_WATER_MASK) || !s_water.srv
        || !s_water.zsrv || !s_water.cb)
        return 0;
    if (kind == NV_HOST_WATER_KIND_CLEAR)
        return m == TSM_BUMP || m == TSM_BUMP_LUM
               ? WATER_W_ON | (uint32_t)cs : 0;
    if (kind == NV_HOST_WATER_KIND_COLOURED
        && host_float(s_water.p[10]) > 0.0f) {
        if (m == TSM_BUMP || m == TSM_BUMP_LUM)
            return WATER_W_ON | WATER_W_FLUID | (uint32_t)cs;
        if (m == TSM_DOT_ST && cs >= 2)
            return WATER_W_ON | WATER_W_FLUID | WATER_W_DOT | (uint32_t)cs;
    }
    return 0;
}

/* Inside the water pass: this batch's water kind (NV_HOST_WATER_KIND_*),
 * or 0 when it is no water batch. *copy_st: the stage that reads the
 * title's copy; *col_st: the colour stage (-1: none). */
static uint32_t batch_water_kind(uint32_t bound, uint32_t prog, int *copy_st,
                                 int *col_st)
{
    const uint32_t want = s_water.copy_addr & 0x0FFFFFFFu;
    int st, cs = -1, cc = -1;

    for (st = 1; st < 4 && cs < 0; st++) {
        uint32_t m = (prog >> (st * 5)) & 31u;
        if ((bound >> st) & 1u
            && (m == TSM_BUMP || m == TSM_BUMP_LUM || m == TSM_DOT_ST)
            && (g_pb.texs[st].offset & 0x0FFFFFFFu) == want)
            cs = st;
    }
    if (cs < 0)
        return 0;
    for (st = cs + 1; st < 4; st++)
        if ((bound >> st) & 1u && ((prog >> (st * 5)) & 31u) == TSM_2D)
            cc = st;
    *copy_st = cs;
    *col_st = cc;
    if (s_water.p[15] >= NV_HOST_WATER_KIND_CLEAR
        && s_water.p[15] <= NV_HOST_WATER_KIND_ORIGINAL)
        return s_water.p[15];
    /* The copy read through DOT_ST is a fluid's whatever its colour tile:
     * Conker's slime has a 64-texel one, its prune juice trough a larger one
     * (taken for clear water, which reads through bump-env only, it was
     * drawn as the title's; 2026-11-28). */
    if (((prog >> (cs * 5)) & 31u) == TSM_DOT_ST)
        return NV_HOST_WATER_KIND_COLOURED;
    /* A blended batch with a small tile is no fluid's surface (those are
     * unblended): small sprites that bend the copy (a title's 4-corner ones
     * with a 64x64 mask round a swimmer: ripple rings or splashes). */
    if (cc >= 0 && g_pb.texs[cc].width <= 64u && g_pb.texs[cc].height <= 64u)
        return g_pb.blend_enable ? NV_HOST_WATER_KIND_ORIGINAL
                                 : NV_HOST_WATER_KIND_COLOURED;
    return NV_HOST_WATER_KIND_CLEAR;
}

/* Better water's flow (water_flow.c): clear water's ripples drift along the
 * current. A title's swirl scrolls the coordinates its bump stage reads at
 * a fixed rate, one way for a whole mesh (on a winding river: along some
 * stretches, across or up others). Per water mesh, found again by its
 * arrays and first vertex, the back end measures that rate from the scroll
 * constants' change over the title's clock (the copy mark's p6; a jump by a
 * whole number undone: the texture repeats), then once makes the mesh's
 * flow map from its own vertices and the triangles of this batch: along the
 * banks, downhill, one way round each channel, the swirl's own way in open
 * water. The shader (K_FLOW) reads it at the swirl's coordinates without
 * the scroll. Those coordinates are stage 0's, written by the vertex
 * program as dp4(an input, a constant) for x and y (the scroll the
 * constants' w); positions are input 0 times the constant the program
 * scales it by. A batch made otherwise, or merged with others, has none. */
#define WFLOW_MESHES 16
#define WFLOW_TA 1.2f                   /* seconds a ripple cycle, layer A */
#define WFLOW_TB 1.7f                   /*   layer B */
#define WFLOW_CB_FLOATS 20u             /* cbuffer WF: fa fb fc fd fe */
#define WFLOW_RATE_SECS 1.0f            /* the rate measured over this long */
typedef struct {
    uint32_t a0, au, n, check;          /* the arrays, indices, 1st vertex */
    int used;
    uint32_t seen;                      /* presents at the last sight */
    float scroll[2], clock;             /* at the last sight the clock ran */
    float cur[2];                       /* the scroll at the last sight */
    float moved[2], secs;               /* the scroll's change and the time
                                         * it took, added up sight by sight */
    int have, rated, built;
    float rate[2];                      /* the scroll's rate, uv a second */
    float uv0[2], uvk[2], tile, speed;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
} WFlowState;
static WFlowState s_wflow[WFLOW_MESHES];
static ID3D11Texture2D *s_wrip_tex;
static ID3D11ShaderResourceView *s_wrip_srv;
static ID3D11SamplerState *s_wrap_samp;
static ID3D11Buffer *s_wflow_cb;
static int s_wflow_tried;

/* The ripple texture (wflow_ripples, all its mip levels), its wrapping
 * sampler and cbuffer WF, once. */
static int wflow_setup(void)
{
    const uint32_t n = WFLOW_RIPPLES;
    D3D11_SUBRESOURCE_DATA sd[12];
    D3D11_TEXTURE2D_DESC td;
    D3D11_SAMPLER_DESC smp;
    D3D11_BUFFER_DESC bd;
    int8_t *lv[12];
    uint32_t levels = 0, s, x, y;

    if (s_wflow_tried)
        return s_wrip_srv && s_wrap_samp && s_wflow_cb;
    s_wflow_tried = 1;
    memset(lv, 0, sizeof lv);
    for (s = n; s; s >>= 1) {
        lv[levels] = (int8_t *)malloc((size_t)s * s * 2);
        if (!lv[levels])
            goto out;
        if (!levels) {
            wflow_ripples(lv[0], n, 1);
        } else {                        /* each level the 2 x 2 mean */
            const int8_t *u = lv[levels - 1];
            const uint32_t p = s * 2;
            for (y = 0; y < s; y++)
                for (x = 0; x < s; x++) {
                    int c;
                    for (c = 0; c < 2; c++) {
                        int t = u[((2 * y) * p + 2 * x) * 2 + c]
                              + u[((2 * y) * p + 2 * x + 1) * 2 + c]
                              + u[((2 * y + 1) * p + 2 * x) * 2 + c]
                              + u[((2 * y + 1) * p + 2 * x + 1) * 2 + c];
                        lv[levels][(y * s + x) * 2 + c] =
                            (int8_t)(t >= 0 ? (t + 2) / 4 : -((-t + 2) / 4));
                    }
                }
        }
        sd[levels].pSysMem = lv[levels];
        sd[levels].SysMemPitch = s * 2;
        sd[levels].SysMemSlicePitch = 0;
        levels++;
    }
    memset(&td, 0, sizeof td);
    td.Width = td.Height = n;
    td.MipLevels = levels;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8_SNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, sd, &s_wrip_tex))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
               (ID3D11Resource *)s_wrip_tex, NULL, &s_wrip_srv)))
        goto out;
    memset(&smp, 0, sizeof smp);
    smp.Filter = D3D11_FILTER_ANISOTROPIC;
    smp.MaxAnisotropy = 4;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &smp, &s_wrap_samp)))
        goto out;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = WFLOW_CB_FLOATS * 4u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_wflow_cb)))
        s_wflow_cb = NULL;
out:
    for (s = 0; s < 12; s++)
        free(lv[s]);
    fprintf(stderr, "[GPU] d3d11: better water's ripples %s%c",
            s_wrip_srv && s_wrap_samp && s_wflow_cb
            ? "ready" : "failed (clear water without them)", 10);
    return s_wrip_srv && s_wrap_samp && s_wflow_cb;
}

/* The current vertex program's swirl: the input and the constants of the
 * dp4s that write oT0.x and oT0.y, and the constant it scales input 0 (the
 * position) by (1: none). 0 when its stage-0 coordinates are made
 * otherwise. */
static int wflow_program(uint32_t *uvin, uint32_t *cu, uint32_t *cv,
                         float *pscale)
{
    uint32_t cnt, i;
    uint64_t h;
    const Nv2aVshIns *p = nv2a_vsh_decoded(&cnt, &h);
    int fu = -1, fv = -1, inu = -1, inv = -1, scaled = 0;

    *pscale = 1.0f;
    if (!p)
        return 0;
    for (i = 0; i < cnt; i++) {
        const Nv2aVshIns *I = &p[i];
        int s, in = 0, cn = 0;
        for (s = 0; s < 3; s++) {
            if (!((I->need >> s) & 1))
                continue;
            if (I->src[s].mux == 2)
                in = 1;
            else if (I->src[s].mux != 1)
                cn = 1;
        }
        if (I->rel || !in || !cn)
            continue;
        if (I->mac == 7 && I->out_o && I->oaddr == 9) {     /* dp4 to oT0 */
            if (I->omask & 8) { fu = I->cidx; inu = I->iidx; }
            if (I->omask & 4) { fv = I->cidx; inv = I->iidx; }
        }
        if (I->mac == 2 && I->iidx == 0 && !scaled) {       /* mul v0, c */
            *pscale = nv2a_vsh_constant(I->cidx)[0];
            scaled = 1;
        }
    }
    if (fu < 0 || fv < 0 || inu != inv || inu <= 0 || inu >= NV_VERTEX_ATTRS
        || !(*pscale > 0.0f))
        return 0;
    *uvin = (uint32_t)inu;
    *cu = (uint32_t)fu;
    *cv = (uint32_t)fv;
    return 1;
}

static uint32_t f_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

/* The mesh's flow map from this batch (n indices of g_pb.idx, g_pb.prim):
 * its triangles, their vertices' positions and swirl coordinates. */
static void wflow_make(WFlowState *st, uint32_t n, uint32_t uvin,
                       const float *ku, const float *kv, float ps)
{
    static int dump = -1;
    const uint32_t *x = g_pb.idx;
    uint32_t lo = 0xFFFFFFFFu, hi = 0, i, nt = 0, nv = 0, cap;
    uint32_t *map = NULL, *tri = NULL;
    float (*pos)[3] = NULL, (*uv)[2] = NULL;
    WFlowMesh m;
    WFlowMap fm;

    st->built = 1;                      /* once, made or not */
    for (i = 0; i < n; i++) {
        if (x[i] < lo) lo = x[i];
        if (x[i] > hi) hi = x[i];
    }
    if (hi < lo || hi - lo > (1u << 20))
        return;
    cap = g_pb.prim == NV_PRIM_TRIANGLES ? n / 3
        : g_pb.prim == NV_PRIM_TRIANGLE_STRIP || g_pb.prim == NV_PRIM_TRIANGLE_FAN
          ? n - 2 : g_pb.prim == NV_PRIM_QUADS ? n / 2 : 0;
    if (!cap)
        return;
    map = (uint32_t *)malloc((size_t)(hi - lo + 1) * sizeof *map);
    tri = (uint32_t *)malloc((size_t)cap * 3 * sizeof *tri);
    pos = malloc((size_t)(hi - lo + 1) * sizeof *pos);
    uv = malloc((size_t)(hi - lo + 1) * sizeof *uv);
    if (!map || !tri || !pos || !uv)
        goto out;
    memset(map, 0xFF, (size_t)(hi - lo + 1) * sizeof *map);
#define WF_PUT(a, b, c) do { if ((a) != (b) && (b) != (c) && (a) != (c)) {   \
        tri[nt * 3] = (a); tri[nt * 3 + 1] = (b); tri[nt * 3 + 2] = (c);      \
        nt++; } } while (0)
    switch (g_pb.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) WF_PUT(x[i], x[i + 1], x[i + 2]);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) WF_PUT(x[i], x[i + 1], x[i + 2]);
        break;
    case NV_PRIM_TRIANGLE_FAN:
        for (i = 1; i + 1 < n; i++) WF_PUT(x[0], x[i], x[i + 1]);
        break;
    default:                            /* quads */
        for (i = 0; i + 3 < n; i += 4) {
            WF_PUT(x[i], x[i + 1], x[i + 2]);
            WF_PUT(x[i], x[i + 2], x[i + 3]);
        }
        break;
    }
#undef WF_PUT
    for (i = 0; i < nt * 3; i++) {
        uint32_t k = tri[i] - lo;
        if (map[k] == 0xFFFFFFFFu) {
            float f[4];
            map[k] = nv++;
            pb_fetch_attr(&g_pb.attr[0], tri[i], f);
            pos[map[k]][0] = f[0] * ps;
            pos[map[k]][1] = f[1] * ps;
            pos[map[k]][2] = f[2] * ps;
            pb_fetch_attr(&g_pb.attr[uvin], tri[i], f);
            uv[map[k]][0] = f[0] * ku[0] + f[1] * ku[1] + f[2] * ku[2];
            uv[map[k]][1] = f[0] * kv[0] + f[1] * kv[1] + f[2] * kv[2];
        }
        tri[i] = map[k];
    }
    m.pos = (const float (*)[3])pos;
    m.uv = (const float (*)[2])uv;
    m.nv = nv;
    m.tri = tri;
    m.ntri = nt;
    m.swirl[0] = -st->rate[0];          /* the pattern moves against the */
    m.swirl[1] = -st->rate[1];          /* scroll's growth */
    if (!wflow_build(&m, &fm))
        goto out;
    if (fm.tile > 0.0f) {
        D3D11_TEXTURE2D_DESC td;
        D3D11_SUBRESOURCE_DATA sd;
        memset(&td, 0, sizeof td);
        td.Width = fm.w;
        td.Height = fm.h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sd.pSysMem = fm.v;
        sd.SysMemPitch = fm.w * 2 * sizeof(float);
        sd.SysMemSlicePitch = 0;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &st->tex))
            && FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                   (ID3D11Resource *)st->tex, NULL, &st->srv))) {
            ID3D11Texture2D_Release(st->tex);
            st->tex = NULL;
            st->srv = NULL;
        }
        st->uv0[0] = fm.uv0[0];
        st->uv0[1] = fm.uv0[1];
        st->uvk[0] = fm.uvk[0];
        st->uvk[1] = fm.uvk[1];
        st->tile = fm.tile;
        st->speed = fm.speed;
    }
    fprintf(stderr, "[GPU] d3d11: water flow: mesh %08X (%u triangles, %u"
            " vertices; position x %g, swirl from input %u): swirl %.4f %.4f"
            " uv a second = %.1f units a second, one uv = %.0f units; map"
            " %ux%u%s: %u cells, %u sloping, %u along a bank, %u open water,"
            " %u turned round by their channel (%u channels)%s%c", st->a0, nt,
            nv, (double)ps, uvin, (double)m.swirl[0], (double)m.swirl[1],
            (double)fm.speed, (double)fm.tile, fm.w, fm.h,
            fm.fallback ? " (the swirl's own: no map)" : "", fm.cells,
            fm.sloped, fm.banked, fm.open, fm.flipped, fm.channels,
            st->srv ? "" : "; no texture (water without ripples)", 10);
    if (dump < 0) {
        const char *e = getenv("RECOMP_WATER_FLOWDUMP");
        dump = e && *e ? 1 : 0;
    }
    if (dump) {
        /* RECOMP_WATER_FLOWDUMP=<folder>: the mesh and its map, for a look
         * from above (u32 nv, ntri, w, h; f32 uv0[2], uvk[2], tile, speed,
         * swirl[2]; pos[nv][3], uv[nv][2], u32 tri[ntri][3], f32 v[w*h][2]). */
        char path[512];
        FILE *f;
        snprintf(path, sizeof path, "%s/flow_%08X.bin",
                 getenv("RECOMP_WATER_FLOWDUMP"), st->a0);
        if ((f = fopen(path, "wb")) != NULL) {
            uint32_t hd[4] = { nv, nt, fm.w, fm.h };
            float fh[8] = { fm.uv0[0], fm.uv0[1], fm.uvk[0], fm.uvk[1],
                            fm.tile, fm.speed, m.swirl[0], m.swirl[1] };
            fwrite(hd, sizeof hd, 1, f);
            fwrite(fh, sizeof fh, 1, f);
            fwrite(pos, sizeof *pos, nv, f);
            fwrite(uv, sizeof *uv, nv, f);
            fwrite(tri, sizeof *tri * 3, nt, f);
            fwrite(fm.v, sizeof(float) * 2, (size_t)fm.w * fm.h, f);
            fclose(f);
        }
    }
    wflow_free(&fm);
out:
    free(map);
    free(tri);
    free(pos);
    free(uv);
}

/* This water batch's flow (n indices): found or made, the rate measured,
 * the map made once the rate is known. NULL: no ripples (yet). */
static WFlowState *wflow_for(uint32_t n)
{
    uint32_t uvin, cu, cv, i, a0, au, chk;
    float ps, pz[4], uz[4], clock, sc[2];
    const float *ku, *kv;
    WFlowState *st = NULL, *old = &s_wflow[0];

    if (g_pb.merge_nparts || n < 3
        || !wflow_program(&uvin, &cu, &cv, &ps)
        || !g_pb.attr[0].size || !g_pb.attr[uvin].size)
        return NULL;
    a0 = g_pb.attr[0].offset;
    au = g_pb.attr[uvin].offset;
    pb_fetch_attr(&g_pb.attr[0], g_pb.idx[0], pz);
    pb_fetch_attr(&g_pb.attr[uvin], g_pb.idx[0], uz);
    chk = f_bits(pz[0]) ^ f_bits(pz[1]) * 3u ^ f_bits(pz[2]) * 5u
        ^ f_bits(uz[0]) * 7u ^ f_bits(uz[1]) * 11u;
    for (i = 0; i < WFLOW_MESHES; i++) {
        WFlowState *s = &s_wflow[i];
        if (s->used && s->a0 == a0 && s->au == au && s->n == n
            && s->check == chk) {
            st = s;
            break;
        }
        if (!s->used || (old->used && s->seen < old->seen))
            old = s;
    }
    ku = nv2a_vsh_constant(cu);
    kv = nv2a_vsh_constant(cv);
    sc[0] = ku[3];
    sc[1] = kv[3];
    clock = host_float(s_water.p[6]);
    if (!st) {                          /* a new one, in the least recent's place */
        st = old;
        if (st->srv)
            ID3D11ShaderResourceView_Release(st->srv);
        if (st->tex)
            ID3D11Texture2D_Release(st->tex);
        memset(st, 0, sizeof *st);
        st->used = 1;
        st->a0 = a0;
        st->au = au;
        st->n = n;
        st->check = chk;
    }
    st->seen = s_water.presents;
    st->cur[0] = sc[0];
    st->cur[1] = sc[1];
    /* The rate: the scroll's change over the clock, added up sight by sight
     * (each step small, so a jump by a whole number is told from motion)
     * over WFLOW_RATE_SECS: one step right after a load was up to 67 % off
     * (Conker's Windmill, 2026-11-28). */
    if (!st->have || clock < st->clock) {
        st->moved[0] = st->moved[1] = st->secs = 0.0f;
        st->have = 1;
    } else if (!st->rated && clock > st->clock) {
        float du = sc[0] - st->scroll[0], dv = sc[1] - st->scroll[1];
        du -= floorf(du + 0.5f);        /* a jump by a whole number: the */
        dv -= floorf(dv + 0.5f);        /* texture repeats, it shows none */
        st->moved[0] += du;
        st->moved[1] += dv;
        st->secs += clock - st->clock;
        if (st->secs >= WFLOW_RATE_SECS) {
            st->rate[0] = st->moved[0] / st->secs;
            st->rate[1] = st->moved[1] / st->secs;
            st->rated = 1;
        }
    }
    st->scroll[0] = sc[0];
    st->scroll[1] = sc[1];
    st->clock = clock;
    if (st->rated && !st->built)
        wflow_make(st, n, uvin, ku, kv, ps);
    return st->srv ? st : NULL;
}

/* cbuffer WF for one batch of st (s_hlsl_water, K_FLOW), from the copy
 * mark's values: p12 / p13 the layers' strength, p14 their wave lengths
 * (world units: bits 0-11 and 12-23) and the shade (bits 24-31, percent),
 * p9 bits 8-15 the sparkle (percent), bits 16-27 the speed (percent of the
 * swirl's). */
static int wflow_constants(const WFlowState *st)
{
    D3D11_MAPPED_SUBRESOURCE map;
    const uint32_t p9 = s_water.p[9], p14 = s_water.p[14];
    const double clock = (double)host_float(s_water.p[6]);
    float sa = (float)(p14 & 0xFFFu), sb = (float)((p14 >> 12) & 0xFFFu);
    float speed = (float)((p9 >> 16) & 0xFFFu) / 100.0f, na, nb;
    float c[WFLOW_CB_FLOATS];

    if (!(sa > 0.0f)) sa = 60.0f;
    if (!(sb > 0.0f)) sb = 160.0f;
    na = st->tile / (12.0f * sa);       /* the pattern holds ~12 waves */
    nb = st->tile / (12.0f * sb);
    c[0] = st->uv0[0];
    c[1] = st->uv0[1];
    c[2] = st->uvk[0];
    c[3] = st->uvk[1];
    c[4] = st->cur[0];
    c[5] = st->cur[1];
    c[6] = na;
    c[7] = nb;
    c[8] = (float)(clock / WFLOW_TA - floor(clock / WFLOW_TA));
    c[9] = (float)(clock / WFLOW_TB + 0.25 - floor(clock / WFLOW_TB + 0.25));
    c[10] = WFLOW_TA * na * speed;
    c[11] = WFLOW_TB * nb * speed * 0.6f;
    c[12] = host_float(s_water.p[12]);
    c[13] = host_float(s_water.p[13]);
    c[14] = (float)((p9 >> 8) & 0xFFu) / 100.0f;
    c[15] = 1.0f / 150.0f;              /* full bend from 1.5 m deep */
    c[16] = (float)(p14 >> 24) / 100.0f;
    c[17] = c[18] = c[19] = 0.0f;
    if (!(c[12] > 0.0f) || FAILED(ID3D11DeviceContext_Map(s_ctx,
            (ID3D11Resource *)s_wflow_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return 0;
    memcpy(map.pData, c, sizeof c);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_wflow_cb, 0);
    return 1;
}

/* Better water's rings (NV_HOST_FX_WATER_RIPPLES / _RINGS): rings spreading
 * where bodies and drops meet the water. Per view a wave sheet of RIP_N x
 * RIP_N cells of RIP_CELL world units round the player, in two RG32F
 * textures, each texel the height now (r) and a step before (g). A step
 * (s_hlsl_rsheet) is the wave equation with a damping, at a fixed RIP_STEP
 * of the title's clock, at most RIP_MAX_STEPS a frame: 30 and 240 fps give
 * the same rings, and photo mode (the clock stands still) freezes them. New
 * rings dip it at the frame's first step. It moves with the player in whole
 * cells, its content shifted the other way (rings stay where they are in
 * the world), and its border soaks rings up. The water shader (K_RING)
 * reads it at each pixel's spot in the world -- the pixel's camera-space
 * point from its own depth (as for the thickness) through the rows the
 * title sends -- blended between the last two steps by how far the clock
 * is past the newest, so it moves smoothly at any frame rate. Rings carry
 * numbers: one already taken is never taken again (a frame drawn twice
 * adds nothing). Only while water was drawn lately: a level without water
 * steps nothing. */
#define RIP_N 256
#define RIP_CELL 4.0f
#define RIP_STEP (1.0 / 60.0)
#define RIP_MAX_STEPS 4
#define RIP_PEND 96                     /* rings waiting for a step */
#define RIP_SPLATS 32                   /* rings into one step (cbuffer RS) */
#define RIP_CB_FLOATS 24                /* cbuffer WR: ra rb rc rd re rf */
#define RIP_JUMP 512.0f                 /* the player moved this far in one
                                         * frame: a warp, a new level */
typedef struct {
    float x, z, r, a;                   /* world spot, radius, dip */
} RipRing;
typedef struct {
    ID3D11Texture2D *tex[2];
    ID3D11RenderTargetView *rtv[2];
    ID3D11ShaderResourceView *srv[2];
    int cur;                            /* the texture with the newest step */
    int have;                           /* stepped since it was cleared */
    int ox, oz;                         /* its corner, in cells of the world */
    float cx, cz;                       /* the centre asked for last */
    double t;                           /* the title's clock at the newest */
    uint32_t seq;                       /* the last ring number taken */
    int seq_have;
    RipRing pend[RIP_PEND];
    int npend;
} RipView;
static RipView s_rip[4];
static int s_rip_view = -1;             /* this frame's view with rings on */
static ID3D11VertexShader *s_rip_vs;
static ID3D11PixelShader *s_rip_ps;
static ID3D11Buffer *s_rip_scb;         /* cbuffer RS (the step) */
static ID3D11Buffer *s_rip_cb;          /* cbuffer WR (the water shader) */
static int s_rip_tried;

/* The step pass's shaders and the two cbuffers, once. */
static int rip_setup(void)
{
    D3D11_BUFFER_DESC bd;
    ID3DBlob *vs, *ps;

    if (s_rip_tried)
        return s_rip_ps != NULL;
    s_rip_tried = 1;
    vs = compile_src(s_hlsl_rsheet, "hfx_vs", "vs_4_0", 1, NULL);
    ps = compile_src(s_hlsl_rsheet, "rs_ps", "ps_4_0", 1, NULL);
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = (2u + RIP_SPLATS) * 16u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (!vs || !ps
        || FAILED(ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs),
                NULL, &s_rip_vs))
        || FAILED(ID3D11Device_CreatePixelShader(s_dev,
                ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps),
                NULL, &s_rip_ps))
        || FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_rip_scb))
        || (bd.ByteWidth = RIP_CB_FLOATS * 4u,
            FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_rip_cb)))) {
        if (s_rip_ps)
            ID3D11PixelShader_Release(s_rip_ps);
        s_rip_ps = NULL;
    }
    if (vs)
        ID3D10Blob_Release(vs);
    if (ps)
        ID3D10Blob_Release(ps);
    fprintf(stderr, "[GPU] d3d11: better water's rings %s%c",
            s_rip_ps ? "ready" : "failed (water without them)", 10);
    return s_rip_ps != NULL;
}

/* rv's two textures, once; cleared. */
static int rip_textures(RipView *rv)
{
    static const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    int i;

    if (rv->srv[1])
        return 1;
    for (i = 0; i < 2; i++)
        if (!water_twin(&rv->tex[i], &rv->rtv[i], &rv->srv[i],
                        DXGI_FORMAT_R32G32_FLOAT, RIP_N, RIP_N))
            return 0;
    for (i = 0; i < 2; i++)
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rv->rtv[i], zero);
    return 1;
}

/* One step of rv's sheet into its other texture: its corner moved to
 * (nx, nz) (the content shifted the other way), with its waiting rings
 * when rings (into its new cells), c2 the wave's (speed x step / cell)^2,
 * damp what is left of a wave after the step. Leaves no target or view
 * bound, as water_take. */
static void rip_step(RipView *rv, int nx, int nz, int rings, float c2,
                     float damp, float dip)
{
    static ID3D11ShaderResourceView *const none[1] = { NULL };
    float cb[(2 + RIP_SPLATS) * 4];
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    int i, n = 0, dst = 1 - rv->cur;

    memset(cb, 0, sizeof cb);
    cb[0] = (float)(nx - rv->ox);
    cb[1] = (float)(nz - rv->oz);
    cb[2] = c2;
    cb[3] = damp;
    if (rings) {
        for (i = 0; i < rv->npend && n < RIP_SPLATS; i++) {
            const RipRing *g = &rv->pend[i];
            float r = g->r / RIP_CELL, *o = &cb[(2 + n) * 4];
            if (r < 0.75f)
                r = 0.75f;
            o[0] = g->x / RIP_CELL - (float)nx;
            o[1] = g->z / RIP_CELL - (float)nz;
            o[2] = 1.0f / (r * r);
            o[3] = g->a * dip;
            if (o[0] > -8.0f && o[1] > -8.0f && o[0] < RIP_N + 8.0f
                && o[1] < RIP_N + 8.0f && o[3] > 0.0f)
                n++;
        }
        s_stat.rip_rings += (uint32_t)n;
        rv->npend = 0;
    }
    cb[4] = (float)n;
    rv->ox = nx;
    rv->oz = nz;
    if (!buf_fill(s_rip_scb, cb, sizeof cb))
        return;
    vp.TopLeftX = vp.TopLeftY = 0.0f;
    vp.Width = vp.Height = (float)RIP_N;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = sc.top = 0;
    sc.right = sc.bottom = RIP_N;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rv->rtv[dst], NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_rip_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_rip_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 2, 1, &s_rip_scb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &rv->srv[rv->cur]);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    rv->cur = dst;
    s_stat.rip_steps++;
    gt_mark(GT_RINGS, GT_KEYS);
}

/* NV_HOST_FX_WATER_RINGS: new rings for a view's sheet, each taken once
 * (by its number). */
static void d3d_host_water_rings(const uint32_t *p)
{
    RipView *rv = &s_rip[p[0] & 3u];
    uint32_t n = (p[0] >> 2) & 15u, seq0 = p[0] >> 8, i;
    const float bx = host_float(p[1]), bz = host_float(p[2]);

    if (n > NV_HOST_RINGS_MAX)
        n = NV_HOST_RINGS_MAX;
    for (i = 0; i < n; i++) {
        const uint32_t s = (seq0 + i) & 0xFFFFFFu, w = p[3 + i];
        int dx = (int)(w & 0x7FFu), dz = (int)((w >> 11) & 0x7FFu);
        float a;
        RipRing *g;
        if (rv->seq_have && ((s - rv->seq - 1u) & 0xFFFFFFu) >= 0x800000u)
            continue;                   /* taken already */
        rv->seq = s;
        rv->seq_have = 1;
        if (rv->npend >= RIP_PEND)
            continue;
        if (dx >= 1024)
            dx -= 2048;
        if (dz >= 1024)
            dz -= 2048;
        a = (float)(w >> 27) / 31.0f;
        g = &rv->pend[rv->npend++];
        g->x = bx + (float)dx;
        g->z = bz + (float)dz;
        g->r = (float)(((w >> 22) & 31u) + 1u) * 2.0f;
        g->a = a * a * 8.0f;
    }
}

/* NV_HOST_FX_WATER_RIPPLES: a view's sheet stepped to the title's clock,
 * and cbuffer WR filled for the water window that follows. */
static void d3d_host_water_ripples(const uint32_t *p)
{
    const uint32_t v = p[14] & 3u;
    RipView *rv = &s_rip[v];
    const double clock = (double)host_float(p[10]);
    const float cx = host_float(p[8]), cz = host_float(p[9]);
    const float speed = host_float(p[13]), fade = host_float(p[12]);
    int nx, nz, steps, k;
    float c2, damp, cb[RIP_CB_FLOATS], frac;

    s_rip_view = -1;
    if (!s_water.seen_at || s_water.presents - s_water.seen_at > WATER_IDLE) {
        rv->npend = 0;                  /* no water lately: nothing to do */
        rv->have = 0;
        s_stat.rip_idle++;
        return;
    }
    if (!rip_setup() || !rip_textures(rv))
        return;
    nx = (int)floorf(cx / RIP_CELL) - RIP_N / 2;
    nz = (int)floorf(cz / RIP_CELL) - RIP_N / 2;
    if (!rv->have || clock < rv->t - 0.001 || clock - rv->t > 1.0
        || fabsf(cx - rv->cx) > RIP_JUMP || fabsf(cz - rv->cz) > RIP_JUMP) {
        static const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rv->rtv[0], zero);
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rv->rtv[1], zero);
        if (rv->have)
            s_stat.rip_resets++;
        rv->have = 1;
        rv->t = clock;
        rv->ox = nx;
        rv->oz = nz;
        rv->npend = 0;
    }
    rv->cx = cx;
    rv->cz = cz;
    steps = (int)floor((clock - rv->t) / RIP_STEP);
    if (steps > RIP_MAX_STEPS) {        /* a slow frame: catch up, no more */
        rv->t = clock - RIP_MAX_STEPS * RIP_STEP;
        steps = RIP_MAX_STEPS;
    }
    c2 = speed > 0.0f ? speed * (float)RIP_STEP / RIP_CELL : 0.5f;
    c2 = c2 * c2 < 0.45f ? c2 * c2 : 0.45f;
    damp = fade > 0.05f ? expf(-3.0f * (float)RIP_STEP / fade) : 0.9f;
    for (k = 0; k < steps; k++) {
        rip_step(rv, k ? rv->ox : nx, k ? rv->oz : nz, k == 0, c2, damp,
                 host_float(p[15]) > 0.0f ? host_float(p[15]) : 1.0f);
        rv->t += RIP_STEP;
    }
    frac = (float)((clock - rv->t) / RIP_STEP);
    frac = frac < 0.0f ? 0.0f : frac > 1.0f ? 1.0f : frac;
    /* cbuffer WR (s_hlsl_water, K_RING): the rows, the sheet, the values. */
    for (k = 0; k < 8; k++)
        cb[k] = host_float(p[k]);
    cb[8] = (float)rv->ox * RIP_CELL;
    cb[9] = (float)rv->oz * RIP_CELL;
    cb[10] = 1.0f / ((float)RIP_N * RIP_CELL);
    cb[11] = frac;
    cb[12] = host_float(p[11]);                         /* bend */
    cb[13] = (float)((p[14] >> 16) & 0xFFu) / 100.0f;   /* shade */
    cb[14] = (float)(p[14] >> 24) / 100.0f;             /* sparkle */
    cb[15] = (p[14] & NV_HOST_RIPPLES_CHECKER) ? 1.0f : 0.0f;
    cb[16] = cx;
    cb[17] = cz;
    cb[18] = 1.0f / (float)RIP_N;                       /* one cell, in uv */
    cb[19] = 0.5f / RIP_CELL;                           /* slope per height */
    cb[20] = cb[21] = cb[22] = cb[23] = 0.0f;
    if (!buf_fill(s_rip_cb, cb, sizeof cb))
        return;
    s_rip_view = (int)v;
    {
        /* RECOMP_WATER_LOG=1: every 10 s, the steps against the title's
         * clock (60 a second of it at any frame rate) and the frames. */
        static int log = -1;
        static ULONGLONG t0;
        static uint32_t st0, pr0;
        static double c0;
        ULONGLONG now = GetTickCount64();
        if (log < 0) {
            const char *e = getenv("RECOMP_WATER_LOG");
            log = e && *e == '1';
        }
        if (log && v == 0 && !t0) {
            t0 = now;
            st0 = s_stat.rip_steps;
            pr0 = s_water.presents;
            c0 = clock;
        } else if (log && v == 0 && now - t0 >= 10000) {
            fprintf(stderr, "[GPU] d3d11: water rings: %u steps over %.2f s of"
                    " the title's clock in %u frames (%u rings taken so far,"
                    " %u sheets cleared)%c", s_stat.rip_steps - st0,
                    clock - c0, s_water.presents - pr0, s_stat.rip_rings,
                    s_stat.rip_resets, 10);
            t0 = now;
            st0 = s_stat.rip_steps;
            pr0 = s_water.presents;
            c0 = clock;
        }
    }
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host water ripples, view %u: %d steps"
                " (clock %.3f), sheet corner %d,%d cells, centre %.0f,%.0f%c",
                v, steps, clock, rv->ox, rv->oz, (double)cx, (double)cz, 10);
}

/* The debug view's shaders (NV_HOST_WATER_MASK): the batch's own colour
 * (the one shader's, so slow; a debug view) with its kind's tint over it,
 * blue clear, orange coloured, magenta left as the title draws it (also
 * where the vertex alpha says opaque: the shading rule keeps those).
 * Compiled at the first water batch that needs one. */
static const char s_hlsl_wmask[] =
    "float4 ps_wmask(V i) : SV_Target {\n"
    "  float4 o = ps(i);\n"
    "  float3 t = i.d0.a >= 0.95 ? float3(1.0, 0.1, 0.9) : WM_TINT;\n"
    "  return float4(lerp(o.rgb, t, 0.6), o.a);\n"
    "}\n";

static ID3D11PixelShader *water_mask_ps(uint32_t kind)
{
    static const char *const tint[4] = {
        "", "float3(0.1, 0.45, 1.0)", "float3(1.0, 0.55, 0.05)",
        "float3(1.0, 0.1, 0.9)",
    };
    uint32_t k;

    if (!s_wmask_tried) {
        s_wmask_tried = 1;
        for (k = 1; k < 4; k++) {
            size_t n = sizeof s_hlsl + sizeof s_hlsl_wmask + 64;
            char *src = (char *)malloc(n);
            ID3DBlob *code;
            int at;
            if (!src)
                break;
            at = snprintf(src, n, "#define WM_TINT %s\n", tint[k]);
            memcpy(src + at, s_hlsl, sizeof s_hlsl - 1);
            memcpy(src + at + sizeof s_hlsl - 1, s_hlsl_wmask,
                   sizeof s_hlsl_wmask);
            code = compile_src(src, "ps_wmask", "ps_4_0", 0, NULL);
            free(src);
            if (code && FAILED(ID3D11Device_CreatePixelShader(s_dev,
                        ID3D10Blob_GetBufferPointer(code),
                        ID3D10Blob_GetBufferSize(code), NULL,
                        &s_wmask_ps[k])))
                s_wmask_ps[k] = NULL;
            if (code)
                ID3D10Blob_Release(code);
        }
        fprintf(stderr, "[GPU] d3d11: water debug view (NV_HOST_WATER_MASK):"
                " shaders %s%c", s_wmask_ps[1] && s_wmask_ps[2]
                && s_wmask_ps[3] ? "ready" : "failed (water drawn as is)", 10);
    }
    return kind < 4 ? s_wmask_ps[kind] : NULL;
}

/* Another picture of stage st's animated light map, at guest address addr:
 * the same size and format, so only the offset differs. From the texture
 * cache (the title showed it a moment ago), as the present one; the stage's
 * own notes stay the present one's. NULL when it can't be read alike (a
 * texture pack that replaces only one of the two). */
static ID3D11ShaderResourceView *lightmap_prev(int st, uint32_t addr)
{
    Texture *t = &g_pb.texs[st];
    const uint32_t offset = t->offset, levels = s_tex_levels[st],
                   shift = s_tex_shift[st], sgn = s_tex_sgn[st];
    const char src = s_tex_src[st];
    const int slot = s_tex_slot[st];
    ID3D11ShaderResourceView *srv;
    uint32_t flags = 0;

    t->offset = addr;
    srv = texture_stage(st, &flags, 0);
    t->offset = offset;
    if (flags || s_tex_src[st] != 'G' || s_tex_levels[st] != levels
        || s_tex_shift[st] != shift || s_tex_sgn[st] != sgn)
        srv = NULL;
    s_tex_levels[st] = levels;
    s_tex_shift[st] = shift;
    s_tex_sgn[st] = sgn;
    s_tex_src[st] = src;
    s_tex_slot[st] = slot;
    return srv;
}

/* Stage st's texture asked about (xbox_SetLightmaps) and the answer put in
 * cbuffer D: how the shader reads this stage. For a texture from guest
 * memory only; volumes too (their depth: the smooth read is 2D). *mix: the
 * other picture to bind for it (t19 + st), when there is one. */
static void stage_lightmap(int st, ID3D11ShaderResourceView **mix)
{
    const Texture *t = &g_pb.texs[st];
    xbox_LightmapFn fn = s_lightmap_fn;
    float depth = s_lightmap_depth, share = 0.0f;
    uint32_t prev = 0;
    int what;

    if (s_smooth_alt < 0) {
        const char *e = getenv("RECOMP_TEX_SMOOTH");
        s_smooth_alt = e && e[0] == '2';
    }
    if (!fn || t->cube)
        return;
    what = fn(t->offset, t->color, t->width, t->height, s_title_clock,
              &prev, &share);
    if (!(what & LIGHTMAP_IS))
        return;
    if ((what & LIGHTMAP_SMOOTH) && ((t->filter >> 24) & 0xF) == 2
        && tex_filter() != 0 && t->depth <= 1
        && !(s_smooth_alt && (g_pb.flips & 1))) {
        s_cbd.tsmooth[st][0] = 1.0f;
        s_stat.tex_smooth++;
        if (share > 0.0f && share <= 1.0f
            && (*mix = lightmap_prev(st, prev)) != NULL) {
            s_cbd.tsmooth[st][1] = share;
            s_stat.lm_mixed++;
        }
    }
    if (depth != 1.0f) {
        s_cbd.tsmooth[st][2] = depth - 1.0f;
        s_cbd.tsmooth[st][3] = (what & LIGHTMAP_CHARACTERS) ? 1.0f : 0.5f;
        if (what & LIGHTMAP_CHARACTERS) {
            /* What a half shade (a quarter where a half is neutral) on the
             * ground beside him is multiplied by. */
            s_cbd.tnear[2] = powf(0.5f, depth - 1.0f);
            s_cbd.tnear[3] = (float)st;
        }
        s_stat.lm_deep++;
    }
}

/* The eye (NV_HOST_FX_EYE): the view being drawn, as the title sent it. */
static struct {
    int on;
    uint32_t addr;                      /* its colour surface */
    uint32_t clip[4];                   /* guest pixels: x, y, w, h */
    uint32_t flips;                     /* the frame it was sent in */
    float row[12], zn, zf, m00, m11;
} s_eye;
static ID3D11Buffer *s_eye_cb;          /* cbuffer Eye (b7), made when a
                                         * shader first wants it */
#define RIM_GAIN 2.0f                   /* the rim at 100 %, x the key light */
/* NV_HOST_FX_CHAR_LOOK: the shine of the lit draws that follow, and its
 * sharpness. */
static float s_shine, s_shine_sharp = 24.0f;

static void d3d_host_char_look(const uint32_t *p)
{
    const float s = host_float(p[0]), k = host_float(p[1]);

    s_shine = s > 0.0f ? (s < 4.0f ? s : 4.0f) : 0.0f;
    s_shine_sharp = k >= 1.0f ? (k <= 200.0f ? k : 200.0f) : 24.0f;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host character look: shine %.2f,"
                " sharpness %.0f%c", (double)s_shine, (double)s_shine_sharp,
                10);
}

static void d3d_host_eye(const uint32_t *p)
{
    int si, i;

    s_eye.on = 0;
    if (!p[16] || (si = surface_current()) < 0 || !g_pb.clip_w
        || !g_pb.clip_h)
        return;
    for (i = 0; i < 12; i++)
        s_eye.row[i] = host_float(p[i]);
    s_eye.zn = host_float(p[12]);
    s_eye.zf = host_float(p[13]);
    s_eye.m00 = fabsf(host_float(p[14]));
    s_eye.m11 = fabsf(host_float(p[15]));
    if (!(s_eye.m00 > 0.0f && s_eye.m11 > 0.0f))
        return;
    s_eye.addr = s_surf[si].addr;
    s_eye.clip[0] = g_pb.clip_x;
    s_eye.clip[1] = g_pb.clip_y;
    s_eye.clip[2] = g_pb.clip_w;
    s_eye.clip[3] = g_pb.clip_h;
    s_eye.flips = g_pb.flips;
    s_eye.on = 1;
    s_stat.eyes++;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host eye on %08X, %u,%u %ux%u: at %.0f"
                " %.0f %.0f, looking %.3f %.3f %.3f%c", s_eye.addr,
                s_eye.clip[0], s_eye.clip[1], s_eye.clip[2], s_eye.clip[3],
                (double)s_eye.row[3], (double)s_eye.row[7],
                (double)s_eye.row[11], (double)s_eye.row[2],
                (double)s_eye.row[6], (double)s_eye.row[10], 10);
}

/* cbuffer Eye for a draw on surface si, bound at b7: call it for a batch
 * whose shader declares it. rim: the rim light's strength, 0..1; shine: the
 * wet shine's (0 none; its sharpness is s_shine_sharp). A shader
 * that finds b7 not bound reads zeros: the eye not known, everything off;
 * so while nothing wants it nothing is made or bound. */
static void eye_bind(int si, float rim, float shine, int want)
{
    static float last[EYE_CB_FLOATS];
    static int valid;
    float c[EYE_CB_FLOATS];

    if (!s_eye_cb && !want)
        return;
    memset(c, 0, sizeof c);
    if (want && s_eye.on && !s_off.on && s_surf[si].addr == s_eye.addr
        && s_eye.flips == g_pb.flips) {
        const float x0 = (float)to_host(s_eye.clip[0], surf_sx(si));
        const float y0 = (float)to_host(s_eye.clip[1], surf_sy(si));
        const float w = (float)to_host(s_eye.clip[0] + s_eye.clip[2],
                                       surf_sx(si)) - x0;
        const float h = (float)to_host(s_eye.clip[1] + s_eye.clip[3],
                                       surf_sy(si)) - y0;
        if (w >= 1.0f && h >= 1.0f) {
            memcpy(c + EYE_ROW_X, s_eye.row, sizeof s_eye.row);
            c[EYE_RECT + 0] = x0;
            c[EYE_RECT + 1] = y0;
            c[EYE_RECT + 2] = 1.0f / w;
            c[EYE_RECT + 3] = 1.0f / h;
            c[EYE_PROJ + 0] = s_eye.zn;
            c[EYE_PROJ + 1] = s_eye.zf;
            c[EYE_PROJ + 2] = 1.0f / s_eye.m00;
            c[EYE_PROJ + 3] = 1.0f / s_eye.m11;
            c[EYE_RIM] = rim * RIM_GAIN;
            c[EYE_KNOWN] = 1.0f;
            if (shine > 0.0f) {
                c[EYE_SHINE] = shine;
                c[EYE_SHARP] = s_shine_sharp;
                s_stat.shine_draws++;
            }
            if (rim > 0.0f)
                s_stat.rim_draws++;
        }
    }
    if (!s_eye_cb) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = EYE_CB_FLOATS * 4u;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_eye_cb))) {
            s_eye_cb = NULL;
            return;
        }
        valid = 0;
    }
    if (!valid || memcmp(last, c, sizeof c)) {
        if (!buf_fill(s_eye_cb, c, sizeof c)) {
            ID3D11Buffer *none = NULL;
            valid = 0;
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 7, 1, &none);
            return;
        }
        memcpy(last, c, sizeof c);
        valid = 1;
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 7, 1, &s_eye_cb);
}

/* A clear water batch on surface si gets the light ripples (WATER_W_CAUS):
 * asked for by the copy mark, and the view's eye known. */
static int water_caus(int si, uint32_t word)
{
    return word && !(word & WATER_W_FLUID)
        && host_float(s_water.p[19]) > 0.0f && s_eye.on && !s_off.on
        && s_surf[si].addr == s_eye.addr && s_eye.flips == g_pb.flips
        && caustics_setup(s_dev);
}

/* NV_HOST_FX_CAUSTICS: light ripples for a camera under water, in the eye's
 * rectangle; like the ambient occlusion, only on a frame-sized surface with
 * a depth buffer. */
static void d3d_host_caustics(const uint32_t *p)
{
    CausticsParams cp;
    const int si = surface_current();
    int zi;

    if (si < 0 || s_surf[si].w < 320 || s_off.on || !s_eye.on
        || s_surf[si].addr != s_eye.addr || s_eye.flips != g_pb.flips
        || !(host_float(p[1]) > 0.0f) || !caustics_setup(s_dev)) {
        s_stat.caus_skipped++;
        return;
    }
    zi = zeta_current(0, s_surf[si].scaled, s_surf[si].boost, s_surf[si].tw,
                      s_surf[si].th);
    if (zi < 0) {
        s_stat.caus_skipped++;
        return;
    }
    caustics_values(host_float(p[0]), host_float(p[1]), host_float(p[2]),
                    host_float(p[3]), cp.q);
    cp.line = host_float(p[4]);
    cp.reach = host_float(p[5]);
    eye_bind(si, 0.0f, 0.0f, 1);
    if (!caustics_draw(s_dev, s_ctx, s_surf[si].rtv, s_zeta[zi].srv_z,
                       to_host(s_eye.clip[0], surf_sx(si)),
                       to_host(s_eye.clip[1], surf_sy(si)),
                       to_host(s_eye.clip[2], surf_sx(si)),
                       to_host(s_eye.clip[3], surf_sy(si)), &cp)) {
        s_stat.caus_skipped++;
        return;
    }
    s_stat.caus_passes++;
    gt_mark(GT_WATER, GT_KEYS);
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host light ripples under water on %08X"
                " (line %.0f, strength %.2f)%c", s_surf[si].addr,
                (double)cp.line, (double)host_float(p[1]), 10);
}

/* A volume's third axis as the title asks for it (SET_TEXTURE_ADDRESS bits
 * 16-19). Clamped, as it was for every volume, a light map animated by
 * sliding through its slices never blended from the last one back to the
 * first: it snapped. RECOMP_TEX_WRAP_W=0: clamped again, for A/B. */
static uint32_t volume_addr_w(const Texture *t)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_TEX_WRAP_W");
        on = !(e && *e == '0');
    }
    return on && t->depth > 1 ? t->addr_w : 3u;
}

static ID3D11SamplerState *sampler_stage(int st, int combiners)
{
    const Texture *t = &g_pb.texs[st];
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int lin = combiners && (mag == 2 || min == 2 || min == 4 || min == 6);
    int border = t->border_from_color && (t->addr_u == 4 || t->addr_v == 4);
    int bu = border && t->addr_u == 4, bv = border && t->addr_v == 4;
    int wu = t->addr_u == 1, wv = t->addr_v == 1;
    /* Mirror (2) needs its own mode: clamped, a mirrored floor shows one
     * tile and then streaks of its edge texels. */
    int mu = t->addr_u == 2, mv = t->addr_v == 2;
    int ww = volume_addr_w(t) == 1, mw = volume_addr_w(t) == 2;
    /* 0 level 0 only, 1 nearest level, 2 blend of two levels */
    uint32_t mip = min == 3 || min == 4 ? 1u : min == 5 || min == 6 ? 2u : 0u;
    uint32_t lmin = ((t->control0 >> 18) & 0xFFF) >> 8;
    uint32_t lmax = ((t->control0 >> 6) & 0xFFF) >> 8;
    uint32_t key, bias, lods, color, aniso;
    /* A replacement bigger than the guest texture (replaced_tex): its levels
     * 0..shift are sharper than the guest's level 0, so the guest's levels
     * lmin..lmax are ours shifted by shift (1/16 levels), and a guest with
     * one level blends ours (trilinear) down to its own size. */
    uint32_t shift = s_tex_shift[st], own = 0;
    int filt = tex_filter();
    int32_t sbias;
    D3D11_SAMPLER_DESC d;
    int i;

    if (s_tex_levels[st] <= 1 || filt == 0)
        mip = 0;                        /* nothing to pick from, or off */
    if (filt == 0)
        lmin = 0;                       /* off: level 0, as before mips */
    if (filt == 0 || s_tex_levels[st] <= 1)
        shift = 0;
    if (lmin > s_tex_levels[st] - 1)
        lmin = s_tex_levels[st] - 1;
    if (shift) {
        own = !mip;                     /* the guest has no levels: ours */
        mip = 2;                        /* blended: a title that turns in 3D
                                         * (Conker's menu titles ask for the
                                         * nearest level) would jump between
                                         * sharp and soft */
    }
    if (lmax < lmin || (!mip || own))
        lmax = lmin;
    bias = mip && !own ? t->filter & 0x1FFF : 0;
    lods = lmin | lmax << 8 | shift << 16;
    color = border ? t->border_color : 0;
    aniso = filt >= 2 && mip && lin ? (uint32_t)filt : 0u;
    key = (uint32_t)lin | bu << 1 | bv << 2 | wu << 3 | wv << 4 | mip << 5
          | aniso << 7 | mu << 12 | mv << 13 | ww << 14 | mw << 15;
    if (mip)
        s_stat.mip_binds++;
    else if (s_tex_levels[st] > 1)
        s_stat.mip_unused++;
    if (s_tex_levels[st] > 1) {
        /* What the title asks of its mipped textures: first few kinds. */
        static uint64_t seen[16];
        static int nseen;
        uint64_t kind = min | (t->filter & 0x1FFF) << 8 | (uint64_t)lods << 24
                        | (uint64_t)s_tex_levels[st] << 48;
        int k;
        for (k = 0; k < nseen && seen[k] != kind; k++)
            ;
        if (k == nseen && nseen < 16) {
            seen[nseen++] = kind;
            fprintf(stderr, "[GPU] d3d11: mip kind: min filter %u, %u levels"
                    " %ux%u fmt 0x%02X, CONTROL0 %08X (levels %u-%u), bias"
                    " %d/256, bigger replacement +%u/16 (flip %u)%c", min,
                    s_tex_levels[st], t->width, t->height, t->color,
                    t->control0, lmin, lmax,
                    (int32_t)((t->filter & 0x1FFF) << 19) >> 19, shift,
                    g_pb.flips, 10);
        }
    }
    for (i = 0; i < s_nsamp; i++)
        if (s_samp[i].key == key && s_samp[i].bias == bias
            && s_samp[i].lods == lods && s_samp[i].color == color)
            return s_samp[i].s;
    if (s_nsamp == SAMP_CACHE) {        /* full: start over */
        for (i = 0; i < s_nsamp; i++)
            ID3D11SamplerState_Release(s_samp[i].s);
        s_nsamp = 0;
    }
    memset(&d, 0, sizeof d);
    d.Filter = aniso ? D3D11_FILTER_ANISOTROPIC
             : lin ? (mip == 2 ? D3D11_FILTER_MIN_MAG_MIP_LINEAR
                               : D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT)
                   : (mip == 2 ? D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR
                               : D3D11_FILTER_MIN_MAG_MIP_POINT);
    d.MaxAnisotropy = aniso ? aniso : 1;
    d.AddressU = bu ? D3D11_TEXTURE_ADDRESS_BORDER
               : wu ? D3D11_TEXTURE_ADDRESS_WRAP
               : mu ? D3D11_TEXTURE_ADDRESS_MIRROR : D3D11_TEXTURE_ADDRESS_CLAMP;
    d.AddressV = bv ? D3D11_TEXTURE_ADDRESS_BORDER
               : wv ? D3D11_TEXTURE_ADDRESS_WRAP
               : mv ? D3D11_TEXTURE_ADDRESS_MIRROR : D3D11_TEXTURE_ADDRESS_CLAMP;
    d.AddressW = ww ? D3D11_TEXTURE_ADDRESS_WRAP
               : mw ? D3D11_TEXTURE_ADDRESS_MIRROR : D3D11_TEXTURE_ADDRESS_CLAMP;
    d.BorderColor[0] = ((color >> 16) & 0xFF) / 255.0f;
    d.BorderColor[1] = ((color >>  8) & 0xFF) / 255.0f;
    d.BorderColor[2] = ( color        & 0xFF) / 255.0f;
    d.BorderColor[3] = ((color >> 24) & 0xFF) / 255.0f;
    sbias = (int32_t)(bias << 19) >> 19;    /* sign-extend 13 bits */
    d.MipLODBias = (float)sbias / 256.0f;
    d.MinLOD = lmin ? (float)lmin + shift / 16.0f : 0.0f;
    d.MaxLOD = (float)lmax + shift / 16.0f;
    if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &d, &s_samp[s_nsamp].s)))
        return NULL;
    s_samp[s_nsamp].key = key;
    s_samp[s_nsamp].bias = bias;
    s_samp[s_nsamp].lods = lods;
    s_samp[s_nsamp].color = color;
    return s_samp[s_nsamp++].s;
}

/* Near-plane clipping, a port of raster_xf_clipped (nv2a_draw_sw.c): a
 * triangle with a corner behind the eye (w <= NV_CLIP_W) or in front of the
 * near plane (depth below 0) is taken back to clip space, clipped against
 * both planes, re-projected and fanned. The pieces are appended to the
 * batch's vertices (s_cv, after the batch's own n) and indexed like any
 * other triangle. Keep this in step with the C version: the same arithmetic
 * in the same order gives the same vertices, and the same corner sort keeps
 * depth bit-identical between passes that send the triangle in another
 * vertex order (the lighting layers test LEQUAL against the base layer). */
static Nv2aVshOutput *s_cv;             /* clipped vertices, grown */
static uint32_t       s_cv_cap, s_cv_n;

static Nv2aVshOutput *clip_vertex(void)
{
    if (s_cv_n == s_cv_cap) {
        uint32_t cap = s_cv_cap ? s_cv_cap * 2 : 1024;
        Nv2aVshOutput *p = (Nv2aVshOutput *)realloc(s_cv, cap * sizeof *p);
        if (!p)
            return NULL;
        s_cv = p;
        s_cv_cap = cap;
    }
    return &s_cv[s_cv_n++];
}

static void xf_to_clip(const Nv2aVshOutput *v, const float k[3],
                       const float o[3], float c[3])
{
    int i;
    for (i = 0; i < 3; i++)
        c[i] = k[i] != 0.0f ? (v->pos[i] - o[i]) / k[i] * pb_w_away0(v->pos[3]) : 0.0f;
}

static void xf_lerp(const Nv2aVshOutput *a, const Nv2aVshOutput *b, float t,
                    Nv2aVshOutput *out)
{
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)out;
    size_t i, n = sizeof(Nv2aVshOutput) / sizeof(float);
    for (i = 0; i < n; i++)
        po[i] = pa[i] + (pb[i] - pa[i]) * t;
}

static float xf_plane_dist(const Nv2aVshOutput *v, int p)
{
    return p == 0 ? v->pos[3] - NV_CLIP_W : v->pos[2];
}

/* Clip triangle a b c of batch v (n vertices); writes the fan's indices at
 * ib and returns how many. */
static uint32_t clip_triangle(const Nv2aVshOutput *v, uint32_t n,
                              uint32_t a, uint32_t b, uint32_t c, uint32_t *ib)
{
    const Nv2aVshOutput *in[3];
    Nv2aVshOutput poly[2][8];
    const float *sc = nv2a_vsh_constant(58), *of = nv2a_vsh_constant(59);
    float k[3], o[3], cc[3];
    int m = 3, cur = 0, i, j, p;
    uint32_t base, out = 0;

    for (i = 0; i < 3; i++) { k[i] = sc[i]; o[i] = of[i]; }
    in[0] = &v[a]; in[1] = &v[b]; in[2] = &v[c];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 2 - i; j++)
            if (memcmp(in[j]->pos, in[j + 1]->pos, sizeof in[j]->pos) > 0) {
                const Nv2aVshOutput *t = in[j];
                in[j] = in[j + 1];
                in[j + 1] = t;
            }
    for (i = 0; i < 3; i++) {
        poly[0][i] = *in[i];
        xf_to_clip(in[i], k, o, cc);
        for (j = 0; j < 3; j++)
            poly[0][i].pos[j] = cc[j];
    }
    /* Sutherland-Hodgman, one plane at a time; 3 -> at most 5 vertices. */
    for (p = 0; p < 2; p++) {
        const Nv2aVshOutput *src = poly[cur];
        Nv2aVshOutput *dst = poly[cur ^ 1];
        int q = 0;
        for (i = 0; i < m; i++) {
            const Nv2aVshOutput *P = &src[i], *Q = &src[(i + 1) % m];
            float dp = xf_plane_dist(P, p), dq = xf_plane_dist(Q, p);
            if (dp >= 0.0f)
                dst[q++] = *P;
            if ((dp >= 0.0f) != (dq >= 0.0f))
                xf_lerp(P, Q, dp / (dp - dq), &dst[q++]);
        }
        m = q;
        cur ^= 1;
        if (m < 3) {
            s_stat.tris_behind++;               /* nothing left in front */
            return 0;
        }
    }
    base = n + s_cv_n;
    for (i = 0; i < m; i++) {
        Nv2aVshOutput *d = clip_vertex();
        if (!d) {
            s_cv_n -= (uint32_t)i;
            return 0;
        }
        *d = poly[cur][i];
        for (j = 0; j < 3; j++)
            d->pos[j] = d->pos[j] / d->pos[3] * k[j] + o[j];
    }
    for (i = 1; i + 1 < m; i++) {
        ib[out++] = base;
        ib[out++] = base + (uint32_t)i;
        ib[out++] = base + (uint32_t)i + 1;
    }
    s_stat.tris_clipped++;
    return out;
}

/* The triangle list for the batch's primitive, as raster_batch cuts it, as
 * indices into the batch's vertices v (n of them). Returns the index count.
 * Triangles with an unusable vertex are left out, as raster_indexed and
 * raster_xf_triangle leave them out; triangles crossing the near plane are
 * clipped into s_cv. */
static uint32_t build_triangles(const Nv2aVshOutput *v, uint32_t n)
{
    uint32_t i, out = 0;

    s_cv_n = 0;
    /* A strip's odd triangles wind the other way: culling tests them with
     * the first two corners swapped (the emitted order stays as it was). */
#define TRI(a, b, c) TRI_W(a, b, c, 0)
#define TRI_W(a, b, c, odd) do {                                        \
        uint8_t ka = s_bv_ok[a], kb = s_bv_ok[b], kc = s_bv_ok[c];      \
        if (ka && kb && kc && ((odd) ? pb_cull_tri(&v[b], &v[a], &v[c]) \
                                     : pb_cull_tri(&v[a], &v[b], &v[c]))) \
            s_stat.tris_culled++;                                       \
        else if (ka == BV_OK && kb == BV_OK && kc == BV_OK) {           \
            s_ib[out++] = (a); s_ib[out++] = (b); s_ib[out++] = (c);    \
        } else if (ka && kb && kc) {                                    \
            out += clip_triangle(v, n, (a), (b), (c), &s_ib[out]);      \
        } } while (0)

    switch (g_pb.prim) {
    case NV_PRIM_TRIANGLES:
        /* A merged batch: where each part's triangles end in s_ib, culled
         * and clipped as they are (s_part_out, for cutout_parts). */
        if (g_pb.merge_nparts) {
            uint32_t p = 0;
            for (i = 0; i + 2 < n; i += 3) {
                while (p < g_pb.merge_nparts && g_pb.merge_part[p] <= i)
                    s_part_out[p++] = out;
                TRI(i, i + 1, i + 2);
            }
            while (p < g_pb.merge_nparts)
                s_part_out[p++] = out;
            break;
        }
        for (i = 0; i + 2 < n; i += 3) TRI(i, i + 1, i + 2);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) TRI_W(i, i + 1, i + 2, i & 1);
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++) TRI(0, i, i + 1);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            TRI(i, i + 1, i + 2);
            TRI(i, i + 2, i + 3);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            TRI(i, i + 1, i + 3);
            TRI(i, i + 3, i + 2);
        }
        break;
    case NV_PRIM_POINTS:
        /* Each point a sprite square (pb_point_quad), its corners appended
         * after the batch like clipped vertices. */
        for (i = 0; i < n; i++) {
            Nv2aVshOutput q[4], *d;
            uint32_t base = n + s_cv_n, j;
            if (!s_bv_ok[i] || !pb_point_quad(&v[i], q))
                continue;
            for (j = 0; j < 4; j++) {
                if (!(d = clip_vertex()))
                    break;
                *d = q[j];
            }
            if (j < 4) {
                s_cv_n -= j;
                break;
            }
            s_ib[out++] = base;     s_ib[out++] = base + 1; s_ib[out++] = base + 2;
            s_ib[out++] = base;     s_ib[out++] = base + 2; s_ib[out++] = base + 3;
        }
        break;
    default:
        break;                          /* lines: not yet */
    }
#undef TRI
#undef TRI_W
    return out;
}

/* Which vertices of an Nv2aVshOutput batch can be drawn as they are (BV_OK:
 * in front of the eye and past the near plane, raster_xf_clipped's test),
 * need their triangles clipped (BV_CLIP), or can't be used (0: not
 * finite). */
static void mark_unclipped(const Nv2aVshOutput *v, uint32_t n)
{
    const float *zs = nv2a_vsh_constant(58), *zo = nv2a_vsh_constant(59);
    uint32_t i;

    for (i = 0; i < n; i++) {
        const float *p = v[i].pos;
        if (!(isfinite(p[0]) && isfinite(p[1])
              && isfinite(p[2]) && isfinite(p[3])))
            s_bv_ok[i] = 0;
        else if (p[3] > NV_CLIP_W
                 && !(zs[2] != 0.0f && (p[2] - zo[2]) / zs[2] < 0.0f))
            s_bv_ok[i] = BV_OK;
        else {
            s_bv_ok[i] = BV_CLIP;
            s_stat.verts_need_clip++;
        }
    }
}

/* The combiner registers and the per-pixel state around them. */
static void consts_combiners(GpuConsts *k)
{
    uint32_t s;

    k->stage[0] = g_pb.rc.stage_program;
    k->stage[1] = g_pb.clip_plane_mode;
    k->stage[2] = g_pb.rc.control;
    k->stage[3] = g_pb.fog_enable ? 0x10000u | (g_pb.fog_mode & 0xFFFF) : 0;
    for (s = 0; s < 8; s++) {
        k->icw[s][0] = g_pb.rc.color_icw[s];
        k->icw[s][1] = g_pb.rc.alpha_icw[s];
        k->icw[s][2] = g_pb.rc.color_ocw[s];
        k->icw[s][3] = g_pb.rc.alpha_ocw[s];
        nv2a_rc_unpack(g_pb.rc.factor0[s], k->cf0[s]);
        nv2a_rc_unpack(g_pb.rc.factor1[s], k->cf1[s]);
    }
    k->fin[0] = g_pb.rc.final0;
    k->fin[1] = g_pb.rc.final1;
    nv2a_rc_unpack(g_pb.rc.final_c0, k->fc0);
    nv2a_rc_unpack(g_pb.rc.final_c1, k->fc1);
    /* FOG_COLOR is R in bits 0-7, the reverse of a D3DCOLOR. */
    nv2a_rc_unpack(g_pb.fog_color, k->fogc);
    { float r = k->fogc[2]; k->fogc[2] = k->fogc[0]; k->fogc[0] = r; }
    k->fogp[0] = g_pb.fog_param[0];
    k->fogp[1] = g_pb.fog_param[1];
}

static void heavy_note(const Nv2aVshOutput *verts, uint32_t n, uint32_t tris);
static void heavy_report(void);
static void vis_note_scale(float area);
static void vis_note_batch(const Nv2aVshOutput *v, uint32_t n, uint32_t nidx);
static void vis_note_target(int si, int zi);

/* Polygon offset (SET_POLY_OFFSET_FILL_ENABLE with the scale factor and
 * bias), as xemu passes it to glPolygonOffset: depth + factor x the
 * triangle's depth slope + bias x one depth unit. Without it a decal drawn
 * on the surface under it fights that surface for every pixel: the floor
 * cracks the barn boss leaves flickered in and out in pieces (2026-10-15).
 * D3D11 has the same two terms. DepthBias counts units of the D24 buffer,
 * which are guest units for Z24 and 256 to a guest unit for Z16; its slope
 * is per host pixel, and a surface drawn at scale s has 1/s of the guest
 * pixel's slope, so the factor is multiplied by s. Each combination gets a
 * state of its own (kept, a handful at most) and is reported once.
 * RECOMP_POLY_OFFSET=0 turns it off. */
#define OFFSET_STATES 16
static struct {
    int zcull;
    INT bias;
    float slope;
    ID3D11RasterizerState *rs;
} s_offset[OFFSET_STATES];
static int s_noffset;

static ID3D11RasterizerState *offset_state(int zcull, float scale)
{
    static int on = -1, reported;
    ID3D11RasterizerState *base = zcull ? s_rs_zcull : s_rs;
    D3D11_RASTERIZER_DESC rd;
    float units = g_pb.poly_offset_bias
                * (zeta_format() == 1 ? 256.0f : 1.0f);
    INT bias;
    float slope;
    int i;

    if (on < 0) {
        const char *e = getenv("RECOMP_POLY_OFFSET");
        on = !(e && e[0] == '0');
    }
    if ((g_pb.poly_offset_point || g_pb.poly_offset_line) && !(reported & 1)) {
        reported |= 1;
        fprintf(stderr, "[GPU] d3d11: polygon offset for points/lines"
                " enabled (not handled)%c", 10);
    }
    if (!on || !g_pb.poly_offset_fill
        || (g_pb.poly_offset_factor == 0.0f && g_pb.poly_offset_bias == 0.0f))
        return base;
    bias = (INT)(units < 0.0f ? units - 0.5f : units + 0.5f);
    slope = g_pb.poly_offset_factor * scale;
    for (i = 0; i < s_noffset; i++)
        if (s_offset[i].zcull == zcull && s_offset[i].bias == bias
            && s_offset[i].slope == slope)
            return s_offset[i].rs;
    if (s_noffset == OFFSET_STATES) {
        if (!(reported & 2)) {
            reported |= 2;
            fprintf(stderr, "[GPU] d3d11: more than %d polygon offset states;"
                    " the rest draw without%c", OFFSET_STATES, 10);
        }
        return base;
    }
    ID3D11RasterizerState_GetDesc(base, &rd);
    rd.DepthBias = bias;
    rd.SlopeScaledDepthBias = slope;
    rd.DepthBiasClamp = 0.0f;
    if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd,
                                                  &s_offset[s_noffset].rs)))
        return base;
    s_offset[s_noffset].zcull = zcull;
    s_offset[s_noffset].bias = bias;
    s_offset[s_noffset].slope = slope;
    fprintf(stderr, "[GPU] d3d11: polygon offset factor %g bias %g (Z%d,"
            " scale %g): DepthBias %d, slope %g%c", g_pb.poly_offset_factor,
            g_pb.poly_offset_bias, zeta_format() == 1 ? 16 : 24, scale, bias,
            slope, 10);
    return s_offset[s_noffset++].rs;
}

/* Pixels outside the depth range. NV2A drops a pixel whose depth lies
 * outside [CLIP_MIN, CLIP_MAX] when SET_ZMIN_MAX_CONTROL says cull (bits
 * 4-7 = 0, as D3D sets it), or clamps it into the range (1); xemu discards
 * the same way. Clamping everything, as this back end did, let a quad beyond
 * the far plane pass a LESSEQUAL test against the cleared depth: Conker's
 * light glows measure a light by two visibility tests (ALWAYS, then
 * LESSEQUAL; visible fraction = second / first), so lights placed past the
 * far plane read as fully visible and drew beams the console never shows
 * (Windy beehive, the barn, the rope bridge; 2026-10-14). D3D11's depth
 * clip drops exactly what lies outside 0..1, which is the range in use when
 * it is the whole of the zeta format's; any other range is clamped as
 * before and reported once. The range is in raw depth units, not the
 * format's: Conker draws its shadow pictures on a 16-bit target with the
 * 0..2^24 range of the main scene, at depths around 1.3 million, which the
 * console keeps; culling at the Z16 maximum dropped every shadow pixel and
 * left the shadows blank (#8, 2026-11-03). So a range wider than the
 * format's is clamped too. */
extern unsigned nv2a_interp_replay_id(void);

static ID3D11RasterizerState *raster_state(float scale)
{
    static uint32_t seen[8][3];
    static int nseen;
    static int zclamp = -1;
    float full = 1.0f / zeta_scale();
    int cull = ((g_pb.zminmax_control >> 4) & 0xF) == 0 && g_pb.clip_seen;
    /* Frame interpolation (test, RECOMP_INTERP_ZCLAMP=1): an in-between
     * picture clamps depth past the far limit instead of culling it. */
    if (zclamp < 0) {
        const char *e = getenv("RECOMP_INTERP_ZCLAMP");
        zclamp = e && *e == '1';
    }
    if (zclamp && nv2a_interp_replaying())
        cull = 0;
    int whole = g_pb.clip_min <= 0.5f && g_pb.clip_max >= full - 0.5f
                && g_pb.clip_max <= full + 1.5f;
    uint32_t key[3], i;

    key[0] = g_pb.zminmax_control | (uint32_t)zeta_format() << 16;
    memcpy(&key[1], &g_pb.clip_min, 4);
    memcpy(&key[2], &g_pb.clip_max, 4);
    for (i = 0; i < (uint32_t)nseen; i++)
        if (!memcmp(seen[i], key, sizeof key))
            break;
    if (i == (uint32_t)nseen && nseen < 8) {
        memcpy(seen[nseen++], key, sizeof key);
        fprintf(stderr, "[GPU] d3d11: depth range %.1f..%.1f (format max"
                " %.0f), ZMIN_MAX_CONTROL 0x%X: %s%c", g_pb.clip_min,
                g_pb.clip_max, full, g_pb.zminmax_control,
                !cull ? "clamped" : whole ? "outside culled"
                      : "not the format's range, clamped (not handled)", 10);
    }
    return offset_state(cull && whole && s_rs_zcull, scale);
}

/* Time between two presents of a new frame, as a histogram per report:
 * what the player sees. The fps line averages flips over the report, so a
 * 66 ms frame next to a short one still reads 30 (It's War, 2026-10-20);
 * [HITCH] marks the title's own frame (audio_update), which may run ahead
 * of the screen. Buckets at 25/40/55/75 ms: at 30 fps a frame is 33 ms,
 * one vblank late 50, two late 66. */
static const double s_gap_edge[] = { 25.0, 40.0, 55.0, 75.0 };
static uint32_t s_gap_hist[5], s_gap_n;
static double s_gap_max;
static int64_t s_gap_last;

static void present_gap_note(void)
{
    static double tick_ms;
    LARGE_INTEGER now;
    double ms;
    int b = 0;

    QueryPerformanceCounter(&now);
    if (!tick_ms) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        tick_ms = 1000.0 / (double)f.QuadPart;
    }
    if (s_gap_last) {
        ms = (double)(now.QuadPart - s_gap_last) * tick_ms;
        while (b < 4 && ms >= s_gap_edge[b])
            b++;
        s_gap_hist[b]++;
        s_gap_n++;
        if (ms > s_gap_max)
            s_gap_max = ms;
    }
    s_gap_last = now.QuadPart;
}

static void present_gap_report(void)
{
    if (!s_gap_n)
        return;
    fprintf(stderr, "[GPU] d3d11: present gaps: %u | <25 ms %u <40 %u <55 %u"
            " <75 %u >=75 %u | worst %.0f ms%c", s_gap_n, s_gap_hist[0],
            s_gap_hist[1], s_gap_hist[2], s_gap_hist[3], s_gap_hist[4],
            s_gap_max, 10);
    memset(s_gap_hist, 0, sizeof s_gap_hist);
    s_gap_n = 0;
    s_gap_max = 0;
}

/* Keep the host GPU at most RECOMP_GPU_PACE ms (default 100) behind the
 * executor. The guest takes a batch as done once it is handed to D3D11, so a
 * title that draws without presenting (Conker's level loads: ~12,000
 * full-screen passes, 2026-10-13) queues seconds of GPU work, and the next
 * ring wrap's discard then waits for all of it while D3D's GPU DPC spins and
 * no interrupt gets through. An event query every PACE_DRAWS draws, stamped
 * with the time it was issued; while the oldest one still pending is older
 * than the limit (or all PACE_SLOTS are pending), the executor waits for it.
 * Time, not a draw count: It's War draws ~15,000 cheap batches a frame, and
 * a window of 1,024 draws (the first version) made the executor wait ~16% of
 * the time, 24 fps on the beach where unpaced gave 30 (2026-10-20). Queries
 * younger than the limit are polled without a flush, so the driver still
 * batches its submissions. RECOMP_GPU_PACE=0 turns it off. */
#define PACE_DRAWS 64
#define PACE_SLOTS 256
static ID3D11Query *s_pace_q[PACE_SLOTS];
static int64_t s_pace_t[PACE_SLOTS];
static uint32_t s_pace_draws, s_pace_head, s_pace_n, s_pace_waits;
static double s_pace_wait_ms;
extern void xbox_Nv2aAnswerVblank(void);   /* xbox_memory_layout.c */

static void pace_draw(void)
{
    static int64_t lag = -1;
    static double tick_ms;
    LARGE_INTEGER now;
    ID3D11Query **q;

    if (lag < 0) {
        const char *e = getenv("RECOMP_GPU_PACE");
        LARGE_INTEGER f;
        int ms = e && e[0] ? atoi(e) : 100;
        QueryPerformanceFrequency(&f);
        tick_ms = 1000.0 / (double)f.QuadPart;
        lag = ms > 0 ? (int64_t)ms * f.QuadPart / 1000 : 0;
        fprintf(stderr, "[GPU] d3d11: pacing: the GPU may fall %d ms behind%s%c",
                ms > 0 ? ms : 0, ms > 0 ? "" : " (off: any distance)", 10);
    }
    if (!lag || ++s_pace_draws % PACE_DRAWS)
        return;
    QueryPerformanceCounter(&now);
    while (s_pace_n) {
        ID3D11Asynchronous *a = (ID3D11Asynchronous *)s_pace_q[s_pace_head];
        int must = s_pace_n == PACE_SLOTS
                   || now.QuadPart - s_pace_t[s_pace_head] > lag;
        BOOL done = FALSE;
        HRESULT hr = ID3D11DeviceContext_GetData(s_ctx, a, &done, sizeof done,
                         must ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE) {
            LARGE_INTEGER t1;
            if (!must)
                break;
            while ((hr = ID3D11DeviceContext_GetData(s_ctx, a, &done,
                                                     sizeof done, 0)) == S_FALSE) {
                xbox_Nv2aAnswerVblank();   /* D3D's vblank DPC waits on it */
                SwitchToThread();
            }
            QueryPerformanceCounter(&t1);
            s_pace_waits++;
            s_pace_wait_ms += (double)(t1.QuadPart - now.QuadPart) * tick_ms;
            now = t1;
        }
        s_pace_head = (s_pace_head + 1) % PACE_SLOTS;
        s_pace_n--;
    }
    q = &s_pace_q[(s_pace_head + s_pace_n) % PACE_SLOTS];
    if (!*q) {
        D3D11_QUERY_DESC qd;
        qd.Query = D3D11_QUERY_EVENT;
        qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, q))) {
            *q = NULL;
            return;
        }
    }
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)*q);
    s_pace_t[(s_pace_head + s_pace_n) % PACE_SLOTS] = now.QuadPart;
    s_pace_n++;
}

/* RECOMP_VSH_GPU_CHECK=<N>: every Nth program batch (1 = all), and the
 * first batch of every program seen for the first time, also runs through
 * the program translated to HLSL (nv2a_vsh_hlsl.c, nv2a_vsh_gpu.c) on the
 * same inputs; the GPU's results come back through stream-out and are
 * compared with what the interpreter made ([VSHGPU] lines), and the inputs
 * are read again on the GPU from the batch's own bytes ([VSHGPU] fetch
 * lines). Steps 1 and 2 of vertex programs on the GPU: nothing is drawn
 * from them yet. Up to the
 * first 1024 vertices of a batch; each check waits for the GPU. Programs
 * that may write constants (CXT_WRITE_EN) stay CPU-only and are skipped. */
/* The batch's vertex arrays as the GPU fetch takes them: guest memory, or
 * INLINE_ARRAY's payload with its end as pb_fetch_attr tests it (an element
 * whose first dword lies past the payload reads as absent). */
static void vsh_gpu_arrays(Nv2aVshArray arr[NV2A_VSH_INPUTS])
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    size_t end = (size_t)g_pb.inline_count * 4;
    uint32_t a;

    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        const VertexAttr *v = &g_pb.attr[a];
        Nv2aVshArray *x = &arr[a];
        x->src = NULL;
        x->type = v->type;
        x->size = v->size;
        x->stride = v->stride;
        x->last = UINT32_MAX;
        if (g_pb.inline_active) {
            if (v->stride && (size_t)v->offset + 4 <= end) {
                x->src = (const uint8_t *)g_pb.inline_buf + v->offset;
                x->last = (uint32_t)((end - 4 - v->offset) / v->stride);
            }
        } else if (v->offset) {
            x->src = mem + v->offset;
        }
    }
}

/* Step 2 of the check: the inputs pb_fetch_attr gave the interpreter (in),
 * read again on the GPU from a copy of the batch's own bytes. Floats and
 * shorts are copied and must match to the bit; the normalising divides of a
 * hardware driver may be an ulp out (tests/nv2a_vsh_gpu), more is a fault. */
static void vsh_gpu_fetch_check(const float (*in)[NV2A_VSH_INPUTS][4],
                                uint32_t m)
{
    static float got[1024][NV2A_VSH_INPUTS][4];
    static unsigned long long batches, values, inexact, bad, not_run;
    static uint32_t printed;
    Nv2aVshArray arr[NV2A_VSH_INPUTS];
    uint32_t used, lo = UINT32_MAX, hi = 0, i, a, c;

    if (!nv2a_vsh_prepare(&used))
        return;
    vsh_gpu_arrays(arr);
    for (i = 0; i < m; i++) {
        if (g_pb.idx[i] < lo) lo = g_pb.idx[i];
        if (g_pb.idx[i] > hi) hi = g_pb.idx[i];
    }
    if (!nv2a_vsh_gpu_inputs(arr, used, lo, hi)
        || !nv2a_vsh_gpu_fetch(g_pb.idx, m, got)) {
        not_run++;
        return;
    }
    for (i = 0; i < m; i++)
        for (a = 0; a < NV2A_VSH_INPUTS; a++) {
            if (!(used >> a & 1))
                continue;
            for (c = 0; c < 4; c++) {
                float x = in[i][a][c], y = got[i][a][c];
                int32_t p, q;
                values++;
                if (!memcmp(&x, &y, 4) || (x != x && y != y))
                    continue;
                inexact++;
                memcpy(&p, &x, 4);
                memcpy(&q, &y, 4);
                if ((p ^ q) >= 0 && (p - q == 1 || q - p == 1)
                    && g_pb.attr[a].type != 2 && g_pb.attr[a].type != 5)
                    continue;
                bad++;
                if (printed < 32) {
                    printed++;
                    fprintf(stderr, "[VSHGPU] fetch: draw %u vertex %u (index"
                            " %u) input %u type %u size %u stride %u%s: %c"
                            " cpu %.9g gpu %.9g%c", g_pb.draws, i, g_pb.idx[i],
                            a, g_pb.attr[a].type, g_pb.attr[a].size,
                            g_pb.attr[a].stride,
                            g_pb.inline_active ? " inline" : "", "xyzw"[c],
                            x, y, 10);
                }
            }
        }
    if (++batches % 500 == 0) {
        uint64_t nb, bytes, wraps;
        nv2a_vsh_gpu_input_stats(&nb, &bytes, &wraps);
        fprintf(stderr, "[VSHGPU] fetch: %llu batches, %llu values, %llu not"
                " to the bit, %llu wrong; %llu batches not run; %.1f KB"
                " copied per batch, %llu ring restarts%c", batches, values,
                inexact, bad, not_run,
                nb ? (double)bytes / 1024.0 / (double)nb : 0.0,
                (unsigned long long)wraps, 10);
    }
}

static void vsh_gpu_check(const Nv2aVshOutput *verts, uint32_t n)
{
    static long every = -1;
    static int ok;
    static uint32_t since, printed;
    static unsigned long long batches, vertices, bad_verts, bad_batches;
    static unsigned long long unprepared;
    static float in[1024][NV2A_VSH_INPUTS][4];
    static Nv2aVshOutput out[1024];
    uint32_t i, a, m, bad = 0, count;
    uint64_t hash;
    int is_new;

    if (every < 0) {
        const char *e = getenv("RECOMP_VSH_GPU_CHECK");
        every = e ? atol(e) : 0;
        if (every > 0)
            ok = nv2a_vsh_gpu_init((struct ID3D11Device *)s_dev,
                                   (struct ID3D11DeviceContext *)s_ctx);
    }
    if (every <= 0 || !ok || nv2a_vsh_cxt_write())
        return;
    if (!nv2a_vsh_gpu_prepare(&is_new)) {
        unprepared++;
        return;
    }
    if (!is_new && ++since < (uint32_t)every)
        return;
    since = 0;
    m = n < 1024 ? n : 1024;
    for (i = 0; i < m; i++)
        for (a = 0; a < NV2A_VSH_INPUTS; a++)
            pb_fetch_attr(&g_pb.attr[a], g_pb.idx[i], in[i][a]);
    if (!nv2a_vsh_gpu_run((const float (*)[NV2A_VSH_INPUTS][4])in, m, out)) {
        unprepared++;
        return;
    }
    nv2a_vsh_decoded(&count, &hash);
    for (i = 0; i < m; i++) {
        int f = nv2a_vsh_outputs_close(&verts[i], &out[i]);
        if (f < 0)
            continue;
        bad++;
        if (printed < 32) {
            printed++;
            fprintf(stderr, "[VSHGPU] check: program %016llX (%u instructions)"
                    " draw %u vertex %u (index %u): %s cpu %g gpu %g%c",
                    (unsigned long long)hash, count, g_pb.draws, i, g_pb.idx[i],
                    nv2a_vsh_output_name(f), ((const float *)&verts[i])[f],
                    ((const float *)&out[i])[f], 10);
        }
    }
    vsh_gpu_fetch_check((const float (*)[NV2A_VSH_INPUTS][4])in, m);
    batches++;
    vertices += m;
    bad_verts += bad;
    bad_batches += bad != 0;
    if (batches % 500 == 0) {
        uint32_t compiled, failed;
        double ms;
        nv2a_vsh_gpu_stats(&compiled, &failed, &ms);
        fprintf(stderr, "[VSHGPU] check: %llu batches, %llu vertices, %llu"
                " differ (in %llu batches); %u programs compiled, %u failed,"
                " %.0f ms compiling; %llu batches not run%c", batches,
                vertices, bad_verts, bad_batches, compiled, failed, ms,
                unprepared, 10);
    }
}

/* RECOMP_VSH_GPU=1: step 3, program batches drawn with the program on the
 * GPU. The batch's vertex bytes and the constants go up (step 2, step 1),
 * the index list is the batch's own indices cut into triangles
 * (vsh_gpu_index_list), and the program's drawing shader (vs_gpu in
 * nv2a_draw_d3d11_hlsl.h) fetches, runs the program and maps to clip space;
 * the GPU then clips and culls. Everything after the vertex shader -- the
 * pixel shader, textures, blending, depth -- is the CPU path's.
 *
 * Points go to a second drawing shader (s_hlsl_vsh_points: pb_point_quad
 * on the GPU, each point its sprite square) unless RECOMP_GPU_POINTS=0
 * (=2: even frames only, the held-picture check). Before (0.3.0) they were
 * kept on the CPU, and the plankton under water (~26,000 points a frame in
 * UBend) cost the executor about a third of a frame (GitHub #18).
 *
 * Kept on the CPU: a program that may write constants (CXT_WRITE_EN: one
 * vertex can change what the next computes), lines (not drawn either way),
 * FRONT_AND_BACK culling of triangles (nothing to draw), frame-trace
 * batches and
 * RECOMP_VIS_LOG (both report the transformed vertices), RECOMP_GPU=both
 * (the two back ends share pb_transform_batch's results), and a program
 * whose shader is still compiling (nv2a_vsh_gpu_draw_shader). The vertex
 * shader, or NULL: draw this batch the CPU way. */
static int s_vsh_gpu = -1, s_gpu_points;

static ID3D11VertexShader *vsh_gpu_begin(uint32_t n)
{
    Nv2aVshArray arr[NV2A_VSH_INPUTS];
    ID3D11VertexShader *vs;
    uint32_t used, lo = UINT32_MAX, hi = 0, i;
    static int vis_log, ftrace_gpu;
    int points = g_pb.prim == NV_PRIM_POINTS;

    if (s_vsh_gpu < 0) {
        const char *e = getenv("RECOMP_VSH_GPU");
        s_vsh_gpu = e && e[0] && e[0] != '0' && !s_shadow;
        vis_log = getenv("RECOMP_VIS_LOG") != NULL;
        /* RECOMP_FTRACE_GPU=1: traced batches stay on the GPU, so the
         * trace shows what GPU runs draw. */
        ftrace_gpu = getenv("RECOMP_FTRACE_GPU") != NULL;
        e = getenv("RECOMP_GPU_POINTS");
        s_gpu_points = !(e && e[0] == '0') ? 1 + (e && e[0] == '2') : 0;
        if (s_vsh_gpu) {
            s_vsh_gpu = nv2a_vsh_gpu_init((struct ID3D11Device *)s_dev,
                                          (struct ID3D11DeviceContext *)s_ctx);
            nv2a_vsh_gpu_draw_source(s_hlsl_vsh_head, s_hlsl_vsh_draw,
                                     "vs_gpu");
            nv2a_vsh_gpu_point_source(s_hlsl_vsh_points, "vs_gpu_pts");
            nv2a_vsh_gpu_lit_source(s_hlsl_vsh_lit, "vs_gpu_lit");
        }
        fprintf(stderr, "[VSHGPU] vertex programs drawn on the %s, points"
                " on the %s%c", s_vsh_gpu ? "GPU" : "CPU",
                s_vsh_gpu && s_gpu_points
                    ? s_gpu_points == 2 ? "GPU in even frames" : "GPU"
                    : "CPU", 10);
    }
    if (!s_vsh_gpu)
        return NULL;
    switch (g_pb.prim) {
    case NV_PRIM_TRIANGLES: case NV_PRIM_TRIANGLE_STRIP:
    case NV_PRIM_TRIANGLE_FAN: case NV_PRIM_QUADS: case NV_PRIM_QUAD_STRIP:
    case NV_PRIM_POLYGON:
        break;
    case NV_PRIM_POINTS:
        if (s_gpu_points && !(s_gpu_points == 2 && (g_pb.flips & 1)))
            break;
        /* fall through */
    default:
        s_stat.vsh_cpu_kept++;
        return NULL;
    }
    /* Points have no face to cull: the CPU path draws them whatever the
     * culling, and so does this one. */
    if (nv2a_vsh_cxt_write() || (g_pb_ftrace == 2 && !ftrace_gpu) || vis_log
        || (!points && g_pb.cull_enable && g_pb.cull_face == 0x408)
        || !nv2a_vsh_gpu_prepare(NULL) || !nv2a_vsh_prepare(&used)) {
        s_stat.vsh_cpu_kept++;
        return NULL;
    }
    if (!(vs = points ? nv2a_vsh_gpu_point_shader(0)
                      : nv2a_vsh_gpu_draw_shader(0))) {
        s_stat.vsh_cpu_waiting++;
        return NULL;
    }
    for (i = 0; i < n; i++) {
        if (g_pb.idx[i] < lo) lo = g_pb.idx[i];
        if (g_pb.idx[i] > hi) hi = g_pb.idx[i];
    }
    vsh_gpu_arrays(arr);
    {
        uint64_t ct0 = ct_now();
        int ok = nv2a_vsh_gpu_inputs(arr, used, lo, hi)
                 && nv2a_vsh_gpu_constants();
        ct_add(CT_INPUTS, ct0);
        if (!ok) {
            s_stat.vsh_cpu_inputs++;
            return NULL;
        }
    }
    return vs;
}

/* build_triangles' triangles for the GPU path, as the batch's own indices
 * (the drawing shader's SV_VertexID): the same cut of each primitive, with
 * a strip's odd triangles turned round to (i, i+2, i+1) so the rasteriser's
 * culling sees the winding pb_cull_tri tests. Returns the index count. */
static uint32_t vsh_gpu_index_list(uint32_t n)
{
    const uint32_t *x = g_pb.idx;
    uint32_t i, out = 0;

#define PUT(a, b, c) do { s_ib[out++] = x[a]; s_ib[out++] = x[b];        \
                          s_ib[out++] = x[c]; } while (0)
    switch (g_pb.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) PUT(i, i + 1, i + 2);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) PUT(i, i + 2, i + 1);
            else PUT(i, i + 1, i + 2);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++) PUT(0, i, i + 1);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            PUT(i, i + 1, i + 2);
            PUT(i, i + 2, i + 3);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            PUT(i, i + 1, i + 3);
            PUT(i, i + 3, i + 2);
        }
        break;
    case NV_PRIM_POINTS:
        /* vs_gpu_pts: index * 6 + k, k the corner of the point's square
         * (s_hlsl_vsh_points); six per point, never more than s_ib holds. */
        for (i = 0; i < n; i++) {
            uint32_t b = x[i] * 6u, k;
            for (k = 0; k < 6; k++)
                s_ib[out++] = b + k;
        }
        break;
    default:
        break;
    }
#undef PUT
    return out;
}

/* RECOMP_GPU_STRIPS (on; =0 off, =2 on even frames only, for the
 * held-picture check): a triangle strip drawn on the GPU path goes up as
 * the title's own indices with D3D's strip topology, instead of cut into a
 * list (vsh_gpu_index_list, ~2.5 % of the executor; three times the
 * indices to upload). D3D turns a strip's odd triangles round for culling
 * as that cut does. Not for merged batches (one list of several), and not
 * the flat path, whose colour is the first vertex's: in a strip D3D's odd
 * triangle starts at i + 1, the cut's at i. */
static int s_strips = -1;

static int gpu_strip(uint32_t path, uint32_t n)
{
    if (s_strips < 0) {
        const char *e = getenv("RECOMP_GPU_STRIPS");
        s_strips = !(e && e[0] == '0') ? 1 + (e && e[0] == '2') : 0;
    }
    return s_strips && !(s_strips == 2 && (g_pb.flips & 1))
           && g_pb.prim == NV_PRIM_TRIANGLE_STRIP && !g_pb.merge_nparts
           && path != PATH_FLAT && n >= 3;
}

/* base with pb_cull_tri's face culling, for the GPU path (the CPU path
 * culls before the draw). On the render target, as on the guest's screen,
 * y runs down, so the winding there is the one pb_cull_tri measures:
 * SET_FRONT_FACE CW (0x900) is D3D's default front. FRONT_AND_BACK never
 * gets here (vsh_gpu_begin). A few states at most; kept. */
#define CULL_STATES 32
static struct {
    ID3D11RasterizerState *base, *rs;
    D3D11_CULL_MODE mode;
    BOOL ccw;
} s_cull[CULL_STATES];
static int s_ncull;

/* NV_HOST_FX_WIRE: the same state filling as lines; each kept once made. */
#define WIRE_STATES 64
static int s_wire;
static struct {
    ID3D11RasterizerState *base, *rs;
} s_wires[WIRE_STATES];
static int s_nwires;

static ID3D11RasterizerState *wire_state(ID3D11RasterizerState *base)
{
    D3D11_RASTERIZER_DESC rd;
    int i;

    for (i = 0; i < s_nwires; i++)
        if (s_wires[i].base == base)
            return s_wires[i].rs;
    if (s_nwires == WIRE_STATES)
        return base;
    ID3D11RasterizerState_GetDesc(base, &rd);
    rd.FillMode = D3D11_FILL_WIREFRAME;
    if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_wires[s_nwires].rs)))
        return base;
    s_wires[s_nwires].base = base;
    return s_wires[s_nwires++].rs;
}

static ID3D11RasterizerState *cull_state(ID3D11RasterizerState *base)
{
    D3D11_RASTERIZER_DESC rd;
    D3D11_CULL_MODE mode;
    BOOL ccw;
    int i;
    static int off = -1;

    if (off < 0)                       /* RECOMP_CULL_OFF=1: diagnosis only */
        off = getenv("RECOMP_CULL_OFF") != NULL;
    if (!g_pb.cull_enable || off)
        return base;
    mode = g_pb.cull_face == 0x404 ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
    ccw = g_pb.front_face != 0x900;
    for (i = 0; i < s_ncull; i++)
        if (s_cull[i].base == base && s_cull[i].mode == mode
            && s_cull[i].ccw == ccw)
            return s_cull[i].rs;
    ID3D11RasterizerState_GetDesc(base, &rd);
    rd.CullMode = mode;
    rd.FrontCounterClockwise = ccw;
    if (s_ncull == CULL_STATES
        || FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd,
                                                     &s_cull[s_ncull].rs))) {
        static int said;
        if (!said++)
            fprintf(stderr, "[VSHGPU] no culling state (%d made): batches"
                    " drawn unculled%c", s_ncull, 10);
        return base;
    }
    s_cull[s_ncull].base = base;
    s_cull[s_ncull].mode = mode;
    s_cull[s_ncull].ccw = ccw;
    return s_cull[s_ncull++].rs;
}

/* ── Cut-out depth (RECOMP_CUTOUT_DEPTH) ──────────────────────────────────
 *
 * Titles draw thin cut-out things (wire, leaves) in two passes: alpha-tested
 * with depth writes, then blended without them for soft edges. Whatever only
 * the blended pass draws -- all of Conker's barbed-wire strands in It's War --
 * has no depth, so blended smoke, fire and glows drawn later in the frame
 * paint straight over it (2026-10-23). With the switch on, a blended batch
 * that writes no depth and samples at stage 0 a texture that an
 * alpha-tested, depth-writing batch used earlier in the frame is drawn a
 * second time into depth only, alpha-tested as that earlier batch was: its
 * solid texels then hide what is drawn behind them later, its soft edges
 * still blend as before. Not what the hardware does, so off unless set.
 * Point sprites are left out (cutout_match), and so is a stage-0 texture
 * under CUT_MIN_SIDE texels a side: it holds no shape to cut out, and a
 * small helper texture many batches share made a pane of glass solid
 * (Conker's multiplayer Mission Brief: the glass over its movie panel
 * shares a 4x4 texture with an alpha-tested batch, so its depth pass hid
 * the movie, drawn behind it later; to-do 294). */
#define CUT_TEX 32
#define CUT_MIN_SIDE 16
static struct {
    uint32_t offset, func, ref;
} s_cut[CUT_TEX];
static uint32_t s_cut_n, s_cut_flip = ~0u, s_cut_rep;
static ID3D11BlendState *s_bs_no_colour;

static int cutout_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_CUTOUT_DEPTH");
        on = e && *e && strcmp(e, "0") != 0;
    }
    return on;
}

/* After a batch is drawn: remember stage 0's texture when the batch was a
 * cut-out pass (alpha test GREATER/GEQUAL above 0, depth written), and
 * return the entry when it was a blended pass of such a texture that wrote
 * no depth, else -1. */
static int cutout_match(int zi, uint32_t bound)
{
    uint32_t i, off = g_pb.texs[0].offset;

    /* Per frame, and per replay of one (frame interpolation): a replay
     * runs with its frame's flip number, after the frame itself filled the
     * table. */
    if (s_cut_flip != g_pb.flips || s_cut_rep != nv2a_interp_replay_id()) {
        s_cut_flip = g_pb.flips;
        s_cut_rep = nv2a_interp_replay_id();
        s_cut_n = 0;
    }
    if (zi < 0 || !(bound & 1u) || !g_pb.depth_test)
        return -1;
    for (i = 0; i < s_cut_n; i++)
        if (s_cut[i].offset == off)
            break;
    if (g_pb.depth_mask) {
        if (i == s_cut_n && s_cut_n < CUT_TEX && g_pb.alpha_test
            && (g_pb.alpha_func == 0x204 || g_pb.alpha_func == 0x206)
            && (g_pb.alpha_ref & 0xFFu)) {
            s_cut[i].offset = off;
            s_cut[i].func = g_pb.alpha_func;
            s_cut[i].ref = g_pb.alpha_ref & 0xFFu;
            s_cut_n++;
        }
        return -1;
    }
    /* Not point sprites: their shape comes from another stage, so a pass
     * alpha-tested on stage 0's texture wrote depth over each whole faint
     * square (Conker's floating dust shares an atlas with cut-out scenery
     * and punched square holes in smoke drawn behind it, 2026-10-28). */
    if (i == s_cut_n || !g_pb.blend_enable || g_pb.prim == NV_PRIM_POINTS)
        return -1;
    if (g_pb.texs[0].width < CUT_MIN_SIDE
        || g_pb.texs[0].height < CUT_MIN_SIDE) {
        s_stat.cutout_tiny++;           /* no shape to cut out: not a match */
        return -1;
    }
    return (int)i;
}

/* The second, depth-only draw of the batch d3d_draw just drew (everything
 * else still bound): no colour writes, depth written, alpha-tested as the
 * cut-out pass of entry c was. The stencil test stays (Conker's wire passes
 * test ALWAYS and replace with 0) but writes nothing, so ops that count are
 * not applied twice. */
static void cutout_depth(GpuConsts *k, int c, uint32_t nidx)
{
    ID3D11DepthStencilState *ds;
    uint32_t mask = g_pb.depth_mask, wmask = g_pb.stencil_wmask;

    if (!s_bs_no_colour) {
        D3D11_BLEND_DESC d;
        memset(&d, 0, sizeof d);        /* blend off, write mask 0 */
        if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_bs_no_colour)))
            return;
    }
    k->mode[2] = s_cut[c].func;
    k->mode[3] = s_cut[c].ref;
    if (!consts_put(k))
        return;
    consts_bind_vs();                   /* the ring's piece, or s_cb as before */
    consts_bind_ps();
    g_pb.depth_mask = 1;
    g_pb.stencil_wmask = 0;
    ds = ds_state();
    g_pb.depth_mask = mask;
    g_pb.stencil_wmask = wmask;
    if (!ds)
        return;
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_no_colour, NULL,
                                        0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, ds,
            g_pb.stencil_ref & 0xFFu);
    ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
    s_stat.cutout_draws++;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     cut-out depth pass: tex %08X alpha"
                " func %X ref %02X%c", s_cut[c].offset, s_cut[c].func,
                s_cut[c].ref, 10);
}

/* "What is at this pixel" (pixel_probe.h, NV_HOST_FX_PROBE): the draws of one
 * frame between the start and the end mark, each with its own query. */
#define PROBE_DRAWS 8192
typedef struct {
    ID3D11Query *q;                     /* kept from probe to probe */
    uint32_t seq, addr, who, num;       /* addr: the surface it drew into */
    int solid;
    char src[4];
    Texture tex[4];
} ProbeDraw;
static ProbeDraw *s_probe;
static int      s_probe_state;          /* 0 idle, 1 between the marks, 2 waiting for the GPU */
static uint32_t s_probe_n, s_probe_seen, s_probe_addr;
static float    s_probe_x, s_probe_y;   /* guest pixels */
static uint32_t s_who_kind, s_who_num;  /* NV_HOST_FX_WHO */

/* The batch d3d_draw is about to draw (everything bound), first into nothing
 * at the probed pixel: before the real draw, so its own depth is not there
 * yet. The state it changes is put back. A count the title has running may
 * see one pixel more. */
static void probe_draw(int si, uint32_t nidx, uint32_t bound,
                       const D3D11_RECT *sc, ID3D11BlendState *bs,
                       const float *bf, ID3D11DepthStencilState *ds)
{
    uint32_t mask = g_pb.depth_mask, wmask = g_pb.stencil_wmask;
    ID3D11DepthStencilState *dsn;
    D3D11_QUERY_DESC qd;
    ProbeDraw *p;
    D3D11_RECT r;
    int st;

    s_probe_seen++;
    if (s_off.on || !(g_pb.color_mask & 0x00010101u)
        || s_probe_n >= PROBE_DRAWS)
        return;                         /* another picture's, or no colour */
    r.left = (LONG)(s_probe_x * surf_sx(si));
    r.top = (LONG)(s_probe_y * surf_sy(si));
    r.right = r.left + 1;
    r.bottom = r.top + 1;
    if (r.left < sc->left || r.left >= sc->right || r.top < sc->top
        || r.top >= sc->bottom)
        return;
    if (!s_bs_no_colour) {
        D3D11_BLEND_DESC d;
        memset(&d, 0, sizeof d);        /* blend off, write mask 0 */
        if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_bs_no_colour)))
            return;
    }
    p = &s_probe[s_probe_n];
    if (!p->q) {
        qd.Query = D3D11_QUERY_OCCLUSION;
        qd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &p->q))) {
            p->q = NULL;
            return;
        }
    }
    if (ds)                             /* ds_state may drop its oldest */
        ID3D11DepthStencilState_AddRef(ds);
    g_pb.depth_mask = 0;
    g_pb.stencil_wmask = 0;
    dsn = ds_state();
    g_pb.depth_mask = mask;
    g_pb.stencil_wmask = wmask;
    if (!dsn) {
        if (ds)
            ID3D11DepthStencilState_Release(ds);
        return;
    }
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_no_colour, NULL,
                                        0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, dsn,
            g_pb.stencil_ref & 0xFFu);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &r);
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)p->q);
    ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)p->q);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, sc);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, ds,
            g_pb.stencil_ref & 0xFFu);
    if (ds)
        ID3D11DepthStencilState_Release(ds);
    p->seq = s_probe_seen;
    p->addr = s_surf[si].addr;
    p->who = s_who_kind;
    p->num = s_who_num;
    p->solid = !g_pb.blend_enable && g_pb.depth_mask;
    for (st = 0; st < 4; st++) {
        p->src[st] = (bound & (0x111u << st)) ? s_tex_src[st] : '-';
        p->tex[st] = g_pb.texs[st];
    }
    s_probe_n++;
}

/* A merged batch (g_pb.merge_part) that gets the cut-out depth pass: each
 * part drawn and then drawn into depth before the next part's colour, as the
 * title's own batches were, so overlapping strands hide each other as they
 * did. The batch's setup stays shared; the depth draws read their alpha test
 * from a second constant buffer. end[p] = where part p's indices end in the
 * bound index list. 0 when nothing was drawn: draw the batch whole. */
static int cutout_parts(GpuConsts *k, int c, const uint32_t *end,
                         uint32_t nparts, ID3D11BlendState *bs,
                         const float *bf, ID3D11DepthStencilState *ds)
{
    static ID3D11Buffer *cb_cut;
    ID3D11DepthStencilState *dsc;
    GpuConsts kc = *k;
    uint32_t mask = g_pb.depth_mask, wmask = g_pb.stencil_wmask;
    uint32_t p, start = 0, ref = g_pb.stencil_ref & 0xFFu;
    int cut_bound = 0;

    if (!s_bs_no_colour) {
        D3D11_BLEND_DESC d;
        memset(&d, 0, sizeof d);        /* blend off, write mask 0 */
        if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_bs_no_colour)))
            return 0;
    }
    if (!cb_cut) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof(GpuConsts);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &cb_cut)))
            return 0;
    }
    kc.mode[2] = s_cut[c].func;
    kc.mode[3] = s_cut[c].ref;
    if (!buf_fill(cb_cut, &kc, sizeof kc))
        return 0;
    g_pb.depth_mask = 1;
    g_pb.stencil_wmask = 0;
    dsc = ds_state();
    g_pb.depth_mask = mask;
    g_pb.stencil_wmask = wmask;
    if (!dsc)
        return 0;
    for (p = 0; p < nparts; start = end[p++]) {
        uint32_t cnt = end[p] - start;
        if (!cnt)
            continue;
        if (cut_bound) {
            ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFFu);
            ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, ds, ref);
            consts_bind_vs();           /* the batch's cbuffer C again */
            consts_bind_ps();
        }
        ID3D11DeviceContext_DrawIndexed(s_ctx, cnt, start, 0);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_no_colour, NULL,
                                            0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, dsc, ref);
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &cb_cut);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &cb_cut);
        ID3D11DeviceContext_DrawIndexed(s_ctx, cnt, start, 0);
        cut_bound = 1;
        s_stat.cutout_draws++;
    }
    return 1;
}

/* RECOMP_BOOST_NEAREST (on; =0 off, =2 on even frames only, for the
 * held-picture check): a shadow projected onto the scene -- a multiply pass
 * (DST_COLOR x ZERO, or ZERO x SRC_COLOR) reading a boosted surface
 * (xbox_SetSurfaceBoost), depth tested, depth not written -- darkens each
 * pixel once, from the nearest of its own triangles there. Conker's shadow
 * receivers hold the floor and the rug laid over it a few units higher, and
 * both passed the depth test (the rug's own draw leaves the floor's depth),
 * so under the rug the shadow fell twice at two heights: a dark one and a
 * lighter copy beside it (Berri's dance, user 2026-11-06). The original does
 * it too; the blurred 128-pixel shadow hid it. Two draws: the batch writes
 * its depth into s_near (R32F, blend MIN: the nearest), then draws with
 * every fragment behind that discarded (shader tnear). Only for boosted
 * surfaces: a title's original-size shadows stay as they were. */
static int s_near_on = -1;
static struct {
    uint32_t w, h;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
} s_near;
static ID3D11BlendState *s_bs_min;

static int receiver_draw(int si, int zi, uint32_t bound, uint32_t nidx,
                         ID3D11BlendState *bs, const float *bf)
{
    static const float far1[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    ID3D11ShaderResourceView *none = NULL;
    D3D11_TEXTURE2D_DESC td;
    int st, boosted = 0;

    if (s_near_on < 0) {
        const char *e = getenv("RECOMP_BOOST_NEAREST");
        UINT fs = 0;
        s_near_on = !(e && e[0] == '0') ? 1 + (e && e[0] == '2') : 0;
        /* MIN on an R32F target: required from feature level 10.1. */
        if (s_near_on && (FAILED(ID3D11Device_CheckFormatSupport(s_dev,
                              DXGI_FORMAT_R32_FLOAT, &fs))
                          || !(fs & D3D11_FORMAT_SUPPORT_BLENDABLE)))
            s_near_on = 0;
    }
    if (!s_near_on || (s_near_on == 2 && (g_pb.flips & 1)) || zi < 0
        || !g_pb.blend_enable || !g_pb.depth_test || g_pb.depth_mask
        || g_pb.stencil_test || g_pb.merge_nparts > 1
        || !((g_pb.blend_sfactor == 0x306 && g_pb.blend_dfactor == 0)
             || (g_pb.blend_sfactor == 0 && g_pb.blend_dfactor == 0x300)))
        return 0;
    for (st = 0; st < 4; st++)
        if (((bound >> st) & 1u) && s_tex_src[st] == 'S'
            && s_tex_slot[st] >= 0 && s_surf[s_tex_slot[st]].boost)
            boosted = 1;
    if (!boosted)
        return 0;

    ID3D11Texture2D_GetDesc(s_surf[si].tex, &td);
    if (!s_near.tex || s_near.w != td.Width || s_near.h != td.Height) {
        D3D11_TEXTURE2D_DESC nd;
        if (s_near.srv) ID3D11ShaderResourceView_Release(s_near.srv);
        if (s_near.rtv) ID3D11RenderTargetView_Release(s_near.rtv);
        if (s_near.tex) ID3D11Texture2D_Release(s_near.tex);
        memset(&s_near, 0, sizeof s_near);
        memset(&nd, 0, sizeof nd);
        nd.Width = td.Width;
        nd.Height = td.Height;
        nd.MipLevels = 1;
        nd.ArraySize = 1;
        nd.Format = DXGI_FORMAT_R32_FLOAT;
        nd.SampleDesc.Count = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &nd, NULL, &s_near.tex))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                    (ID3D11Resource *)s_near.tex, NULL, &s_near.rtv))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_near.tex, NULL, &s_near.srv))) {
            if (s_near.rtv) ID3D11RenderTargetView_Release(s_near.rtv);
            if (s_near.tex) ID3D11Texture2D_Release(s_near.tex);
            memset(&s_near, 0, sizeof s_near);
            s_near_on = 0;
            return 0;
        }
        s_near.w = td.Width;
        s_near.h = td.Height;
    }
    if (!s_bs_min) {
        D3D11_BLEND_DESC d;
        memset(&d, 0, sizeof d);
        d.RenderTarget[0].BlendEnable = TRUE;
        d.RenderTarget[0].SrcBlend = d.RenderTarget[0].SrcBlendAlpha
                                   = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = d.RenderTarget[0].DestBlendAlpha
                                    = D3D11_BLEND_ONE;
        d.RenderTarget[0].BlendOp = d.RenderTarget[0].BlendOpAlpha
                                  = D3D11_BLEND_OP_MIN;
        d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
        if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_bs_min))) {
            s_bs_min = NULL;
            s_near_on = 0;
            return 0;
        }
    }

    /* 1: the nearest depth of the batch's own fragments that pass. */
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_near.rtv, far1);
    s_cbd.tnear[0] = 1.0f;
    s_cbd.tnear[1] = 0.0f;
    if (!tclamp_upload())
        return 0;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_near.rtv,
                                           s_zeta[zi].dsv);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_bs_min, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
    /* 2: the batch as the title drew it, at that depth only. */
    s_cbd.tnear[0] = 0.0f;
    s_cbd.tnear[1] = 1.0f;
    tclamp_upload();
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_surf[si].rtv,
                                           s_zeta[zi].dsv);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 15, 1, &s_near.srv);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 15, 1, &none);
    s_cbd.tnear[1] = 0.0f;
    s_stat.near_draws++;
    return 1;
}

static void d3d_draw(void)
{
    static int ready = -1, no_rc = -1, no_vsh = -1;
    static GpuConsts k;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    ID3D11ShaderResourceView *srv[4] = {NULL, NULL, NULL, NULL};
    /* Volume textures go to t7-t10 (Texture3D in the shader); mode.y bits
     * 4-7 say which stages read there. */
    ID3D11ShaderResourceView *vsrv[4] = {NULL, NULL, NULL, NULL};
    ID3D11ShaderResourceView *csrv[4] = {NULL, NULL, NULL, NULL};
    ID3D11SamplerState *samp[4] = {NULL, NULL, NULL, NULL};
    /* Animated light maps' other pictures (stage_lightmap), t19-t22. */
    ID3D11ShaderResourceView *lmix[4] = {NULL, NULL, NULL, NULL};
    const Nv2aVshOutput *verts = s_bv;
    float bf[4];
    uint32_t n, i, nidx, bpp, bound = 0, stride = sizeof(Nv2aVshOutput);
    uint32_t offset = 0, ib_offset = 0, path, rtt;
    int strip = 0;
    int si, st, combiners, program, zi, cut, movie43, layout, moviefill = 0;
    float lay_a = 0.0f, lay_s = 1.0f, lay_gl = 0.0f, lay_gr = 0.0f;
    ID3D11BlendState *bs;
    ID3D11DepthStencilState *ds;
    ID3D11RasterizerState *rs;
    ID3D11VertexShader *gvs = NULL;     /* the program on the GPU */
    ID3D11VertexShader *lit_vs;         /* per-pixel lighting's pair, */
    ID3D11PixelShader *lit_ps;          /*   when this batch uses it */
    ID3D11PixelShader *water_ps = NULL; /* better water's (s_hlsl_water) */
    ID3D11PixelShader *mask_ps = NULL;  /* the water debug view's */
    int water_cs = -1;                  /* the stage reading the copy then */
    WFlowState *wflow = NULL;           /* its ripples' flow (K_FLOW) */
    RipView *wrip = NULL;               /* its view's ring sheet (K_RING) */
    int wcaus = 0;                      /* light ripples on its bed (K_CAUS) */
    uint64_t ct_draw0;

    s_stat.batches++;
    if (ready < 0)
        ready = draw_setup();
    if (no_rc < 0)
        no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    if (no_vsh < 0)
        no_vsh = getenv("RECOMP_NO_VSH") != NULL;
    if (!ready || g_pb.idx_count < (g_pb.prim == NV_PRIM_POINTS ? 1u : 3u))
        return;
    /* RECOMP_SKIP_TEX=<addr>[,<addr>...] (hex): leave out every batch whose
     * combiner stages sample one of those textures, to see which batch
     * draws something on screen. Debug only. */
    {
        static uint32_t skip[8];
        static int nskip = -1;
        if (nskip < 0) {
            const char *e = getenv("RECOMP_SKIP_TEX");
            nskip = 0;
            while (e && *e && nskip < 8) {
                char *end;
                skip[nskip++] = (uint32_t)strtoul(e, &end, 16);
                e = *end == ',' ? end + 1 : end;
                if (end == e && *e) break;
            }
        }
        for (st = 0; nskip && st < 4; st++) {
            int j;
            if (!((g_pb.rc.stage_program >> (st * 5)) & 0x1F))
                continue;
            for (j = 0; j < nskip; j++)
                if (g_pb.texs[st].offset == skip[j])
                    return;
        }
    }
    program = (g_pb.xf_mode & 3) == 2 && !no_vsh;
    if (!program && !pb_batch_screen_space()) {
        s_stat.skip_not_screen++;
        return;
    }
    bpp = pb_surface_bpp();
    si = bpp == 2 || bpp == 4 ? surface_current() : -1;
    if (si < 0) {
        s_stat.skip_surface++;
        return;
    }
    combiners = g_pb.rc_seen && !no_rc;
    n = g_pb.idx_count;
    memset(&k, 0, sizeof k);
    memset(&s_cbd, 0, sizeof s_cbd);
    s_rtt_target = si;
    s_draw_seq++;
    nv2a_cring_draw_begin();            /* wraps the constant ring between draws only */

    if (program || combiners) {
        /* Through the title's own program, or the fixed-function vertex
         * built the way the combiner path takes it. Every stage the program
         * samples is bound; coordinates are normalised for swizzled and DXT
         * formats and texels otherwise (rc_texel). */
        const Nv2aVshOutput *ftv = NULL;
        if (program && g_pb_ftrace == 2 && getenv("RECOMP_FTRACE_GPU")) {
            /* A traced frame with RECOMP_FTRACE_GPU draws on the GPU; the
             * CPU's vertices are for the trace's lines and, with
             * RECOMP_VSH_GPU_CHECK, the CPU/GPU comparison. */
            ftv = pb_transform_batch();
            if (ftv)
                vsh_gpu_check(ftv, n);
        }
        if (program && (gvs = vsh_gpu_begin(n)) != NULL) {
            verts = ftv;
        } else if (program) {
            verts = ftv ? ftv : pb_transform_batch();
            if (!verts) {
                s_stat.skip_program++;
                return;
            }
            if (!ftv)
                vsh_gpu_check(verts, n);
        } else {
            for (i = 0; i < n; i++)
                pb_fixed_vertex(g_pb.idx[i], &s_bv[i]);
        }
        uint64_t ct0;
        if (!gvs)
            mark_unclipped(verts, n);
        s_rtt_vk = gvs ? 'G' : program ? 'C' : 'F';
        s_rtt_n = n;
        s_rtt_verts = gvs ? verts : program ? verts : s_bv;
        path = combiners ? PATH_COMBINERS : PATH_MODULATE;
        s_rtt_path = path;
        ct0 = ct_now();
        if (combiners && pb_dot_modes_on()) {
            s_cbd.tdot[0] = g_pb.dot_rgb_mapping;
            s_cbd.tdot[1] = 1;
        }
        for (st = 0; st < 4; st++) {
            uint32_t m = (g_pb.rc.stage_program >> (st * 5)) & 0x1F;
            const Texture *t = &g_pb.texs[st];
            int dot = combiners && s_cbd.tdot[1] && st > 0
                      && (m == 17 || (m == 9 && st >= 2));
            /* The dot-product stages read their input stage's colour
             * (stage_fetch0); DOT_ST also samples, at the dots. */
            if (dot)
                k.bsc[st][2] = (float)pb_rc_input_stage(st);
            /* Without combiners only stage 0 is sampled (xf_rows). Bump-env
             * stages (6, 7) sample too, at coordinates the shader shifts. */
            if (combiners ? !((m >= 1 && m <= 3) || m == 6 || m == 7
                              || (dot && m == 9)) : st != 0)
                continue;
            if (m == 6 || m == 7) {
                memcpy(k.bmat[st], t->bump_mat, sizeof k.bmat[st]);
                k.bsc[st][0] = t->bump_scale;
                k.bsc[st][1] = t->bump_offset;
                k.bsc[st][2] = (float)pb_rc_input_stage(st);
            }
            srv[st] = texture_stage(st, &rtt, combiners && m == 2);
            samp[st] = srv[st] ? sampler_stage(st, combiners) : NULL;
            /* A cube map is read by the combiner path only (stage_fetch);
             * elsewhere it stays unbound and reads white, as before. */
            if (!samp[st] || ((rtt & TEX_CUBE) && !combiners)) {
                srv[st] = NULL;
                samp[st] = NULL;
                continue;
            }
            bound |= 1u << st;
            k.bsc[st][3] = (float)s_tex_sgn[st];
            if (rtt & TEX_VOLUME) {
                vsrv[st] = srv[st];
                srv[st] = NULL;
                bound |= 16u << st;
            }
            if (rtt & TEX_CUBE) {
                csrv[st] = srv[st];
                srv[st] = NULL;
                bound |= 256u << st;
                s_stat.cube_binds++;
            }
            k.tscale[st][0] = tex_size_from_format(t->color)
                              ? 1.0f : 1.0f / (float)t->width;
            k.tscale[st][1] = tex_size_from_format(t->color)
                              ? 1.0f : 1.0f / (float)t->height;
            k.tscale[st][2] = (rtt & RTT_ALPHA_ONE) ? 1.0f : 0.0f;
            k.tscale[st][3] = (rtt & RTT_SWAP_RB) ? 1.0f : 0.0f;
            if (rtt & RTT_DIRECT)
                tclamp_stage(&k, st);
            if (rtt & RTT_FILL)
                memcpy(s_cbd.tfill[st], s_rtt_fill[st],
                       sizeof s_cbd.tfill[st]);
            if (combiners && !(rtt & ~(uint32_t)TEX_VOLUME))
                stage_lightmap(st, &lmix[st]);
        }
        ct_add(CT_TEXTURES, ct0);
        if (g_pb.alpha_test) {
            k.mode[2] = g_pb.alpha_func;
            k.mode[3] = g_pb.alpha_ref & 0xFF;
        }
        if (combiners)
            consts_combiners(&k);
    } else {
        /* raster_indexed: stage 0 when every vertex carries texcoords for
         * it, in texels; flat colour otherwise. */
        int textured = 1;
        for (i = 0; i < n; i++) {
            float c[4], uv[2];
            Nv2aVshOutput *v = &s_bv[i];
            memset(v, 0, sizeof *v);
            s_bv_ok[i] = pb_fetch_attr(&g_pb.attr[0], g_pb.idx[i], v->pos)
                         ? BV_OK : 0;
            v->pos[2] = 0.0f;
            v->pos[3] = 1.0f;
            if (!pb_fetch_color(g_pb.idx[i], c))
                c[0] = c[1] = c[2] = c[3] = 1.0f;
            memcpy(v->d0, c, sizeof c);
            if (pb_fetch_texcoord(g_pb.idx[i], uv)) {
                v->tex[0][0] = uv[0];
                v->tex[0][1] = uv[1];
            } else {
                textured = 0;
            }
        }
        path = PATH_FLAT;
        if (textured) {
            s_rtt_vk = 'R';
            s_rtt_n = n;
            s_rtt_verts = s_bv;
            s_rtt_path = PATH_FLAT;
            srv[0] = texture_stage(0, &rtt, 0);
            samp[0] = srv[0] && !(rtt & TEX_CUBE) ? sampler_stage(0, 0) : NULL;
            if (samp[0]) {
                bound = 1;
                k.bsc[0][3] = (float)s_tex_sgn[0];
                k.tscale[0][0] = 1.0f / (float)g_pb.texs[0].width;
                k.tscale[0][1] = 1.0f / (float)g_pb.texs[0].height;
                k.tscale[0][2] = (rtt & RTT_ALPHA_ONE) ? 1.0f : 0.0f;
                k.tscale[0][3] = (rtt & RTT_SWAP_RB) ? 1.0f : 0.0f;
                if (rtt & RTT_DIRECT)
                    tclamp_stage(&k, 0);
                if (rtt & RTT_FILL)
                    memcpy(s_cbd.tfill[0], s_rtt_fill[0],
                           sizeof s_cbd.tfill[0]);
            } else {
                srv[0] = NULL;
            }
        }
    }

    if (gvs) {
        strip = gpu_strip(path, n);
        nidx = strip ? n : vsh_gpu_index_list(n);
    } else {
        nidx = build_triangles(verts, n);
        vis_note_batch(verts, n, nidx);
    }
    if ((!gvs || verts) && g_pb_ftrace == 2) {
        /* What this batch draws where, from which textures: the GPU-side
         * counterpart of sw_draw's trace, for runs without the software
         * path. Screen box and texture coordinate ranges are over the
         * batch's vertices (positions in surface pixels, as the vertex
         * shader takes them; coordinates as the pixel shader gets them). */
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (i = 0; i < n; i++) {
            float x = verts[i].pos[0], y = verts[i].pos[1];
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
        /* RECOMP_FTRACE_DUMP_BIG=1: a blended batch whose drawn triangles
         * (after clipping) cover more than 200x150 surface pixels gets its
         * target dumped before and after (ftdump_big), to find which batch
         * paints something large. */
        s_ftdump_big = 0;
        if (g_pb.blend_enable && getenv("RECOMP_FTRACE_DUMP_BIG")) {
            float d0 = 1e30f, d1 = -1e30f, e0 = 1e30f, e1 = -1e30f;
            /* On the GPU path s_ib holds the batch's own indices and the
             * GPU clips: the whole batch's box stands in. */
            if (gvs) {
                d0 = x0; d1 = x1; e0 = y0; e1 = y1;
            }
            for (i = 0; !gvs && i < nidx; i++) {
                const Nv2aVshOutput *p = s_ib[i] < n ? &verts[s_ib[i]]
                                                     : &s_cv[s_ib[i] - n];
                if (p->pos[0] < d0) d0 = p->pos[0];
                if (p->pos[0] > d1) d1 = p->pos[0];
                if (p->pos[1] < e0) e0 = p->pos[1];
                if (p->pos[1] > e1) e1 = p->pos[1];
            }
            if (d0 < 0) d0 = 0;
            if (e0 < 0) e0 = 0;
            if (d1 > (float)g_pb.clip_w) d1 = (float)g_pb.clip_w;
            if (e1 > (float)g_pb.clip_h) e1 = (float)g_pb.clip_h;
            if (d1 - d0 > 200.0f && e1 - e0 > 150.0f) {
                s_ftdump_big = 1;
                fprintf(stderr, "[FTRACE] big draw: x %.0f..%.0f y %.0f..%.0f%c",
                        d0, d1, e0, e1, 10);
            }
        }
        fprintf(stderr, "[FTRACE] d3d %s n %u surf %08X slot %d %ux%u+%u+%u"
                " | box x %.1f..%.1f y %.1f..%.1f | blend %u %X/%X eq %X"
                " | z %u st %u at %u | tris %u prim %u%c",
                path == PATH_FLAT ? "FLAT" : gvs ? "PRG/GPU" : program ? "PRG"
                                                                     : "RC", n,
                g_pb.color_offset, si, g_pb.clip_w, g_pb.clip_h,
                g_pb.clip_x, g_pb.clip_y, x0, x1, y0, y1, g_pb.blend_enable,
                g_pb.blend_sfactor, g_pb.blend_dfactor, g_pb.blend_equation,
                g_pb.depth_test, g_pb.stencil_test, g_pb.alpha_test,
                nidx / 3, g_pb.prim, 10);
        if (program) {
            /* Which vertex program, and whether it is a lit one
             * (nv2a_vsh_lit.c): which program draws what, from a trace
             * with `wireframe models` marks. */
            uint32_t pc;
            uint64_t ph;
            const Nv2aVshIns *pi = nv2a_vsh_decoded(&pc, &ph);
            if (pi) {
                Nv2aVshLit pl;
                char pd[200];
                if (nv2a_vsh_lit_scan(pi, pc, nv2a_vsh_lit_regs(), &pl))
                    nv2a_vsh_lit_describe(&pl, pd, sizeof pd);
                else
                    snprintf(pd, sizeof pd, "not lit");
                fprintf(stderr, "[FTRACE]     vsh %016llX (%u instructions):"
                        " %s%c", (unsigned long long)ph, pc, pd, 10);
            }
        }
        {   /* Depth against the depth range and the zeta format (Z16 or
             * Z24): a batch outside the range is culled (raster_state). */
            float z0 = 1e30f, z1 = -1e30f, w0 = 1e30f, w1 = -1e30f;
            for (i = 0; i < n; i++) {
                if (verts[i].pos[2] < z0) z0 = verts[i].pos[2];
                if (verts[i].pos[2] > z1) z1 = verts[i].pos[2];
                if (verts[i].pos[3] < w0) w0 = verts[i].pos[3];
                if (verts[i].pos[3] > w1) w1 = verts[i].pos[3];
            }
            fprintf(stderr, "[FTRACE]     depth %g..%g w %g..%g | range"
                    " %g..%g Z%d%c", z0, z1, w0, w1, g_pb.clip_min,
                    g_pb.clip_max, zeta_format() == 1 ? 16 : 24, 10);
        }
        /* RECOMP_FTRACE_VERTS=1: every vertex of a small batch (at most
         * 256): the title's position (attribute 0), the screen position
         * and stage 0's coordinates, to see what a pass covers (two layers
         * at different heights, ...). */
        if (n <= 256 && getenv("RECOMP_FTRACE_VERTS")) {
            for (i = 0; i < n; i++) {
                float a[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                pb_fetch_attr(&g_pb.attr[0], g_pb.idx[i], a);
                fprintf(stderr, "[FTRACE]     v%u in %g %g %g | pos %.1f %.1f"
                        " %g w %g | t0 %g %g %g %g%c", i, a[0], a[1], a[2],
                        verts[i].pos[0], verts[i].pos[1], verts[i].pos[2],
                        verts[i].pos[3], verts[i].tex[0][0],
                        verts[i].tex[0][1], verts[i].tex[0][2],
                        verts[i].tex[0][3], 10);
            }
        }
        fprintf(stderr, "[FTRACE]     cmask %08X | stencil func %X ref %02X"
                " r %02X w %02X op %X/%X/%X | alpha func %X ref %02X | zmask"
                " %u zfunc %X | d0 %.2f %.2f %.2f %.2f%c", g_pb.color_mask,
                g_pb.stencil_func, g_pb.stencil_ref & 0xFF,
                g_pb.stencil_rmask & 0xFF, g_pb.stencil_wmask & 0xFF,
                g_pb.stencil_op_fail, g_pb.stencil_op_zfail,
                g_pb.stencil_op_zpass, g_pb.alpha_func, g_pb.alpha_ref & 0xFF,
                g_pb.depth_mask, g_pb.depth_func, verts[0].d0[0],
                verts[0].d0[1], verts[0].d0[2], verts[0].d0[3], 10);
        if (g_pb.cull_enable)
            fprintf(stderr, "[FTRACE]     cull face %X front %X%c",
                    g_pb.cull_face, g_pb.front_face, 10);
        if (g_pb.prim == NV_PRIM_POINTS) {
            float p0 = 1e30f, p1 = -1e30f;
            for (i = 0; i < n; i++) {
                if (verts[i].pts < p0) p0 = verts[i].pts;
                if (verts[i].pts > p1) p1 = verts[i].pts;
            }
            fprintf(stderr, "[FTRACE]     points: oPts %.2f..%.2f | params %u"
                    " sprite %u size %u/8 | %u drawn%c", p0, p1,
                    g_pb.point_params_enable, g_pb.point_sprite,
                    g_pb.point_size, nidx / 6, 10);
        }
        if (path == PATH_COMBINERS) {
            /* The combiner setup: which registers each stage reads. */
            uint32_t s, ns = g_pb.rc.control & 0xFF;
            fprintf(stderr, "[FTRACE]     rc prog %05X control %X final"
                    " %08X %08X fc0 %08X fc1 %08X | d1 %.2f %.2f %.2f %.2f%c",
                    g_pb.rc.stage_program, g_pb.rc.control, g_pb.rc.final0,
                    g_pb.rc.final1, g_pb.rc.final_c0, g_pb.rc.final_c1,
                    verts[0].d1[0], verts[0].d1[1], verts[0].d1[2],
                    verts[0].d1[3], 10);
            for (s = 0; s < ns && s < 8; s++)
                fprintf(stderr, "[FTRACE]     rc %u: rgb %08X->%05X a %08X->"
                        "%05X c0 %08X c1 %08X%c", s, g_pb.rc.color_icw[s],
                        g_pb.rc.color_ocw[s], g_pb.rc.alpha_icw[s],
                        g_pb.rc.alpha_ocw[s], g_pb.rc.factor0[s],
                        g_pb.rc.factor1[s], 10);
        }
        for (st = 0; st < 4; st++) {
            const Texture *t = &g_pb.texs[st];
            float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
            uint32_t m = (g_pb.rc.stage_program >> (st * 5)) & 0x1F;
            /* Unbound stages too, when the program uses them: a stage the
             * GPU could not make a texture of is the first thing to know. */
            if (!(bound & (1u << st)) && !(combiners && m))
                continue;
            if (!(bound & (1u << st)))
                fprintf(stderr, "[FTRACE]     t%d unbound mode %u (%c)%c", st,
                        m, s_tex_src[st], 10);
            for (i = 0; i < n; i++) {
                float u = verts[i].tex[st][0], v = verts[i].tex[st][1];
                if (u < u0) u0 = u;
                if (u > u1) u1 = u;
                if (v < v0) v0 = v;
                if (v > v1) v1 = v;
            }
            fprintf(stderr, "[FTRACE]     t%d %c", st, s_tex_src[st]);
            if (s_tex_src[st] == 'S')
                fprintf(stderr, "%d", s_tex_slot[st]);
            fprintf(stderr, " %08X fmt %02X %ux%ux%u pitch %u | u %.2f..%.2f"
                    " v %.2f..%.2f q0 %.2f | addr %u/%u filter %08X%c",
                    t->offset, t->color, t->width, t->height,
                    t->depth ? t->depth : 1, t->pitch, u0,
                    u1, v0, v1, verts[0].tex[st][3], t->addr_u, t->addr_v,
                    t->filter, 10);
            if (combiners && (m == 6 || m == 7)) {
                /* Bump-env takes the coordinates as they are, with no
                 * divide by q: its q range says whether that matters. */
                float q0 = 1e30f, q1 = -1e30f;
                for (i = 0; i < n; i++) {
                    if (verts[i].tex[st][3] < q0) q0 = verts[i].tex[st][3];
                    if (verts[i].tex[st][3] > q1) q1 = verts[i].tex[st][3];
                }
                fprintf(stderr, "[FTRACE]     t%d bump mat %g %g %g %g scale %g"
                        " offset %g from t%u | q %.2f..%.2f%c", st,
                        t->bump_mat[0], t->bump_mat[1], t->bump_mat[2],
                        t->bump_mat[3], t->bump_scale, t->bump_offset,
                        pb_rc_input_stage(st), q0, q1, 10);
            }
        }
        if (program) {
            /* What the program was fed: each attribute with an array (format
             * and its value at the first vertex), then every constant that
             * changed since the last traced program batch (all non-zero ones
             * at the first). A skinned model's bone palette shows up as the
             * block of constants uploaded before its batches; whether those
             * matrices differ from one another, and from frame to frame, tells
             * a model the title never posed from one we pose wrongly. */
            static float prev[NV2A_VSH_CONSTANTS][4];
            static int have_prev;
            uint32_t at, r, changed = 0;
            float d[4];
            for (at = 0; at < NV_VERTEX_ATTRS; at++) {
                const VertexAttr *va = &g_pb.attr[at];
                if (!va->size || !va->stride)
                    continue;
                pb_fetch_attr(va, g_pb.idx[0], d);
                fprintf(stderr, "[FTRACE]     attr %u type %u size %u stride %u"
                        " @%08X: v0 %g %g %g %g%c", at, va->type, va->size,
                        va->stride, va->offset, d[0], d[1], d[2], d[3], 10);
            }
            for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
                const float *c = nv2a_vsh_constant(r);
                if (have_prev ? !memcmp(c, prev[r], sizeof prev[r])
                              : !(c[0] || c[1] || c[2] || c[3]))
                    continue;
                changed++;
                fprintf(stderr, "[FTRACE]     c[%u] %g %g %g %g%c", r, c[0],
                        c[1], c[2], c[3], 10);
                memcpy(prev[r], c, sizeof prev[r]);
            }
            if (!have_prev)
                for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
                    memcpy(prev[r], nv2a_vsh_constant(r), sizeof prev[r]);
            have_prev = 1;
            fprintf(stderr, "[FTRACE]     %u constants changed%c", changed, 10);
        }
        if (program && n) {
            /* The colour outputs' alpha over the whole batch: a layer that
             * takes its strength from oD0.a (Conker's water glints, added
             * with SRC_ALPHA/ONE) draws nothing if the program never lifts
             * it off zero, and verts[0] alone cannot say that. */
            float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f;
            uint32_t top = 0, want, ts;
            const char *e;
            for (i = 0; i < n; i++) {
                if (verts[i].d0[3] < a0) a0 = verts[i].d0[3];
                if (verts[i].d0[3] > a1) { a1 = verts[i].d0[3]; top = i; }
                if (verts[i].d1[3] < b0) b0 = verts[i].d1[3];
                if (verts[i].d1[3] > b1) b1 = verts[i].d1[3];
            }
            fprintf(stderr, "[FTRACE]     d0.a %.3f..%.3f (top vertex %u)"
                    " d1.a %.3f..%.3f%c", a0, a1, top, b0, b1, 10);
            /* RECOMP_FRAME_TRACE_VSTEP=<texture address>: a traced program
             * batch that binds that texture on any stage runs its top-alpha
             * vertex through the program again, instruction by instruction
             * ([VSTEP]), on GPU runs where the pixel probe cannot reach. */
            e = getenv("RECOMP_FRAME_TRACE_VSTEP");
            want = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
            for (ts = 0; want && ts < 4; ts++)
                if ((bound & (1u << ts)) && g_pb.texs[ts].offset == want) {
                    float in[NV2A_VSH_INPUTS][4];
                    uint32_t at;
                    for (at = 0; at < NV2A_VSH_INPUTS; at++)
                        pb_fetch_attr(&g_pb.attr[at], g_pb.idx[top], in[at]);
                    nv2a_vsh_trace((const float (*)[4])in);
                    /* And every vertex as it came out (pos, w, the first
                     * two texture coordinates): enough to see where a
                     * strip leaves the screen or crosses the eye. */
                    for (i = 0; i < n; i++)
                        fprintf(stderr, "[FTRACE]     v%u pos %g %g %g w %g"
                                " | t0 %g %g %g %g | t1 %g %g %g %g%c", i,
                                verts[i].pos[0], verts[i].pos[1],
                                verts[i].pos[2], verts[i].pos[3],
                                verts[i].tex[0][0], verts[i].tex[0][1],
                                verts[i].tex[0][2], verts[i].tex[0][3],
                                verts[i].tex[1][0], verts[i].tex[1][1],
                                verts[i].tex[1][2], verts[i].tex[1][3], 10);
                    break;
                }
        }
    }
    if (!nidx)
        return;
    {
        uint64_t ct0 = ct_now();
        int ok = gvs || ring_put(&s_vb, D3D11_BIND_VERTEX_BUFFER,
                          verts, (size_t)n * sizeof(Nv2aVshOutput),
                          s_cv, (size_t)s_cv_n * sizeof(Nv2aVshOutput),
                          &offset);
        ct_add(CT_VB, ct0);
        if (!ok)
            return;
        ct0 = ct_now();
        ok = ring_put(&s_ib_ring, D3D11_BIND_INDEX_BUFFER,
                      strip ? g_pb.idx : s_ib, (size_t)nidx * 4, NULL, 0,
                      &ib_offset);
        ct_add(CT_IB, ct0);
        if (!ok)
            return;
    }

    /* Depth and stencil where raster_xf_triangle has them: on the program
     * and combiner paths, when the batch tests or writes either (the flat
     * path has no depth). */
    zi = -1;
    if (path != PATH_FLAT
        && (g_pb.depth_test || g_pb.depth_mask || g_pb.stencil_test)) {
        /* A boosted surface's buffer is made at its size. */
        if (s_surf[si].boost
            || (s_surf[si].w == ZETA_W && s_surf[si].h == ZETA_H))
            zi = zeta_current(1, s_surf[si].scaled, s_surf[si].boost,
                              s_surf[si].tw, s_surf[si].th);
        else
            s_stat.zeta_too_big++;
    }
    ds = zi >= 0 ? ds_state() : NULL;
    if (!ds)
        zi = -1;
    if (zi >= 0) {
        s_zeta[zi].used = ++s_zeta_tick;
        /* Drawn with before a full clear this frame: depth or stencil left
         * from an earlier frame (frame interpolation keeps it for replays). */
        if (s_zeta[zi].draw_flip != g_pb.flips
            && s_zeta[zi].clear_flip != g_pb.flips)
            carry_add_zeta(zi);
        s_zeta[zi].draw_flip = g_pb.flips;
    }
    if (zi >= 0 && si == s_shown)
        s_main_zi = zi;                 /* frame interpolation, NV_INTERP_BOTH */

    /* Guest pixels to clip space over the whole surface; the viewport is
     * the texture's host size, so a scaled surface draws the same picture
     * bigger. */
    k.rt[0] = 2.0f / (float)s_surf[si].w;
    k.rt[1] = -2.0f / (float)s_surf[si].h;
    k.rt[2] = -1.0f;
    k.rt[3] = 1.0f;
    /* A movie squeezed to 4:3, or a 2D piece in its guest shape
     * (NV_HOST_FX_LAYOUT): decided here, as a piece reads its x over a
     * wider range. Squeezed round host x a, guest x lands on
     * a (1 - s) + x sx s, so the guest's own width covers only a 4:3 box;
     * clip space then spans the guest x range [gl, gr] that covers the
     * whole surface, and a piece sliding in past the guest's edge shows
     * past the box (as it would past a 4:3 screen's edge) instead of being
     * cut there (Conker's lives counter at HUD Area 0 %). */
    {
        const int wide = surf_sy(si) < surf_sx(si) * 0.999f;

        movie43 = bound && wide && batch_is_movie(bound) && !movie_stretch();
        if (movie43 && !movie_fills_clip()) {
            movie43 = 0;                /* in a menu's panel: as the menu */
            s_stat.movie_part++;
        }
        if (movie43 && movie_fill()) {
            movie43 = 0;
            moviefill = 1;              /* zoomed to the width (xbox_SetMovieFill) */
        }
        layout = !movie43 && s_layout_on && wide;
    }
    if (layout) {
        const float gw = (float)s_surf[si].w, hs = surf_sx(si);
        const float gx = s_layout_abs ? s_layout_x
                       : (float)g_pb.clip_x + s_layout_x * (float)g_pb.clip_w;
        float h0, xl, xr;

        lay_s = surf_sy(si) / hs;
        lay_a = gx * hs;
        h0 = lay_a * (1.0f - lay_s);                /* guest x 0 */
        xl = -h0 / (hs * lay_s);                    /* host 0 */
        xr = ((float)s_surf[si].tw - h0) / (hs * lay_s);   /* host right */
        lay_gl = xl < 0.0f ? xl : 0.0f;
        lay_gr = xr > gw ? xr : gw;
        k.rt[0] = 2.0f / (lay_gr - lay_gl);
        k.rt[2] = -2.0f * lay_gl / (lay_gr - lay_gl) - 1.0f;
    }
    k.mode[0] = path;
    k.mode[1] = bound;
    k.zsc[0] = zeta_scale();
    if (gvs && g_pb.prim == NV_PRIM_POINTS) {
        /* vs_gpu_pts: pb_point_quad's size (SET_POINT_SIZE in 1/8 pixels,
         * or bit 0: the program's oPts.x) and point sprites (bit 1). */
        k.zsc[1] = (float)g_pb.point_size / 8.0f;
        k.zsc[2] = (float)(((g_pb.xf_mode & 3) == 2 && g_pb.point_params_enable
                            ? 1 : 0) | (g_pb.point_sprite ? 2 : 0));
    }
    lit_vs = NULL;
    lit_ps = NULL;
    {
        /* Per-pixel lighting (to-do 51 of Conker, nv2a_vsh_lit.c): a lit
         * program's triangles draw with its lit vertex shader (kind 2) and
         * the lit variant of the setup's pixel shader, both or neither: a
         * shader not ready yet keeps the batch per vertex. Decided before
         * the constants go up: zsc.w carries the lit shaders' flags
         * (s_hlsl_lit): bits 0-3 the debug view (xbox_SetLitView), bit 4
         * culling is off (so which side faces the camera matters), bit 5
         * the side the title's culling keeps is D3D's front (clockwise:
         * the base rasteriser states keep D3D's default winding), bits
         * 8-23 the blob softness (xbox_SetBlobSoftness; all of it below
         * 2^24, so the float holds it exactly). */
        int lm = gvs && g_pb.prim != NV_PRIM_POINTS ? nv2a_vsh_lit_mode() : 0;
        if (lm && !(lm == 2 && (g_pb.flips & 1))) {
            uint32_t w = nv2a_vsh_lit_word(nv2a_vsh_gpu_lit());
            if (w && path == PATH_COMBINERS) {
                ID3D11PixelShader *lps = ps_spec_lit(&k, w);
                ID3D11VertexShader *lvs =
                    (ID3D11VertexShader *)nv2a_vsh_gpu_lit_shader(0);
                if (lps && lvs) {
                    uint32_t f = ((uint32_t)nv2a_vsh_lit_view() & 15u)
                                 | nv2a_vsh_lit_soft_bits();
                    if (!g_pb.cull_enable)
                        f |= 16u | ((g_pb.cull_face == 0x405)
                                    != (g_pb.front_face != 0x900) ? 32u : 0u);
                    k.zsc[3] = (float)f;
                    lit_vs = lvs;
                    lit_ps = lps;
                    s_stat.lit_draws++;
                } else {
                    s_stat.lit_waits++;
                }
            }
        }
    }
    if (s_water.open) {
        /* NV_HOST_FX_WATER_PASS: which water this batch is (WaterState),
         * decided before the constants go up: clear water drawn by better
         * water's shader reads the back end's copy of the view in place of
         * the title's small one, 0..1 over it as the title's (the copy
         * stage's scale 1, no clamp or fill of a surface read as it is).
         * A coloured fluid the same way, with its own shader. */
        int cs = -1, cc = -1;
        uint32_t wk = bound ? batch_water_kind(bound, k.stage[0], &cs, &cc)
                            : 0;
        uint32_t word = 0;
        s_stat.water_batches[wk]++;
        if (wk) {
            water_seen();               /* a held copy is taken now */
            s_water.pass_batches++;
            word = lit_ps ? 0 : water_word(wk, cs, k.stage[0]);
            /* Clear water's ripples (p12 their strength): the mesh's flow
             * known and the ripples' shader made, else without them. */
            if (word && !(word & WATER_W_FLUID)
                && !(s_water.p[1] & NV_HOST_WATER_MASK)
                && host_float(s_water.p[12]) > 0.0f && wflow_setup()) {
                wflow = wflow_for(n);
                if (wflow && wflow_constants(wflow))
                    word |= WATER_W_FLOW;
                else
                    wflow = NULL;
            }
            /* The rings (K_RING): this view's sheet stepped this frame. */
            if (word && s_rip_view >= 0
                && !(s_water.p[1] & NV_HOST_WATER_MASK)
                && s_rip[s_rip_view].have && s_rip_cb)
                word |= WATER_W_RING;
            if (!(s_water.p[1] & NV_HOST_WATER_MASK) && water_caus(si, word))
                word |= WATER_W_CAUS;
            if (s_water.p[1] & NV_HOST_WATER_MASK && !lit_ps) {
                mask_ps = water_mask_ps(wk);
                if (mask_ps)
                    s_stat.water_masked++;
            } else if (word) {
                water_ps = ps_spec_water(&k, word);
                if (!water_ps && (word & WATER_W_CAUS)) {
                    word &= ~WATER_W_CAUS;      /* still being made */
                    water_ps = ps_spec_water(&k, word);
                }
                if (!water_ps && (word & WATER_W_RING)) {
                    word &= ~WATER_W_RING;      /* still being made */
                    water_ps = ps_spec_water(&k, word);
                }
                if (word & WATER_W_RING)
                    wrip = &s_rip[s_rip_view];
                if (!water_ps && (word & WATER_W_FLOW)) {
                    word &= ~WATER_W_FLOW;      /* still being made */
                    wflow = NULL;
                    water_ps = ps_spec_water(&k, word);
                }
                if (!water_ps)
                    wrip = NULL;
                if (water_ps) {
                    wcaus = (word & WATER_W_CAUS) != 0;
                    s_stat.caus_draws += (uint32_t)wcaus;
                    if (wflow)
                        s_stat.water_flow++;
                    if (wrip)
                        s_stat.water_rings++;
                    /* The copy's format flags (alpha reads 1, red / blue)
                     * stay the title's copy's: ours holds the same frame.
                     * A DOT_ST read keeps the title's copy at its stage, as
                     * the title reads it (Conker's dots span a corner of
                     * it, no picture of the bed): ours goes to t6 for the
                     * bed under each pixel (water_cs stays -1). */
                    if (!(word & WATER_W_DOT)) {
                        water_cs = cs;
                        k.tscale[cs][0] = k.tscale[cs][1] = 1.0f;
                        memset(s_cbd.tclamp[cs], 0, sizeof s_cbd.tclamp[cs]);
                        memset(s_cbd.tfill[cs], 0, sizeof s_cbd.tfill[cs]);
                        memset(s_cbd.tsmooth[cs], 0,
                               sizeof s_cbd.tsmooth[cs]);
                    }
                    s_stat.water_drawn++;
                    if (word & WATER_W_FLUID)
                        s_stat.water_fluids++;
                } else {
                    s_stat.water_waits++;
                }
            }
        }
        if (g_pb_ftrace == 2)
            fprintf(stderr, "[FTRACE]     water pass batch: %s (program"
                    " %05X, copy read in stage %d, colour stage %d %ux%u)%s%c",
                    wk == 1 ? "clear water" : wk == 2 ? "coloured fluid"
                    : wk == 3 ? "water left as drawn" : "not water",
                    k.stage[0] & 0xFFFFFu, cs, cc,
                    cc >= 0 ? g_pb.texs[cc].width : 0u,
                    cc >= 0 ? g_pb.texs[cc].height : 0u,
                    !water_ps ? (mask_ps ? ", tinted" : "")
                    : (word & WATER_W_FLUID)
                      ? (wrip ? ", drawn as a fluid with rings"
                              : ", drawn as a fluid")
                    : wflow ? (wrip ? ", drawn clear with ripples and rings"
                                    : ", drawn clear with ripples")
                    : wrip ? ", drawn clear with rings" : ", drawn clear",
                    10);
    }
    {
        uint64_t ct0 = ct_now();
        int ok = consts_put(&k);
        ct_add(CT_CB, ct0);
        if (!ok)
            return;
    }

    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)s_surf[si].tw;
    vp.Height = (float)s_surf[si].th;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = (LONG)to_host(g_pb.clip_x, surf_sx(si));
    sc.top = (LONG)to_host(g_pb.clip_y, surf_sy(si));
    sc.right = (LONG)to_host(g_pb.clip_x + g_pb.clip_w, surf_sx(si));
    sc.bottom = (LONG)to_host(g_pb.clip_y + g_pb.clip_h, surf_sy(si));
    if (moviefill) {
        /* Zoomed to the window's width (xbox_SetMovieFill): every y to
         * cy + (y - cy) * s through the viewport, s the x scale over the y
         * scale; the scissor stays the clip, so the top and bottom are cut. */
        const float s = surf_sx(si) / surf_sy(si);
        const float cy = 0.5f * (float)(sc.top + sc.bottom);

        vp.TopLeftY = cy * (1.0f - s);
        vp.Height = (float)s_surf[si].th * s;
        s_stat.movie_fill++;
    } else if (movie43) {
        /* Squeezed to the guest frame's shape (xbox_SetMovieStretch): every
         * x to cx + (x - cx) * s through the viewport, the scissor with it,
         * and black where the stretched picture would have been. */
        const float s = surf_sy(si) / surf_sx(si);
        const float cx = 0.5f * (float)(sc.left + sc.right);
        D3D11_RECT bar[2];
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

        vp.TopLeftX = cx * (1.0f - s);
        vp.Width = (float)s_surf[si].tw * s;
        bar[0] = bar[1] = sc;
        sc.left = (LONG)(cx + ((float)sc.left - cx) * s + 0.5f);
        sc.right = (LONG)(cx + ((float)sc.right - cx) * s + 0.5f);
        bar[0].right = sc.left;
        bar[1].left = sc.right;
        if (s_ctx1)
            ID3D11DeviceContext1_ClearView(s_ctx1,
                    (ID3D11View *)s_surf[si].rtv, black, bar, 2);
        s_stat.movie_43++;
    } else if (layout) {
        /* A 2D piece in its guest shape (NV_HOST_FX_LAYOUT): every x to
         * a + (x - a) * s, as the movie squeeze above but round the anchor
         * and without bars, over the range [gl, gr] chosen above. A clip
         * side inside the frame (a piece's own window) is squeezed with it;
         * a side at the frame's edge stays there, so nothing is cut at the
         * 4:3 box (the frame: the shown part of the surface, which is often
         * padded wider, Conker's 640 of 1024). NV_HOST_LAYOUT_BOX: both
         * sides squeezed, the draws kept inside the box. */
        const float hs = surf_sx(si) * lay_s;
        const uint32_t fl = si == s_shown && s_shown_w ? s_shown_x : 0u;
        const uint32_t fr = si == s_shown && s_shown_w ? s_shown_x + s_shown_w
                                                       : s_surf[si].w;

        vp.TopLeftX = lay_a * (1.0f - lay_s) + lay_gl * hs;
        vp.Width = (lay_gr - lay_gl) * hs;
        if (g_pb.clip_x > fl || s_layout_box)
            sc.left = (LONG)(lay_a + ((float)sc.left - lay_a) * lay_s + 0.5f);
        if (g_pb.clip_x + g_pb.clip_w < fr || s_layout_box)
            sc.right = (LONG)(lay_a + ((float)sc.right - lay_a) * lay_s + 0.5f);
        s_stat.layout_draws++;
    }
    blend_constant(bf);
    vis_note_scale(surf_sx(si) * surf_sy(si));
    vis_note_target(si, zi);

    ct_draw0 = ct_now();
    /* The GPU path reads no vertex buffer: vs_gpu fetches by index. */
    ID3D11DeviceContext_IASetInputLayout(s_ctx, gvs ? NULL : s_layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, strip
            ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
            : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (!gvs)
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb.b, &stride,
                                               &offset);
    ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_ib_ring.b,
                                         DXGI_FORMAT_R32_UINT, ib_offset);
    {
        /* A lit batch or water (decided above, before the constants went
         * up). */
        ID3D11PixelShader *sp = water_ps ? water_ps : mask_ps ? mask_ps
                              : lit_ps ? lit_ps
                              : s_tint_on && tint_bind() ? ps_spec_tint(&k)
                              : NULL;
        if (!sp)                        /* also a tinted setup still being made */
            sp = ps_spec(&k);
        ID3D11DeviceContext_VSSetShader(s_ctx, lit_vs ? lit_vs
                                               : gvs ? gvs : s_vs, NULL, 0);
        consts_bind_vs();
        ID3D11DeviceContext_PSSetShader(s_ctx, sp ? sp : s_ps, NULL, 0);
        if (lit_ps) {
            const float rim = nv2a_vsh_lit_rim();
            nv2a_vsh_gpu_bind_ps_constants();
            eye_bind(si, rim, s_shine, rim > 0.0f || s_shine > 0.0f
                              || nv2a_vsh_lit_view() == NV2A_LIT_VIEW_EDGE);
        }
    }
    consts_bind_ps();
    {
        uint64_t ct0 = ct_now();
        int ok = tclamp_upload();
        ct_add(CT_TCLAMP, ct0);
        if (!ok)
            return;
    }
    if (!s_cbd_ring)                    /* the ring's piece is bound by tclamp_upload */
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_cb1);
    /* The target before the textures: a surface read as it is
     * (RECOMP_RTT_DIRECT) is often the one the batch before drew into, still
     * bound as the target, and D3D unbinds a view that overlaps a bound
     * target, so the batch read black (rain ripples as black discs). */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_surf[si].rtv,
            zi >= 0 ? s_zeta[zi].dsv : NULL);
    if (water_ps) {
        /* Better water: the view's sharp copy where the title's copy was
         * (a DOT_ST fluid: at t6 with the bilinear clamp sampler at s4),
         * the distance twin at t5, cbuffer W at b4 (s_hlsl_water). */
        if (water_cs >= 0) {
            srv[water_cs] = s_water.srv;
        } else {
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1,
                                                     &s_water.srv);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 4, 1, &s_bsamp);
        }
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 5, 1, &s_water.zsrv);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 4, 1, &s_water.cb);
        if (wflow) {
            /* The ripples (K_FLOW): the mesh's flow map at t16 (bilinear
             * clamp, s4), the ripple pattern at t17 (wrapping, s5), WF. */
            ID3D11ShaderResourceView *fs[2] = { wflow->srv, s_wrip_srv };
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 16, 2, fs);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 4, 1, &s_bsamp);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 5, 1, &s_wrap_samp);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 5, 1, &s_wflow_cb);
        }
        if (wrip) {
            /* The rings (K_RING): the view's sheet at t18 (bilinear clamp,
             * s6), cbuffer WR at b6. */
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 18, 1,
                                                     &wrip->srv[wrip->cur]);
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 6, 1, &s_bsamp);
            ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 6, 1, &s_rip_cb);
        }
        if (wcaus) {
            /* Light ripples (K_CAUS): the net at t23 (wrapping, s7), the
             * view's eye at b7. */
            caustics_bind(s_ctx);
            eye_bind(si, 0.0f, 0.0f, 1);
        }
    }
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, srv);
    if (lmix[0] || lmix[1] || lmix[2] || lmix[3])
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 19, 4, lmix);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 7, 4, vsrv);
    if (bound & 0xF00u)
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 11, 4, csrv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, samp);
    rs = raster_state(surf_sx(si));
    rs = gvs && g_pb.prim != NV_PRIM_POINTS ? cull_state(rs) : rs;
    ID3D11DeviceContext_RSSetState(s_ctx, s_wire ? wire_state(rs) : rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    bs = blend_state(bpp);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, ds,
            g_pb.stencil_ref & 0xFFu);
    if (s_probe_state == 1)
        probe_draw(si, nidx, bound, &sc, bs, bf, ds);
    cut = cutout_on() ? cutout_match(zi, bound) : -1;
    if (cut >= 0 && g_pb.merge_nparts > 1
        && cutout_parts(&k, cut, gvs ? g_pb.merge_part : s_part_out,
                        g_pb.merge_nparts, bs, bf, ds)) {
        cut = -1;                       /* drawn, depth pass and all */
    } else if (g_pb_ftrace == 2) {
        uint32_t dw = to_host(g_pb.clip_x + g_pb.clip_w, surf_sx(si));
        uint32_t dh = to_host(g_pb.clip_y + g_pb.clip_h, surf_sy(si));
        int tiny = g_pb.clip_w * g_pb.clip_h <= 256u * 256u;
        int adds = (g_pb.blend_enable && g_pb.blend_dfactor == 1 && !tiny)
                   || s_ftdump_big;
        char what[64];
        if (adds) {
            snprintf(what, sizeof what, "%08X_before_add", g_pb.color_offset);
            ftdump_tex(what, s_surf[si].tex, dw, dh, 0);
            ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_surf[si].rtv,
                    zi >= 0 ? s_zeta[zi].dsv : NULL);
        }
        if (!receiver_draw(si, zi, bound, nidx, bs, bf))
            ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
        if (tiny || adds || s_ftdump_zeta) {
            snprintf(what, sizeof what, "%08X%s", g_pb.color_offset,
                     s_ftdump_zeta ? "_reads_zeta" : adds ? "_after_add" : "");
            ftdump_tex(what, s_surf[si].tex, dw, dh, 0);
            if (tiny)
                ftdump_tex(strcat(what, "_alpha"), s_surf[si].tex, dw, dh, 1);
        }
        s_ftdump_zeta = 0;
        s_ftdump_big = 0;
    } else if (!receiver_draw(si, zi, bound, nidx, bs, bf)) {
        ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, 0, 0);
    }
    if (cut >= 0)
        cutout_depth(&k, cut, nidx);
    if (gt_on()) {
        gt_frame_begin();
        gt_mark(water_ps ? GT_WATERDRAW : g_pb.blend_enable ? GT_BLEND
                                         : GT_OPAQUE, gt_draw_key());
    }
    if (zi >= 0)
        s_stat.zeta_draws++;
    /* Unbound again, so a later batch may draw into a texture this one
     * sampled without D3D refusing the overlap. */
    memset(srv, 0, sizeof srv);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, srv);
    if (water_ps)
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 5, 1, srv);
    if (bound & 0xF0u)
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 7, 4, srv);
    if (bound & 0xF00u)
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 11, 4, srv);
    ct_add(CT_DRAW, ct_draw0);
    pace_draw();

    s_stat.drawn++;
    s_stat.tris += strip ? nidx - 2 : nidx / 3;
    if (bound)
        s_stat.textured++;
    if (path == PATH_COMBINERS)
        s_stat.combined++;
    if (gvs)
        s_stat.vsh_gpu++;
    note_shown(si);
    if (s_ct_on > 0)                    /* no screen box on the GPU path */
        heavy_note(verts, gvs ? 0 : n, strip ? nidx - 2 : nidx / 3);
}

/* RECOMP_GPU_CALL_TIMES: a present after 3000+ batches (a frame is ~1000)
 * also lists, per surface drawn into, the batches, triangles and screen area
 * (each batch's vertex box clipped to its scissor, summed). A level load
 * gives the GPU seconds of work between two presents (2026-10-13). */
#define HEAVY_SURF 12
static struct {
    uint32_t off, w, h, batches, tris, maxn;
    double area;
} s_heavy[HEAVY_SURF];
static uint32_t s_heavy_n, s_heavy_batches, s_heavy_other;

static void heavy_note(const Nv2aVshOutput *verts, uint32_t n, uint32_t tris)
{
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    double a;
    uint32_t i;

    s_heavy_batches++;
    {
        /* RECOMP_HEAVY_TRACE=1: frame-trace batches 3000-3039 of a heavy
         * frame (the rest of it would be tens of thousands of lines). */
        static int on = -1;
        if (on < 0)
            on = getenv("RECOMP_HEAVY_TRACE") != NULL;
        if (on && s_heavy_batches == 3000 && g_pb_ftrace == 0) {
            fprintf(stderr, "[FTRACE] heavy frame: batches 3001-3040%c", 10);
            g_pb_ftrace = 2;
        } else if (on && s_heavy_batches == 3040 && g_pb_ftrace == 2) {
            fprintf(stderr, "[FTRACE] heavy frame: trace off%c", 10);
            g_pb_ftrace = 0;
        }
    }
    for (i = 0; i < n; i++) {
        float x = verts[i].pos[0], y = verts[i].pos[1];
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    if (x0 < (float)g_pb.clip_x) x0 = (float)g_pb.clip_x;
    if (y0 < (float)g_pb.clip_y) y0 = (float)g_pb.clip_y;
    if (x1 > (float)(g_pb.clip_x + g_pb.clip_w)) x1 = (float)(g_pb.clip_x + g_pb.clip_w);
    if (y1 > (float)(g_pb.clip_y + g_pb.clip_h)) y1 = (float)(g_pb.clip_y + g_pb.clip_h);
    a = (x1 > x0 && y1 > y0) ? (double)(x1 - x0) * (double)(y1 - y0) : 0.0;
    for (i = 0; i < s_heavy_n; i++)
        if (s_heavy[i].off == g_pb.color_offset && s_heavy[i].w == g_pb.clip_w
            && s_heavy[i].h == g_pb.clip_h)
            break;
    if (i == s_heavy_n) {
        if (s_heavy_n == HEAVY_SURF) {
            s_heavy_other++;
            return;
        }
        memset(&s_heavy[i], 0, sizeof s_heavy[i]);
        s_heavy[i].off = g_pb.color_offset;
        s_heavy[i].w = g_pb.clip_w;
        s_heavy[i].h = g_pb.clip_h;
        s_heavy_n++;
    }
    s_heavy[i].batches++;
    s_heavy[i].tris += tris;
    s_heavy[i].area += a;
    if (n > s_heavy[i].maxn)
        s_heavy[i].maxn = n;
}

static void heavy_report(void)
{
    uint32_t i;
    if (s_ct_on > 0 && s_heavy_batches >= 3000) {
        fprintf(stderr, "[GPU] d3d11: heavy frame before flip %u: %u batches%c",
                g_pb.flips, s_heavy_batches, 10);
        for (i = 0; i < s_heavy_n; i++)
            fprintf(stderr, "[GPU]   surf %08X clip %ux%u: %u batches, %u tris,"
                    " area %.0f px (%.1f screens of it), largest batch %u verts%c",
                    s_heavy[i].off, s_heavy[i].w, s_heavy[i].h, s_heavy[i].batches,
                    s_heavy[i].tris, s_heavy[i].area,
                    s_heavy[i].w && s_heavy[i].h
                        ? s_heavy[i].area / ((double)s_heavy[i].w * s_heavy[i].h) : 0.0,
                    s_heavy[i].maxn, 10);
        if (s_heavy_other)
            fprintf(stderr, "[GPU]   +%u batches on further surfaces%c",
                    s_heavy_other, 10);
    }
    s_heavy_n = s_heavy_batches = s_heavy_other = 0;
}

/* RECOMP_FB_DUMP_FLIPS, as in the software path: "1" dumps every presented
 * frame from boot, anything else names a flag file that switches it on. */
static int flip_dump_on(void)
{
    static const char *spec = (const char *)-1, *dump;
    FILE *f;

    if (spec == (const char *)-1) {     /* once: every flip asks */
        spec = getenv("RECOMP_FB_DUMP_FLIPS");
        dump = getenv("RECOMP_FB_DUMP");
    }
    if (!spec || !dump)
        return 0;
    if (strcmp(spec, "1") == 0)
        return 1;
    f = fopen(spec, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* Rectangle x,y,w,h (guest pixels) of surface i (or of nothing, i < 0), read
 * back from the GPU and written as a 24-bit BMP, at the surface's scale: a
 * scaled frame dumps at the render resolution. What lies outside the
 * surface's texture comes out black. 1 when the file was written. */
static int dump_tex(const char *path, ID3D11Texture2D *tex, uint32_t tw,
                    uint32_t th, uint32_t x, uint32_t y, uint32_t w,
                    uint32_t h);

static int dump_rect(const char *path, int i, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h)
{
    if (i >= 0 && (s_surf[i].scaled || s_surf[i].boost)) {
        float sx = surf_sx(i), sy = surf_sy(i);
        uint32_t x1 = to_host(x + w, sx), y1 = to_host(y + h, sy);
        x = to_host(x, sx);
        y = to_host(y, sy);
        w = x1 - x;
        h = y1 - y;
    }
    return i >= 0 ? dump_tex(path, s_surf[i].tex, s_surf[i].tw, s_surf[i].th,
                             x, y, w, h)
                  : dump_tex(path, NULL, 0, 0, x, y, w, h);
}

/* Rectangle x,y,w,h (host pixels) of B8G8R8A8 texture tex (tw x th; or of
 * nothing, tex NULL), as dump_rect writes it. */
static int dump_tex(const char *path, ID3D11Texture2D *tex, uint32_t tw,
                    uint32_t th, uint32_t x, uint32_t y, uint32_t w,
                    uint32_t h)
{
    static const uint8_t black[4] = {0, 0, 0, 0};
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *staging = NULL;
    uint32_t cw = 0, ch = 0, row_bytes, pad, filesz, r, c;
    uint8_t hdr[54];
    FILE *f;

    if (!w || !h)
        return 0;
    if (tex && x < tw && y < th) {
        cw = tw - x < w ? tw - x : w;
        ch = th - y < h ? th - y : h;
    }
    memset(&m, 0, sizeof m);
    if (cw && ch) {
        D3D11_TEXTURE2D_DESC d;
        D3D11_BOX box;
        memset(&d, 0, sizeof d);
        d.Width = cw;
        d.Height = ch;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &staging)))
            return 0;
        box.left = x; box.top = y; box.front = 0;
        box.right = x + cw; box.bottom = y + ch; box.back = 1;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                (ID3D11Resource *)staging, 0, 0, 0, 0,
                (ID3D11Resource *)tex, 0, &box);
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)staging,
                                           0, D3D11_MAP_READ, 0, &m))) {
            ID3D11Texture2D_Release(staging);
            return 0;
        }
    }

    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;
    f = fopen(path, "wb");
    if (f) {
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M';
        memcpy(hdr + 2, &filesz, 4);
        hdr[10] = 54;
        hdr[14] = 40;
        memcpy(hdr + 18, &w, 4);
        memcpy(hdr + 22, &h, 4);
        hdr[26] = 1;
        hdr[28] = 24;
        fwrite(hdr, 1, sizeof hdr, f);
        for (r = h; r-- > 0; ) {             /* BMP rows run bottom-up */
            const uint8_t *row = r < ch
                ? (const uint8_t *)m.pData + (size_t)r * m.RowPitch : NULL;
            for (c = 0; c < w; c++)                  /* B, G, R */
                fwrite(row && c < cw ? row + c * 4 : black, 1, 3, f);
            if (pad)
                fwrite(black, 1, pad, f);
        }
        fclose(f);
    }
    if (staging) {
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)staging, 0);
        ID3D11Texture2D_Release(staging);
    }
    return f != NULL;
}

/* The presented rectangle, as <prefix>NNNNN.bmp. Its number, or -1 when
 * nothing is shown. */
static int s_dump_seq;

/* The next frame dump's number (in-between pictures take theirs too). */
static int dump_seq_next(void)
{
    return s_dump_seq++;
}

static int dump_shown(void)
{
    char path[512];
    int seq;

    if (s_shown < 0 || !s_shown_w || !s_shown_h)
        return -1;
    seq = dump_seq_next();
    snprintf(path, sizeof path, "%s%05d.bmp", getenv("RECOMP_FB_DUMP"), seq);
    if (dump_rect(path, s_shown, s_shown_x, s_shown_y, s_shown_w, s_shown_h)
        && seq == 0)
        fprintf(stderr, "  [GPU] d3d11 frame dump: %s (%ux%u)%c", path,
                s_shown_w, s_shown_h, 10);
    return seq;
}

/* RECOMP_BB_DUMP=<prefix> with the frame dumps: the back buffer as the
 * filter chain left it (before the overlay), as <prefix>NNNNN.bmp with the
 * frame dump's number, so compare_frames.py can check the chain against
 * the frame (at 640x480 the two are the same size). */
static void dump_back(int seq)
{
    static const char *prefix = (const char *)-1;   /* once: every present */
    ID3D11Texture2D *back = NULL;
    char path[512];

    if (prefix == (const char *)-1)
        prefix = getenv("RECOMP_BB_DUMP");
    if (!prefix || seq < 0 || !(back = back_tex()))
        return;
    snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq);
    if (dump_tex(path, back, s_bb_w, s_bb_h, 0, 0, s_bb_w, s_bb_h)
        && seq == 0)
        fprintf(stderr, "  [GPU] d3d11 back buffer dump: %s (%ux%u)%c", path,
                s_bb_w, s_bb_h, 10);
    ID3D11Texture2D_Release(back);
}

/* Shadow mode: the software path has just dumped a rectangle of a surface;
 * dump this back end's copy of it beside it, as <prefix>gpu_NNNNN.bmp. A
 * surface this back end never made comes out black, and is counted. */
static void dump_beside_sw(const Nv2aPbDump *sw)
{
    char path[512];
    int i;

    for (i = 0; i < GPU_SURFACES; i++)
        if (s_surf[i].tex && s_surf[i].addr == sw->addr
            && s_surf[i].pitch == sw->pitch)
            break;
    if (i == GPU_SURFACES) {
        i = -1;
        s_stat.shadow_no_surface++;
    }
    snprintf(path, sizeof path, "%sgpu_%05d.bmp", getenv("RECOMP_FB_DUMP"),
             sw->seq);
    if (dump_rect(path, i, sw->x, sw->y, sw->w, sw->h)
        && s_stat.shadow_dumps++ == 0)
        fprintf(stderr, "  [GPU] d3d11 shadow dump: %s (%ux%u)%c", path,
                sw->w, sw->h, 10);
}

/* The shown frame into the swap chain's back buffer, on black: copied, or
 * drawn through the filter chain (postfx_d3d11.c) when a filter is on or
 * the frame is drawn at another scale than the back buffer's. Only the
 * black under a black present (xbox_Nv2aPresentNow). */
extern int g_pb_present_black;
/* Rectangle x,y,w,h (guest pixels) of tex, drawn at scale sx, sy, into dst
 * (the back buffer, or the float s_hdr_in while the HDR step runs) as
 * shown_to_back describes; tex NULL: black only. */
static void tex_to_back(ID3D11Texture2D *tex, float sx, float sy,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        ID3D11RenderTargetView *dst);

/* NV_HOST_FX_ASPECT: the shape the frame being drawn is shown at (0:0 = the
 * whole back buffer). The executor presents at the flip, before it reads the
 * next frame's commands, so the last mark before a flip is that frame's. */
static uint32_t s_aspect_w, s_aspect_h;

/* The back buffer's rectangle for the shape asked for: centred, as big as
 * fits. 0 when none is asked for or it is the whole back buffer anyway. */
static int aspect_rect(float *x, float *y, float *w, float *h)
{
    uint64_t cw = s_bb_w, ch = s_bb_h;

    if (!s_aspect_w || !s_aspect_h || !cw || !ch
        || cw * s_aspect_h == ch * s_aspect_w)
        return 0;
    if (cw * s_aspect_h > ch * s_aspect_w) {        /* wider: bars left and right */
        *h = (float)ch;
        *w = (float)(uint32_t)(ch * s_aspect_w / s_aspect_h);
    } else {                                        /* taller: bars above and below */
        *w = (float)cw;
        *h = (float)(uint32_t)(cw * s_aspect_h / s_aspect_w);
    }
    *x = (float)(uint32_t)(((float)cw - *w) * 0.5f);
    *y = (float)(uint32_t)(((float)ch - *h) * 0.5f);
    return 1;
}

/* s_map_*: the shown surface's rectangle sx,sy sw x sh onto the target's
 * dx,dy dw x dh. */
static void map_note(float sx, float sy, float sw, float sh, float dx,
                     float dy, float dw, float dh)
{
    s_map_src[0] = sx; s_map_src[1] = sy; s_map_src[2] = sw; s_map_src[3] = sh;
    s_map_dst[0] = dx; s_map_dst[1] = dy; s_map_dst[2] = dw; s_map_dst[3] = dh;
    s_map_ok = sw > 0.0f && sh > 0.0f && dw > 0.0f && dh > 0.0f;
}

/* t at w x h in format f, a render target with a shader view; made again
 * when the size changes. 0 (said once) when it cannot be made. */
static int hdr_tex_fit(HdrTex *t, uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    D3D11_TEXTURE2D_DESC td;
    HRESULT hr;

    if (t->tex && t->w == w && t->h == h)
        return 1;
    if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
    if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
    if (t->tex) ID3D11Texture2D_Release(t->tex);
    memset(t, 0, sizeof *t);
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &t->tex);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)t->tex,
                                                 NULL, &t->rtv);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)t->tex, NULL, &t->srv);
    if (FAILED(hr)) {
        static int said;
        if (!said++)
            fail("HDR texture", hr);
        if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
        if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
        if (t->tex) ID3D11Texture2D_Release(t->tex);
        memset(t, 0, sizeof *t);
        return 0;
    }
    t->w = w;
    t->h = h;
    return 1;
}

/* For the host overlay, during its hook: with the HDR step on, a render
 * target the back buffer's size, cleared to transparent, to draw into
 * instead of back_rtv (which then holds the SDR picture, for photos). Its
 * colours are SDR, shown at the paper white over the HDR picture and
 * blended as they would be over the SDR one. NULL when the overlay draws
 * into back_rtv as before. */
void *xbox_GpuOverlayTarget(void)
{
    static const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    if (!s_hdr_step)
        return NULL;
    if (!s_hdr_ui_used) {
        if (!hdr_tex_fit(&s_hdr_ui, s_hdr_in.w, s_hdr_in.h,
                         DXGI_FORMAT_B8G8R8A8_UNORM))
            return NULL;
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_hdr_ui.rtv, clear);
        s_hdr_ui_used = 1;
    }
    return s_hdr_ui.rtv;
}

/* For the title's side of NV_HOST_FX_SCENE_END: 1 while the HDR step runs
 * (as of the last present), so the mark is sent only then. */
int xbox_HdrStepOn(void)
{
    return s_hdr_step;
}

static const char *const s_hdr_out_name[] = {
    "SDR", "HDR10 (PQ, BT.2020, R10G10B10A2)",
    "scRGB (linear, 16-bit float)",
};

/* The swap chain to output out (HDR_OUT_*), between two presents: its
 * buffers in the new format (the canvas too in exclusive mode), then the
 * colour space. Refused: SDR from now on (said). */
static void swap_reformat(int out)
{
    int was = s_hdr_out;
    HRESULT hr;

    s_hdr_out = out;
    if (out != HDR_OUT_SDR)
        s_hdr_ever = 1;
    drop_views();
    hr = IDXGISwapChain1_ResizeBuffers(s_swap, 0, s_excl ? s_out_w : s_bb_w,
                                       s_excl ? s_out_h : s_bb_h,
                                       swap_format(), s_swap_flags);
    if (SUCCEEDED(hr) && !hdr_colour_space())
        hr = E_NOTIMPL;
    if (FAILED(hr) && out != HDR_OUT_SDR) {
        fprintf(stderr, "[HDR] the swap chain could not output %s (hr"
                " 0x%08lX): SDR from now on%c", s_hdr_out_name[out],
                (unsigned long)hr, 10);
        s_hdr_failed = 1;
        s_hdr_out = HDR_OUT_SDR;
        hr = IDXGISwapChain1_ResizeBuffers(s_swap, 0, s_excl ? s_out_w : s_bb_w,
                                           s_excl ? s_out_h : s_bb_h,
                                           swap_format(), s_swap_flags);
        hdr_colour_space();
    }
    if (FAILED(hr))
        fail("ResizeBuffers (HDR output)", hr);
    if (!swap_view() || (s_excl && !make_canvas())) {
        /* Remade at the next present, in the format wanted now. */
        drop_swap_chain();
        hdr_set_active(s_hdr_out);
        return;
    }
    hdr_set_active(s_hdr_out);
    if (s_hdr_out != was && s_hdr_out == HDR_OUT_SDR) {
        fprintf(stderr, "[HDR] output now SDR on %s%c", s_hdr_mon.name[0]
                ? s_hdr_mon.name : "?", 10);
    } else if (s_hdr_out != was) {
        float paper, peak, stretch;
        hdr_levels(&s_hdr_mon, &paper, &peak, &stretch);
        fprintf(stderr, "[HDR] output now %s on %s; paper white %.0f nits,"
                " peak %.0f, highlight stretch %.0f %%%c",
                s_hdr_out_name[s_hdr_out], s_hdr_mon.name[0] ? s_hdr_mon.name
                : "?", paper, peak, stretch * 100.0f, 10);
    }
}

/* Before each present (held ones too): the window's monitor followed, the
 * swap chain switched to HDR or back as the setting and that monitor say,
 * and whether the HDR step runs this present. */
static void hdr_update(void)
{
    int out;

    hdr_follow((HWND)xbox_FramebufferWindowHandle(), &s_hdr_mon);
    out = s_hdr_failed ? HDR_OUT_SDR : hdr_wanted_out(&s_hdr_mon);
    if (out != s_hdr_out && s_swap)
        swap_reformat(out);
    s_hdr_step = s_swap && (s_hdr_out != HDR_OUT_SDR || hdr_mode() == 2);
    if (s_hdr_step && !hdr_tex_fit(&s_hdr_in, s_bb_w, s_bb_h,
                                   DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        s_hdr_step = 0;
        if (s_hdr_out != HDR_OUT_SDR) {
            s_hdr_failed = 1;
            swap_reformat(HDR_OUT_SDR);
        }
    }
}

/* NV_HOST_FX_SCENE_END: the current colour surface copied into s_scene_tex
 * (only while the HDR step runs: nothing changes for SDR). Marked again in a
 * frame, the copy is taken again (the haze, a full-screen wash, belongs to
 * the 3D picture). */
static void scene_copy(void)
{
    D3D11_TEXTURE2D_DESC d, sd;
    int si;

    if (!s_hdr_step)
        return;
    si = surface_current();
    if (si < 0)
        return;
    ID3D11Texture2D_GetDesc(s_surf[si].tex, &d);
    if (s_scene_tex) {
        ID3D11Texture2D_GetDesc(s_scene_tex, &sd);
        if (sd.Width != d.Width || sd.Height != d.Height
            || sd.Format != d.Format) {
            ID3D11ShaderResourceView_Release(s_scene_srv);
            ID3D11Texture2D_Release(s_scene_tex);
            s_scene_srv = NULL;
            s_scene_tex = NULL;
        }
    }
    if (!s_scene_tex) {
        sd = d;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sd.CPUAccessFlags = 0;
        sd.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &sd, NULL, &s_scene_tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)s_scene_tex, NULL, &s_scene_srv))) {
            static int said;
            if (!said++)
                fail("HDR scene copy", E_FAIL);
            if (s_scene_tex) ID3D11Texture2D_Release(s_scene_tex);
            s_scene_tex = NULL;
            s_scene_srv = NULL;
            return;
        }
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_scene_tex,
                                     (ID3D11Resource *)s_surf[si].tex);
    s_scene_addr = s_surf[si].addr;
    s_scene_pitch = s_surf[si].pitch;
    s_scene_valid = 1;
    s_scene_fresh = 1;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host scene end: %08X copied (%ux%u)%c",
                s_surf[si].addr, d.Width, d.Height, 10);
}

/* The HDR step, after the overlay: s_hdr_in (the SDR picture) and the
 * overlay's s_hdr_ui onto the back buffer, the 2D layer told from the 3D
 * picture by the frame and its scene-end copy. A step that cannot run:
 * SDR from the next present on. */
static void hdr_run(int why, ID3D11Texture2D *ftex,
                    ID3D11ShaderResourceView **fsrv, ID3D11Texture2D *stex,
                    ID3D11ShaderResourceView *ssrv);

static void hdr_step(void)
{
    /* The 2D layer: 0 known, else why not (said whenever it changes): 1 no
     * scene-end mark this frame (all 2D: a menu, a movie, a loading
     * screen), 2 the mark's surface is not the one shown, 3 their sizes
     * differ, 4 nothing shown. */
    int why = !s_scene_valid ? 1
        : !s_map_ok || s_shown < 0 || !s_surf[s_shown].tex ? 4
        : s_surf[s_shown].addr != s_scene_addr
          || s_surf[s_shown].pitch != s_scene_pitch ? 2 : 0;
    hdr_run(why, why ? NULL : s_surf[s_shown].tex,
            why ? NULL : &s_surf[s_shown].srv, s_scene_tex, s_scene_srv);
}

/* hdr_step with the frame and its scene-end copy given (frame interpolation:
 * an in-between picture shown by NV_INTERP_SHOW is not in the shown surface,
 * and has its own copy, pic_scene_keep). */
static void hdr_run(int why, ID3D11Texture2D *ftex,
                    ID3D11ShaderResourceView **fsrv, ID3D11Texture2D *stex,
                    ID3D11ShaderResourceView *ssrv)
{
    static int last_why = -1;
    PostfxHdr h;
    float paper, peak, stretch;
    D3D11_TEXTURE2D_DESC fd, sd;

    memset(&h, 0, sizeof h);
    hdr_levels(&s_hdr_mon, &paper, &peak, &stretch);
    h.out = s_hdr_out;
    h.paper = paper;
    h.peak = peak;
    h.stretch = s_hdr_out == HDR_OUT_SDR ? 0.0f : stretch;
    h.mask_view = hdr_mode() == 2;
    h.sdr = s_hdr_in.srv;
    h.ui = s_hdr_ui_used ? s_hdr_ui.srv : NULL;
    if (!why && ftex && fsrv && stex && ssrv
        && (*fsrv
            || SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev,
                    (ID3D11Resource *)ftex, NULL, fsrv)))) {
        ID3D11Texture2D_GetDesc(ftex, &fd);
        ID3D11Texture2D_GetDesc(stex, &sd);
        if (fd.Width != sd.Width || fd.Height != sd.Height) {
            why = 3;
        } else {
            /* frame uv = (target pixel - dst corner) * src/dst + src corner,
             * over the texture's size */
            float kx = s_map_src[2] / s_map_dst[2];
            float ky = s_map_src[3] / s_map_dst[3];
            h.frame = *fsrv;
            h.scene = ssrv;
            h.map[0] = kx / (float)fd.Width;
            h.map[1] = ky / (float)fd.Height;
            h.map[2] = (s_map_src[0] - s_map_dst[0] * kx) / (float)fd.Width;
            h.map[3] = (s_map_src[1] - s_map_dst[1] * ky) / (float)fd.Height;
            h.rect[0] = s_map_dst[0];
            h.rect[1] = s_map_dst[1];
            h.rect[2] = s_map_dst[0] + s_map_dst[2];
            h.rect[3] = s_map_dst[1] + s_map_dst[3];
        }
    }
    if (why != last_why) {
        static const char *const what[] = {
            "known (the frame against its scene-end copy)",
            "unknown: no scene-end mark this frame (all at paper white)",
            "unknown: the scene-end copy is of another surface",
            "unknown: the scene-end copy is another size",
            "unknown: nothing shown",
        };
        fprintf(stderr, "[HDR] 2D layer %s", what[why]);
        if (why == 2)
            fprintf(stderr, " (copied %08X pitch %u, shown %08X pitch %u)",
                    s_scene_addr, s_scene_pitch, s_surf[s_shown].addr,
                    s_surf[s_shown].pitch);
        fprintf(stderr, "%c", 10);
        last_why = why;
    }
    if (!postfx_hdr(s_dev, s_ctx, &h, s_back_rtv, (float)s_bb_w,
                    (float)s_bb_h)) {
        static int said;
        if (!said++)
            fprintf(stderr, "[HDR] the HDR step could not run: SDR from now"
                    " on%c", 10);
        s_hdr_failed = 1;
    }
}

/* RECOMP_BB_DUMP with an HDR back buffer: <prefix>NNNNN.hdr, raw: "HDR1",
 * width, height, DXGI format (little-endian 32-bit each), then the rows,
 * 4 bytes a pixel for R10G10B10A2, 8 for R16G16B16A16_FLOAT. */
static void dump_hdr(int seq)
{
    static const char *prefix = (const char *)-1;
    ID3D11Texture2D *back = NULL, *st = NULL;
    D3D11_TEXTURE2D_DESC d;
    D3D11_MAPPED_SUBRESOURCE m;
    char path[512];
    uint32_t hdr[4], bpp, y;
    FILE *f;

    if (prefix == (const char *)-1)
        prefix = getenv("RECOMP_BB_DUMP");
    if (!prefix || seq < 0 || !(back = back_tex()))
        return;
    ID3D11Texture2D_GetDesc(back, &d);
    bpp = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &st))) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st,
                                         (ID3D11Resource *)back);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0,
                                              D3D11_MAP_READ, 0, &m))) {
            snprintf(path, sizeof path, "%s%05d.hdr", prefix, seq);
            f = fopen(path, "wb");
            if (f) {
                memcpy(&hdr[0], "HDR1", 4);
                hdr[1] = d.Width;
                hdr[2] = d.Height;
                hdr[3] = (uint32_t)d.Format;
                fwrite(hdr, 4, 4, f);
                for (y = 0; y < d.Height; y++)
                    fwrite((const uint8_t *)m.pData + (size_t)y * m.RowPitch,
                           bpp, d.Width, f);
                fclose(f);
                if (seq == 0)
                    fprintf(stderr, "  [GPU] d3d11 HDR back buffer dump: %s"
                            " (%ux%u)%c", path, d.Width, d.Height, 10);
            }
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        }
        ID3D11Texture2D_Release(st);
    }
    ID3D11Texture2D_Release(back);
}

/* The shown frame into dst (the back buffer, or with the HDR step on the
 * float s_hdr_in, which takes no plain copy from the frame), on black. */
static void shown_to_back(ID3D11RenderTargetView *dst)
{
    if (s_shown >= 0 && s_scale_on && !s_surf[s_shown].scaled) {
        /* An unscaled surface shown while the frame is scaled: said once. */
        static int said;
        if (!said++)
            fprintf(stderr, "[GPU] d3d11: presenting unscaled"
                    " surface 0x%08X pitch %u (%ux%u) while the"
                    " render scale is on%c", s_surf[s_shown].addr,
                    s_surf[s_shown].pitch, s_shown_w, s_shown_h, 10);
    }
    if (s_shown >= 0 && !g_pb_present_black)
        tex_to_back(s_surf[s_shown].tex, surf_sx(s_shown), surf_sy(s_shown),
                    s_shown_x, s_shown_y, s_shown_w, s_shown_h, dst);
    else
        tex_to_back(NULL, 1.0f, 1.0f, 0, 0, 0, 0, dst);
}

static void tex_to_back(ID3D11Texture2D *tex, float sx, float sy,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        ID3D11RenderTargetView *dst)
{
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ID3D11Texture2D *back = NULL;
    float ax, ay, aw, ah;
    int to_float = dst != s_back_rtv;

    s_map_ok = 0;
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, dst, black);
    if (tex && (back = back_tex()) && aspect_rect(&ax, &ay, &aw, &ah)) {
        /* At a set shape (NV_HOST_FX_ASPECT): the whole shown rectangle
         * squeezed into the middle, black at the sides. */
        float bl = (float)to_host(x, sx), bt = (float)to_host(y, sy);
        float bw = (float)(to_host(x + w, sx) - to_host(x, sx));
        float bh = (float)(to_host(y + h, sy) - to_host(y, sy));
        map_note(bl, bt, bw, bh, ax, ay, aw, ah);
        if (!postfx_draw(s_dev, s_ctx, tex, bl, bt, bw, bh,
                         dst, ax, ay, aw, ah))
            blit_stretch(tex, bl, bt, bw, bh, dst,
                         ax, ay, aw, ah);
        ID3D11Texture2D_Release(back);
    } else if (tex && (back || (back = back_tex()))) {
        /* The shown rectangle at its surface's scale; the back buffer's
         * scale (bx, by: host pixels per guest pixel, worked out as
         * set_render_scale does, so equal sizes give equal scales). */
        D3D11_BOX box;
        float bx = (float)s_bb_w / (float)SC_W;
        float by = (float)s_bb_h / (float)SC_H;
        uint32_t bw = to_host(x + w, sx) - to_host(x, sx);
        uint32_t bh = to_host(y + h, sy) - to_host(y, sy);
        box.left = to_host(x, sx);
        box.top = to_host(y, sy);
        box.front = 0;
        box.right = box.left + (bw < s_bb_w ? bw : s_bb_w);
        box.bottom = box.top + (bh < s_bb_h ? bh : s_bb_h);
        box.back = 1;
        if (sx != bx || sy != by) {
            /* Drawn at another scale: a render scale, or drawn before the
             * render resolution changed (a held frame, or the one
             * presented right after the change). Shrunk or stretched to
             * the back buffer by the filter chain; bilinearly here if
             * that cannot run. */
            uint32_t dw = to_host(w, bx);
            uint32_t dh = to_host(h, by);
            float fw = (float)(dw < s_bb_w ? dw : s_bb_w);
            float fh = (float)(dh < s_bb_h ? dh : s_bb_h);
            map_note((float)box.left, (float)box.top, (float)bw, (float)bh,
                     0.0f, 0.0f, fw, fh);
            if (!postfx_draw(s_dev, s_ctx, tex,
                             (float)box.left, (float)box.top, (float)bw,
                             (float)bh, dst, 0.0f, 0.0f, fw, fh))
                blit_stretch(tex, (float)box.left,
                             (float)box.top, (float)bw, (float)bh,
                             dst, 0.0f, 0.0f, fw, fh);
        } else {
            float cw = (float)(box.right - box.left);
            float ch = (float)(box.bottom - box.top);
            map_note((float)box.left, (float)box.top, cw, ch, 0.0f, 0.0f,
                     cw, ch);
            if ((to_float || postfx_active())
                && postfx_draw(s_dev, s_ctx, tex,
                               (float)box.left, (float)box.top, cw, ch, dst,
                               0.0f, 0.0f, cw, ch)) {
                /* Filtered, pixel for pixel (into s_hdr_in always). */
            } else if (to_float) {
                blit_stretch(tex, (float)box.left,
                             (float)box.top, cw, ch, dst, 0.0f, 0.0f, cw, ch);
            } else {
                ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                        (ID3D11Resource *)back, 0, 0, 0, 0,
                        (ID3D11Resource *)tex, 0, &box);
            }
        }
        ID3D11Texture2D_Release(back);
    }
}

/* A picture of the shown frame at the size it is drawn at, not the window's
 * (a photo mode's big photo: render scale up, grab, render scale back). Asked
 * from the overlay hook; done in a later present, on this thread, before that
 * present's overlay. A scale change reaches the frame only when the title
 * draws again, so it waits for a shown surface at the scale in force, and for
 * the frame after that one: the first may still read textures stretched over
 * from the old size. */
typedef void (*xbox_FrameGrabFn)(void *user, const void *bgra, unsigned w,
                                 unsigned h, unsigned pitch, const char *why);
#define GRAB_PRESENTS 60
static xbox_FrameGrabFn s_grab_fn;      /* one waits */
static void    *s_grab_user;
static uint32_t s_grab_w, s_grab_h;     /* at most this big; 0 = the frame's */
static uint32_t s_grab_tries, s_grab_good, s_grab_flip;

/* The next frame drawn at the render scale set now, through the filter chain
 * without anti-aliasing (the size does that), shrunk to max_w x max_h when it is
 * bigger (0 x 0: as it is), with the shape and bars the window shows. fn gets
 * its rows (8-bit B G R A, top to bottom, valid only during the call), or bgra NULL and
 * the reason in why, after GRAB_PRESENTS presents at the latest; it may
 * change the render scale and ask for another. 1 when taken, 0 when one waits
 * already. */
int xbox_GrabFrame(unsigned max_w, unsigned max_h, xbox_FrameGrabFn fn,
                   void *user)
{
    if (!fn || s_grab_fn)
        return 0;
    s_grab_user = user;
    s_grab_w = max_w;
    s_grab_h = max_h;
    s_grab_tries = s_grab_good = 0;
    s_grab_flip = g_pb.flips;
    s_grab_fn = fn;
    return 1;
}

/* No longer wanted: fn is not called. */
void xbox_GrabCancel(void)
{
    s_grab_fn = NULL;
}

static void grab_done(const void *bgra, unsigned w, unsigned h,
                      unsigned pitch, const char *why)
{
    xbox_FrameGrabFn fn = s_grab_fn;

    s_grab_fn = NULL;                   /* first: fn may ask again */
    if (fn)
        fn(s_grab_user, bgra, w, h, pitch, why);
}

/* The shown rectangle, as shown_to_back just drew it (s_map_*), at the grab's
 * size, and handed over. Everything made here is let go again. */
static void grab_draw(void)
{
    static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *tex = NULL, *stage = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    const char *why = NULL;
    uint32_t tw = s_sc_w, th = s_sc_h;
    float fx, fy, x, y, w, h;
    HRESULT hr;

    if (s_grab_w && s_grab_h && (tw > s_grab_w || th > s_grab_h)) {
        tw = s_grab_w;
        th = s_grab_h;
    }
    fx = (float)tw / (float)s_bb_w;
    fy = (float)th / (float)s_bb_h;
    x = floorf(s_map_dst[0] * fx + 0.5f);
    y = floorf(s_map_dst[1] * fy + 0.5f);
    w = floorf(s_map_dst[2] * fx + 0.5f);
    h = floorf(s_map_dst[3] * fy + 0.5f);
    memset(&td, 0, sizeof td);
    td.Width = tw;
    td.Height = th;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)tex,
                                                 NULL, &rtv);
    if (FAILED(hr)) {
        why = "no texture of that size";
    } else {
        int drawn;
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv, black);
        postfx_skip_aa(1);
        drawn = postfx_draw(s_dev, s_ctx, s_surf[s_shown].tex, s_map_src[0],
                            s_map_src[1], s_map_src[2], s_map_src[3], rtv, x,
                            y, w, h);
        postfx_skip_aa(0);
        if (!drawn)
            blit_stretch(s_surf[s_shown].tex, s_map_src[0], s_map_src[1],
                         s_map_src[2], s_map_src[3], rtv, x, y, w, h);
        /* The chain's own textures are as big: let go before the copy. */
        postfx_trim();
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stage);
        if (FAILED(hr)) {
            why = "no memory for the copy";
        } else {
            ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage,
                                             (ID3D11Resource *)tex);
            hr = ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage, 0,
                                         D3D11_MAP_READ, 0, &m);
            if (FAILED(hr))
                why = "the copy could not be read";
        }
    }
    if (rtv)
        ID3D11RenderTargetView_Release(rtv);
    if (tex)
        ID3D11Texture2D_Release(tex);
    if (why) {
        fprintf(stderr, "[GPU] d3d11: no frame grab at %ux%u: %s (hr"
                " 0x%08lX)%c", tw, th, why, (unsigned long)hr, 10);
        if (stage)
            ID3D11Texture2D_Release(stage);
        grab_done(NULL, 0, 0, 0, why);
        return;
    }
    fprintf(stderr, "[GPU] d3d11: frame grabbed at %ux%u (drawn at %ux%u)%c",
            tw, th, s_sc_w, s_sc_h, 10);
    grab_done(m.pData, tw, th, m.RowPitch, NULL);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
    ID3D11Texture2D_Release(stage);
    ID3D11DeviceContext_Flush(s_ctx);   /* what was let go really goes */
}

/* Each present, after shown_to_back. */
static void grab_step(void)
{
    if (!s_grab_fn)
        return;
    if (s_shown >= 0 && s_surf[s_shown].tex && s_map_ok
        && surf_sx(s_shown) == s_rsx && surf_sy(s_shown) == s_rsy
        && g_pb.flips != s_grab_flip) {
        s_grab_flip = g_pb.flips;
        if (++s_grab_good >= 2) {
            grab_draw();
            return;
        }
    }
    if (++s_grab_tries >= GRAB_PRESENTS) {
        fprintf(stderr, "[GPU] d3d11: no frame grab: no frame at %ux%u came in"
                " %u presents%c", s_sc_w, s_sc_h, s_grab_tries, 10);
        grab_done(NULL, 0, 0, 0, "no frame of that size came");
    }
}

/* RECOMP_RES_FILE=<path> (debug): about once a second the present looks for
 * that file; when it is there, its first line ("WxH", or "off" for the
 * title's own size) goes to xbox_SetRenderRes, or ("scale N") N to
 * xbox_SetRenderScale, and the file is deleted. Tests render-size changes
 * without a settings menu. */
static void res_file_poll(void)
{
    static const char *path = (const char *)-1;
    static unsigned n;
    char line[64];
    unsigned w = 0, h = 0;
    FILE *f;

    if (path == (const char *)-1)
        path = getenv("RECOMP_RES_FILE");
    if (!path || ++n % 60)
        return;
    f = fopen(path, "rb");
    if (!f)
        return;
    if (!fgets(line, sizeof line, f))
        line[0] = 0;
    fclose(f);
    remove(path);
    line[strcspn(line, "\r\n")] = 0;
    if (!_strnicmp(line, "scale", 5)) {
        int pct = 0;
        sscanf(line + 5, "%d", &pct);
        fprintf(stderr, "[GPU] d3d11: RECOMP_RES_FILE asks for %s%s%c", line,
                xbox_SetRenderScale(pct) ? "" : " (refused)", 10);
        return;
    }
    if (_strnicmp(line, "off", 3) != 0 && sscanf(line, "%ux%u", &w, &h) != 2)
        w = h = 1;                      /* refused below */
    fprintf(stderr, "[GPU] d3d11: RECOMP_RES_FILE asks for %s%s%c",
            w ? line : "off", xbox_SetRenderRes(w, h) ? "" : " (refused)", 10);
}

/* The render size changed (xbox_SetRenderRes, xbox_SetRenderScale): swap
 * chain, scale and depth buffers follow, between two frames. Called before
 * each present, held ones too, so a change made while the game is paused
 * shows at once. Colour surfaces follow when next drawn into
 * (surface_current). A scale change alone leaves the swap chain as it is. */
static void apply_render_res(void)
{
    unsigned w = 0, h = 0;
    uint32_t dw, dh;
    ID3D11Texture2D *back = NULL;
    HRESULT hr;
    int i;

    if (s_shadow || !s_swap)
        return;
    if (!xbox_RenderRes(&w, &h) || !w || !h) {
        w = SC_W;
        h = SC_H;
    }
    draw_size(w, h, render_scale_pct(), &dw, &dh);
    if (w == s_bb_w && h == s_bb_h && dw == s_sc_w && dh == s_sc_h)
        return;
    if (dw != s_sc_w || dh != s_sc_h) {
        set_render_scale(dw, dh);
        s_scale_gen++;
        /* Scaled depth buffers are remade at the new scale when next
         * used; a title clears its depth buffer every frame, so nothing
         * is lost. */
        for (i = 0; i < GPU_ZETAS; i++)
            if (s_zeta[i].tex && s_zeta[i].scaled) {
                if (s_zeta[i].srv_s) ID3D11ShaderResourceView_Release(s_zeta[i].srv_s);
                if (s_zeta[i].srv_z) ID3D11ShaderResourceView_Release(s_zeta[i].srv_z);
                if (s_zeta[i].dsv) ID3D11DepthStencilView_Release(s_zeta[i].dsv);
                ID3D11Texture2D_Release(s_zeta[i].tex);
                memset(&s_zeta[i], 0, sizeof s_zeta[i]);
            }
    }
    if (w == s_bb_w && h == s_bb_h) {
        fprintf(stderr, "[GPU] d3d11: frame now drawn at %ux%u (scaled %.3g"
                " x %.3g) for %ux%u%c", s_sc_w, s_sc_h, s_rsx, s_rsy,
                s_bb_w, s_bb_h, 10);
        return;
    }
    if (s_excl) {
        /* The canvas at the new size; the monitor's buffer stays. */
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        if (s_back_rtv) {
            ID3D11RenderTargetView_Release(s_back_rtv);
            s_back_rtv = NULL;
        }
        if (s_canvas) {
            ID3D11Texture2D_Release(s_canvas);
            s_canvas = NULL;
        }
        s_bb_w = w;
        s_bb_h = h;
        if (!make_canvas()) {
            s_swap_failed = 1;
            drop_swap_chain();
            return;
        }
        xbox_FramebufferWindowShapeChanged(s_bb_w, s_bb_h);
        fprintf(stderr, "[GPU] d3d11: render resolution now %ux%u, frame"
                " drawn at %ux%u (scaled %.3g x %.3g)%c", s_bb_w, s_bb_h,
                s_sc_w, s_sc_h, s_rsx, s_rsy, 10);
        return;
    }
    /* The back buffer must have no view left for ResizeBuffers. */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (s_back_rtv) {
        ID3D11RenderTargetView_Release(s_back_rtv);
        s_back_rtv = NULL;
    }
    ID3D11DeviceContext_Flush(s_ctx);
    hr = IDXGISwapChain1_ResizeBuffers(s_swap, 0, w, h, DXGI_FORMAT_UNKNOWN,
                                       s_swap_flags);
    if (FAILED(hr))
        fail("ResizeBuffers", hr);
    hdr_colour_space();
    if (SUCCEEDED(IDXGISwapChain1_GetBuffer(s_swap, 0, &IID_ID3D11Texture2D,
                                            (void **)&back))) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(back, &d);
        if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)back, NULL, &s_back_rtv)))
            fail("back buffer view", E_FAIL);
        /* Still the old size when it failed: presented at what it is,
         * the frame shrunk or stretched onto it. */
        s_bb_w = d.Width;
        s_bb_h = d.Height;
        ID3D11Texture2D_Release(back);
    }
    if (!s_back_rtv) {
        s_swap_failed = 1;              /* nothing to present into */
        IDXGISwapChain1_Release(s_swap);
        s_swap = NULL;
        return;
    }
    xbox_FramebufferWindowShapeChanged(s_bb_w, s_bb_h);
    fprintf(stderr, "[GPU] d3d11: render resolution now %ux%u, frame drawn"
            " at %ux%u (scaled %.3g x %.3g)%c", s_bb_w, s_bb_h, s_sc_w,
            s_sc_h, s_rsx, s_rsy, 10);
}

/* RECOMP_GPU_PACING: presents in each wall-clock second, ten to a line --
 * how evenly the title paces its frames once drawing costs nothing. */
static void pace_count(void)
{
    static int on = -1;
    static ULONGLONG second;
    static uint32_t n, line[10], nline;
    ULONGLONG now;
    if (on < 0)
        on = getenv("RECOMP_GPU_PACING") != NULL;
    if (on) {
        now = GetTickCount64() / 1000;
        if (second && now != second) {
            line[nline++] = n;
            n = 0;
            if (nline == 10) {
                fprintf(stderr, "[PACE] presents/s: %u %u %u %u %u %u %u"
                        " %u %u %u (flip %u)%c", line[0], line[1], line[2],
                        line[3], line[4], line[5], line[6], line[7],
                        line[8], line[9], g_pb.flips, 10);
                nline = 0;
            }
        }
        second = now;
        n++;
    }
}

/* Frame interpolation (nv2a_interp.c): copies of the shown surface, each with
 * what presenting it needs. */
#define INTERP_PICS 8
static struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;      /* of tex, for the HDR step (lazily) */
    int surf;                           /* s_surf it is a copy of */
    ID3D11Texture2D *src;               /* that surface's texture then */
    float sx, sy;
    uint32_t x, y, w, h;                /* shown rectangle, guest pixels */
    /* With the HDR step on: the scene-end copy the picture was drawn with
     * (pic_scene_keep); scene_ok 0 = none (all of it at paper white). */
    ID3D11Texture2D *scene;
    ID3D11ShaderResourceView *scene_srv;
    int scene_ok;
} s_pic[INTERP_PICS];

/* HDR10 (Conker to-do 239) with frame interpolation: at NV_INTERP_SAVE the
 * scene-end copy taken since the last save -- the one this picture's frame
 * or replay drew (each replay runs NV_HOST_FX_SCENE_END again) -- is kept
 * with the picture, since the next replay overwrites s_scene_tex. */
static void pic_scene_keep(int slot)
{
    D3D11_TEXTURE2D_DESC d, h;
    int fresh = s_scene_fresh;

    s_scene_fresh = 0;
    s_pic[slot].scene_ok = 0;
    if (!s_hdr_step || !fresh || !s_scene_valid || !s_scene_tex || s_shown < 0
        || s_surf[s_shown].addr != s_scene_addr
        || s_surf[s_shown].pitch != s_scene_pitch)
        return;
    ID3D11Texture2D_GetDesc(s_scene_tex, &d);
    if (s_pic[slot].scene) {
        ID3D11Texture2D_GetDesc(s_pic[slot].scene, &h);
        if (h.Width != d.Width || h.Height != d.Height || h.Format != d.Format) {
            ID3D11ShaderResourceView_Release(s_pic[slot].scene_srv);
            ID3D11Texture2D_Release(s_pic[slot].scene);
            s_pic[slot].scene = NULL;
            s_pic[slot].scene_srv = NULL;
        }
    }
    if (!s_pic[slot].scene) {
        if (!interp_mem_ok(&d)
            || FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &s_pic[slot].scene))) {
            s_pic[slot].scene = NULL;
            return;
        }
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)s_pic[slot].scene, NULL, &s_pic[slot].scene_srv))) {
            ID3D11Texture2D_Release(s_pic[slot].scene);
            s_pic[slot].scene = NULL;
            s_pic[slot].scene_srv = NULL;
            return;
        }
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_pic[slot].scene,
                                     (ID3D11Resource *)s_scene_tex);
    s_pic[slot].scene_ok = 1;
}

/* NV_INTERP_LOAD puts a picture back into its surface for the back end's
 * own present (the first in-between, in N's place) or for the next frame
 * (N): its scene-end copy goes back with it, so hdr_step tells that
 * picture's 2D layer by its own copy. */
static void pic_scene_load(int slot)
{
    D3D11_TEXTURE2D_DESC d, h;

    if (!s_hdr_step)
        return;
    s_scene_valid = 0;
    if (!s_pic[slot].scene_ok || !s_scene_tex)
        return;
    ID3D11Texture2D_GetDesc(s_scene_tex, &d);
    ID3D11Texture2D_GetDesc(s_pic[slot].scene, &h);
    if (h.Width != d.Width || h.Height != d.Height || h.Format != d.Format)
        return;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_scene_tex,
                                     (ID3D11Resource *)s_pic[slot].scene);
    s_scene_addr = s_surf[s_pic[slot].surf].addr;
    s_scene_pitch = s_surf[s_pic[slot].surf].pitch;
    s_scene_valid = 1;
}

/* Picture slot's shown rectangle as dump_rect writes a surface's. */
static int dump_pic_rect(const char *path, int slot)
{
    D3D11_TEXTURE2D_DESC d;
    uint32_t x = s_pic[slot].x, y = s_pic[slot].y;
    uint32_t w = s_pic[slot].w, h = s_pic[slot].h;
    float sx = s_pic[slot].sx, sy = s_pic[slot].sy;
    uint32_t x1 = to_host(x + w, sx), y1 = to_host(y + h, sy);

    x = to_host(x, sx);
    y = to_host(y, sy);
    ID3D11Texture2D_GetDesc(s_pic[slot].tex, &d);
    return dump_tex(path, s_pic[slot].tex, d.Width, d.Height, x, y, x1 - x,
                    y1 - y);
}

/* NV_INTERP_DEPTH / NV_INTERP_BOTH: the kept depth and its view, the
 * combining pass, a picture-sized texture to draw it into. */
static ID3D11Texture2D *s_zkeep;
static ID3D11ShaderResourceView *s_zkeep_srv;
static ID3D11PixelShader *s_both_ps[2];
static ID3D11Texture2D *s_both_tex;
static int s_both_tried;

/* ca, za: picture `slot` and its kept depth; cb, zb: the shown surface and
 * its depth. Variant 0 keeps cb unless ca is nearer by more than EPS (or cb
 * is the cleared far depth there and ca is not); variant 1 the other way
 * round. Same surfaces drawn from the two frames' blended constants come out
 * at the same depth up to rounding, so a plain "nearer" flipped between the
 * two pictures pixel by pixel over decals, see-through layers and anything
 * that writes no depth (RECOMP_INTERP_BOTH_EPS: the margin, default 2e-6;
 * 0 = the old plain test). */
static const char k_both_ps[] =
    "Texture2D<float4> ca : register(t0);\n"
    "Texture2D<float4> cb : register(t1);\n"
    "Texture2D<float> za : register(t2);\n"
    "Texture2D<float> zb : register(t3);\n"
    "float4 both(float4 p : SV_Position) : SV_Target {\n"
    "    int3 q = int3(int2(p.xy), 0);\n"
    "    float a = za.Load(q), b = zb.Load(q);\n"
    "    bool takea = PREFER_A ? !(b < a - EPS || (a >= HOLE && b < a))\n"
    "                          : (a < b - EPS || (b >= HOLE && a < b));\n"
    "    return takea ? ca.Load(q) : cb.Load(q);\n"
    "}\n";

static int interp_both(int slot)
{
    int pa = (slot & NV_INTERP_PREFER_OLD) != 0;
    D3D11_TEXTURE2D_DESC d, dz;
    ID3D11ShaderResourceView *srv[4] = {NULL, NULL, NULL, NULL};
    ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;
    int ok = 0;

    slot &= ~NV_INTERP_PREFER_OLD;
    if (slot < 0 || slot >= INTERP_PICS)
        return 0;
    if (!s_both_tried) {
        const char *e = getenv("RECOMP_INTERP_BOTH_EPS");
        double eps = e ? atof(e) : 2e-6;
        int v;
        s_both_tried = 1;
        for (v = 0; v < 2; v++) {
            char src[1024];
            ID3DBlob *b;
            /* EPS 0: the old plain test (ties to the shown surface). */
            snprintf(src, sizeof src, "#define PREFER_A %d\n#define EPS %.9g\n"
                     "#define HOLE %s\n%s", eps > 0.0 ? v : 0,
                     eps > 0.0 ? eps : 0.0, eps > 0.0 ? "0.9999999" : "2.0",
                     k_both_ps);
            b = compile_src(src, "both", "ps_4_0", 0, NULL);
            if (b) {
                ID3D11Device_CreatePixelShader(s_dev,
                        ID3D10Blob_GetBufferPointer(b),
                        ID3D10Blob_GetBufferSize(b), NULL, &s_both_ps[v]);
                ID3D10Blob_Release(b);
            }
        }
    }
    if (!s_both_ps[pa] || !s_zvs || !s_zkeep_srv || s_main_zi < 0 || s_shown < 0
        || !s_zeta[s_main_zi].srv_z || !s_pic[slot].tex
        || !s_surf[s_shown].tex)
        return 0;
    ID3D11Texture2D_GetDesc(s_pic[slot].tex, &d);
    ID3D11Texture2D_GetDesc(s_zeta[s_main_zi].tex, &dz);
    if (dz.Width < d.Width || dz.Height < d.Height)
        return 0;                       /* not one pixel each */
    if (s_both_tex) {
        D3D11_TEXTURE2D_DESC h;
        ID3D11Texture2D_GetDesc(s_both_tex, &h);
        if (h.Width != d.Width || h.Height != d.Height || h.Format != d.Format) {
            ID3D11Texture2D_Release(s_both_tex);
            s_both_tex = NULL;
        }
    }
    if (!s_both_tex && (!interp_mem_ok(&d)
                        || FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL,
                                                               &s_both_tex))))
        return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
            (ID3D11Resource *)s_pic[slot].tex, NULL, &srv[0]))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
            (ID3D11Resource *)s_surf[s_shown].tex, NULL, &srv[1]))
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
            (ID3D11Resource *)s_both_tex, NULL, &rtv)))
        goto out;
    srv[2] = s_zkeep_srv;
    srv[3] = s_zeta[s_main_zi].srv_z;
    vp.TopLeftX = vp.TopLeftY = 0.0f;
    vp.Width = (float)d.Width;
    vp.Height = (float)d.Height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = sc.top = 0;
    sc.right = (LONG)d.Width;
    sc.bottom = (LONG)d.Height;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_zvs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_both_ps[pa], NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, srv);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_pic[slot].tex,
                                     (ID3D11Resource *)s_both_tex);
    ok = 1;
out:
    if (srv[0]) ID3D11ShaderResourceView_Release(srv[0]);
    if (srv[1]) ID3D11ShaderResourceView_Release(srv[1]);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    return ok;
}

static int interp_depth(void)
{
    D3D11_TEXTURE2D_DESC d, h;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    ID3D11Texture2D *src;

    if (s_main_zi < 0 || !(src = s_zeta[s_main_zi].tex)
        || !s_zeta[s_main_zi].srv_z)
        return 0;
    ID3D11Texture2D_GetDesc(src, &d);
    if (s_zkeep) {
        ID3D11Texture2D_GetDesc(s_zkeep, &h);
        if (h.Width != d.Width || h.Height != d.Height || h.Format != d.Format) {
            ID3D11ShaderResourceView_Release(s_zkeep_srv);
            ID3D11Texture2D_Release(s_zkeep);
            s_zkeep = NULL;
            s_zkeep_srv = NULL;
        }
    }
    if (!s_zkeep) {
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (!interp_mem_ok(&d)
            || FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &s_zkeep)))
            return 0;
        ID3D11ShaderResourceView_GetDesc(s_zeta[s_main_zi].srv_z, &sv);
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)s_zkeep, &sv, &s_zkeep_srv))) {
            ID3D11Texture2D_Release(s_zkeep);
            s_zkeep = NULL;
            return 0;
        }
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_zkeep,
                                     (ID3D11Resource *)src);
    return 1;
}

/* NV_INTERP_FREE: every copy kept for interpolation released (it was turned
 * off); the next time it is on they are made again as needed. */
static void interp_free_all(void)
{
    int i, g, n = 0;

    for (i = 0; i < INTERP_PICS; i++) {
        if (s_pic[i].srv)
            ID3D11ShaderResourceView_Release(s_pic[i].srv);
        if (s_pic[i].tex) {
            ID3D11Texture2D_Release(s_pic[i].tex);
            n++;
        }
        if (s_pic[i].scene_srv)
            ID3D11ShaderResourceView_Release(s_pic[i].scene_srv);
        if (s_pic[i].scene) {
            ID3D11Texture2D_Release(s_pic[i].scene);
            n++;
        }
        memset(&s_pic[i], 0, sizeof s_pic[i]);
    }
    for (i = 0; i < s_ncarry; i++)
        for (g = 0; g < CARRY_GENS; g++)
            if (s_carry[i].keep[g]) {
                ID3D11Texture2D_Release(s_carry[i].keep[g]);
                n++;
            }
    memset(s_carry, 0, sizeof s_carry);
    s_ncarry = 0;
    if (s_zkeep_srv)
        ID3D11ShaderResourceView_Release(s_zkeep_srv);
    if (s_zkeep) {
        ID3D11Texture2D_Release(s_zkeep);
        n++;
    }
    s_zkeep = NULL;
    s_zkeep_srv = NULL;
    if (s_both_tex) {
        ID3D11Texture2D_Release(s_both_tex);
        n++;
    }
    s_both_tex = NULL;
    s_under = s_under_for = NULL;       /* they pointed at pictures */
    s_under_on = 0;
    fprintf(stderr, "[INTERP] off: %d kept copies released%c", n, 10);
}

/* Video memory for interpolation's copies (night 5): a new copy is made only
 * while the process stays under 90 % of the budget Windows gives it (at 4K
 * the copies took ~2.3 GB); else interpolation is turned off from the next
 * flip (nv2a_interp_mem_off), its copies released, and the title's menu says
 * why. Unknown budget (no IDXGIAdapter3): no check, as before. */
static int gpu_mem(uint64_t *used, uint64_t *budget);   /* below */

static int interp_mem_ok(const D3D11_TEXTURE2D_DESC *d)
{
    uint64_t used, budget, more;
    unsigned bpp;

    static int test_mb = -1;

    if (nv2a_interp_mem_is_off())
        return 0;
    if (!gpu_mem(&used, &budget) || !budget)
        return 1;
    if (test_mb < 0) {                  /* RECOMP_INTERP_MEM_BUDGET_MB (tests):
                                         * a smaller budget, to see the cap */
        const char *e = getenv("RECOMP_INTERP_MEM_BUDGET_MB");
        test_mb = e ? atoi(e) : 0;
    }
    if (test_mb > 0)
        budget = (uint64_t)test_mb << 20;
    switch (d->Format) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        bpp = 8;
        break;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        bpp = 16;
        break;
    default:
        bpp = 4;
        break;
    }
    more = (uint64_t)d->Width * d->Height * bpp * (d->SampleDesc.Count ? d->SampleDesc.Count : 1);
    if (used + more <= budget / 10 * 9)
        return 1;
    fprintf(stderr, "[INTERP] video memory: %u MB used of a %u MB budget, a"
            " %ux%u copy needs %u MB more: interpolation off (a lower render"
            " resolution or scale leaves room for it)%c", (unsigned)(used >> 20),
            (unsigned)(budget >> 20), d->Width, d->Height,
            (unsigned)(more >> 20), 10);
    nv2a_interp_mem_off();
    return 0;
}

static int d3d_interp(int op, int slot)
{
    if (op == NV_INTERP_FREE) {
        interp_free_all();
        return 1;
    }
    if (op == NV_INTERP_DEPTH)
        return !s_shadow && interp_depth();
    if (op == NV_INTERP_BOTH)
        return !s_shadow && interp_both(slot);
    if (op == NV_INTERP_KEEP || op == NV_INTERP_PUT) {
        static int dbg = -1, said;
        uint32_t before = s_carry_puts;
        if (s_shadow || slot < 0 || slot >= CARRY_GENS)
            return 0;
        if (dbg < 0)
            dbg = getenv("RECOMP_INTERP_CARRY_LOG") != NULL;
        if (op == NV_INTERP_KEEP)
            carry_keep(slot);
        else
            carry_put(slot);
        if (dbg && said < 400) {
            int k, kept = 0;
            for (k = 0; k < s_ncarry; k++)
                kept += s_carry[k].from[slot] != NULL;
            said++;
            fprintf(stderr, "[ICARRY] flip %u %s gen %d: %u of %d entries"
                    " (%d kept in it)%c", g_pb.flips,
                    op == NV_INTERP_KEEP ? "keep" : "put", slot,
                    op == NV_INTERP_KEEP ? (unsigned)kept
                                         : s_carry_puts - before,
                    s_ncarry, kept, 10);
        }
        return 1;
    }
    if (slot < 0 || slot >= INTERP_PICS || s_shadow)
        return 0;
    if (op == NV_INTERP_UNDER) {
        s_under_on = slot;
        return 1;
    }
    if (op == NV_INTERP_SAVE && flip_dump_on() && getenv("RECOMP_FB_DUMP")
        && getenv("RECOMP_INTERP_SURFDUMP")) {
        /* RECOMP_INTERP_SURFDUMP=<hex addr>[,...] (test): those colour
         * surfaces as each picture is saved -- the real frame (slot 0 / 4)
         * and each replay -- to <RECOMP_FB_DUMP>sd_<addr>_<flip>_<slot>.bmp:
         * where a replay starts to differ from its frame. */
        const char *e = getenv("RECOMP_INTERP_SURFDUMP");
        if (strchr(e, 'Z')) {
            /* Z: the zeta copies (texture_from_zeta) as last made. */
            int st;
            for (st = 0; st < 4; st++)
                if (s_zcopy[st].tex) {
                    char path[512];
                    snprintf(path, sizeof path, "%szc%d_%u_%d.bmp",
                             getenv("RECOMP_FB_DUMP"), st, g_pb.flips, slot);
                    dump_tex(path, s_zcopy[st].tex, s_zcopy[st].w,
                             s_zcopy[st].h, 0, 0, s_zcopy[st].w, s_zcopy[st].h);
                }
        }
        while (*e) {
            uint32_t a = (uint32_t)strtoul(e, NULL, 16);
            int i;
            for (i = 0; i < GPU_SURFACES; i++)
                if (s_surf[i].tex && s_surf[i].addr == a) {
                    char path[512];
                    snprintf(path, sizeof path, "%ssd_%08X_%u_%d.bmp",
                             getenv("RECOMP_FB_DUMP"), a, g_pb.flips, slot);
                    dump_rect(path, i, 0, 0, s_surf[i].w > 256 ? 256
                              : s_surf[i].w, s_surf[i].h > 256 ? 256
                              : s_surf[i].h);
                }
            while (*e && *e != ',')
                e++;
            if (*e)
                e++;
        }
    }
    if (op == NV_INTERP_SAVE) {
        D3D11_TEXTURE2D_DESC d, h;
        ID3D11Texture2D *src;
        if (s_shown < 0 || !s_shown_w || !s_shown_h
            || !(src = s_surf[s_shown].tex))
            return 0;
        if ((slot & 3) == 0) {
            /* The frame before's picture (the other four slots) is the
             * underlay, under the surface this frame is shown from. */
            s_under = s_pic[slot ^ 4].tex;
            s_under_for = src;
        }
        ID3D11Texture2D_GetDesc(src, &d);
        if (s_pic[slot].tex) {
            ID3D11Texture2D_GetDesc(s_pic[slot].tex, &h);
            if (h.Width != d.Width || h.Height != d.Height
                || h.Format != d.Format || h.MipLevels != d.MipLevels) {
                if (s_pic[slot].srv)
                    ID3D11ShaderResourceView_Release(s_pic[slot].srv);
                s_pic[slot].srv = NULL;
                ID3D11Texture2D_Release(s_pic[slot].tex);
                s_pic[slot].tex = NULL;
            }
        }
        if (!s_pic[slot].tex) {
            d.Usage = D3D11_USAGE_DEFAULT;
            d.CPUAccessFlags = 0;
            d.MiscFlags = 0;
            if (!interp_mem_ok(&d) || FAILED(ID3D11Device_CreateTexture2D(
                    s_dev, &d, NULL, &s_pic[slot].tex))) {
                s_pic[slot].tex = NULL;
                return 0;
            }
        }
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_pic[slot].tex,
                                         (ID3D11Resource *)src);
        s_pic[slot].surf = s_shown;
        s_pic[slot].src = src;
        s_pic[slot].sx = surf_sx(s_shown);
        s_pic[slot].sy = surf_sy(s_shown);
        s_pic[slot].x = s_shown_x;
        s_pic[slot].y = s_shown_y;
        s_pic[slot].w = s_shown_w;
        s_pic[slot].h = s_shown_h;
        pic_scene_keep(slot);
        return 1;
    }
    if (!s_pic[slot].tex || s_pic[slot].surf < 0
        || s_surf[s_pic[slot].surf].tex != s_pic[slot].src)
        return 0;                       /* the surface is gone or remade */
    if (op == NV_INTERP_LOAD) {
        /* And it is the surface shown next: a picture drawn from the frame
         * before is in that frame's surface. */
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_pic[slot].src,
                                         (ID3D11Resource *)s_pic[slot].tex);
        s_shown = s_pic[slot].surf;
        s_shown_x = s_pic[slot].x;
        s_shown_y = s_pic[slot].y;
        s_shown_w = s_pic[slot].w;
        s_shown_h = s_pic[slot].h;
        pic_scene_load(slot);
        return 1;
    }
    if (op == NV_INTERP_SHOW) {
        /* As d3d_present, once and without what belongs between two of the
         * title's frames (render size and display mode changes, GPU frame
         * times, a held frame): this is in the middle of the next one. */
        int seq = -1;
        xbox_GpuOverlayFn overlay = s_overlay;
        pace_count();
        if (flip_dump_on() && getenv("RECOMP_FB_DUMP")) {
            static int said;
            char path[512];
            seq = dump_seq_next();
            snprintf(path, sizeof path, "%s%05d.bmp",
                     getenv("RECOMP_FB_DUMP"), seq);
            dump_pic_rect(path, slot);
            if (!said++)
                fprintf(stderr, "  [GPU] d3d11 in-between dump: %s%c", path,
                        10);
            /* Which picture each dump is (an unnamed one is slot 1, shown
             * by the frame's own present). */
            fprintf(stderr, "[IDUMP] %05d slot %d flip %u%c", seq, slot,
                    g_pb.flips, 10);
        }
        if (!s_swap || !ensure_swap_chain())
            return 0;
        /* With the HDR step on (HDR10, Conker to-do 239), in its order: the
         * picture into the float s_hdr_in, the overlay into its own layer,
         * then the step, the 2D layer told by the picture's own scene-end
         * copy (pic_scene_keep). */
        tex_to_back(s_pic[slot].tex, s_pic[slot].sx, s_pic[slot].sy,
                    s_pic[slot].x, s_pic[slot].y, s_pic[slot].w,
                    s_pic[slot].h, s_hdr_step ? s_hdr_in.rtv : s_back_rtv);
        if (!s_hdr_step)
            dump_back(seq);
        s_hdr_ui_used = 0;
        if (overlay)
            overlay(s_dev, s_ctx, s_hdr_step ? s_hdr_in.rtv : s_back_rtv,
                    s_bb_w, s_bb_h);
        if (s_hdr_step) {
            int why = !s_pic[slot].scene_ok ? 1 : !s_map_ok ? 4 : 0;
            hdr_run(why, why ? NULL : s_pic[slot].tex,
                    why ? NULL : &s_pic[slot].srv, s_pic[slot].scene,
                    s_pic[slot].scene_srv);
            if (s_hdr_out == HDR_OUT_SDR)
                dump_back(seq);
            else
                dump_hdr(seq);
        }
        if (s_excl)
            canvas_to_out();
        vsync_present(s_swap, s_excl_on);
        s_stat.presents++;
        return 1;
    }
    return 0;
}

static int gpu_mem(uint64_t *used, uint64_t *budget);

/* The render scale's pixel cap from the video memory budget (see RS_MAX). */
static void rs_cap_from_memory(void)
{
    uint64_t used, budget;
    double px;
    const char *e = getenv("RECOMP_RENDER_SCALE_MPX");

    /* RECOMP_RENDER_SCALE_MPX=<million pixels a frame> (tests): the cap itself,
     * as if on a card with less memory. */
    if (e && atof(e) > 0.0) {
        s_rs_max_px = atof(e) * 1e6;
        fprintf(stderr, "[GPU] d3d11: render scale up to %.1f Mpx a frame"
                " (RECOMP_RENDER_SCALE_MPX)%c", s_rs_max_px / 1e6, 10);
        return;
    }
    if (!gpu_mem(&used, &budget) || !budget)
        return;
    px = ((double)budget * 0.75 - RS_BASE_MB * 1048576.0) / RS_BYTES_PX;
    if (px < RS_MIN_PIXELS)
        px = RS_MIN_PIXELS;
    s_rs_max_px = px;
    fprintf(stderr, "[GPU] d3d11: render scale up to %.0f Mpx a frame (%u MB"
            " video memory budget)%c", px / 1e6, (unsigned)(budget >> 20), 10);
}

/* Video memory in use by this process and the budget Windows gives it
 * (IDXGIAdapter3, local segment); 0 when the adapter can't say. */
static int gpu_mem(uint64_t *used, uint64_t *budget)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO mi;

    if (!s_adapter3 || FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(s_adapter3,
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
        return 0;
    *used = mi.CurrentUsage;
    *budget = mi.Budget;
    return 1;
}

/* Whether a render scale of percent fits in the video memory now free for this
 * process: RS_BYTES_PX for every frame pixel more than now, and 24 bytes a
 * pixel for a grab of it (its target and the filter chain's). Against the
 * least memory seen in use at such a question, not what is in use now: a
 * driver may keep what an earlier big frame gave back. 1 = it fits, or the
 * adapter cannot say. Executor thread. */
int xbox_RenderScaleFits(int percent)
{
    static uint64_t least;
    uint64_t used, budget;
    unsigned w, h;
    double now, want;

    xbox_RenderScaleSizeAt(percent, &w, &h, NULL);
    now = (double)s_sc_w * s_sc_h;
    want = (double)w * h;
    if (want <= now || !gpu_mem(&used, &budget) || !budget)
        return 1;
    if (!least || used < least)
        least = used;
    return (double)least + (want - now) * RS_BYTES_PX + want * 24.0
           <= (double)budget;
}

/* RECOMP_GPU_MEM_LOG=1: every 5 s, [GPUMEM] video memory used / budget and
 * the size the frame is drawn at (what a render scale costs). */
static void gpu_mem_log(void)
{
    static int on = -1;
    static ULONGLONG last;
    ULONGLONG now;
    uint64_t used, budget;

    if (on < 0)
        on = getenv("RECOMP_GPU_MEM_LOG") != NULL;
    if (!on)
        return;
    now = GetTickCount64();
    if (now - last < 5000)
        return;
    last = now;
    if (gpu_mem(&used, &budget))
        fprintf(stderr, "[GPUMEM] %u MB used of a %u MB budget (%u MB on"
                " the card); frame drawn at %ux%u, shown at %ux%u%c",
                (unsigned)(used >> 20), (unsigned)(budget >> 20),
                (unsigned)(s_vram_total >> 20), s_sc_w, s_sc_h, s_bb_w,
                s_bb_h, 10);
}

/* RECOMP_EXEC_STATS=1 (executor cheap wins, step 1): every 10 s, what the
 * executor's back end did in that window, as counts and per flip: batches,
 * the texture checks by kind (answered by the flip's earlier check, by a
 * sample hash, by a full hash and why that was taken), the bytes hashed and
 * uploaded, and the vertex inputs copied and drawn from the ring's cache.
 * Counting only: no check or upload behaves differently with it on. */
typedef struct {
    uint64_t flips, batches, drawn, uploads, tex_made, sampled, missed;
    uint64_t in_batches, in_bytes, in_wraps, in_hits, in_hit_bytes;
    uint64_t cr_puts, cr_hits, cr_bytes, cr_wraps;  /* the constant ring */
    TexStats tx;
} ExecStats;

static void exec_stats_snap(ExecStats *cur)
{
    memset(cur, 0, sizeof *cur);
    cur->flips = g_pb.flips;
    cur->batches = s_stat.batches;
    cur->drawn = s_stat.drawn;
    cur->uploads = s_stat.tex_uploads;
    cur->tex_made = s_stat.tex_made;
    cur->sampled = s_tex_sampled;
    cur->missed = s_tex_missed;
    nv2a_vsh_gpu_input_stats(&cur->in_batches, &cur->in_bytes,
                             &cur->in_wraps);
    nv2a_vsh_gpu_cache_stats(&cur->in_hits, &cur->in_hit_bytes);
    cur->cr_puts = s_cr_puts;
    cur->cr_hits = s_cr_hits;
    cur->cr_bytes = s_cr_bytes;
    cur->cr_wraps = s_cr_wraps;
    cur->tx = s_tx;
}

static void exec_stats_tick(void)
{
    static int on = -1;
    static ULONGLONG t0;
    static ExecStats prev;
    ExecStats cur, d;
    ULONGLONG now;
    uint64_t *c, *p, *o, flips;
    size_t i;
    double secs, f;

    if (on < 0) {
        const char *e = getenv("RECOMP_EXEC_STATS");
        on = e && *e && *e != '0';
        if (on)
            fprintf(stderr, "[EXECSTAT] on: a block of counts every 10 s%c",
                    10);
    }
    if (!on)
        return;
    now = GetTickCount64();
    if (!t0) {                          /* the first window starts here */
        t0 = now;
        exec_stats_snap(&prev);
        return;
    }
    if (now - t0 < 10000)
        return;
    exec_stats_snap(&cur);
    c = (uint64_t *)&cur;
    p = (uint64_t *)&prev;
    o = (uint64_t *)&d;
    for (i = 0; i < sizeof cur / sizeof *c; i++)
        o[i] = c[i] - p[i];
    secs = (double)(now - t0) / 1000.0;
    flips = d.flips ? d.flips : 1;
    f = (double)flips;
#define EXECN(x) ((unsigned long long)(x))
    fprintf(stderr, "[EXECSTAT] %.1f s: %llu flips, %llu batches (%.0f a flip,"
            " %llu drawn)%c", secs, EXECN(d.flips), EXECN(d.batches),
            (double)d.batches / f, EXECN(d.drawn), 10);
    fprintf(stderr, "[EXECSTAT]   texture binds on guest memory %llu (%.0f a"
            " flip): answered by the flip's earlier check %llu, by a sample"
            " hash %llu, by a full hash %llu%c", EXECN(d.tx.binds),
            (double)d.tx.binds / f, EXECN(d.tx.flip_hit), EXECN(d.sampled),
            EXECN(d.tx.full_n), 10);
    fprintf(stderr, "[EXECSTAT]   full hashes %llu (%.1f a flip, %.2f MB, %.2f"
            " MB a flip): first sight %llu, under 4 KB or sampling off %llu,"
            " not calm yet %llu, calm and due %llu (%llu of them calm 2 s+),"
            " sample changed %llu, check mode: sample missed %llu (%llu"
            " calm 2 s+); result: same bytes %llu, changed %llu%c",
            EXECN(d.tx.full_n), (double)d.tx.full_n / f,
            (double)d.tx.full_bytes / 1048576.0,
            (double)d.tx.full_bytes / 1048576.0 / f, EXECN(d.tx.why[0]),
            EXECN(d.tx.why[1]), EXECN(d.tx.why[2]), EXECN(d.tx.why[3]),
            EXECN(d.tx.due_long), EXECN(d.tx.why[4]), EXECN(d.tx.why[5]),
            EXECN(d.tx.missed_long), EXECN(d.tx.full_same),
            EXECN(d.tx.full_changed), 10);
    fprintf(stderr, "[EXECSTAT]   sample hashes %llu (%.2f MB); check mode's"
            " extra full hashes %llu (%.2f MB); uploads %llu (%.2f MB read,"
            " %llu textures made)%c", EXECN(d.tx.samp_n),
            (double)d.tx.samp_bytes / 1048576.0, EXECN(d.tx.check_n),
            (double)d.tx.check_bytes / 1048576.0, EXECN(d.uploads),
            (double)d.tx.upload_bytes / 1048576.0, EXECN(d.tex_made), 10);
    fprintf(stderr, "[EXECSTAT]   vertex inputs: %llu batches, %.2f MB copied"
            " (%.2f MB a flip), %llu spans (%.2f MB) drawn from the ring's"
            " cache, %llu ring wraps%c", EXECN(d.in_batches),
            (double)d.in_bytes / 1048576.0,
            (double)d.in_bytes / 1048576.0 / f, EXECN(d.in_hits),
            (double)d.in_hit_bytes / 1048576.0, EXECN(d.in_wraps), 10);
    if (s_cr_on)
        fprintf(stderr, "[EXECSTAT]   constant ring: %llu pieces asked for"
                " (%.0f a flip), %llu already there (%.0f %%), %.2f MB"
                " written, %llu wraps%c", EXECN(d.cr_puts),
                (double)d.cr_puts / f, EXECN(d.cr_hits),
                d.cr_puts ? 100.0 * (double)d.cr_hits / (double)d.cr_puts
                          : 0.0,
                (double)d.cr_bytes / 1048576.0, EXECN(d.cr_wraps), 10);
#undef EXECN
    prev = cur;
    t0 = now;
}

/* RECOMP_D3D_DEBUG=1: the device made with the D3D11 debug layer (the
 * Graphics Tools; without them the device is made as usual and a line
 * says so), and its messages copied into the log at each present as
 * [D3DDBG] lines: the first three of each kind, then a count at the
 * report. For checks such as a vertex and pixel shader that do not link
 * (per-pixel lighting's lit pair, to-do 51 of Conker). */
static ID3D11InfoQueue *s_dbgq;
#define DBG_IDS 64
static struct { D3D11_MESSAGE_ID id; uint32_t n; } s_dbg_ids[DBG_IDS];
static uint32_t s_dbg_nids, s_dbg_total;

static void d3d_debug_drain(void)
{
    static const char *const sev[] = { "corruption", "error", "warning",
                                       "info", "message" };
    UINT64 n, i;

    if (!s_dbgq)
        return;
    n = ID3D11InfoQueue_GetNumStoredMessages(s_dbgq);
    for (i = 0; i < n; i++) {
        SIZE_T len = 0;
        D3D11_MESSAGE *m;
        uint32_t j;
        if (FAILED(ID3D11InfoQueue_GetMessage(s_dbgq, i, NULL, &len))
            || !(m = (D3D11_MESSAGE *)malloc(len)))
            continue;
        if (SUCCEEDED(ID3D11InfoQueue_GetMessage(s_dbgq, i, m, &len))) {
            for (j = 0; j < s_dbg_nids && s_dbg_ids[j].id != m->ID; j++)
                ;
            if (j == s_dbg_nids && j < DBG_IDS) {
                s_dbg_ids[j].id = m->ID;
                s_dbg_nids++;
            }
            s_dbg_total++;
            if (j < DBG_IDS && s_dbg_ids[j].n++ < 3)
                fprintf(stderr, "[D3DDBG] %s %d: %.*s%c",
                        (unsigned)m->Severity < 5 ? sev[m->Severity] : "?",
                        (int)m->ID, (int)m->DescriptionByteLength,
                        m->pDescription, 10);
        }
        free(m);
    }
    ID3D11InfoQueue_ClearStoredMessages(s_dbgq);
}

static void d3d_present(void)
{
    s_layout_on = 0;
    s_tint_on = 0;
    d3d_debug_drain();
    heavy_report();
    pace_count();
    gpu_mem_log();
    exec_stats_tick();

    int seq = -1;

    if (s_shadow) {
        /* The software back end presented first and has said what it
         * dumped; the window is its, not ours. */
        const Nv2aPbDump *sw = pb_sw_flip_dump();
        if (sw)
            dump_beside_sw(sw);
    } else if (flip_dump_on()) {
        seq = dump_shown();
    }
    if (!s_shadow && ensure_swap_chain()) {
        int hold;
        /* An offscreen picture resolved since the last present is the
         * one this frame drew (xbox_GpuOffscreenImage), also for a held
         * frame's presents; none, none shown. */
        s_off.show = s_off.ready;
        s_off.ready = 0;
        do {
            xbox_GpuOverlayFn overlay = s_overlay;
            res_file_poll();
            apply_display_mode();
            if (!s_swap)
                break;
            apply_render_res();
            if (!s_swap)
                break;
            hdr_update();
            if (!s_swap)
                break;
            /* Redone for every present of a held frame: FLIP_DISCARD
             * leaves the back buffer undefined after each Present. */
            gt_frame_begin();
            shown_to_back(s_hdr_step ? s_hdr_in.rtv : s_back_rtv);
            gt_mark(GT_POST, GT_KEYS);
            grab_step();
            if (!s_hdr_step) {
                dump_back(seq);
                seq = -1;               /* not again for a held frame */
            }
            s_hdr_ui_used = 0;
            hold = overlay
                 ? overlay(s_dev, s_ctx, s_hdr_step ? s_hdr_in.rtv : s_back_rtv,
                           s_bb_w, s_bb_h) : 0;
            gt_mark(GT_OVERLAY, GT_KEYS);
            if (s_hdr_step) {
                /* The overlay drawn into s_hdr_ui (xbox_GpuOverlayTarget):
                 * the back buffer's dump has it too. */
                hdr_step();
                if (s_hdr_out == HDR_OUT_SDR)
                    dump_back(seq);
                else
                    dump_hdr(seq);
                seq = -1;
            }
            gt_frame_end();
            /* The title paces itself on the vblank the kernel emulates;
             * whether the present also waits for the monitor is VSync's
             * (vsync_d3d11.c). */
            if (s_excl)
                canvas_to_out();
            uint64_t ct0 = ct_now();
            vsync_present(s_swap, s_excl_on);
            ct_add(CT_PRESENT, ct0);
            s_stat.presents++;
            if (!hold)
                present_gap_note();
            if (hold)
                xbox_Nv2aIdle(16);
        } while (hold);
    }
    /* No swap chain any more (the device lost, the window gone): no present
     * will bring the frame. Said now, so the asker puts its scale back. */
    if (s_grab_fn && !s_swap)
        grab_done(NULL, 0, 0, 0, "the picture's window is gone");
    s_shown_stale = 1;
    s_scene_valid = 0;                  /* the next frame marks its own */
    s_water.valid = 0;                  /* and copies its own water */
    s_water.pending = 0;
    s_water.open = 0;
    s_water.presents++;
    s_rip_view = -1;                    /* and marks its own rings */
    /* A new pack list (tex_replace_set_packs, e.g. from the overlay above):
     * listed here, between two frames, on this thread, which is the one
     * that looks replacements up. */
    if (tex_replace_reload())
        tex_relisted();
    if (s_tex_drop_due) {
        s_tex_drop_due = 0;
        tex_drop_old();
    }
    tex_level_change();
}

/* Visibility reports (d3d_get_report, below): FIFO [head, tail) and counts. */
static uint32_t s_vis_head, s_vis_tail;
static uint32_t s_vis_reports, s_vis_dropped, s_vis_failed;

static void d3d_report(void)
{
    fprintf(stderr, "[GPU] d3d11: %u colour clears (%u without a surface),"
            " %u presents, %u surfaces made%c",
            s_stat.clears, s_stat.clears_skipped, s_stat.presents,
            s_stat.surfaces, 10);
    fprintf(stderr, "[GPU] d3d11: %u batches: %u drawn (%u textured, %u"
            " through the combiners, %u triangles); not drawn: %u program"
            " did not run, %u not screen-space, %u no surface; %u vertices"
            " needing a near clip: %u triangles clipped, %u wholly behind; %u"
            " triangles culled%c",
            s_stat.batches, s_stat.drawn, s_stat.textured, s_stat.combined,
            s_stat.tris, s_stat.skip_program,
            s_stat.skip_not_screen, s_stat.skip_surface,
            s_stat.verts_need_clip, s_stat.tris_clipped, s_stat.tris_behind,
            s_stat.tris_culled,
            10);
    if (s_vsh_gpu > 0) {
        uint32_t made, failed, queued;
        double ms;
        nv2a_vsh_gpu_draw_stats(&made, &failed, &queued, &ms);
        fprintf(stderr, "[VSHGPU] %u program batches drawn with the program"
                " on the GPU; on the CPU: %u while its shader compiled, %u"
                " kept there, %u with inputs too big; %u draw shaders made"
                " (%u failed, %u waiting), %.0f ms compiling%c",
                s_stat.vsh_gpu, s_stat.vsh_cpu_waiting, s_stat.vsh_cpu_kept,
                s_stat.vsh_cpu_inputs, made, failed, queued, ms, 10);
        {
            uint64_t nb, bytes, wraps, hits, hit_bytes;
            nv2a_vsh_gpu_input_stats(&nb, &bytes, &wraps);
            nv2a_vsh_gpu_cache_stats(&hits, &hit_bytes);
            fprintf(stderr, "[VSHGPU] inputs: %.1f MB copied, %.1f MB drawn"
                    " from an earlier copy (%llu spans), %llu ring wraps%c",
                    bytes / 1048576.0, hit_bytes / 1048576.0,
                    (unsigned long long)hits, (unsigned long long)wraps, 10);
        }
    }
    fprintf(stderr, "[GPU] d3d11: textures: %u made, %u uploads (%u of them"
            " DXT kept compressed), %u binds unchanged, %u binds of a format"
            " the sampler cannot read%c",
            s_stat.tex_made, s_stat.tex_uploads, s_stat.tex_bc,
            s_stat.tex_reused, s_stat.tex_unreadable, 10);
    if (s_tex_sample == 1)
        fprintf(stderr, "[GPU] d3d11: texture checks: %u by a sample, %u full%c",
                s_tex_sampled, s_tex_full, 10);
    else if (s_tex_sample == 2)
        fprintf(stderr, "[GPU] d3d11: texture checks (check mode): %u by a sample,"
                " %u full, %u changes the sample missed%c",
                s_tex_sampled, s_tex_full, s_tex_missed, 10);
    fprintf(stderr, "[GPU] d3d11: mip levels: %u binds sampled through the"
            " chain, %u binds of a texture with levels under a level-0 filter%c",
            s_stat.mip_binds, s_stat.mip_unused, 10);
    fprintf(stderr, "[GPU] d3d11: cube maps: %u binds, %u cube addresses with"
            " a GPU-drawn face (read stale from guest memory)%c",
            s_stat.cube_binds, s_stat.cube_drawn, 10);
    fprintf(stderr, "[GPU] d3d11: render to texture: %u binds of a GPU"
            " surface (%u copy textures made), %u of a surface in a reading"
            " not handled (guest memory used); %.0f Mpx copied, %u copies"
            " of only the part read; %u read as they are (no copy)%c",
            s_stat.rtt_binds, s_stat.rtt_made,
            s_stat.rtt_unhandled, (double)s_stat.rtt_px / 1e6,
            s_stat.rtt_rects, s_stat.rtt_direct, 10);
    if (s_stat.boosted)
        fprintf(stderr, "[GPU] d3d11: boosted surfaces (xbox_SetSurfaceBoost):"
                " %u made, %u stage reads filled in (RECOMP_BOOST_FILL), %u"
                " projected nearest-only (RECOMP_BOOST_NEAREST)%c",
                s_stat.boosted, s_stat.rtt_filled, s_stat.near_draws, 10);
    if (s_stat.tex_smooth)
        fprintf(stderr, "[GPU] d3d11: %u stage reads smoothed"
                " (xbox_SetLightmaps)%c", s_stat.tex_smooth, 10);
    if (s_stat.lm_deep)
        fprintf(stderr, "[GPU] d3d11: %u light map reads deepened or"
                " lightened (xbox_SetLightmapDepth)%c", s_stat.lm_deep, 10);
    if (s_stat.lm_mixed)
        fprintf(stderr, "[GPU] d3d11: %u light map reads mixed with the"
                " picture before%c", s_stat.lm_mixed, 10);
    if (s_stat.lit_draws || s_stat.lit_waits)
        fprintf(stderr, "[GPU] d3d11: per-pixel lit draws: %u (%u per vertex:"
                " shader not ready)%c", s_stat.lit_draws, s_stat.lit_waits, 10);
    if (s_stat.caus_draws || s_stat.caus_passes || s_stat.caus_skipped)
        fprintf(stderr, "[GPU] d3d11: light ripples: %u water batches with"
                " them on the bed, %u passes under water (%u skipped)%c",
                s_stat.caus_draws, s_stat.caus_passes, s_stat.caus_skipped,
                10);
    if (s_stat.eyes)
        fprintf(stderr, "[GPU] d3d11: %u views with an eye (NV_HOST_FX_EYE),"
                " %u lit draws with the rim light on, %u with a wet shine%c",
                s_stat.eyes, s_stat.rim_draws, s_stat.shine_draws, 10);
    if (s_dbgq) {
        d3d_debug_drain();
        fprintf(stderr, "[D3DDBG] %u debug layer messages of %u kinds%c",
                s_dbg_total, s_dbg_nids, 10);
    }
    if (s_stat.movie_43)
        fprintf(stderr, "[GPU] d3d11: %u movie batches drawn in 4:3"
                " (xbox_SetMovieStretch)%c", s_stat.movie_43, 10);
    if (s_stat.movie_fill)
        fprintf(stderr, "[GPU] d3d11: %u movie batches zoomed to the window's width"
                " (xbox_SetMovieFill)%c", s_stat.movie_fill, 10);
    if (s_stat.movie_part)
        fprintf(stderr, "[GPU] d3d11: %u movie batches in part of the frame,"
                " not squeezed (movie_fills_clip)%c", s_stat.movie_part, 10);
    if (s_stat.movie_made || s_stat.movie_reused)
        fprintf(stderr, "[GPU] d3d11: movie upscaling: %u frames made (%u"
                " with chroma rows in pairs), %u binds of one already made"
                " (xbox_SetMovieUpscale)%c", s_stat.movie_made,
                s_stat.movie_paired, s_stat.movie_reused, 10);
    if (s_stat.layout_draws)
        fprintf(stderr, "[GPU] d3d11: hud layout: %u batches squeezed to the"
                " guest's shape (host layout)%c", s_stat.layout_draws, 10);
    {
        static uint32_t last_presents;
        rtt_kind_report(s_stat.presents - last_presents);
        last_presents = s_stat.presents;
    }
    gt_report();
    fprintf(stderr, "[GPU] d3d11: depth/stencil: %u buffers made, %u clears,"
            " %u batches drawn with them, %u on a surface too big for them"
            " (drawn without); %u reads as a texture, %u in a reading not"
            " handled (guest memory used)%c", s_stat.zeta_made,
            s_stat.zeta_clears, s_stat.zeta_draws, s_stat.zeta_too_big,
            s_stat.zeta_reads, s_stat.zeta_unhandled, 10);
    if (cutout_on())
        fprintf(stderr, "[GPU] d3d11: cut-out depth (RECOMP_CUTOUT_DEPTH):"
                " %u blended batches drawn again into depth; %u batches"
                " left out for a stage-0 texture under %ux%u%c",
                s_stat.cutout_draws, s_stat.cutout_tiny, CUT_MIN_SIDE,
                CUT_MIN_SIDE, 10);
    if (s_pss_on > 0)
        fprintf(stderr, "[GPU] d3d11: combiner setups (RECOMP_PS_SPEC): %u"
                " seen, %ld compiled, %ld from the cache, %ld failed, %.1f s"
                " of compile threads; batches %llu with their own shader,"
                " %llu with the one (theirs not ready); %u listed at the"
                " start, %ld of them loaded ahead, %ld compiled ahead%c",
                s_pss_seen, (long)s_pss_compiled, (long)s_pss_loaded,
                (long)s_pss_failed, (double)s_pss_us / 1e6,
                (unsigned long long)s_pss_draws,
                (unsigned long long)s_pss_waits, s_pss_listed,
                (long)s_pss_pre_loaded, (long)s_pss_pre_compiled, 10);
    if (s_names_pp || s_names_raw)
        fprintf(stderr, "[GPU] d3d11: shader cache names: %ld from the"
                " preprocessed source (%.0f ms preprocessing), %ld from the"
                " raw source (preprocessing failed)%c", (long)s_names_pp,
                (double)s_names_us / 1000.0, (long)s_names_raw, 10);
    if (s_stat.dof_drawn || s_stat.dof_skipped)
        fprintf(stderr, "[GPU] d3d11: host depth of field: %u drawn, %u not"
                " (no surface, depth buffer or shaders)%c", s_stat.dof_drawn,
                s_stat.dof_skipped, 10);
    if (s_stat.off_drawn || s_stat.off_skipped)
        fprintf(stderr, "[GPU] d3d11: host offscreen pictures: %u drawn, %u"
                " not (no surface, depth buffer or shader)%c", s_stat.off_drawn,
                s_stat.off_skipped, 10);
    if (s_stat.ao_drawn || s_stat.ao_skipped)
        fprintf(stderr, "[GPU] d3d11: host ambient occlusion: %u drawn, %u"
                " not (not the frame, no depth buffer, or no shaders)%c",
                s_stat.ao_drawn, s_stat.ao_skipped, 10);
    if (s_stat.mblur_drawn || s_stat.mblur_skipped)
        fprintf(stderr, "[GPU] d3d11: host motion blur: %u drawn, %u not"
                " (not the frame, no depth buffer, or no shaders)%c",
                s_stat.mblur_drawn, s_stat.mblur_skipped, 10);
    if (s_stat.water_copies || s_stat.water_skipped || s_stat.water_passes
        || s_stat.water_pass_nocopy || s_stat.water_held)
        fprintf(stderr, "[GPU] d3d11: water: %u copies kept (%u of them taken"
                " late, at the first water batch), %u marks held and not"
                " needed (no water drawn), %u not (not the frame or no depth"
                " buffer); %u windows, %u without a copy; water batches %u"
                " clear, %u coloured, %u left as drawn, %u other batches in"
                " the windows; %u drawn tinted (debug view), %u drawn clear"
                " (%u of them coloured fluids, %u with ripples), %u as the"
                " title's while their shader was made%c",
                s_stat.water_copies, s_stat.water_late,
                s_stat.water_held - s_stat.water_late, s_stat.water_skipped,
                s_stat.water_passes, s_stat.water_pass_nocopy,
                s_stat.water_batches[1], s_stat.water_batches[2],
                s_stat.water_batches[3], s_stat.water_batches[0],
                s_stat.water_masked, s_stat.water_drawn, s_stat.water_fluids,
                s_stat.water_flow, s_stat.water_waits, 10);
    if (s_stat.rip_steps || s_stat.rip_rings || s_stat.rip_idle
        || s_stat.water_rings)
        fprintf(stderr, "[GPU] d3d11: water rings: %u sheet steps, %u rings"
                " taken, %u sheets cleared, %u marks without water lately;"
                " %u water batches drawn with them%c", s_stat.rip_steps,
                s_stat.rip_rings, s_stat.rip_resets, s_stat.rip_idle,
                s_stat.water_rings, 10);
    fprintf(stderr, "[GPU] d3d11: %u texture reads (once per texture per"
            " flip) from guest memory inside a GPU surface or zeta buffer"
            " (stale); surface binds:"
            " %u of a surface not drawn for 2+ flips, %u with a twin at the"
            " same address%c", s_stat.stale_reads, s_stat.rtt_old,
            s_stat.rtt_twin, 10);
    fprintf(stderr, "[GPU] d3d11: surface table (%d slots): %u evictions"
            " (%d addresses), %u texture binds of an evicted surface%c",
            GPU_SURFACES, s_stat.evictions, s_nevicted,
            s_stat.evicted_reads, 10);
    fprintf(stderr, "[GPU] d3d11: rings: vertices %u wraps (%u MB), indices"
            " %u wraps (%u MB)%c", s_vb.wraps, s_vb.bytes >> 20,
            s_ib_ring.wraps, s_ib_ring.bytes >> 20, 10);
    fprintf(stderr, "[GPU] d3d11: pacing: %u waits for the GPU, %.0f ms%c",
            s_pace_waits, s_pace_wait_ms, 10);
    present_gap_report();
    fprintf(stderr, "[GPU] d3d11: visibility reports: %u written, %u waiting,"
            " %u written as visible unmeasured (GPU too far behind), %u"
            " queries not made%c", s_vis_reports, s_vis_tail - s_vis_head,
            s_vis_dropped, s_vis_failed, 10);
    if (s_shadow)
        fprintf(stderr, "[GPU] d3d11 shadow: %u frames dumped beside the"
                " software ones (%u from a surface the GPU never made)%c",
                s_stat.shadow_dumps, s_stat.shadow_no_surface, 10);
    ct_report();
}

/* Visibility tests: NV2A counts the samples that pass the depth and stencil
 * tests while SET_ZPASS_PIXEL_COUNT_ENABLE is on, from CLEAR_REPORT_VALUE, and
 * GET_REPORT writes the count. D3D11's occlusion query counts the same thing.
 * One query per stretch of counting; a report sums the stretches since the
 * last clear and is written once the GPU has answered all of them, in order.
 * Until then the title's slot reads incomplete (D3D set it to 0xFFFFFFFF),
 * as it does on the console while its GPU catches up.
 *
 * Without this every report said 0 pixels: harmless while the reports went
 * astray (they landed in D3D's pushbuffer, fixed in xbox_ContiguousAllocEx),
 * but once they reached their slots Conker took its characters for hidden
 * and stopped drawing them (the throne, Berri; 2026-10-14).
 *
 * At a render scale a pixel the guest draws covers sx x sy host pixels, so
 * each stretch's count is divided by the largest such area drawn into while
 * it counted (vis_note_scale), and a count that rounds to nothing but saw
 * something is 1: what the title compares is guest pixels. */
#define VIS_STRETCHES 8               /* stretches summed into one report */
#define VIS_PENDING   1024            /* reports waiting for the GPU */
static ID3D11Query *s_vis_open;       /* counting now */
static float s_vis_open_area = 1.0f;  /* host pixels per guest pixel in it */
static ID3D11Query *s_vis_since[VIS_STRETCHES];
static float s_vis_since_area[VIS_STRETCHES];
static int s_vis_nsince, s_vis_overflow;
/* RECOMP_VIS_LOG=1: a [VIS] line per report, with what was drawn while it
 * counted (since the last clear): batches, triangles, the screen box and
 * depth range of their vertices (guest pixels and depth units), the depth
 * test, and whether a depth buffer was bound. For finding which test reads
 * "visible" when it should not. */
typedef struct {
    uint32_t batches, tris, empty, zbound, nozeta, func, test, mask, cmask;
    uint32_t sw, sh, zoff;
    float x0, y0, x1, y1, z0, z1, w0, w1;
} VisInfo;
static int s_vis_log = -1;
static VisInfo s_vis_info;
static struct {
    uint32_t at;
    uint64_t stamp;
    ID3D11Query *q[VIS_STRETCHES];
    float area[VIS_STRETCHES];
    int nq, overflow;
    LONGLONG since;                   /* QPC when queued, to flush once */
    int flushed;
    VisInfo info;
    uint32_t frame;
} s_vis_pend[VIS_PENDING];

/* A batch drawn (nidx indices built) while counting; RECOMP_VIS_LOG only. */
static void vis_note_batch(const Nv2aVshOutput *v, uint32_t n, uint32_t nidx)
{
    VisInfo *f = &s_vis_info;
    uint32_t i;
    if (s_vis_log < 0)
        s_vis_log = getenv("RECOMP_VIS_LOG") != NULL;
    if (!s_vis_log || !s_vis_open)
        return;
    if (!f->batches) {
        f->x0 = f->y0 = f->z0 = f->w0 = 3.0e38f;
        f->x1 = f->y1 = f->z1 = f->w1 = -3.0e38f;
    }
    f->batches++;
    f->tris += nidx / 3;
    if (!nidx)
        f->empty++;
    for (i = 0; i < n; i++) {
        const float *p = v[i].pos;
        if (p[0] < f->x0) f->x0 = p[0];
        if (p[0] > f->x1) f->x1 = p[0];
        if (p[1] < f->y0) f->y0 = p[1];
        if (p[1] > f->y1) f->y1 = p[1];
        if (p[2] < f->z0) f->z0 = p[2];
        if (p[2] > f->z1) f->z1 = p[2];
        if (p[3] < f->w0) f->w0 = p[3];
        if (p[3] > f->w1) f->w1 = p[3];
    }
    f->func = g_pb.depth_func;
    f->test = g_pb.depth_test;
    f->mask = g_pb.depth_mask;
    f->cmask = g_pb.color_mask;
    f->zoff = g_pb.zeta_offset;
}

/* The same batch's target: surface si, depth buffer zi (-1: none). */
static void vis_note_target(int si, int zi)
{
    if (!s_vis_log || !s_vis_open)
        return;
    if (zi >= 0)
        s_vis_info.zbound++;
    else if (g_pb.depth_test)
        s_vis_info.nozeta++;
    s_vis_info.sw = s_surf[si].w;
    s_vis_info.sh = s_surf[si].h;
}

static void vis_begin(void)
{
    D3D11_QUERY_DESC qd;
    qd.Query = D3D11_QUERY_OCCLUSION;
    qd.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &s_vis_open))) {
        s_vis_open = NULL;
        s_vis_failed++;
        return;
    }
    s_vis_open_area = 1.0f;
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_vis_open);
}

/* A batch is drawn into a surface of `area` host pixels per guest pixel. */
static void vis_note_scale(float area)
{
    if (s_vis_open && area > s_vis_open_area)
        s_vis_open_area = area;
}

static void vis_end(void)
{
    if (!s_vis_open)
        return;
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_vis_open);
    if (s_vis_nsince < VIS_STRETCHES) {
        s_vis_since_area[s_vis_nsince] = s_vis_open_area;
        s_vis_since[s_vis_nsince++] = s_vis_open;
    } else {
        ID3D11Query_Release(s_vis_open);
        s_vis_overflow = 1;           /* reported as visible, see vis_write */
    }
    s_vis_open = NULL;
}

static void vis_clear(void)
{
    int i;
    for (i = 0; i < s_vis_nsince; i++)
        ID3D11Query_Release(s_vis_since[i]);
    s_vis_nsince = 0;
    s_vis_overflow = 0;
    memset(&s_vis_info, 0, sizeof s_vis_info);
}

static void d3d_zpass(int what)
{
    if (s_shadow)
        return;
    if (what == 0) {                  /* clear: a count running now restarts */
        int was_open = s_vis_open != NULL;
        if (was_open) {
            ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_vis_open);
            ID3D11Query_Release(s_vis_open);
            s_vis_open = NULL;
        }
        vis_clear();
        if (was_open)
            vis_begin();
    } else if (what == 1) {
        if (!s_vis_open)
            vis_begin();
    } else {
        vis_end();
    }
}

/* Host effects (nv2a_pb_state.h). NV_HOST_FX_DOF: depth of field over the
 * current colour surface's clip, from its depth buffer (dof_d3d11.c), in
 * place of the title's own, which the game left out. */
static float host_float(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

/* NV_HOST_FX_AO: ambient occlusion over the current colour surface's clip
 * (ao_d3d11.c). Only on a frame-sized surface with a depth buffer: a mark
 * that lands while a small target is current (a game drawing a light map
 * mid-scene) is counted and skipped. */
static void d3d_host_ao(const uint32_t *p)
{
    AoParams ap;
    int si, zi;

    si = surface_current();
    zi = si >= 0 && s_surf[si].w >= 320 && g_pb.clip_w >= 64
             && g_pb.clip_h >= 48
         ? zeta_current(0, s_surf[si].scaled, s_surf[si].boost,
                        s_surf[si].tw, s_surf[si].th) : -1;
    ap.zn = host_float(p[0]);
    ap.zf = host_float(p[1]);
    ap.sx = host_float(p[2]);
    ap.sy = host_float(p[3]);
    ap.radius = host_float(p[4]);
    ap.strength = host_float(p[5]);
    ap.flags = p[6];
    ap.fade_end = host_float(p[7]);
    if (zi < 0 || !ao_draw(s_dev, s_ctx, s_surf[si].tex, s_surf[si].rtv,
                           s_zeta[zi].srv_z, s_zeta[zi].srv_s,
                           to_host(g_pb.clip_x, surf_sx(si)),
                           to_host(g_pb.clip_y, surf_sy(si)),
                           to_host(g_pb.clip_w, surf_sx(si)),
                           to_host(g_pb.clip_h, surf_sy(si)), &ap)) {
        s_stat.ao_skipped++;
        return;
    }
    s_stat.ao_drawn++;
    gt_mark(GT_AO, GT_KEYS);
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host ambient occlusion on %08X, %ux%u"
                " (radius %g, strength %g, flags %u)%c", s_surf[si].addr,
                g_pb.clip_w, g_pb.clip_h, (double)ap.radius,
                (double)ap.strength, ap.flags, 10);
}

/* NV_HOST_FX_MBLUR: camera motion blur over the current colour surface's
 * clip (mblur_d3d11.c); like the ambient occlusion, only on a frame-sized
 * surface with a depth buffer. */
static void d3d_host_mblur(const uint32_t *p)
{
    MblurParams mp;
    int si, zi, i;

    si = surface_current();
    zi = si >= 0 && s_surf[si].w >= 320 && g_pb.clip_w >= 64
             && g_pb.clip_h >= 48
         ? zeta_current(0, s_surf[si].scaled, s_surf[si].boost,
                        s_surf[si].tw, s_surf[si].th) : -1;
    for (i = 0; i < 4; i++)
        mp.q[i] = host_float(p[i]);
    for (i = 0; i < 3; i++)
        mp.t[i] = host_float(p[4 + i]);
    mp.zn = host_float(p[7]);
    mp.zf = host_float(p[8]);
    mp.sx = host_float(p[9]);
    mp.sy = host_float(p[10]);
    mp.amount = host_float(p[11]);
    mp.max_blur = host_float(p[12]);
    mp.centre = host_float(p[13]);
    mp.flags = p[14];
    if (zi < 0 || !mblur_draw(s_dev, s_ctx, s_surf[si].tex, s_surf[si].rtv,
                              s_zeta[zi].srv_z,
                              to_host(g_pb.clip_x, surf_sx(si)),
                              to_host(g_pb.clip_y, surf_sy(si)),
                              to_host(g_pb.clip_w, surf_sx(si)),
                              to_host(g_pb.clip_h, surf_sy(si)),
                              (float)g_pb.clip_h, &mp)) {
        s_stat.mblur_skipped++;
        return;
    }
    s_stat.mblur_drawn++;
    gt_mark(GT_MBLUR, GT_KEYS);
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host motion blur on %08X, %ux%u (share"
                " %g, longest %g, middle %g, flags %u)%c", s_surf[si].addr,
                g_pb.clip_w, g_pb.clip_h, (double)mp.amount,
                (double)mp.max_blur, (double)mp.centre, mp.flags, 10);
}

/* NV_HOST_FX_WATER_COPY: the colour surface and its depth buffer to be kept
 * as they are now (WaterState). Like the ambient occlusion, only on a
 * frame-sized surface with a depth buffer. Taken now while water was drawn
 * in the last WATER_IDLE presents; otherwise held, and taken at the
 * window's first water batch (water_take_pending), so a level or a view
 * without water costs nothing. */
static void d3d_host_water_copy(const uint32_t *p)
{
    int si, zi;

    s_water.valid = 0;
    s_water.pending = 0;
    s_water.open = 0;
    si = surface_current();
    zi = si >= 0 && s_surf[si].w >= 320 && g_pb.clip_w >= 64
             && g_pb.clip_h >= 48
         ? zeta_current(0, s_surf[si].scaled, s_surf[si].boost,
                        s_surf[si].tw, s_surf[si].th) : -1;
    if (zi < 0) {
        s_stat.water_skipped++;
        return;
    }
    memcpy(s_water.p, p, sizeof s_water.p);
    s_water.copy_addr = p[0];
    /* The view: the clip now, as the title's copy takes it (0x00064B60 of
     * Conker blits the view's rectangle). */
    s_water.pend_clip[0] = g_pb.clip_x;
    s_water.pend_clip[1] = g_pb.clip_y;
    s_water.pend_clip[2] = g_pb.clip_w;
    s_water.pend_clip[3] = g_pb.clip_h;
    if (s_water.seen_at && s_water.presents - s_water.seen_at <= WATER_IDLE) {
        water_take(si, zi, s_water.pend_clip, 0);
        return;
    }
    s_water.pending = 1;
    s_water.pend_si = si;
    s_water.pend_zi = zi;
    s_water.pend_addr = s_surf[si].addr;
    s_stat.water_held++;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host water copy held (no water drawn"
                " lately): taken at the first water batch%c", 10);
}

/* NV_HOST_FX_WATER_PASS: p0 1 the window opens, 0 it closes. A window
 * without a copy (kept or held) this frame tells no water batches (they
 * draw as the title's). */
static void d3d_host_water_pass(const uint32_t *p)
{
    if (p[0]) {
        s_water.open = s_water.valid || s_water.pending;
        s_water.pass_batches = 0;
        if (s_water.open)
            s_stat.water_passes++;
        else
            s_stat.water_pass_nocopy++;
        if (g_pb_ftrace == 2)
            fprintf(stderr, "[FTRACE]     host water window opens%s%c",
                    s_water.open ? "" : " (no copy this frame: as drawn)", 10);
        return;
    }
    if (g_pb_ftrace == 2 && s_water.open)
        fprintf(stderr, "[FTRACE]     host water window closes: %u water"
                " batches%s%c", s_water.pass_batches,
                s_water.pending ? " (the held copy was not needed)" : "", 10);
    s_water.open = 0;
    s_water.pending = 0;
    s_rip_view = -1;                    /* the next view marks its own */
}

/* NV_HOST_FX_OFFSCREEN (nv2a_pb_state.h): from p0 = 1 to p0 = 0 the title's
 * draws go to a picture and a depth buffer of ours instead of the current
 * colour surface and its zeta, both made like those (size, format, scale)
 * and cleared at the start (colour 0, depth far). Done by swapping our
 * textures and views into the surface's and the zeta's slots for the
 * window, so every path that draws, copies or dumps there takes ours, and
 * back at the end. Then the resolve: our picture with alpha 1 where
 * something was drawn (its depth nearer than far: the back end never
 * writes a surface's alpha) and 0 elsewhere, kept for the host overlay
 * (xbox_GpuOffscreenImage) until the next present but one. Use: a host's
 * picture of 3D things drawn by the title's own code (a menu's models)
 * that nothing in the world hides and no after-effect touches. */
static const char s_hlsl_off[] =
"/* The offscreen picture's resolve, on zvs: the colour where the depth\n"
"   was written, else transparent. */\n"
"Texture2D oc : register(t6); Texture2D<float> oz : register(t4);\n"
"float4 ops(float4 p : SV_Position) : SV_Target {\n"
"  int3 c = int3(p.xy, 0);\n"
"  return oz.Load(c) < 1.0 ? float4(oc.Load(c).rgb, 1.0)\n"
"                          : float4(0.0, 0.0, 0.0, 0.0);\n"
"}\n";


static void off_free_textures(void)
{
#define OFF_REL(x, T) if (s_off.x) { T##_Release(s_off.x); s_off.x = NULL; }
    OFF_REL(rtv, ID3D11RenderTargetView)
    OFF_REL(out_rtv, ID3D11RenderTargetView)
    OFF_REL(srv, ID3D11ShaderResourceView)
    OFF_REL(zsrv, ID3D11ShaderResourceView)
    OFF_REL(out_srv, ID3D11ShaderResourceView)
    OFF_REL(dsv, ID3D11DepthStencilView)
    OFF_REL(tex, ID3D11Texture2D)
    OFF_REL(ztex, ID3D11Texture2D)
    OFF_REL(out, ID3D11Texture2D)
#undef OFF_REL
    s_off.w = s_off.h = 0;
}

/* Our three textures made like surface si's and zeta zi's: 1 when ready. */
static int off_fit(int si, int zi)
{
    D3D11_TEXTURE2D_DESC cd, zd;
    D3D11_DEPTH_STENCIL_VIEW_DESC dvd;
    D3D11_SHADER_RESOURCE_VIEW_DESC zvd;

    if (s_off.state == 0) {
        ID3DBlob *b = compile_src(s_hlsl_off, "ops", "ps_4_0", 0, NULL);
        s_off.state = -1;
        if (b && s_zvs && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev,
                ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b),
                NULL, &s_off.ps)))
            s_off.state = 1;
        if (b)
            ID3D10Blob_Release(b);
        if (s_off.state < 0)
            fprintf(stderr, "[GPU] d3d11: no offscreen pictures (its resolve"
                    " shader failed)%c", 10);
    }
    if (s_off.state < 0 || !s_surf[si].tex || !s_zeta[zi].tex
        || !s_zeta[zi].dsv || !s_zeta[zi].srv_z)
        return 0;
    ID3D11Texture2D_GetDesc(s_surf[si].tex, &cd);
    ID3D11Texture2D_GetDesc(s_zeta[zi].tex, &zd);
    if (s_off.tex && s_off.w == cd.Width && s_off.h == cd.Height) {
        D3D11_TEXTURE2D_DESC have;
        ID3D11Texture2D_GetDesc(s_off.ztex, &have);
        if (have.Width == zd.Width && have.Height == zd.Height
            && have.Format == zd.Format)
            return 1;
    }
    off_free_textures();
    ID3D11DepthStencilView_GetDesc(s_zeta[zi].dsv, &dvd);
    ID3D11ShaderResourceView_GetDesc(s_zeta[zi].srv_z, &zvd);
    cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    cd.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &cd, NULL, &s_off.tex))
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)s_off.tex, NULL, &s_off.rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)s_off.tex, NULL, &s_off.srv))
        || FAILED(ID3D11Device_CreateTexture2D(s_dev, &cd, NULL, &s_off.out))
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev,
                (ID3D11Resource *)s_off.out, NULL, &s_off.out_rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)s_off.out, NULL, &s_off.out_srv))
        || FAILED(ID3D11Device_CreateTexture2D(s_dev, &zd, NULL, &s_off.ztex))
        || FAILED(ID3D11Device_CreateDepthStencilView(s_dev,
                (ID3D11Resource *)s_off.ztex, &dvd, &s_off.dsv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev,
                (ID3D11Resource *)s_off.ztex, &zvd, &s_off.zsrv))) {
        static int said;
        if (!said++)
            fprintf(stderr, "[GPU] d3d11: an offscreen picture %ux%u could"
                    " not be made%c", cd.Width, cd.Height, 10);
        off_free_textures();
        return 0;
    }
    s_off.w = cd.Width;
    s_off.h = cd.Height;
    return 1;
}

/* Ours into surface si's and zeta zi's slots, or theirs back. */
static void off_swap(int in)
{
    GpuSurface *s = &s_surf[s_off.si];
    GpuZeta *z = &s_zeta[s_off.zi];

    if (in) {
        s_off.keep_tex = s->tex;   s->tex = s_off.tex;
        s_off.keep_rtv = s->rtv;   s->rtv = s_off.rtv;
        s_off.keep_srv = s->srv;   s->srv = NULL;
        s_off.keep_ztex = z->tex;  z->tex = s_off.ztex;
        s_off.keep_dsv = z->dsv;   z->dsv = s_off.dsv;
        s_off.keep_zsrv = z->srv_z; z->srv_z = s_off.zsrv;
        s_off.keep_ssrv = z->srv_s; z->srv_s = NULL;
    } else {
        s->tex = s_off.keep_tex;
        s->rtv = s_off.keep_rtv;
        if (s->srv && s->srv != s_off.keep_srv)    /* made in the window, on ours */
            ID3D11ShaderResourceView_Release(s->srv);
        s->srv = s_off.keep_srv;
        z->tex = s_off.keep_ztex;
        z->dsv = s_off.keep_dsv;
        z->srv_z = s_off.keep_zsrv;
        z->srv_s = s_off.keep_ssrv;
    }
}

static void off_resolve(void)
{
    ID3D11ShaderResourceView *none[3] = { NULL, NULL, NULL };
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;

    vp.TopLeftX = vp.TopLeftY = 0.0f;
    vp.Width = (float)s_off.w;
    vp.Height = (float)s_off.h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    sc.left = sc.top = 0;
    sc.right = (LONG)s_off.w;
    sc.bottom = (LONG)s_off.h;
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_off.out_rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_zvs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_off.ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 1, &s_off.zsrv);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 6, 1, &s_off.srv);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 3, none);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
}

/* xbox_GpuOffscreenDump: the next resolved picture written to a file (a debug
 * aid for a host's layout): "OFF1", width, height (u32), the frame's clip on
 * it (4 floats: left, top, width, height in its pixels), then BGRA rows, top
 * first. */
static char s_off_dump_path[512];
static volatile LONG s_off_dump_want;

void xbox_GpuOffscreenDump(const char *path)
{
    if (!path || !path[0] || strlen(path) >= sizeof s_off_dump_path)
        return;
    memcpy(s_off_dump_path, path, strlen(path) + 1);
    InterlockedExchange(&s_off_dump_want, 1);
}

static void off_dump(void)
{
    D3D11_TEXTURE2D_DESC d;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *st = NULL;
    const int si = s_off.si;
    float clip[4];
    FILE *f;

    if (!InterlockedExchange(&s_off_dump_want, 0))
        return;
    ID3D11Texture2D_GetDesc(s_off.out, &d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &st)))
        return;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)s_off.out);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        ID3D11Texture2D_Release(st);
        return;
    }
    clip[0] = (float)to_host(g_pb.clip_x, surf_sx(si));
    clip[1] = (float)to_host(g_pb.clip_y, surf_sy(si));
    clip[2] = (float)to_host(g_pb.clip_x + g_pb.clip_w, surf_sx(si)) - clip[0];
    clip[3] = (float)to_host(g_pb.clip_y + g_pb.clip_h, surf_sy(si)) - clip[1];
    f = fopen(s_off_dump_path, "wb");
    if (f) {
        fwrite("OFF1", 1, 4, f);
        fwrite(&d.Width, 4, 1, f);
        fwrite(&d.Height, 4, 1, f);
        fwrite(clip, 4, 4, f);
        for (uint32_t r = 0; r < d.Height; r++)
            fwrite((const uint8_t *)m.pData + (size_t)r * m.RowPitch, 4, d.Width, f);
        fclose(f);
        fprintf(stderr, "[GPU] d3d11: offscreen picture written to %s (%ux%u)%c", s_off_dump_path,
                d.Width, d.Height, 10);
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    ID3D11Texture2D_Release(st);
}

static void d3d_host_offscreen(const uint32_t *p)
{
    static const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    if (p[0]) {
        int si, zi;
        if (s_off.on)
            return;
        si = surface_current();
        zi = si >= 0 ? zeta_current(0, s_surf[si].scaled, s_surf[si].boost,
                                    s_surf[si].tw, s_surf[si].th) : -1;
        if (zi < 0 || !off_fit(si, zi)) {
            s_stat.off_skipped++;
            return;
        }
        s_off.si = si;
        s_off.zi = zi;
        s_off.addr = s_surf[si].addr;
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_off.rtv, clear);
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, s_off.dsv,
                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        off_swap(1);
        s_off.on = 1;
        if (g_pb_ftrace == 2)
            fprintf(stderr, "[FTRACE]     host offscreen picture on, for %08X%c",
                    s_off.addr, 10);
        return;
    }
    if (!s_off.on)
        return;
    /* (Merged batches are flushed by the executor before any host method.) */
    off_swap(0);
    s_off.on = 0;
    off_resolve();
    off_dump();
    s_off.ready = 1;
    s_stat.off_drawn++;
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host offscreen picture off%c", 10);
}

/* For the host overlay, during its hook: the offscreen picture the frame
 * being shown drew (NV_HOST_FX_OFFSCREEN), with alpha, and where to lay it
 * so it lines up with that frame: uv the part of it (0..1: left, top,
 * right, bottom), dst the rectangle on the overlay's target (pixels, the
 * same order). 0 when this frame drew none. */
int xbox_GpuOffscreenImage(void **srv, float uv[4], float dst[4])
{
    if (!s_off.show || !s_off.out_srv || !s_map_ok || s_shown < 0
        || s_surf[s_shown].addr != s_off.addr || !s_off.w || !s_off.h)
        return 0;
    *srv = s_off.out_srv;
    uv[0] = s_map_src[0] / (float)s_off.w;
    uv[1] = s_map_src[1] / (float)s_off.h;
    uv[2] = (s_map_src[0] + s_map_src[2]) / (float)s_off.w;
    uv[3] = (s_map_src[1] + s_map_src[3]) / (float)s_off.h;
    dst[0] = s_map_dst[0];
    dst[1] = s_map_dst[1];
    dst[2] = s_map_dst[0] + s_map_dst[2];
    dst[3] = s_map_dst[1] + s_map_dst[3];
    return 1;
}

/* For the host overlay, during its hook: where the frame being shown lies
 * on the overlay's target (pixels: left, top, right, bottom); 0 when none
 * is. A spot there is a guest frame spot: (x - left) / (right - left) of
 * the frame's width. */
int xbox_GpuShownRect(float dst[4])
{
    if (!s_map_ok || s_shown < 0)
        return 0;
    dst[0] = s_map_dst[0];
    dst[1] = s_map_dst[1];
    dst[2] = s_map_dst[0] + s_map_dst[2];
    dst[3] = s_map_dst[1] + s_map_dst[3];
    return 1;
}

/* NV_HOST_FX_PROBE: the marks, and the answer once the GPU has it. The
 * textures' names are worked out here, for the few draws that were seen:
 * the title's bytes as they are now, a frame or two after the draw. */
static volatile LONG s_probe_lk;
static XboxProbeHit s_probe_out[XBOX_PROBE_HITS];
static int      s_probe_nout;
static uint32_t s_probe_serial, s_probe_tried;

static void probe_lock(void)
{
    while (InterlockedExchange(&s_probe_lk, 1))
        SwitchToThread();
}

static void probe_unlock(void)
{
    InterlockedExchange(&s_probe_lk, 0);
}

int xbox_ProbeResult(XboxProbeHit *out, int max, uint32_t *serial,
                     uint32_t *draws)
{
    int n;

    probe_lock();
    n = s_probe_nout < max ? s_probe_nout : max;
    if (n > 0)
        memcpy(out, s_probe_out, (size_t)n * sizeof *out);
    if (serial)
        *serial = s_probe_serial;
    if (draws)
        *draws = s_probe_tried;
    probe_unlock();
    return n > 0 ? n : 0;
}

static uint64_t probe_tex_name(const Texture *t)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = t->cube || t->depth > 1 ? 0 : pb_tex_bytes(t);
    uint64_t name;

    if (!bytes || !t->offset)
        return 0;
    name = hash_bytes(mem + t->offset, bytes, 0xCBF29CE484222325ull);
    if (t->color == 0x0B && t->palette)
        name = hash_bytes(mem + t->palette, 256 * 4, name);
    return name;
}

static void probe_poll(void)
{
    XboxProbeHit hit[XBOX_PROBE_HITS];
    UINT64 count = 0;
    uint32_t i;
    int n = 0, st;

    if (s_probe_state != 2)
        return;
    if (s_probe_n) {                    /* the last one answered: all are */
        HRESULT hr = ID3D11DeviceContext_GetData(s_ctx,
                (ID3D11Asynchronous *)s_probe[s_probe_n - 1].q, &count,
                sizeof count, 0);
        if (hr == S_FALSE)
            return;
    }
    memset(hit, 0, sizeof hit);
    for (i = s_probe_n; i-- > 0 && n < XBOX_PROBE_HITS;) {
        const ProbeDraw *p = &s_probe[i];
        XboxProbeHit *h = &hit[n];

        count = 0;
        if (p->addr != s_probe_addr
            || ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)p->q,
                                           &count, sizeof count, 0) != S_OK
            || !count)
            continue;
        h->draw = p->seq;
        h->who = p->who;
        h->num = p->num;
        h->solid = p->solid;
        for (st = 0; st < 4; st++) {
            const Texture *t = &p->tex[st];
            h->tex[st].src = p->src[st];
            if (p->src[st] == '-')
                continue;
            h->tex[st].w = t->width;
            h->tex[st].h = t->height;
            h->tex[st].fmt = t->color & 0xFF;
            if (p->src[st] == 'G')
                h->tex[st].name = probe_tex_name(t);
        }
        n++;
    }
    probe_lock();
    memcpy(s_probe_out, hit, sizeof hit);
    s_probe_nout = n;
    s_probe_tried = s_probe_n;
    s_probe_serial++;
    probe_unlock();
    s_probe_state = 0;
}

static void d3d_host_probe(const uint32_t *p)
{
    int si;

    if (s_shadow)
        return;
    if (p[0] == 1u) {
        if (s_probe_state == 2)
            probe_poll();
        if (s_probe_state == 2)
            return;                     /* the last one is still on its way */
        if (!s_probe && !(s_probe = calloc(PROBE_DRAWS, sizeof *s_probe)))
            return;
        s_probe_n = s_probe_seen = 0;
        s_probe_x = host_float(p[1]);
        s_probe_y = host_float(p[2]);
        s_who_kind = s_who_num = 0;
        s_probe_state = 1;
    } else if (p[0] == 0u) {
        if (s_probe_state != 1)
            return;
        si = surface_current();
        s_probe_addr = si >= 0 ? s_surf[si].addr : 0;
        s_probe_state = 2;
    } else {
        probe_poll();
    }
}

static void d3d_host_effect(uint32_t id, const uint32_t *p)
{
    DofParams dp;
    int si, zi;

    if (id == NV_HOST_FX_OFFSCREEN) {
        d3d_host_offscreen(p);
        return;
    }
    if (id == NV_HOST_FX_WATER_COPY) {
        d3d_host_water_copy(p);
        return;
    }
    if (id == NV_HOST_FX_WATER_PASS) {
        d3d_host_water_pass(p);
        return;
    }
    if (id == NV_HOST_FX_WATER_RINGS) {
        d3d_host_water_rings(p);
        return;
    }
    if (id == NV_HOST_FX_WATER_RIPPLES) {
        d3d_host_water_ripples(p);
        return;
    }

    if (id == NV_HOST_FX_EYE) {
        d3d_host_eye(p);
        return;
    }
    if (id == NV_HOST_FX_CAUSTICS) {
        d3d_host_caustics(p);
        return;
    }
    if (id == NV_HOST_FX_CHAR_LOOK) {
        d3d_host_char_look(p);
        return;
    }
    if (id == NV_HOST_FX_CLOCK) {
        s_title_clock = host_float(p[0]);
        return;
    }
    if (id == NV_HOST_FX_PROBE) {
        d3d_host_probe(p);
        return;
    }
    if (id == NV_HOST_FX_TINT) {
        int i;
        s_tint_on = p[0] != 0;
        for (i = 0; s_tint_on && i < 6; i++) {
            const int at = i < 3 ? i : i + 1;
            const float v = host_float(p[1 + i]);
            if (s_tint[at] != v) {
                s_tint[at] = v;
                s_tint_new = 1;
            }
        }
        return;
    }
    if (id == NV_HOST_FX_WHO) {
        s_who_kind = p[0];
        s_who_num = p[1];
        return;
    }
    if (id == NV_HOST_FX_WIRE) {
        s_wire = p[0] != 0;
        return;
    }
    if (id == NV_HOST_FX_ASPECT) {
        uint32_t w = p[1] ? p[0] : 0, h = p[0] ? p[1] : 0;
        if (w != s_aspect_w || h != s_aspect_h) {
            static unsigned said;
            if (said++ < 20)
                fprintf(stderr, "[GPU] d3d11: frames shown at %s%u:%u (host aspect)%c",
                        w ? "" : "the window's shape, not ", w ? w : s_aspect_w,
                        w ? h : s_aspect_h, 10);
            s_aspect_w = w;
            s_aspect_h = h;
        }
        return;
    }
    if (id == NV_HOST_FX_LAYOUT) {
        s_layout_on = p[0] != 0;
        s_layout_x = host_float(p[1]);
        s_layout_abs = (p[2] & NV_HOST_LAYOUT_ABS) != 0;
        s_layout_box = (p[2] & NV_HOST_LAYOUT_BOX) != 0;
        return;
    }
    if (id == NV_HOST_FX_AO) {
        d3d_host_ao(p);
        return;
    }
    if (id == NV_HOST_FX_MBLUR) {
        d3d_host_mblur(p);
        return;
    }
    if (id == NV_HOST_FX_SCENE_END) {
        scene_copy();
        return;
    }
    if (id == NV_HOST_FX_MIRROR) {
        si = surface_current();
        if (si >= 0 && mirror_draw(s_dev, s_ctx, s_surf[si].tex, s_surf[si].rtv,
                                   to_host(g_pb.clip_x, surf_sx(si)), to_host(g_pb.clip_y, surf_sy(si)),
                                   to_host(g_pb.clip_w, surf_sx(si)), to_host(g_pb.clip_h, surf_sy(si)))
            && g_pb_ftrace == 2)
            fprintf(stderr, "[FTRACE]     host mirror on %08X, %ux%u%c", s_surf[si].addr, g_pb.clip_w,
                    g_pb.clip_h, 10);
        return;
    }
    if (id != NV_HOST_FX_DOF)
        return;
    si = surface_current();
    zi = si >= 0 ? zeta_current(0, s_surf[si].scaled, s_surf[si].boost,
                                s_surf[si].tw, s_surf[si].th) : -1;
    dp.focus = host_float(p[0]);
    dp.range = host_float(p[1]);
    dp.zn = host_float(p[2]);
    dp.zf = host_float(p[3]);
    dp.style = (int)p[4];
    dp.max_blur = host_float(p[5]);
    if (zi < 0 || !dof_draw(s_dev, s_ctx, s_surf[si].tex, s_surf[si].rtv,
                            s_zeta[zi].srv_z,
                            to_host(g_pb.clip_x, surf_sx(si)),
                            to_host(g_pb.clip_y, surf_sy(si)),
                            to_host(g_pb.clip_w, surf_sx(si)),
                            to_host(g_pb.clip_h, surf_sy(si)),
                            (float)g_pb.clip_h, &dp)) {
        s_stat.dof_skipped++;
        return;
    }
    s_stat.dof_drawn++;
    gt_mark(GT_DOF, GT_KEYS);
    if (g_pb_ftrace == 2)
        fprintf(stderr, "[FTRACE]     host depth of field on %08X, %ux%u%c",
                s_surf[si].addr, g_pb.clip_w, g_pb.clip_h, 10);
}

static void vis_write(uint32_t at, uint64_t stamp, uint32_t count)
{
    volatile uint8_t *slot = (volatile uint8_t *)xbox_GetMemoryOffset() + at;
    memcpy((void *)slot, &stamp, 8);
    *(volatile uint32_t *)(slot + 8) = count;
    MemoryBarrier();                  /* the count before "done" */
    *(volatile uint32_t *)(slot + 12) = 0;
    s_vis_reports++;
}

static void d3d_get_report(uint32_t at, uint64_t stamp)
{
    int i, counting = s_vis_open != NULL;

    if (s_shadow)
        return;
    if (s_vis_tail - s_vis_head >= VIS_PENDING) {
        /* The GPU is far behind: say "visible" rather than lose the test. */
        vis_write(at, stamp, 0xFFFFu);
        s_vis_dropped++;
        return;
    }
    if (counting) {                   /* a report mid-count: split the stretch */
        vis_end();
    }
    {
        uint32_t k = s_vis_tail % VIS_PENDING;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        s_vis_pend[k].at = at;
        s_vis_pend[k].stamp = stamp;
        s_vis_pend[k].nq = s_vis_nsince;
        s_vis_pend[k].overflow = s_vis_overflow;
        for (i = 0; i < s_vis_nsince; i++) {
            ID3D11Query_AddRef(s_vis_since[i]);
            s_vis_pend[k].q[i] = s_vis_since[i];
            s_vis_pend[k].area[i] = s_vis_since_area[i];
        }
        s_vis_pend[k].since = t.QuadPart;
        s_vis_pend[k].flushed = 0;
        s_vis_pend[k].info = s_vis_info;
        s_vis_pend[k].frame = s_stat.presents;
        s_vis_tail++;
    }
    if (counting)
        vis_begin();
}

static void d3d_poll(void)
{
    static LONGLONG two_ms;
    if (!two_ms) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        two_ms = f.QuadPart / 500;
    }
    while (s_vis_head != s_vis_tail) {
        uint32_t k = s_vis_head % VIS_PENDING, count = 0;
        uint64_t sum = 0;
        double scaled = 0.0;
        int i, ready = 1;

        for (i = 0; i < s_vis_pend[k].nq; i++) {
            UINT64 n = 0;
            HRESULT hr = ID3D11DeviceContext_GetData(s_ctx,
                    (ID3D11Asynchronous *)s_vis_pend[k].q[i], &n, sizeof n,
                    D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_FALSE) {
                ready = 0;
                break;
            }
            if (SUCCEEDED(hr)) {
                sum += n;
                scaled += (double)n / s_vis_pend[k].area[i];
            }
        }
        if (!ready) {
            /* Commands sit in the driver's buffer until something flushes
             * them; a title waiting on this result submits nothing more. */
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            if (!s_vis_pend[k].flushed && t.QuadPart - s_vis_pend[k].since > two_ms) {
                ID3D11DeviceContext_Flush(s_ctx);
                s_vis_pend[k].flushed = 1;
            }
            return;
        }
        /* Off (every area 1) this gives sum unchanged. */
        if (sum) {
            scaled += 0.5;
            sum = scaled < 1.0 ? 1 : (uint64_t)scaled;
        }
        count = s_vis_pend[k].overflow || sum > 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                            : (uint32_t)sum;
        vis_write(s_vis_pend[k].at, s_vis_pend[k].stamp, count);
        if (s_vis_log > 0) {
            const VisInfo *f = &s_vis_pend[k].info;
            if (f->batches)
                fprintf(stderr, "[VIS] f%u slot %08X count %u (host %llu,"
                        " %d stretches): %u batches %u tris (%u empty),"
                        " box %.1f,%.1f..%.1f,%.1f z %.1f..%.1f w %.4g..%.4g,"
                        " depth test %u func %X mask %u, zeta %08X %s%s,"
                        " colour mask %08X, surface %ux%u%c",
                        s_vis_pend[k].frame, s_vis_pend[k].at, count,
                        (unsigned long long)sum, s_vis_pend[k].nq,
                        f->batches, f->tris, f->empty, f->x0, f->y0, f->x1,
                        f->y1, f->z0, f->z1, f->w0, f->w1, f->test, f->func,
                        f->mask, f->zoff, f->zbound ? "bound" : "not bound",
                        f->nozeta ? " (tested without one)" : "", f->cmask,
                        f->sw, f->sh, 10);
            else
                fprintf(stderr, "[VIS] f%u slot %08X count %u: nothing"
                        " drawn%c", s_vis_pend[k].frame, s_vis_pend[k].at,
                        count, 10);
        }
        for (i = 0; i < s_vis_pend[k].nq; i++)
            ID3D11Query_Release(s_vis_pend[k].q[i]);
        s_vis_head++;
    }
}

static const Nv2aPbBackend s_backend = {
    "d3d11", d3d_clear, d3d_draw, d3d_present, d3d_report,
    d3d_zpass, d3d_get_report, d3d_poll, d3d_host_effect, d3d_interp
};

const Nv2aPbBackend *nv2a_pb_backend_d3d11_open(int shadow)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    HRESULT hr;

#if !defined(_WIN32)
    /* DXVK-native presents through its SDL3 window back end (the window is
     * fb_present_sdl3.c's SDL_Window *); it reads this at its first DXGI /
     * D3D11 call. A value already set wins. */
    setenv("DXVK_WSI_DRIVER", "SDL3", 0);
#endif
    {
        const char *dbg = getenv("RECOMP_D3D_DEBUG");
        hr = E_FAIL;
        if (dbg && dbg[0] && dbg[0] != '0') {
            hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT
                                   | D3D11_CREATE_DEVICE_DEBUG, levels,
                                   (UINT)(sizeof levels / sizeof levels[0]),
                                   D3D11_SDK_VERSION, &s_dev, &got, &s_ctx);
            if (SUCCEEDED(hr)
                && SUCCEEDED(ID3D11Device_QueryInterface(s_dev,
                             &IID_ID3D11InfoQueue, (void **)&s_dbgq)))
                fprintf(stderr, "[D3DDBG] D3D11 debug layer on (RECOMP_D3D_"
                        "DEBUG): its messages in [D3DDBG] lines%c", 10);
            else
                fprintf(stderr, "[D3DDBG] no D3D11 debug layer (0x%08lX; the"
                        " Graphics Tools not installed?): device made as"
                        " usual%c", (unsigned long)hr, 10);
        }
        if (FAILED(hr))
            hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   (UINT)(sizeof levels / sizeof levels[0]),
                                   D3D11_SDK_VERSION, &s_dev, &got, &s_ctx);
    }
    if (FAILED(hr)) {
        fail("D3D11CreateDevice", hr);
        return NULL;
    }
    hr = ID3D11DeviceContext_QueryInterface(s_ctx, &IID_ID3D11DeviceContext1,
                                            (void **)&s_ctx1);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice,
                                         (void **)&dxgi_dev);
    if (SUCCEEDED(hr))
        hr = IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
    if (SUCCEEDED(hr))
        hr = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2,
                                    (void **)&s_factory);
    if (adapter) {
        DXGI_ADAPTER_DESC ad;
        if (SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &ad))) {
            fprintf(stderr, "[GPU] d3d11: %ls, feature level %X.%X, %u MB"
                    " video memory%c", ad.Description, (unsigned)got >> 12,
                    ((unsigned)got >> 8) & 0xF,
                    (unsigned)(ad.DedicatedVideoMemory >> 20), 10);
            s_vram_total = (uint64_t)ad.DedicatedVideoMemory;
        }
        if (FAILED(IDXGIAdapter_QueryInterface(adapter, &IID_IDXGIAdapter3,
                                               (void **)&s_adapter3)))
            s_adapter3 = NULL;
        IDXGIAdapter_Release(adapter);
    }
    rs_cap_from_memory();
    if (dxgi_dev)
        IDXGIDevice_Release(dxgi_dev);
    if (FAILED(hr)) {
        fail("device setup", hr);
        if (s_ctx1) { ID3D11DeviceContext1_Release(s_ctx1); s_ctx1 = NULL; }
        ID3D11DeviceContext_Release(s_ctx); s_ctx = NULL;
        ID3D11Device_Release(s_dev); s_dev = NULL;
        return NULL;
    }
    s_shadow = shadow;
    {
        /* Not in shadow mode: its dumps must match the software path's
         * 640x480 pixel for pixel. */
        unsigned w = 0, h = 0;
        uint32_t dw, dh;
        if (!shadow) {
            if (!xbox_RenderRes(&w, &h) || !w || !h) {
                w = SC_W;
                h = SC_H;
            }
            draw_size(w, h, render_scale_pct(), &dw, &dh);
            s_bb_w = w;
            s_bb_h = h;
            if (dw != SC_W || dh != SC_H) {
                set_render_scale(dw, dh);
                fprintf(stderr, "[GPU] d3d11: render resolution %ux%u, frame"
                        " drawn at %ux%u (scaled %.3g x %.3g)%c", w, h, dw,
                        dh, s_rsx, s_rsy, 10);
            }
        }
    }
    return &s_backend;
}

#else

const Nv2aPbBackend *nv2a_pb_backend_d3d11_open(int shadow)
{
    (void)shadow;
    return NULL;
}

uint32_t nv2a_d3d11_ps_spec_pending(uint32_t *compiled)
{
    if (compiled)
        *compiled = 0;
    return 0;
}

int xbox_SetRenderScale(int percent)
{
    (void)percent;
    return 0;
}

int xbox_RenderScaleSize(unsigned *w, unsigned *h)
{
    *w = 640;
    *h = 480;
    return 100;
}

int xbox_RenderScaleSizeAt(int percent, unsigned *w, unsigned *h, int *limit)
{
    (void)percent;
    *w = 640;
    *h = 480;
    if (limit)
        *limit = 0;
    return 100;
}

int xbox_RenderScaleFits(int percent)
{
    (void)percent;
    return 1;
}

int xbox_GrabFrame(unsigned max_w, unsigned max_h,
                   void (*fn)(void *user, const void *bgra, unsigned w,
                              unsigned h, unsigned pitch, const char *why),
                   void *user)
{
    (void)max_w; (void)max_h; (void)fn; (void)user;
    return 0;
}

void xbox_GrabCancel(void)
{
}

void *xbox_GpuOverlayTarget(void)
{
    return NULL;
}

int xbox_GpuOffscreenImage(void **srv, float uv[4], float dst[4])
{
    (void)srv; (void)uv; (void)dst;
    return 0;
}

int xbox_GpuShownRect(float dst[4])
{
    (void)dst;
    return 0;
}

#include "pixel_probe.h"

int xbox_ProbeResult(XboxProbeHit *out, int max, uint32_t *serial,
                     uint32_t *draws)
{
    (void)out; (void)max;
    if (serial) *serial = 0;
    if (draws) *draws = 0;
    return 0;
}

void xbox_GpuOffscreenDump(const char *path)
{
    (void)path;
}

int xbox_HdrStepOn(void)
{
    return 0;
}

/* The game's surface / texture hooks: nothing to hook without the renderer
 * (callback types are the Windows half's; C links by name). */
void xbox_SetSurfaceBoost(void (*fn)(void)) { (void)fn; }
void xbox_SetSurfaceBoostBlur(float sigma) { (void)sigma; }
void xbox_SetLightmaps(void (*fn)(void)) { (void)fn; }
void xbox_SetLightmapDepth(float depth) { (void)depth; }

#endif
