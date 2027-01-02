/**
 * The pushbuffer executor's shared state, and the interface to whatever draws.
 *
 * nv2a_pb_exec.c is the front end: it decodes the NV097 methods the title
 * writes, keeps the GPU state they set (surfaces, blend, depth, stencil,
 * combiners, texture stages, vertex arrays) and assembles each BEGIN/END batch
 * into one form, whichever way its vertices arrived. What happens to a batch
 * -- and to a clear, and to a finished frame at the flip -- is a back end's
 * job, behind Nv2aPbBackend.
 *
 * nv2a_draw_sw.c is the software back end: the CPU rasteriser that draws into
 * guest memory and the window that shows it. It is the reference every other
 * back end is checked against, frame for frame.
 *
 * Internal to src/kernel: nothing outside the executor includes this.
 */
#ifndef NV2A_PB_STATE_H
#define NV2A_PB_STATE_H

#include <math.h>
#include <stdint.h>
#include "nv2a_combiner.h"
#include "nv2a_vsh_interp.h"
/* tex_size_from_format below needs the format tables. */
#include "../d3d/d3d8_swizzle.h"

#define NV097_CLEAR_COLOR_MASK            0xF0   /* R,G,B,A bits */

/* NV097 primitive types.
 *
 * These are the operand of SET_BEGIN_END, where 0 is END and the list starts
 * at 1. They were each one too low, so every title's geometry was decomposed
 * as the primitive below the one it asked for -- a strip as a fan, a fan as
 * quads, and TRIANGLES, the one case whose vertex count must be a multiple
 * of three, as a strip.
 *
 * The vertex order says which numbering is right without taking a table on
 * trust: a strip arrives in Z order and a fan in cyclic order, and they only
 * line up with the primitive under this one. */
#define NV_PRIM_POINTS         1
#define NV_PRIM_LINES          2
#define NV_PRIM_LINE_LOOP      3
#define NV_PRIM_LINE_STRIP     4
#define NV_PRIM_TRIANGLES      5
#define NV_PRIM_TRIANGLE_STRIP 6
#define NV_PRIM_TRIANGLE_FAN   7
#define NV_PRIM_QUADS          8
#define NV_PRIM_QUAD_STRIP     9
#define NV_PRIM_POLYGON        10

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
/* One BEGIN/END batch. 4096 used to be the cap and indices past it were
 * dropped in silence: Conker's front-end bar scene draws a triangle strip
 * of 8540 in one batch, and lost more than half of it. */
#define NV_MAX_INDICES  65536
#define NV_MAX_INLINE   65536           /* dwords of INLINE_ARRAY per batch */

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* guest address of texel (0,0)  */
    uint32_t width, height;             /* in use: fmt_* or rect_*       */
    uint32_t fmt_w, fmt_h;              /* FORMAT BASE_SIZE_U/V (swizzled) */
    uint32_t rect_w, rect_h;            /* IMAGE_RECT (linear only)      */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t addr_u, addr_v, addr_w;    /* wrap mode per axis (w: volumes) */
    uint32_t palette;                   /* guest address of the CLUT, P8 */
    uint32_t levels;                    /* mip levels, from FORMAT       */
    uint32_t filter;                    /* SET_TEXTURE_FILTER            */
    uint32_t control0;                  /* SET_TEXTURE_CONTROL0: LOD clamps */
    uint32_t border_color;              /* SET_TEXTURE_BORDER_COLOR, ARGB */
    int      border_from_color;         /* FORMAT bit 3: border is the colour,
                                         * not texels stored with the image */
    int      cube;                      /* FORMAT: six faces, not one    */
    uint32_t depth;                     /* FORMAT: slices of a volume (3D)
                                         * texture, 1 for a 2D one       */
    int      valid;
    /* SET_TEXTURE_SET_BUMP_ENV_MAT/SCALE/OFFSET (stages 1-3): how a bump-env
     * stage turns the previous stage's (du, dv) into a coordinate offset,
     * and the luminance variant's scale. Order 00, 01, 10, 11, as xemu. */
    float    bump_mat[4];
    float    bump_scale, bump_offset;
} Texture;

typedef struct Nv2aPbState {
    VertexAttr attr[NV_VERTEX_ATTRS];
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint32_t   idx[NV_MAX_INDICES];
    uint32_t   idx_count;
    uint32_t   idx_dropped;             /* indices past NV_MAX_INDICES */
    /* A merged batch (nv2a_pb_exec.c, draw merging): idx is a triangle list
     * of merge_nparts title batches, batch p's triangles ending at index
     * merge_part[p]. merge_nparts is 0 for any other batch. */
    const uint32_t *merge_part;
    uint32_t   merge_nparts;
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
    uint32_t   inline_count;
    /* Current values of the immediate-mode attributes, and how many complete
     * vertices they have produced in this batch. */
    /* Immediate mode: every attribute's current value, as the SET_VERTEX
     * methods leave it. Writing attribute 0 (position) emits a vertex. */
    float      imm_attr[NV_VERTEX_ATTRS][4];
    uint16_t   imm_used;                /* attributes written since BEGIN */
    uint16_t   imm_set;                 /* attributes ever written: their
                                         * imm_attr value is the constant an
                                         * array-less attribute takes */
    uint32_t   imm_count;
    int        inline_active;
    uint32_t   draws, verts, nonzero_draws;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    /* The surface the last batch actually drew into. A double-buffered title
     * has already pointed color_offset at the next buffer and cleared it by
     * the time the flip arrives, so dumping the current one dumps the frame
     * that has not been drawn yet -- which is how a correctly rendered
     * sequence came out as 12 black BMPs. */
    uint32_t drawn_offset;
    /* ...and the shape of that surface. A title also draws into small
     * render targets (Burnout 3: 128x128 shadow/reflection maps, pitch 512),
     * often after the main scene, so "last surface drawn" alone picked one of
     * those and read it with the framebuffer's pitch: horizontal noise. The
     * biggest surface drawn since the last flip is the one being presented. */
    uint32_t drawn_pitch, drawn_x, drawn_y, drawn_w, drawn_h, drawn_bpp;
    int drawn_stale;      /* set at a flip: the next draw starts a new frame */
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;
    uint32_t clear_color;
    uint32_t clears, unhandled_total;
    uint32_t flip_read, flip_write, flip_modulo, flips;
    uint32_t tris_drawn, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    uint32_t blend_equation, blend_color;
    uint32_t color_mask;        /* SET_COLOR_MASK: A<<24 R<<16 G<<8 B */
    /* Visibility tests (D3D's Begin/EndVisibilityTest): pixels that pass the
     * depth test while counting is on, reported by GET_REPORT. */
    uint32_t zpass_enable, zpass_count, reports;
    uint32_t blend_pairs[16];   /* sfactor<<16 | dfactor seen, for the report */
    int blend_npairs;
    Texture  texs[4];                   /* one per texture stage */
    /* Register combiners and the per-pixel state around them. rc_seen: the
     * title has programmed the combiners, so they decide every pixel's
     * colour; until then the old "stage 0 texel * diffuse" stands in. */
    Nv2aCombiner rc;
    int      rc_seen;
    uint32_t clip_plane_mode;           /* SET_SHADER_CLIP_PLANE_MODE */
    uint32_t other_stage_input;         /* SET_SHADER_OTHER_STAGE_INPUT */
    uint32_t dot_rgb_mapping;           /* SET_DOT_RGBMAPPING: 4 bits a stage from 1 */
    uint32_t alpha_test, alpha_func, alpha_ref;
    uint32_t fog_enable, fog_mode, fog_color;
    float    fog_param[2];
    /* Vertex programs (nv2a_vsh_interp.c) and the depth buffer, which
     * together are what a 3D scene needs and a 2D one never used. */
    uint32_t xf_mode;                   /* TRANSFORM_EXECUTION_MODE: 2 = program */
    uint32_t batches_program, verts_program, tris_behind;
    uint32_t verts_cached;                  /* program runs saved, vertex cache */
    /* Where program-path triangles go, so "nothing drew" has a reason. */
    uint32_t xf_degenerate, xf_offscreen, xf_drawn;
    uint64_t xf_depth_fail, xf_pixels;
    float xf_min[3], xf_max[3];
    uint32_t xf_fmt[16];  /* attribute formats seen: type | size<<4 | slot<<8 */
    int xf_nfmt, xf_seeded;
    uint32_t depth_test, depth_func, depth_mask;
    /* The depth range the GPU keeps (SET_CLIP_MIN/MAX, guest depth units;
     * D3D's viewport MinZ/MaxZ times the zeta scale) and what it does with
     * a pixel outside it (SET_ZMIN_MAX_CONTROL bits 4-7: 0 culls it, 1
     * clamps it). clip_seen: CLIP_MAX has been sent. */
    float    clip_min, clip_max;
    uint32_t zminmax_control;
    int      clip_seen;
    uint32_t zeta_offset, zstencil_clear;
    /* Stencil, as the methods give it: GL enums for the function and ops,
     * STENCIL_MASK the write mask and FUNC_MASK the read mask. */
    uint32_t stencil_test, stencil_func, stencil_ref, stencil_rmask;
    uint32_t stencil_wmask, stencil_op_fail, stencil_op_zfail, stencil_op_zpass;
    /* Points, as xemu keeps them: SET_POINT_PARAMS_ENABLE (a program's oPts
     * sizes each point; off, SET_POINT_SIZE does, in 1/8 pixels), and
     * SET_POINT_SMOOTH_ENABLE, which makes each point a sprite: stage 3's
     * coordinates run 0..1 across it. SET_POINT_PARAMS is kept for the
     * fixed-function size formula, not used yet. */
    uint32_t point_params_enable, point_sprite, point_size;
    float    point_params[8];
    /* Face culling, as the methods give it: SET_CULL_FACE_ENABLE,
     * SET_CULL_FACE (GL FRONT 0x404 / BACK 0x405 / FRONT_AND_BACK 0x408)
     * and SET_FRONT_FACE (GL CW 0x900 / CCW 0x901; 0 = never sent, which
     * pb_cull_tri reads as GL's default CCW). */
    uint32_t cull_enable, cull_face, front_face;
    /* Polygon offset, as xemu passes it to glPolygonOffset: SET_POLY_OFFSET_
     * FILL_ENABLE and the two floats of SET_POLYGON_OFFSET_SCALE_FACTOR /
     * _BIAS (the bias in guest depth units). Decals lift themselves off the
     * surface under them with it (Conker's barn boss floor cracks); the
     * point and line enables are kept only to report them. */
    uint32_t poly_offset_fill, poly_offset_point, poly_offset_line;
    float    poly_offset_factor, poly_offset_bias;
} Nv2aPbState;
extern Nv2aPbState g_pb;

/* Frame trace (RECOMP_FRAME_TRACE): 0 idle, 2 tracing this frame, 3 done. */
extern int g_pb_ftrace;

/* Formats whose dimensions come from the format word and whose coordinates
 * arrive normalised, rather than from a pitch and SET_TEXTURE_IMAGE_RECT with
 * coordinates in texels. Swizzled and block-compressed are both in this group,
 * and every place that used to test only for swizzled needs the pair. */
static inline int tex_size_from_format(uint32_t fmt)
{
    return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
}

/* A vertex's clip-space w to multiply back into its position. The Xbox D3D epilogue divides by it with the program's
 * rcc, whose result stops at 1.884467e19: for a w of 0 (a corner exactly level with the eye: Conker's mist box seen at
 * 45 degrees) the position is clip * 1.884467e19, and times 0 it was the origin, which takes the whole triangle with
 * it. Times the least w the rcc can have meant it is the clip position again. The sign is the rcc's. */
static inline float pb_w_away0(float w)
{
    const float least = 1.0f / 1.884467e19f;
    return fabsf(w) >= least || w != w ? w : copysignf(least, w);
}

/* Bytes per pixel of the current colour surface. */
static inline uint32_t pb_surface_bpp(void)
{
    /* The surface format says it outright (NV097_SET_SURFACE_FORMAT_COLOR).
     * Deriving it from pitch / clip width -- the only way before -- is right
     * only while the clip spans the whole surface: Burnout 3 narrows the clip
     * to a 250-pixel window to draw its option values, 2560 / 250 came out as
     * 10 bytes a pixel, and every such text quad was refused. */
    switch (g_pb.format & 0xF) {
    case 0x1: case 0x2: case 0x3: case 0xA:
        return 2;
    case 0x4: case 0x5: case 0x6: case 0x7: case 0x8:
        return 4;
    case 0x9:
        return 1;
    default:
        break;
    }
    /* The pitch and the clip width together give the pixel size, which is more
     * reliable than decoding the format field: the format's colour code is
     * only meaningful alongside a type the title also sets, while the pitch is
     * always exactly how many bytes a row occupies. */
    if (!g_pb.clip_w)
        return 0;
    return g_pb.pitch / g_pb.clip_w;
}

/* nv2a_pb_exec.c: where a DMA-object offset lives, and the guard that keeps
 * surface writes off the title's own image. */
uint32_t pb_dma_resolve(uint32_t offset);
int pb_surface_hits_image(uint32_t base, uint32_t bytes);
int pb_surface_write_refused(uint32_t base, uint32_t bytes, const char *what);

/* nv2a_draw_sw.c: vertex attribute reads, which the front end's statistics
 * and diagnostics share with the rasteriser; and whether this is the frame
 * the pixel probe (RECOMP_PROBE) is watching. */
int pb_fetch_attr(const VertexAttr *a, uint32_t index, float out[4]);
int pb_fetch_texcoord(uint32_t index, float out[2]);
int pb_probe_frame(void);

/* nv2a_draw_sw.c: the rules the software back end draws a fixed-function
 * batch by, shared so another back end reads a batch the same way rather
 * than by a second set of heuristics that can disagree with the first.
 * pb_batch_screen_space: the batch carries pixel coordinates (see
 * batch_is_screen_space). pb_fetch_color: a vertex's diffuse colour, from its
 * array or the SET_VERTEX_DATA constant; 0 when there is neither (white).
 * pb_tex_texel: texel (u, v) of level 0 of t as 0xAARRGGBB, through the
 * software sampler's own decoder; 0 for a format it cannot read.
 * pb_tex_texel3: the same for slice w of a volume texture (pb_tex_texel is
 * slice 0).
 * pb_tex_face_texel: the same for face `face` (0-5: +X -X +Y -Y +Z -Z) of
 * a cube map; pb_tex_face_stride: the bytes between two of its faces.
 * pb_tex_level: mip level `level` of a swizzled/DXT 2D texture as a texture
 * of its own (offset past the bigger levels, size halved per level), for
 * pb_tex_texel; 0 when t has no such level.
 * pb_tex_bytes: how many guest bytes level 0 of t covers, palette aside. */
int pb_batch_screen_space(void);
/* pb_transform_batch: every vertex of the current batch through the title's
 * vertex program, one output per index, or NULL when no program ran. Run
 * once per batch whichever back end asks first. Screen-space x, y, z with
 * the clip-space w kept in pos[3], as raster_xf_triangle takes them. */
const Nv2aVshOutput *pb_transform_batch(void);
/* pb_fixed_vertex: a fixed-function screen-space vertex in the form the
 * combiner path takes (fixed_vertex): position with w = 1, colour in d0,
 * one texcoord set per stage. */
void pb_fixed_vertex(uint32_t index, Nv2aVshOutput *out);
int pb_fetch_color(uint32_t index, float c[4]);
int pb_tex_texel(const Texture *t, uint32_t u, uint32_t v, uint32_t *argb);
int pb_tex_texel3(const Texture *t, uint32_t u, uint32_t v, uint32_t w,
                  uint32_t *argb);
int pb_tex_face_texel(const Texture *t, uint32_t face, uint32_t u,
                      uint32_t v, uint32_t *argb);
uint32_t pb_tex_face_stride(const Texture *t);
int pb_tex_level(const Texture *t, uint32_t level, Texture *out);
uint32_t pb_tex_bytes(const Texture *t);
/* pb_rc_input_stage: the earlier stage a bump-env stage (1-3) reads its
 * du/dv from: stage 0 for stage 1, SHADER_OTHER_STAGE_INPUT for 2 and 3. */
int pb_rc_input_stage(int st);
/* pb_dot_modes_on: the dot-product stage modes DOTPRODUCT (17) and DOT_ST
 * (9) are drawn (RECOMP_DOT_MODES, on; =0 they read zero, as before).
 * pb_dot_map: stage st's PS_DOTMAPPING (0-7) of its input stage's colour,
 * the colour as a stage result holds it; v gets the vector (xemu psh.c).
 * pb_note_stage_modes: one [TEXMODE] line per stage setup a draw uses with a
 * mode 8 or above (the dot-product and dependent-read modes), once each. */
int pb_dot_modes_on(void);
/* pb_depth_write: 1 when the batch writes depth (the mask, and the test on;
 * RECOMP_ZWRITE_NO_TEST=1 = the mask alone, the old way). */
int pb_depth_write(void);
void pb_dot_map(int st, const float in[4], float v[3]);
void pb_note_stage_modes(void);
/* pb_point_quad: the square a POINTS vertex p (screen space, as
 * pb_transform_batch gives it) covers, as four corners clockwise from the
 * top left; under SET_POINT_SMOOTH_ENABLE stage 3's coordinates run from
 * (0,0) there to (1,1). 0 when the point is not drawn: not finite, behind
 * the eye or in front of the near plane. */
int pb_point_quad(const Nv2aVshOutput *p, Nv2aVshOutput q[4]);
/* pb_cull_tri: 1 when face culling drops triangle a b c (screen space, as
 * pb_transform_batch gives it, corners in the order the primitive winds
 * them: a strip's odd triangles with their first two swapped). */
int pb_cull_tri(const Nv2aVshOutput *a, const Nv2aVshOutput *b,
                const Nv2aVshOutput *c);

/* nv2a_draw_sw.c: the frame dump the last software present wrote, or NULL
 * when it wrote none. RECOMP_GPU=both dumps the GPU's copy of the same
 * rectangle of the same surface under the same number, so the two sequences
 * pair up frame for frame however far the run goes. */
typedef struct {
    int      seq;                       /* <prefix>NNNNN.bmp */
    uint32_t addr, pitch;               /* resolved surface address, pitch */
    uint32_t x, y, w, h;                /* rectangle dumped */
} Nv2aPbDump;
const Nv2aPbDump *pb_sw_flip_dump(void);

/* What a back end does. The front end has already updated g_pb when each of
 * these is called, and g_pb is all a back end reads. */
typedef struct {
    const char *name;
    /* NV097_CLEAR_SURFACE: param bit 0 depth, bit 1 stencil, 0xF0 colour,
     * over the current clip of the current surfaces. */
    void (*clear)(uint32_t param);
    /* One assembled batch: g_pb.prim, g_pb.idx[0..idx_count) and the vertex
     * arrays in g_pb.attr (or g_pb.inline_buf when g_pb.inline_active). */
    void (*draw)(void);
    /* NV097_FLIP_STALL: the title has finished a frame; show it. */
    void (*present)(void);
    /* nv2a_pb_exec_report: the back end's own lines of the periodic report. */
    void (*report)(void);
    /* Visibility counting, for a back end that counts on a real GPU. NULL:
     * the back end adds to g_pb.zpass_count as it draws (the software
     * rasteriser) and the front end writes each report at once.
     * zpass: 0 CLEAR_REPORT_VALUE, 1 counting on, 2 counting off
     * (SET_ZPASS_PIXEL_COUNT_ENABLE). get_report: GET_REPORT, the 16 bytes
     * at guest address `at` to be written once the count is known (the
     * title sees its slot incomplete until then, as with the console's GPU).
     * poll: called on the executor's thread every tick to finish them. */
    void (*zpass)(int what);
    void (*get_report)(uint32_t at, uint64_t stamp);
    void (*poll)(void);
    /* A host effect asked for in the pushbuffer (NV_HOST_SUBCH below), at
     * its place among the title's draws: id, and the NV_HOST_PARAMS
     * parameters set before it. NULL: the back end has none (the effect is
     * simply not drawn). */
    void (*host_effect)(uint32_t id, const uint32_t *p);
} Nv2aPbBackend;

/* Host methods: commands a game's own code (not the title's) puts in the
 * pushbuffer for the runtime, so that something the host draws lands at
 * exactly that point of the frame, in order with the title's draws -- the
 * executor runs on its own thread, behind the title. They go on
 * subchannel 7, which no Xbox D3D object uses, and never reach the NV2A
 * state. Not 0x0100: the walk (nv2a_pb_scan.c) takes a NO_OPERATION with
 * a parameter on any subchannel for a software-method trap, and a float
 * parameter there sent the title's interrupt handler garbage (a crash).
 *   NV_HOST_PARAM(i)  0x0800 + 4 i, i < NV_HOST_PARAMS (32): parameter i;
 *                     each keeps its value until set again
 *   NV_HOST_EFFECT    0x0880: run effect `param` with the parameters set
 * Effects (back end host_effect):
 *   NV_HOST_FX_DOF    depth of field over the current colour surface, from
 *                     its depth buffer: p0 the depth (0..1) in focus, p1
 *                     the depth distance from it to the most blur, p2/p3
 *                     the camera's near/far planes (for distances), p4 the
 *                     style (0 = blur with the square of the depth
 *                     distance, as Conker's; 1 = cinematic, as a lens; 2 =
 *                     tilt-shift: a sharp level band, p0 its middle and p1
 *                     its height as shares of the picture, blurred above and
 *                     below it whatever the depth), p5
 *                     the most blur in guest pixels (radius). All floats
 *                     but p4.
 *   NV_HOST_FX_WIRE   from here on the title's draws fill as lines (p0 != 0)
 *                     or solid (p0 = 0): a debug view; the frame's own passes
 *                     (the back end's copies and filters) stay solid.
 *   NV_HOST_FX_ASPECT the frame being drawn is shown at the shape p0:p1
 *                     (whole numbers, e.g. 4:3), centred with black bars
 *                     where the window is another shape, instead of
 *                     filling the window; 0:0 = fill it again (the
 *                     default). The last one before a flip counts.
 *   NV_HOST_FX_AO     ambient occlusion (ao_d3d11.c) over the current colour
 *                     surface's clip, from its depth buffer: darkens creases
 *                     and corners. Ask for it after the opaque scenery and
 *                     before anything blended or furry (whatever is drawn
 *                     after is untouched). p0/p1 the camera's near/far
 *                     planes, p2/p3 its projection's x / y scale (m00, m11),
 *                     p4 the radius in world units, p5 the strength (0..1),
 *                     p6 flags (bit 0 the AO term alone, as grey, for
 *                     tuning; bit 1 leave pixels with stencil >= 8 alone;
 *                     bit 2 work at full size above 1080 lines too), p7 the
 *                     distance where it has faded out (it starts fading at
 *                     0.3 of that). All floats but p6.
 *   NV_HOST_FX_MBLUR  camera motion blur (mblur_d3d11.c) over the current
 *                     colour surface's clip, from its depth buffer: each
 *                     pixel smeared along the path its point took on screen
 *                     since the last frame, as if it stood still. Ask for it
 *                     after the 3D picture, before the HUD. Camera space as
 *                     hostfx_view.h's (x right, y up, z the distance in
 *                     front): a point p now was at R p + t in the last
 *                     frame's camera. p0-p3 R as a unit quaternion (x y z
 *                     w), p4-p6 t (world units), p7/p8 the camera's
 *                     near/far planes, p9/p10 its projection's x / y scale
 *                     (m00, m11), p11 the share of that motion smeared (e.g.
 *                     exposure / frame time), p12 the longest smear in guest
 *                     pixels, p13 the radius kept sharp round the middle
 *                     (share of the half diagonal; 0 = none), p14 flags
 *                     (bit 0 the motion as colour instead, for testing).
 *                     All floats but p14.
 *   NV_HOST_FX_LAYOUT a 2D piece drawn for the guest frame's shape (a HUD
 *                     widget, a speech bubble) keeps that shape on a surface
 *                     drawn wider (e.g. 640x480 at 1920x1080): from p0 != 0
 *                     until p0 = 0, each draw's x is squeezed by the
 *                     surface's y scale / x scale round an anchor, through
 *                     the viewport and the scissor (the movie 4:3 trick
 *                     with a movable centre, no bars). p1 the anchor (float):
 *                     a share of the clip's width (0 its left edge, 0.5 its
 *                     middle, 1 its right edge), or with p2 bit 0 a guest x
 *                     on the surface. The squeezed draw still reaches the
 *                     whole surface (clip space widened to match), and a
 *                     clip side at the shown frame's edge stays there, so a
 *                     piece sliding in from off the guest's screen shows
 *                     past the squeezed box instead of being cut at it;
 *                     with p2 bit 1 (NV_HOST_LAYOUT_BOX) the clip is
 *                     squeezed whole instead, so the draws stay inside the
 *                     box (a whole screen in the guest's shape, cut at its
 *                     sides). Clears and copies are untouched; a surface not drawn
 *                     wider than the guest's is too. Off again at every
 *                     present.
 *   NV_HOST_FX_SCENE_END the 3D picture of this frame is done: what is drawn
 *                     on the current colour surface after it (until the
 *                     flip) is the 2D layer (HUD, text, menus), kept at
 *                     the paper white by HDR output (hdr_d3d11.c). Asked
 *                     for again in a frame, the earlier one is forgotten
 *                     (a full-screen wash drawn after it belongs to the
 *                     picture). A frame without one is all 2D. No params.
 *   NV_HOST_FX_WATER_COPY the title copies the frame for its water now (its
 *                     refraction picture): the back end copies the view (the
 *                     clip) of the current colour surface and of its depth
 *                     buffer as they are (the water's bed, before anything
 *                     the water hides), for the water window that follows. Only on a frame-sized
 *                     surface with a depth buffer, and only while the title
 *                     drew water lately: otherwise the copy is taken at the
 *                     window's first water batch (a title or view without
 *                     water costs nothing). p0 the guest address of the
 *                     title's own copy texture (the one its water batches
 *                     read), p1 flags (NV_HOST_WATER_*: bit 0 clear water,
 *                     bit 1 ripples, bit 2 not the first view, bit 3 every
 *                     water batch tinted by its kind, a debug view), p2/p3
 *                     the camera's near/far planes, p4/p5 its projection's x
 *                     / y scale (m00, m11), p6 the title's clock in seconds
 *                     (standing still while the game is paused), p7 clear
 *                     water's depth scale L (world units: water t thick
 *                     keeps 1 - exp(-t / L) of the title's look over its
 *                     bed; 0 = 250), p8 the least of it anywhere (0..1, the
 *                     shore), p9 bits 0-1 a debug view of clear water (0
 *                     off, 1 that share in grey, 2 red where the bent spot
 *                     is above the water, 3 the ripples: red / green their
 *                     slope, blue the current's speed), bits 8-15 the
 *                     ripples' sparkle (percent), bits 16-27 their speed
 *                     (percent of the swirl's), p10 coloured fluids' depth scale (world
 *                     units, as p7 for clear water: fluid t thick keeps
 *                     1 - exp(-t / p10) of the title's look over its bed;
 *                     0 = fluids drawn as the title's), p11 their least
 *                     share (0..1, as p8), p12 clear water's ripples, layer
 *                     A's strength (0 = none: the water's own swirl only;
 *                     added to the swirl's du / dv, 1 = as much again), p13
 *                     layer B's (0 = one layer), p14 their wave lengths
 *                     (world units, A in bits 0-11, B in bits 12-23; 0 = 60
 *                     / 160) and the shade on their slopes (bits 24-31,
 *                     percent lighter / darker), p15 the
 *                     kind for every water batch of this frame
 *                     (NV_HOST_WATER_KIND_*: 0 by the rule below), p16-p18
 *                     the world's up in the camera space of hostfx_view.h (x
 *                     right, y up, z the distance in front): the world
 *                     height of a point v over the camera's is dot(p16-p18,
 *                     v); all 0 = not known. Where the eye is below the water
 *                     surface (the pixel's spot above the eye and the eye
 *                     under the surface's own plane, both by more than a
 *                     world unit) a water batch keeps the title's look: from
 *                     below, the copy behind the surface holds what is above
 *                     the water, not its bed. p19 light ripples on the bed
 *                     under clear water (hostfx_caustics.h), 0..1 (0 =
 *                     none; needs an eye, NV_HOST_FX_EYE), p20 the side of
 *                     their tile in world units (0 = 240), p21 their speed
 *                     (1 = our own), p22 bit 0 a debug view: they alone, in
 *                     grey. Floats: p2-p8, p10-p13,
 *                     p16-p21. The ripples drift along the current
 *                     the back end works out per water mesh from the
 *                     title's swirl and the mesh (water_flow.c), on the
 *                     title's clock (p6). Bit 4 of p1
 *                     (NV_HOST_WATER_HALF): the copy at half size (a quarter
 *                     of the pixels; for weak graphics cards). Clear water
 *                     (bit 0) draws a clear batch with the back end's water
 *                     shader on the copy (and, while p10 is set, a coloured
 *                     one with its fluid variant); without bit 0 the copy
 *                     only tells batches apart (the debug view).
 *   NV_HOST_FX_WATER_PASS p0 = 1: the water window opens (the title's draws
 *                     that may hold water follow; ask for it right after
 *                     the title's copy), p0 = 0: it closes. Between them, a
 *                     batch that reads the last
 *                     WATER_COPY's texture (p0 there) through a bump-env or
 *                     dot-product stage is a water batch; its kind by rule:
 *                     coloured when it reads the copy through DOT_ST, or
 *                     when its colour texture (the last bound 2D
 *                     stage after that one) is at most 64 texels on both
 *                     sides (a fluid's tile) and it is unblended (a blended
 *                     one is a small sprite bending the copy: left as
 *                     drawn), else clear (a light map, or none).
 *   NV_HOST_FX_WATER_RINGS new rings on the water of view p0 bits 0-1 (the
 *                     water ripples' wave sheet, NV_HOST_FX_WATER_RIPPLES):
 *                     p0 bits 2-5 how many (at most 13), bits 8-31 the first
 *                     one's number (the title numbers every ring once, one
 *                     after another, wrapping at 2^24: a ring the back end
 *                     took already is never taken again, so a frame drawn
 *                     twice adds nothing); p1 / p2 the world x / z they are
 *                     placed from (floats); p3.. one ring each: bits 0-10 x
 *                     and 11-21 z from there (signed world units, -1024 ..
 *                     1023), bits 22-26 the radius ((n + 1) x 2 world
 *                     units), bits 27-31 the depth of the dip ((n / 31)^2 x
 *                     8 world units, times WATER_RIPPLES' p15). Ask for it
 *                     before that view's WATER_RIPPLES; they go into the
 *                     sheet at its next step.
 *   NV_HOST_FX_WATER_RIPPLES the water ripples of one view this frame (ask
 *                     for it ahead of the view's WATER_COPY, every frame
 *                     they are on): a wave sheet 1024 world units square
 *                     round p8 / p9 (world x / z, the player), stepped at a
 *                     fixed 1/60 s of the title's clock p10 (seconds; four
 *                     steps a frame at most; standing still while the clock
 *                     does), the rings (WATER_RINGS) dipping it where they
 *                     fall. The water window's water batches read it at
 *                     each pixel's spot in the world: p0-p3 world x =
 *                     p0 x + p1 y + p2 z + p3 and p4-p7 world z the same,
 *                     for the pixel's camera-space point as hostfx_view.h's
 *                     (x right, y up, z the distance in front, from the
 *                     projection's x / y scale without their signs: the
 *                     rows take those). p11 how much the sheet's slope
 *                     bends the bed seen through clear water (1 = as
 *                     much as a real surface of that slope over 150 world
 *                     units of water), p12 the seconds a ring takes to die
 *                     away (to 5 %), p13 how fast rings spread (world
 *                     units a second), p14 bits 0-1 the view (0-3), bit 8
 *                     NV_HOST_RIPPLES_CHECKER (a debug view: a checker of
 *                     100 world units on the water, the sheet's centre
 *                     marked: it must stay put on the world as the camera
 *                     moves), bits 16-23 the shade on the slopes (percent
 *                     lighter / darker; coloured fluids get only this and
 *                     the sparkle), bits 24-31 the sparkle on crests
 *                     (percent), p15 every ring's dip scaled by it (1 = as
 *                     WATER_RINGS says). Floats: p0-p13, p15.
 *   NV_HOST_FX_OFFSCREEN from p0 = 1 until p0 = 0 the title's draws go to a
 *                     picture and a depth buffer of the back end's own,
 *                     made like the current colour surface and its depth
 *                     buffer and cleared at the start (colour 0, depth
 *                     far), not to the surface: nothing in the world
 *                     hides them and the frame is untouched. At p0 = 0
 *                     the picture is kept with alpha 1 where something
 *                     was drawn (its depth nearer than far), for the host
 *                     overlay of the frame's present
 *                     (xbox_GpuOffscreenImage, lined up with the frame).
 *                     One picture a frame (a second window draws over the
 *                     first's). No other params.
 *   NV_HOST_FX_MIRROR the current colour surface's clip flipped left to
 *                     right, in place (mirror_d3d11.c): everything drawn so
 *                     far mirrored, what comes after not (a mirror mode's
 *                     quick look: send it where the 3D picture is done).
 *                     No params.
 *   NV_HOST_FX_EYE    the view the draws that follow belong to, for host
 *                     shaders that need a pixel's place or view direction in
 *                     the world (hostfx_eye.h): p0-p3, p4-p7, p8-p11 the
 *                     rows to world x, y, z: x = p0 X + p1 Y + p2 Z + p3 and
 *                     so on for the camera-space point as hostfx_view.h's
 *                     (x right, y up, z the distance in front, from the
 *                     projection's x / y scale without their signs), so
 *                     (p3, p7, p11) is the camera's own place; p12 / p13 the
 *                     near / far plane, p14 / p15 the projection's x / y
 *                     scale (m00, m11). All floats but p16: 1 = these hold
 *                     from here on, for the current colour surface and its
 *                     clip (the view's rectangle); 0 = no eye from here on
 *                     (the view's world is done). Draws on another surface
 *                     or into an offscreen picture have none either, nor
 *                     has a new frame. One mark per view of a split screen.
 *                     Draws nothing.
 *   NV_HOST_FX_CHAR_LOOK how the per-pixel lit draws that follow look, until
 *                     the next one: p0 a shine (0 = none, the title's own
 *                     look; 1 = a highlight as bright as the key light),
 *                     p1 how small and hard it is (the power of the
 *                     highlight, 1..200). Floats. For a wet character: send
 *                     it ahead of his draws and p0 = 0 after them. Needs an
 *                     eye (NV_HOST_FX_EYE); draws nothing itself.
 *   NV_HOST_FX_CAUSTICS the camera is under water: light ripples
 *                     (caustics_d3d11.c) now, on what the current colour
 *                     surface's depth buffer holds under the water line and
 *                     facing up, inside the eye's rectangle (NV_HOST_FX_EYE;
 *                     none known: nothing). p0 the title's clock (seconds),
 *                     p1 the strength 0..1, p2 the tile's side (world
 *                     units), p3 the speed (1 = our own), p4 the water
 *                     line (world height), p5 the world units after which
 *                     they are weakened to a third. All floats.
 *   NV_HOST_FX_CLOCK  p0 (a float) the title's own clock in seconds, as it
 *                     recorded the draws that follow: what a hook of the
 *                     back end that works with time gets (the executor runs
 *                     behind the title, so reading the clock from guest
 *                     memory there gives a later frame's). Kept until the
 *                     next; below 0 = not known. Draws nothing.
 *   NV_HOST_FX_PROBE  what is at one pixel (pixel_probe.h, a debug tool): p0
 *                     = 1 the draws that follow are tried at the guest pixel
 *                     p1, p2 (floats, of the surface they go to), each once
 *                     more into nothing: a slow frame; p0 = 0 done, what went
 *                     to the current colour surface counts; p0 = 2 the answer
 *                     fetched when the GPU has it (send it every frame until
 *                     xbox_ProbeResult gives a new one). Changes no pixel.
 *   NV_HOST_FX_WHO    p0, p1 the title's own two numbers for what the draws
 *                     that follow belong to (a kind and a number; 0, 0 none),
 *                     handed back by the probe. Draws nothing.
 *   NV_HOST_FX_TINT   one colour of the draws that follow shown as another
 *                     (a HUD in the player's own colour), until the next
 *                     one: p0 1 = on, 0 = off; p1-p3 the colour wanted,
 *                     p4-p6 the title's own, a blue (b above r), red green
 *                     blue as floats 0..1. Shades of the blue become the
 *                     same shades of the new colour; greys, reds and greens
 *                     stay. Combiner draws only; a setup's first moments
 *                     (its shader still being made) are drawn as they are.
 *                     Off again at every present. Draws nothing.
 *   NV_HOST_FX_NEARCUT the draws that follow leave out every pixel nearer to
 *                     the camera than p1 (a float, the clip w: the distance
 *                     ahead in world units), until the next one: p0 1 = on,
 *                     0 = off. For thin scenery a camera passes through (a
 *                     strand of wire fills the picture for a moment).
 *                     Combiner draws only, not lit ones or water; a setup's
 *                     first moments are drawn whole. Off again at every
 *                     present. Draws nothing.
 *   NV_HOST_FX_TEXLOOK the textures of the draws that follow in another look,
 *                     until the next one: p0 a key, 0 = off. Where the title
 *                     has an editor or layers (tex_replace.h) for a texture's
 *                     hash xor the key, the picture is that one; the others
 *                     are as they are. One texture, two looks at once (the
 *                     same model for two things). Off again at every present.
 *                     Draws nothing.
 *   NV_HOST_FX_RING   a ring of light on the ground (ring_d3d11.c) now, over
 *                     the eye's rectangle (NV_HOST_FX_EYE; none known:
 *                     nothing), hidden behind what the depth buffer holds
 *                     nearer: ask for it when the view's 3D picture is done.
 *                     p0-p2 its middle in the world, p3 its radius, p4 the
 *                     height of its wall of light (world units), p5 the
 *                     strength (1 = our own), p6 the title's clock in
 *                     seconds (the pulse and drift), p7 the colour
 *                     (0xRRGGBB, a whole number), p8 one step of the heights
 *                     (world units), p9-p30 the ground over p1 at 64 points
 *                     of the circle (point k at angle 2 pi k / 64: x + r cos,
 *                     z + r sin), three a parameter from bit 0, 10 bits
 *                     each: the height is (value - 512) x p8. Floats: p0-p6,
 *                     p8.
 *   NV_HOST_FX_RING_SIDES the next NV_HOST_FX_RING has straight sides, no
 *                     circle: p0 how many (3 to 16), p1.. its corners in
 *                     order, whole world units from its middle, x in the low
 *                     and z in the high 16 bits (signed). The ring's p3 is
 *                     then its farthest corner's distance, and its heights
 *                     stand 1/64 of the whole way round apart, from corner 0
 *                     towards corner 1. For that one ring. Draws nothing.
 *   NV_HOST_FX_SUNSHAFTS beams of light from the title's sun or moon past
 *                     what stands before the sky (sunshafts_d3d11.c) now,
 *                     over the eye's rectangle (none known: nothing): ask
 *                     for it when the view's 3D picture is done, before the
 *                     HUD. The sky is where the depth buffer is at its far
 *                     end. p0-p2 the world direction towards the sun (any
 *                     length), p3-p5 the beams' colour times their strength
 *                     (red green blue, 0..1), p6 a sky this bright (0..1)
 *                     counts in full, darker ones less, p7 flags
 *                     (NV_HOST_SHAFTS_VIEW: a cross where the sun stands).
 *                     All floats but p7.
 *   NV_HOST_FX_REFLECT reflections on clear water (ssr_d3d11.c). p0 = 1:
 *                     ahead of a view's water (before its
 *                     NV_HOST_FX_WATER_COPY): from here on the back end's
 *                     clear water batches also mark which pixels are water
 *                     and how it lies; p0 = 2: the reflections now, over the
 *                     eye's rectangle (NV_HOST_FX_EYE; none known, or no
 *                     water marked since: nothing), when the view's 3D
 *                     picture is done. p1 the quality (1 low: half size, 24
 *                     steps; 2 high: full size, 48), p2 (a float) the
 *                     water's slopes times this, p3 flags
 *                     (NV_HOST_REFLECT_MASK: the marks as grey instead, a
 *                     debug view; _ALONE: the reflections alone). Without
 *                     p0 = 1 in a view its water is drawn as ever.
 * Numbers 5..7 are taken on the frame-interpolation branch: a new effect
 * takes 16 or more. */
#define NV_HOST_SUBCH    7u
#define NV_HOST_PARAMS   32u            /* 0x0800..0x087C, below NV_HOST_EFFECT */
#define NV_HOST_PARAM(i) (0x0800u + 4u * (i))
#define NV_HOST_EFFECT   0x0880u
#define NV_HOST_FX_DOF   1u
#define NV_HOST_FX_WIRE  2u
#define NV_HOST_FX_ASPECT 3u
#define NV_HOST_FX_WATER_COPY 8u
#define NV_HOST_WATER_CLEAR   1u        /* NV_HOST_FX_WATER_COPY p1 bits */
#define NV_HOST_WATER_RIPPLES 2u
#define NV_HOST_WATER_VIEW    4u
#define NV_HOST_WATER_MASK    8u
#define NV_HOST_WATER_HALF    16u
#define NV_HOST_WATER_KIND_RULE     0u  /* NV_HOST_FX_WATER_COPY p15 */
#define NV_HOST_WATER_KIND_CLEAR    1u
#define NV_HOST_WATER_KIND_COLOURED 2u
#define NV_HOST_WATER_KIND_ORIGINAL 3u
#define NV_HOST_FX_WATER_PASS 9u
#define NV_HOST_FX_AO    10u
#define NV_HOST_AO_ALONE   1u           /* NV_HOST_FX_AO p6 bits */
#define NV_HOST_AO_STENCIL 2u
#define NV_HOST_AO_FULL    4u
#define NV_HOST_FX_MBLUR 11u
#define NV_HOST_MBLUR_VIEW 1u           /* NV_HOST_FX_MBLUR p14 bits */
#define NV_HOST_FX_SCENE_END 12u
#define NV_HOST_FX_LAYOUT 13u
#define NV_HOST_LAYOUT_ABS 1u           /* NV_HOST_FX_LAYOUT p2 bits */
#define NV_HOST_LAYOUT_BOX 2u
#define NV_HOST_FX_WATER_RIPPLES 14u
#define NV_HOST_RIPPLES_CHECKER 0x100u  /* NV_HOST_FX_WATER_RIPPLES p14 bits */
#define NV_HOST_FX_WATER_RINGS 15u
#define NV_HOST_FX_OFFSCREEN 16u
#define NV_HOST_FX_MIRROR 17u
#define NV_HOST_FX_EYE   18u
#define NV_HOST_FX_CHAR_LOOK 19u
#define NV_HOST_FX_CAUSTICS 20u
#define NV_HOST_FX_SUNSHAFTS 21u
#define NV_HOST_SHAFTS_VIEW 1u          /* NV_HOST_FX_SUNSHAFTS p7 bits */
#define NV_HOST_FX_REFLECT 22u
#define NV_HOST_REFLECT_MASK  1u        /* NV_HOST_FX_REFLECT p3 bits */
#define NV_HOST_REFLECT_ALONE 2u
#define NV_HOST_FX_CLOCK 23u
#define NV_HOST_FX_PROBE 24u
#define NV_HOST_FX_WHO   25u
#define NV_HOST_FX_TINT  26u
#define NV_HOST_FX_RING  27u
#define NV_HOST_FX_NEARCUT 28u
#define NV_HOST_FX_TEXLOOK 29u
#define NV_HOST_FX_RING_SIDES 30u
#define NV_HOST_RINGS_MAX 13u           /* rings in one WATER_RINGS */

extern const Nv2aPbBackend nv2a_pb_backend_sw;

/* nv2a_draw_d3d11.c: the D3D11 back end, or NULL when it cannot start.
 * shadow: it runs beside the software back end (RECOMP_GPU=both), which
 * keeps the window; this one draws only into its own textures and dumps
 * them next to the software dumps (pb_sw_flip_dump). */
const Nv2aPbBackend *nv2a_pb_backend_d3d11_open(int shadow);

#endif /* NV2A_PB_STATE_H */
