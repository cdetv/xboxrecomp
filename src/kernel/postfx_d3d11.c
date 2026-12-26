/**
 * The filter chain of the D3D11 back end: what happens to the shown frame on
 * its way to the back buffer, before a host overlay draws on top.
 *
 * shown_to_back (nv2a_draw_d3d11.c) asks postfx_active once per present,
 * held presents too (a paused game, an open menu), so a change shows at
 * once. Every filter off and the frame the back buffer's size: it copies
 * the frame exactly as before and nothing here runs. Any filter on, or a
 * frame of another size (a render scale, or one drawn at an older render
 * resolution): postfx_draw draws the frame through the chain instead.
 *
 * The chain, in order (one full-screen draw per stage that is on):
 *
 *   aa        anti-aliasing: NVIDIA FXAA 3.11 or SMAA 1x (RECOMP_AA=
 *             off|fxaa|smaa; xbox_SetAntiAlias), off by default; their
 *             shaders are compiled the first time each is used. SMAA is
 *             three draws: edges, blend weights, blending
 *   scale     only when the frame is not the target's size: bigger (a
 *             render scale above 100 %, supersampling) is shrunk by area,
 *             each target pixel the average of the frame pixels it covers,
 *             in linear light; smaller is stretched by the upscaler
 *             (RECOMP_UPSCALER=bilinear|fsr; xbox_SetUpscaler): bilinear,
 *             or AMD FidelityFX FSR 1's EASU, compiled the first time it
 *             is used
 *   sharpen   AMD FidelityFX CAS, sharpen-only (RECOMP_SHARPEN, percent;
 *             xbox_SetSharpen), 0 = off; behind FSR's EASU, FSR's own RCAS
 *             instead, at the same setting
 *   picture   black level, gamma, contrast, saturation, in that order
 *             (RECOMP_BLACK_LEVEL percent, xbox_SetBlackLevel, 0 =
 *             unchanged; RECOMP_GAMMA, RECOMP_CONTRAST, RECOMP_SATURATION,
 *             xbox_SetPicture, each 1.0 = unchanged), then a colour look
 *             (black and white, sepia ...; xbox_SetLook), off by default
 *   crt       scanlines, or a CRT look: scanlines plus a slight curve,
 *             glow and vignette (RECOMP_CRT=off|scanlines|crt,
 *             RECOMP_CRT_STRENGTH percent; xbox_SetCrt), off by default.
 *             The scanlines are the title's 480 lines over the target
 *             rectangle's height at any size; CRT's glow is three more
 *             small draws first (shrink to 240 lines, blur across, down)
 *   film      colour fringing, then film grain (RECOMP_COLOUR_FRINGING,
 *             RECOMP_FILM_GRAIN, percent; xbox_SetFringe, xbox_SetGrain),
 *             both 0 = off; compiled the first time either is on
 *
 * Every stage but the last draws into an intermediate texture (s_mid[i]
 * for stage i, 16-bit float, the size that stage puts out: the source
 * rectangle's before the scale stage, the target's from it on), which the
 * next one reads; the last draws into the target. Anti-aliasing runs at
 * the source's own size, sharpening at the target's. The picture stage is
 * left out when it would only copy pixel for pixel behind another stage
 * (the crt stage reads the frame itself when it is the target's size);
 * a bilinear stretch with no sharpening is done by the picture stage
 * itself, one draw. Anti-aliasing and EASU sample by texture coordinates,
 * so a source rectangle that is not its whole texture is first copied out
 * alone (s_in): what lies around it never bleeds in. SMAA always copies,
 * into a typeless texture with an sRGB view as well, so that its last draw
 * blends in linear light as SMAA asks.
 *
 * Values come from the environment once, then only from the setters (no
 * getenv per frame). A menu changes them on the executor thread, between
 * presents; anything else changing them may tear for one frame, harmlessly.
 *
 * RECOMP_POSTFX_FORCE=1 (debug) runs the chain even when every filter is
 * neutral: with RECOMP_BB_DUMP its back buffers must match the copied ones.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_d3d11.h"     /* XBOX_D3D11: windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#if defined(XBOX_D3D11)

#include "postfx_d3d11.h"

/* ---- settings ------------------------------------------------------------- */

/* Each as float bits in a LONG, swapped whole. */
static volatile LONG s_gamma, s_contrast, s_saturation, s_sharpen;
static volatile LONG s_black;         /* black level, percent */
static volatile LONG s_aa;            /* AA_*, a plain number */
static volatile LONG s_upscale;       /* UP_*, a plain number */
static volatile LONG s_fsr_prepare;   /* xbox_PrepareUpscaler asked */
static volatile LONG s_crt;           /* CRT_*, a plain number */
static volatile LONG s_crt_strength;  /* percent, float bits */
static int s_force;

/* Anti-aliasing (xbox_SetAntiAlias; RECOMP_AA by these names). */
enum { AA_OFF, AA_FXAA, AA_SMAA, AA_MODES };
static const char *const s_aa_name[AA_MODES] = { "off", "fxaa", "smaa" };

/* The upscaler (xbox_SetUpscaler; RECOMP_UPSCALER by these names). */
enum { UP_BILINEAR, UP_FSR, UP_MODES };
static const char *const s_up_name[UP_MODES] = { "bilinear", "fsr" };

/* Scanlines or a CRT look (xbox_SetCrt; RECOMP_CRT by these names). */
enum { CRT_OFF, CRT_SCANLINES, CRT_CRT, CRT_N64, CRT_MODES };
static const char *const s_crt_name[CRT_MODES] = { "off", "scanlines",
                                                    "crt", "n64" };

/* A colour-blind filter (xbox_SetColourBlind; RECOMP_COLOUR_BLIND by these
 * names): the picture stage's colours shifted so the pairs a protan, deutan or
 * tritan eye mixes up tell apart (Daltonize: the colours that eye loses are
 * moved into the ones it sees). In the picture stage, after gamma and the rest;
 * our menus are drawn after the chain and keep their colours. */
enum { CVD_OFF, CVD_PROTAN, CVD_DEUTAN, CVD_TRITAN, CVD_MODES };
static const char *const s_cvd_name[CVD_MODES] = { "off", "protanopia",
                                                   "deuteranopia",
                                                   "tritanopia" };
static volatile LONG s_cvd;           /* CVD_* */
static volatile LONG s_cvd_strength;  /* a float: 0 .. 100 % of the shift */

/* A colour look (xbox_SetLook), for a photo mode: a 3 x 4 colour matrix in the
 * picture stage, mixed in by its strength. The matrices are s_hlsl's LOOKS, in
 * this order. */
enum { LOOK_OFF, LOOK_BW, LOOK_SEPIA, LOOK_WARM, LOOK_COOL, LOOK_FADED,
       LOOK_CONTRAST, LOOK_MODES };
static volatile LONG s_look;          /* LOOK_* */
static volatile LONG s_look_strength; /* percent, float bits */
/* The film stage: grain and colour fringing, percent as float bits; the grain's
 * pattern number (the host counts it: the same number, the same grain). */
static volatile LONG s_grain, s_fringe, s_grain_frame;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;

static LONG fbits(float f)
{
    LONG l;
    memcpy(&l, &f, sizeof l);
    return l;
}

static float fval(volatile LONG *p)
{
    LONG l = *p;
    float f;
    memcpy(&f, &l, sizeof f);
    return f;
}

/* Wider than a menu offers: the toolkit only refuses nonsense. */
static int in_range(float v, float lo, float hi)
{
    return v >= lo && v <= hi;
}

/* def when unset or not taken. */
static float env_float(const char *name, float lo, float hi, float def)
{
    const char *v = getenv(name);
    char *end;
    float f;

    if (!v || !*v)
        return def;
    f = strtof(v, &end);
    if (*end || !in_range(f, lo, hi)) {
        fprintf(stderr, "[GPU] postfx: %s=%s not a number from %g to %g;"
                " %g%c", name, v, lo, hi, def, 10);
        return def;
    }
    return f;
}

#define GAMMA_LO 0.1f
#define GAMMA_HI 4.0f
#define ADJ_LO   0.0f
#define ADJ_HI   4.0f
#define SHARP_HI 100.0f
#define BLACK_HI 50.0f    /* black level, percent either way */
#define CRT_HI   100.0f
#define CRT_DEF  50.0f    /* strength when only RECOMP_CRT is given */

/* Variable name's value among names[0..n-1] (any case); 0 when unset or
 * not one of them (said, with what). */
static int env_choice(const char *name, const char *const *names, int n,
                      const char *what)
{
    const char *v = getenv(name);
    int i;

    if (!v || !*v)
        return 0;
    for (i = 0; i < n; i++)
        if (!_stricmp(v, names[i]))
            return i;
    fprintf(stderr, "[GPU] postfx: %s=%s not %s; %s%c", name, v, what,
            names[0], 10);
    return 0;
}

static BOOL CALLBACK params_init(PINIT_ONCE once, PVOID p, PVOID *ctx)
{
    const char *f = getenv("RECOMP_POSTFX_FORCE");
    float g = env_float("RECOMP_GAMMA", GAMMA_LO, GAMMA_HI, 1.0f);
    float c = env_float("RECOMP_CONTRAST", ADJ_LO, ADJ_HI, 1.0f);
    float s = env_float("RECOMP_SATURATION", ADJ_LO, ADJ_HI, 1.0f);
    float b = env_float("RECOMP_BLACK_LEVEL", -BLACK_HI, BLACK_HI, 0.0f);
    float sh = env_float("RECOMP_SHARPEN", 0.0f, SHARP_HI, 0.0f);
    int aa = env_choice("RECOMP_AA", s_aa_name, AA_MODES, "off, fxaa or smaa");
    int up = env_choice("RECOMP_UPSCALER", s_up_name, UP_MODES,
                        "bilinear or fsr");
    int crt = env_choice("RECOMP_CRT", s_crt_name, CRT_MODES,
                         "off, scanlines or crt");
    float cs = env_float("RECOMP_CRT_STRENGTH", 0.0f, CRT_HI, CRT_DEF);
    int cvd = env_choice("RECOMP_COLOUR_BLIND", s_cvd_name, CVD_MODES,
                         "off, protanopia, deuteranopia or tritanopia");
    float cvs = env_float("RECOMP_COLOUR_BLIND_STRENGTH", 0.0f, 100.0f, 100.0f);
    float gr = env_float("RECOMP_FILM_GRAIN", 0.0f, 100.0f, 0.0f);
    float fr = env_float("RECOMP_COLOUR_FRINGING", 0.0f, 100.0f, 0.0f);

    (void)once; (void)p; (void)ctx;
    InterlockedExchange(&s_cvd, cvd);
    InterlockedExchange(&s_cvd_strength, fbits(cvs));
    InterlockedExchange(&s_grain, fbits(gr));
    InterlockedExchange(&s_fringe, fbits(fr));
    InterlockedExchange(&s_gamma, fbits(g));
    InterlockedExchange(&s_contrast, fbits(c));
    InterlockedExchange(&s_saturation, fbits(s));
    InterlockedExchange(&s_black, fbits(b));
    InterlockedExchange(&s_sharpen, fbits(sh));
    InterlockedExchange(&s_aa, aa);
    InterlockedExchange(&s_upscale, up);
    InterlockedExchange(&s_crt, crt);
    InterlockedExchange(&s_crt_strength, fbits(cs));
    s_force = f && !strcmp(f, "1");
    if (g != 1.0f || c != 1.0f || s != 1.0f || b != 0.0f)
        fprintf(stderr, "[GPU] postfx: picture gamma %.2f contrast %.2f"
                " saturation %.2f black level %+.0f %%%c", g, c, s, b, 10);
    if (sh != 0.0f)
        fprintf(stderr, "[GPU] postfx: sharpen %.0f %%%c", sh, 10);
    if (aa != AA_OFF)
        fprintf(stderr, "[GPU] postfx: anti-aliasing %s%c", s_aa_name[aa],
                10);
    if (up != UP_BILINEAR)
        fprintf(stderr, "[GPU] postfx: upscaler %s%c", s_up_name[up], 10);
    if (crt != CRT_OFF)
        fprintf(stderr, "[GPU] postfx: %s %.0f %%%c", s_crt_name[crt], cs,
                10);
    if (cvd != CVD_OFF)
        fprintf(stderr, "[GPU] postfx: colour-blind filter %s %.0f %%%c",
                s_cvd_name[cvd], cvs, 10);
    if (gr != 0.0f || fr != 0.0f)
        fprintf(stderr, "[GPU] postfx: film grain %.0f %%, colour fringing"
                " %.0f %%%c", gr, fr, 10);
    if (s_force)
        fprintf(stderr, "[GPU] postfx: RECOMP_POSTFX_FORCE: the chain runs"
                " even when every filter is off%c", 10);
    return TRUE;
}

static void params(void)
{
    InitOnceExecuteOnce(&s_once, params_init, NULL, NULL);
}

/* For a settings menu: gamma, contrast and saturation, each 1.0 =
 * unchanged; gamma above 1 brightens the mid-tones. A negative value keeps
 * that one as it is. Applies from the next present. 1 when every value
 * given was taken; one out of range is refused and the others still taken. */
int xbox_SetPicture(float gamma, float contrast, float saturation)
{
    int ok = 1;

    params();
    if (gamma >= 0.0f) {
        if (in_range(gamma, GAMMA_LO, GAMMA_HI))
            InterlockedExchange(&s_gamma, fbits(gamma));
        else
            ok = 0;
    }
    if (contrast >= 0.0f) {
        if (in_range(contrast, ADJ_LO, ADJ_HI))
            InterlockedExchange(&s_contrast, fbits(contrast));
        else
            ok = 0;
    }
    if (saturation >= 0.0f) {
        if (in_range(saturation, ADJ_LO, ADJ_HI))
            InterlockedExchange(&s_saturation, fbits(saturation));
        else
            ok = 0;
    }
    return ok;
}

/* For a settings menu: the black level in percent, 0 = unchanged. Above 0
 * lifts the blacks towards grey (+20: black shows as 20 % grey, white stays
 * white); below 0 deepens them (-20: the darkest fifth goes black, white
 * stays white). Applied before the gamma. Applies from the next present.
 * 1 when taken. */
int xbox_SetBlackLevel(float percent)
{
    params();
    if (!in_range(percent, -BLACK_HI, BLACK_HI))
        return 0;
    InterlockedExchange(&s_black, fbits(percent));
    return 1;
}

/* For a settings menu: sharpening in percent, 0 = off, 100 = CAS at its
 * strongest. Applies from the next present. 1 when taken. */
int xbox_SetSharpen(float percent)
{
    params();
    if (!in_range(percent, 0.0f, SHARP_HI))
        return 0;
    InterlockedExchange(&s_sharpen, fbits(percent));
    return 1;
}

/* For a settings menu: anti-aliasing, 0 = off, 1 = FXAA, 2 = SMAA. Applies from the
 * next present. 1 when taken. */
int xbox_SetAntiAlias(int mode)
{
    params();
    if (mode < 0 || mode >= AA_MODES)
        return 0;
    InterlockedExchange(&s_aa, mode);
    return 1;
}

/* For a settings menu: how a frame drawn smaller than the window (a render
 * scale below 100 %) is stretched, 0 = bilinear, 1 = FSR 1. Applies from
 * the next present. 1 when taken. */
int xbox_SetUpscaler(int mode)
{
    params();
    if (mode < 0 || mode >= UP_MODES)
        return 0;
    InterlockedExchange(&s_upscale, mode);
    return 1;
}

/* For a title that will lower the render scale by itself (an automatic
 * resolution): the FSR upscaler's shaders are made at the next present
 * even while the frame is not stretched, so the first stretch doesn't wait
 * the ~110 ms they take to compile. Nothing when the upscaler is bilinear
 * (asked again after a change to FSR). */
void xbox_PrepareUpscaler(void)
{
    InterlockedExchange(&s_fsr_prepare, 1);
}

/* For a settings menu: 0 = off, 1 = scanlines, 2 = CRT (scanlines, curve,
 * glow), and its strength in percent (0 = off too). A negative value keeps
 * that one as it is. Applies from the next present. 1 when every value
 * given was taken; one out of range is refused and the other still taken. */
int xbox_SetCrt(int mode, float strength)
{
    int ok = 1;

    params();
    if (mode >= CRT_MODES)
        ok = 0;
    else if (mode >= 0)
        InterlockedExchange(&s_crt, mode);
    if (strength >= 0.0f) {
        if (in_range(strength, 0.0f, CRT_HI))
            InterlockedExchange(&s_crt_strength, fbits(strength));
        else
            ok = 0;
    }
    return ok;
}

/* For a settings menu: 0 = off, 1 = protanopia, 2 = deuteranopia,
 * 3 = tritanopia; strength 0 to 100 percent of the shift (100 = the default).
 * Below 0 leaves either as it is. Applies from the next present. 1 = taken. */
int xbox_SetColourBlind(int mode, float strength)
{
    int ok = 1;

    params();
    if (mode >= CVD_MODES)
        ok = 0;
    else if (mode >= 0)
        InterlockedExchange(&s_cvd, mode);
    if (strength >= 0.0f) {
        if (in_range(strength, 0.0f, 100.0f))
            InterlockedExchange(&s_cvd_strength, fbits(strength));
        else
            ok = 0;
    }
    return ok;
}

/* A colour look over the picture (a photo mode's): 0 = off, 1 = black and
 * white, 2 = sepia, 3 = warm, 4 = cool, 5 = faded, 6 = high contrast; strength 0
 * to 100 percent, how much of it is mixed in (0 = off too). Below 0 leaves
 * either as it is. Applies from the next present. 1 = taken. */
int xbox_SetLook(int look, float strength)
{
    int ok = 1;

    params();
    if (look >= LOOK_MODES)
        ok = 0;
    else if (look >= 0)
        InterlockedExchange(&s_look, look);
    if (strength >= 0.0f) {
        if (in_range(strength, 0.0f, 100.0f))
            InterlockedExchange(&s_look_strength, fbits(strength));
        else
            ok = 0;
    }
    return ok;
}

/* For a settings menu: film grain in percent, 0 = off. One grain is a 1080th
 * of the picture's height (at least a pixel), so a picture looks the same at
 * any size. Applies from the next present. 1 when taken. */
int xbox_SetGrain(float percent)
{
    params();
    if (!in_range(percent, 0.0f, 100.0f))
        return 0;
    InterlockedExchange(&s_grain, fbits(percent));
    return 1;
}

/* The grain's pattern: a new number is a new pattern, the same one keeps it
 * still (a frozen picture). */
void xbox_SetGrainFrame(unsigned frame)
{
    InterlockedExchange(&s_grain_frame, (LONG)(frame & 0xFFFFu));
}

/* For a settings menu: colour fringing in percent, 0 = off: an old lens's red
 * and blue edges, none in the middle and growing with the square of the
 * distance from it; 100 = 0.4 % of the picture's width in the corners.
 * Applies from the next present. 1 when taken. */
int xbox_SetFringe(float percent)
{
    params();
    if (!in_range(percent, 0.0f, 100.0f))
        return 0;
    InterlockedExchange(&s_fringe, fbits(percent));
    return 1;
}

static int look_on(void)
{
    return s_look != LOOK_OFF && fval(&s_look_strength) > 0.0f;
}

static int film_on(void)
{
    return fval(&s_grain) > 0.0f || fval(&s_fringe) > 0.0f;
}

/* The filter for the picture stage's one free constant: the mode plus 0.4 of
 * the strength (1.0 .. 1.4 = protanopia, 0 .. 100 %), 0 = off. */
static float cvd_const(void)
{
    float s = fval(&s_cvd_strength) / 100.0f;
    return s_cvd == CVD_OFF || s <= 0.0f ? 0.0f : (float)s_cvd + 0.4f * s;
}

static int picture_on(void)
{
    return fval(&s_gamma) != 1.0f || fval(&s_contrast) != 1.0f
        || fval(&s_saturation) != 1.0f || fval(&s_black) != 0.0f
        || cvd_const() != 0.0f || look_on();
}

/* The crt stage's mode, CRT_OFF at strength 0. */
static int crt_mode(void)
{
    return fval(&s_crt_strength) > 0.0f ? (int)s_crt : CRT_OFF;
}

int postfx_active(void)
{
    params();
    return s_force || picture_on() || fval(&s_sharpen) != 0.0f
        || s_aa != AA_OFF || crt_mode() != CRT_OFF || film_on();
}

/* ---- the passes ----------------------------------------------------------- */

/* One full-screen triangle over the viewport. pk.xy: source texture units
 * per target pixel, pk.zw: the source rectangle's corner in texture units;
 * po.xy: the viewport's corner in target pixels, po.z nonzero: pixel for
 * pixel, read from pl.xy (the source corner in pixels) on; pl.zw: the
 * source rectangle's far corner in pixels; pa: gamma, contrast,
 * saturation, black level (a fraction: 0.2 = +20 %); pc.x: CAS's peak
 * (negative lobe), from the sharpen setting.
 *
 * pps, the picture stage, through pic_adjust: black level first (lifted:
 * v (1 - L) + L, deeper: (v + L) / (1 + L), both keep white at white),
 * then gamma, contrast and saturation, then the look (pl.z its number, 0 =
 * none, pl.w how much of it: 0..1; pps reads no far corner). Each look is
 * three rows of LOOKS: red, green, blue out of (r, g, b, 1), on the picture's
 * own gamma-encoded values. A value at 1 (black level at 0) is
 * skipped, so a neutral pass gives back exactly what it read. One function
 * so that a later output stage can apply the same four. Stretching (po.z
 * zero), it samples
 * bilinearly, clamped to pc (the source rectangle's outermost pixel
 * centres, in texture units) so nothing beside the rectangle bleeds in.
 *
 * tps, the crt stage, pixel for pixel over po.zw (the viewport's size),
 * the source rectangle pl, pk.xy one over the texture's size; pa: the
 * title's line count (480), the scanlines' strength (0 = none), the
 * curve and the glow (0 = none); pc.x: the vignette's power (0 = none).
 * In linear light (the sRGB curve). Curved, each pixel reads the frame
 * bilinearly where the bulge puts it (clamped to the rectangle), and
 * black beyond the frame's edge, smoothed over a pixel. The scanlines dim
 * the gap between two of the title's lines along a cosine, averaged over
 * the pixel's own height (exactly, by its integral), so a size that is no
 * whole number of pixels per line shows no stripes; bright light dims
 * less, as a CRT's wider beam would. The glow (t4, the frame shrunk and
 * blurred, gps) is added after them, so it fills their gaps.
 *
 * gps, the glow's blur: 17 taps of a Gaussian (sigma 3 pixels) along
 * pk.zw (1,0 across, 0,1 down), clamped to the texture (pl.zw, its size).
 *
 * zps, the scale stage's shrink: each target pixel covers pk.xy source
 * pixels (above 1); it is the average of every source pixel under it,
 * weighted by how much of it is covered (at most 8 a side), in linear
 * light (the sRGB curve), so a supersampled frame keeps its brightness.
 *
 * cps, the sharpen stage, is AMD FidelityFX CAS 1.20190610 (ffx_cas.h,
 * CasFilter), sharpen-only, ported to plain HLSL: exact rcp and sqrt
 * (CAS_GO_SLOWER), the 5-tap min/max (no CAS_BETTER_DIAGONALS), the green
 * weight for all three channels (no CAS_SLOW). Pixel for pixel, taps
 * clamped to the source rectangle. The game's colours are gamma-encoded
 * and CAS wants linear ones: squared on load and square-rooted on output,
 * the gamma 2.0 approximation ffx_cas.h gives for UNORM input.
 *
 *   Copyright (c) 2017-2019 Advanced Micro Devices, Inc. All rights
 *   reserved. MIT licence; the full text is in LICENSES/FidelityFX-CAS.txt
 *   (see NOTICE). */
static const char s_hlsl[] =
"cbuffer P : register(b0) {\n"
"  float4 pk; float4 po; float4 pl; float4 pa; float4 pc;\n"
"};\n"
"Texture2D pt : register(t0); SamplerState psm : register(s0);\n"
"float4 pvs(uint id : SV_VertexID) : SV_Position {\n"
"  float2 p = float2((id << 1) & 2, id & 2);\n"
"  return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
"}\n"
"static const float3x3 CVD_RGB2LMS = {\n"
"  17.8824, 43.5161, 4.11935, 3.45565, 27.1554, 3.86714,\n"
"  0.0299566, 0.184309, 1.46709 };\n"
"static const float3x3 CVD_LMS2RGB = {\n"
"  0.0809444479, -0.130504409, 0.116721066,\n"
"  -0.0102485335, 0.0540193266, -0.113614708,\n"
"  -0.000365296938, -0.00412161469, 0.693511405 };\n"
"static const float3x3 CVD_P = { 0, 2.02344, -2.52581, 0, 1, 0, 0, 0, 1 };\n"
"static const float3x3 CVD_D = { 1, 0, 0, 0.494207, 0, 1.24827, 0, 0, 1 };\n"
"static const float3x3 CVD_T = { 1, 0, 0, 0, 1, 0, -0.395913, 0.801109, 0 };\n"
"static const float3x3 CVD_ERR = { 0, 0, 0, 0.7, 1, 0, 0.7, 0, 1 };\n"
"float3 cvd_fix(float3 v, float m) {\n"
"  float3x3 s = m < 1.5 ? CVD_P : m < 2.5 ? CVD_D : CVD_T;\n"
"  float3 sim = mul(CVD_LMS2RGB, mul(s, mul(CVD_RGB2LMS, v)));\n"
"  return saturate(v + mul(CVD_ERR, v - sim) * frac(m) * 2.5);\n"
"}\n"
"static const float4 LOOKS[18] = {\n"
/* black and white (the film's luma: skin and leaves apart) */
"  float4(0.299, 0.587, 0.114, 0), float4(0.299, 0.587, 0.114, 0),\n"
"  float4(0.299, 0.587, 0.114, 0),\n"
/* sepia: that, in brown (white = 1.0, 0.93, 0.76) */
"  float4(0.3199, 0.6281, 0.1220, 0), float4(0.2781, 0.5459, 0.1060, 0),\n"
"  float4(0.2272, 0.4461, 0.0866, 0),\n"
/* warm, cool: red against blue */
"  float4(1.08, 0, 0, 0), float4(0, 1.01, 0, 0), float4(0, 0, 0.84, 0),\n"
"  float4(0.86, 0, 0, 0), float4(0, 0.99, 0, 0), float4(0, 0, 1.10, 0),\n"
/* faded: 75 % of the colour, 80 % of the contrast, blacks lifted */
"  float4(0.64252, 0.14304, 0.01444, 0.120),\n"
"  float4(0.04252, 0.74304, 0.01444, 0.120),\n"
"  float4(0.04252, 0.14304, 0.61444, 0.135),\n"
/* high contrast: 135 % round the middle grey, 110 % of the colour */
"  float4(1.45630, -0.09655, -0.00975, -0.175),\n"
"  float4(-0.02870, 1.38845, -0.00975, -0.175),\n"
"  float4(-0.02870, -0.09655, 1.47525, -0.175) };\n"
"float3 look_fix(float3 v, float2 l) {\n"
"  int i = (int(l.x + 0.5) - 1) * 3;\n"
"  float4 c = float4(saturate(v), 1.0);\n"
"  float3 o = float3(dot(LOOKS[i], c), dot(LOOKS[i + 1], c),\n"
"                    dot(LOOKS[i + 2], c));\n"
"  return lerp(c.rgb, saturate(o), l.y);\n"
"}\n"
"float3 pic_adjust(float3 v) {\n"
"  [branch] if (pa.w != 0.0)\n"
"    v = pa.w > 0.0 ? saturate(v) * (1.0 - pa.w) + pa.w\n"
"                   : saturate((v + pa.w) / (1.0 + pa.w));\n"
"  [branch] if (pa.x != 1.0) v = pow(saturate(v), 1.0 / pa.x);\n"
"  [branch] if (pa.y != 1.0) v = saturate((v - 0.5) * pa.y + 0.5);\n"
"  [branch] if (pa.z != 1.0)\n"
"    v = saturate(lerp(dot(v, float3(0.2126, 0.7152, 0.0722)).xxx, v,\n"
"                      pa.z));\n"
"  [branch] if (pl.z != 0.0) v = look_fix(v, pl.zw);\n"
"  [branch] if (po.w != 0.0) v = cvd_fix(v, po.w);\n"
"  return v;\n"
"}\n"
"float4 pps(float4 p : SV_Position) : SV_Target {\n"
"  float2 t = p.xy - po.xy;\n"
"  float4 c = po.z != 0.0 ? pt.Load(int3(t + pl.xy, 0))\n"
"                         : pt.Sample(psm, clamp(t * pk.xy + pk.zw, pc.xy,\n"
"                                               pc.zw));\n"
"  return float4(pic_adjust(c.rgb), c.a);\n"
"}\n"
"float3 cl(int2 q) {\n"
"  float3 c = pt.Load(int3(clamp(q, int2(pl.xy), int2(pl.zw) - 1), 0)).rgb;\n"
"  return c * c;\n"
"}\n"
"float4 cps(float4 p : SV_Position) : SV_Target {\n"
"  int2 q = int2(p.xy - po.xy + pl.xy);\n"
"  float3 b = cl(q + int2(0, -1)), d = cl(q + int2(-1, 0)), e = cl(q);\n"
"  float3 f = cl(q + int2(1, 0)), h = cl(q + int2(0, 1));\n"
"  float mn = min(min(min(d.g, e.g), min(f.g, b.g)), h.g);\n"
"  float mx = max(max(max(d.g, e.g), max(f.g, b.g)), h.g);\n"
"  float amp = sqrt(saturate(min(mn, 1.0 - mx) * rcp(mx)));\n"
"  float w = amp * pc.x;\n"
"  float3 o = saturate(((b + d + f + h) * w + e) * rcp(1.0 + 4.0 * w));\n"
"  return float4(sqrt(o), pt.Load(int3(q, 0)).a);\n"
"}\n"
"float3 zlin(float3 v) {\n"
"  return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);\n"
"}\n"
"float4 zps(float4 p : SV_Position) : SV_Target {\n"
"  float2 a = (p.xy - po.xy - 0.5) * pk.xy, b = a + pk.xy;\n"
"  int2 i0 = int2(floor(a)), i1 = min(int2(ceil(b)) - 1, i0 + 7);\n"
"  float4 s = 0.0;\n"
"  float n = 0.0;\n"
"  [loop] for (int y = i0.y; y <= i1.y; y++) {\n"
"    float wy = min(b.y, y + 1.0) - max(a.y, (float)y);\n"
"    [loop] for (int x = i0.x; x <= i1.x; x++) {\n"
"      float w = (min(b.x, x + 1.0) - max(a.x, (float)x)) * wy;\n"
"      float4 c = pt.Load(int3(clamp(int2(x, y) + int2(pl.xy),\n"
"                                    int2(pl.xy), int2(pl.zw) - 1), 0));\n"
"      s += float4(zlin(saturate(c.rgb)), c.a) * w;\n"
"      n += w;\n"
"    }\n"
"  }\n"
"  float3 v = saturate(s.rgb / n);\n"
"  v = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;\n"
"  return float4(v, s.a / n);\n"
"}\n"
"Texture2D tg : register(t4);\n"
"static const float BAYER4[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };\n"
"float4 tps(float4 p : SV_Position) : SV_Target {\n"
"  float2 u = (p.xy - po.xy) / po.zw;\n"
"  float m = 1.0;\n"
"  float4 c;\n"
"  [branch] if (pc.y != 0.0) {\n"
"    float cell = po.w / pc.y;\n"
"    float2 q = p.xy - po.xy, ci = floor(q / cell);\n"
"    float2 uc = (ci + 0.5) * cell / po.zw, du = 0.25 * cell / po.zw;\n"
"    float3 a = 0.0;\n"
"    [unroll] for (int j = 0; j < 4; j++) {\n"
"      float2 o = float2((j & 1) ? du.x : -du.x, (j & 2) ? du.y : -du.y);\n"
"      a += pt.SampleLevel(psm, clamp(pl.xy + saturate(uc + o) * (pl.zw - pl.xy),\n"
"                                     pl.xy + 0.5, pl.zw - 0.5) * pk.xy, 0).rgb;\n"
"    }\n"
"    int2 b = int2(ci) & 3;\n"
"    float d = (BAYER4[b.y * 4 + b.x] + 0.5) / 16.0 - 0.5;\n"
"    return float4(saturate(floor(saturate(a * 0.25) * 31.0 + 0.5 + d) / 31.0), 1.0);\n"
"  }\n"
"  [branch] if (pa.z != 0.0) {\n"
"    float2 d = u * 2.0 - 1.0;\n"
"    d *= 1.0 + d.yx * d.yx * pa.z * float2(0.75, 1.0);\n"
"    u = d * 0.5 + 0.5;\n"
"    float2 e = min(u, 1.0 - u) * po.zw;\n"
"    m = saturate(e.x + 0.5) * saturate(e.y + 0.5);\n"
"    c = pt.SampleLevel(psm, clamp(pl.xy + u * (pl.zw - pl.xy), pl.xy + 0.5,\n"
"                                  pl.zw - 0.5) * pk.xy, 0);\n"
"  } else {\n"
"    c = pt.Load(int3(p.xy - po.xy + pl.xy, 0));\n"
"  }\n"
"  float3 v = zlin(saturate(c.rgb));\n"
"  [branch] if (pa.y != 0.0) {\n"
"    float f = pa.x / po.w, y = u.y * pa.x;\n"
"    float g = 0.5 + (sin(6.2831853 * (y + 0.5 * f))\n"
"                     - sin(6.2831853 * (y - 0.5 * f))) / (12.566371 * f);\n"
"    v *= 1.0 - pa.y * g * (1.0 - 0.5 * v);\n"
"  }\n"
"  [branch] if (pa.w != 0.0)\n"
"    v += pa.w * zlin(saturate(tg.SampleLevel(psm, u, 0).rgb));\n"
"  [branch] if (pc.x != 0.0)\n"
"    m *= pow(saturate(16.0 * u.x * u.y * (1.0 - u.x) * (1.0 - u.y)), pc.x);\n"
"  v = saturate(v * m);\n"
"  v = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;\n"
"  return float4(v, c.a);\n"
"}\n"
"float4 gps(float4 p : SV_Position) : SV_Target {\n"
"  int2 q = int2(p.xy - po.xy), dv = int2(pk.zw);\n"
"  float4 s = 0.0;\n"
"  float n = 0.0;\n"
"  [unroll] for (int i = -8; i <= 8; i++) {\n"
"    float w = exp(-i * i / 18.0);\n"
"    s += pt.Load(int3(clamp(q + dv * i, int2(0, 0), int2(pl.zw) - 1), 0))\n"
"         * w;\n"
"    n += w;\n"
"  }\n"
"  return s / n;\n"
"}\n";

/* nps, the film stage, the chain's last, pixel for pixel over po.zw (the
 * viewport's size), the source rectangle pl, pk.xy one over the texture's
 * size; pa: the fringing in the corners (target pixels, 0 = none), the grain
 * (0 = none), one grain's size (target pixels, at least 1), the pattern's
 * number. The fringing first: red read a little outwards and blue inwards on
 * the line from the middle, the shift growing with the square of the distance;
 * then the grain over it, so that the grain has no coloured edges. The grain is
 * the same on all three channels, two hashes of the grain's place added (more
 * small steps than big ones), a third as strong in black and white as in the
 * middle greys. The result stays within 0..1: nothing for an HDR step to
 * stretch beyond white. A source of its own: s_hlsl is in every anti-aliasing and
 * upscaler shader too. */
static const char s_film_hlsl[] =
"cbuffer P : register(b0) {\n"
"  float4 pk; float4 po; float4 pl; float4 pa; float4 pc;\n"
"};\n"
"Texture2D pt : register(t0); SamplerState psm : register(s0);\n"
"float3 film_at(float2 q) {\n"
"  return pt.SampleLevel(psm, clamp(pl.xy + q, pl.xy + 0.5, pl.zw - 0.5)\n"
"                             * pk.xy, 0).rgb;\n"
"}\n"
"float film_hash(uint2 g, uint s) {\n"
"  uint h = g.x * 374761393u + g.y * 668265263u + s * 2246822519u;\n"
"  h = (h ^ (h >> 13)) * 1274126177u;\n"
"  h = h ^ (h >> 16);\n"
"  return float(h & 0xFFFFu) / 65535.0;\n"
"}\n"
"float4 nps(float4 p : SV_Position) : SV_Target {\n"
"  float2 q = p.xy - po.xy;\n"
"  float4 c = pt.Load(int3(q + pl.xy, 0));\n"
"  [branch] if (pa.x != 0.0) {\n"
"    float2 e = q - 0.5 * po.zw;\n"
"    float hd = 0.5 * length(po.zw);\n"
"    float2 s = e * (length(e) / (hd * hd)) * pa.x;\n"
"    c.r = film_at(q + s).r;\n"
"    c.b = film_at(q - s).b;\n"
"  }\n"
"  [branch] if (pa.y != 0.0) {\n"
"    uint2 g = uint2(q / pa.z);\n"
"    uint s = uint(pa.w) * 2u;\n"
"    float n = film_hash(g, s) + film_hash(g, s + 1u) - 1.0;\n"
"    float l = dot(saturate(c.rgb), float3(0.2126, 0.7152, 0.0722));\n"
"    c.rgb = saturate(c.rgb + n * pa.y * (0.33 + 2.68 * l * (1.0 - l)));\n"
"  }\n"
"  return c;\n"
"}\n";

/* fps, the anti-aliasing stage: NVIDIA FXAA 3.11 (third_party/fxaa/
 * Fxaa3_11.h, unchanged; its text is built into the library by
 * cmake/embed_text.cmake), the PC quality shader at preset 39 (the
 * highest), luma from green (the game's colours have none in alpha), and
 * the header's own default strengths: subpixel 0.75, edge threshold 0.166,
 * minimum 0.0833. Compiled after s_hlsl (constants and texture) and the
 * defines below. pk.xy: one over the texture's size. Alpha is the
 * source's, not FXAA's luma.
 *
 *   NVIDIA FXAA 3.11 by Timothy Lottes, (c) 2010, 2011 NVIDIA
 *   Corporation; its notice is in the header (see NOTICE). */
static const char s_fxaa_pre[] =
"#define FXAA_PC 1\n"
"#define FXAA_HLSL_5 1\n"
"#define FXAA_QUALITY__PRESET 39\n"
"#define FXAA_GREEN_AS_LUMA 1\n";
static const char s_fxaa_main[] =
"float4 fps(float4 p : SV_Position) : SV_Target {\n"
"  float2 q = p.xy - po.xy + pl.xy;\n"
"  FxaaTex t;\n"
"  t.smpl = psm;\n"
"  t.tex = pt;\n"
"  float4 c = FxaaPixelShader(q * pk.xy, 0.0, t, t, t, pk.xy, 0.0, 0.0,\n"
"                             0.0, 0.75, 0.166, 0.0833, 0.0, 0.0, 0.0,\n"
"                             0.0);\n"
"  return float4(c.rgb, pt.Load(int3(q, 0)).a);\n"
"}\n";
extern const unsigned char postfx_text_fxaa[];
extern const unsigned postfx_text_fxaa_len;

/* The anti-aliasing stage's other choice: SMAA 1x (third_party/smaa/
 * SMAA.hlsl, unchanged, built in like FXAA), preset HIGH, luma edges, no
 * predication, three draws over the source's size, each with its own
 * vertex shader for SMAA's offsets:
 *
 *   se   edges of the source (t0, UNORM: gamma, as SMAA wants) into
 *        s_edges (R8G8, cleared first: the shader discards non-edges)
 *   sb   blend weights from the edges (t0), areaTex (t1) and searchTex
 *        (t2), SMAA's two lookup images, into s_blend (RGBA8, cleared)
 *   sn   blending: the weights (t0) and the source (t3), its sRGB view so
 *        that the mixing is in linear light (pc.y nonzero; encoded back to
 *        sRGB on output), else its UNORM view (gamma space)
 *
 * pk: SMAA_RT_METRICS (1/w, 1/h, w, h). SMAA's porting macros are ours
 * (SMAA_CUSTOM_SL): sampler s0 bilinear, s1 point, both clamped.
 *
 *   SMAA (c) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando
 *   Navarro, Diego Gutierrez. MIT licence; the full text is in
 *   third_party/smaa/LICENSE.txt (see NOTICE). */
static const char s_smaa_pre[] =
"SamplerState ppt : register(s1);\n"
"Texture2D sarea : register(t1); Texture2D ssearch : register(t2);\n"
"Texture2D scol : register(t3);\n"
"#define SMAA_RT_METRICS pk\n"
"#define SMAA_PRESET_HIGH 1\n"
"#define SMAA_CUSTOM_SL 1\n"
"#define SMAATexture2D(tex) Texture2D tex\n"
"#define SMAATexturePass2D(tex) tex\n"
"#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(psm, coord, 0)\n"
"#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(ppt, coord, 0)\n"
"#define SMAASampleLevelZeroOffset(tex, coord, offset)"
" tex.SampleLevel(psm, coord, 0, offset)\n"
"#define SMAASample(tex, coord) tex.Sample(psm, coord)\n"
"#define SMAASamplePoint(tex, coord) tex.Sample(ppt, coord)\n"
"#define SMAASampleOffset(tex, coord, offset) tex.Sample(psm, coord, offset)\n"
"#define SMAA_FLATTEN [flatten]\n"
"#define SMAA_BRANCH [branch]\n"
"#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex\n"
"#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)\n"
"#define SMAAGather(tex, coord) tex.Gather(psm, coord, 0)\n";
static const char s_smaa_main[] =
"float4 sfull(uint id, out float2 tc) {\n"
"  float2 p = float2((id << 1) & 2, id & 2);\n"
"  tc = p;\n"
"  return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
"}\n"
"void sevs(uint id : SV_VertexID, out float4 pos : SV_Position,\n"
"          out float2 tc : TEXCOORD0, out float4 off[3] : TEXCOORD1) {\n"
"  pos = sfull(id, tc);\n"
"  SMAAEdgeDetectionVS(tc, off);\n"
"}\n"
"float4 seps(float4 pos : SV_Position, float2 tc : TEXCOORD0,\n"
"            float4 off[3] : TEXCOORD1) : SV_Target {\n"
"  return float4(SMAALumaEdgeDetectionPS(tc, off, pt), 0.0, 0.0);\n"
"}\n"
"void sbvs(uint id : SV_VertexID, out float4 pos : SV_Position,\n"
"          out float2 tc : TEXCOORD0, out float2 pix : TEXCOORD1,\n"
"          out float4 off[3] : TEXCOORD2) {\n"
"  pos = sfull(id, tc);\n"
"  SMAABlendingWeightCalculationVS(tc, pix, off);\n"
"}\n"
"float4 sbps(float4 pos : SV_Position, float2 tc : TEXCOORD0,\n"
"            float2 pix : TEXCOORD1, float4 off[3] : TEXCOORD2)\n"
"            : SV_Target {\n"
"  return SMAABlendingWeightCalculationPS(tc, pix, off, pt, sarea, ssearch,\n"
"                                         0.0);\n"
"}\n"
"void snvs(uint id : SV_VertexID, out float4 pos : SV_Position,\n"
"          out float2 tc : TEXCOORD0, out float4 off : TEXCOORD1) {\n"
"  pos = sfull(id, tc);\n"
"  SMAANeighborhoodBlendingVS(tc, off);\n"
"}\n"
"float4 snps(float4 pos : SV_Position, float2 tc : TEXCOORD0,\n"
"            float4 off : TEXCOORD1) : SV_Target {\n"
"  float4 c = SMAANeighborhoodBlendingPS(tc, off, scol, pt);\n"
"  float3 v = saturate(c.rgb);\n"
"  [branch] if (pc.y != 0.0)\n"
"    v = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;\n"
"  return float4(v, SMAASampleLevelZeroPoint(scol, tc).a);\n"
"}\n";
extern const unsigned char postfx_text_smaa[];
extern const unsigned postfx_text_smaa_len;

/* The upscaler's other choice: AMD FidelityFX FSR 1.0 (third_party/fsr1/
 * ffx_a.h and ffx_fsr1.h, unchanged, built in like FXAA), its 32-bit float
 * shaders, two draws, each target pixel for pixel:
 *
 *   eps   EASU, the scale stage: the source (t0, its whole texture, gamma-
 *         encoded as EASU wants) stretched to the target size; pk, pl,
 *         pa, pc: FsrEasuCon's con0..con3, as float bits
 *   rps   RCAS, the sharpen stage behind EASU: pc.x FsrRcasCon's con[0]
 *         (as float bits); taps clamped to the rectangle pl; alpha passed
 *         through
 *
 *   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
 *   MIT licence; the full text is in third_party/fsr1/license.txt and
 *   LICENSES/FidelityFX-FSR.txt (see NOTICE). */
static const char s_fsr_pre[] =
"#define A_GPU 1\n"
"#define A_HLSL 1\n"
"#define FSR_EASU_F 1\n"
"#define FSR_RCAS_F 1\n"
"#define FSR_RCAS_PASSTHROUGH_ALPHA 1\n";
static const char s_fsr_mid[] =
"AF4 FsrEasuRF(AF2 p) { return pt.GatherRed(psm, p); }\n"
"AF4 FsrEasuGF(AF2 p) { return pt.GatherGreen(psm, p); }\n"
"AF4 FsrEasuBF(AF2 p) { return pt.GatherBlue(psm, p); }\n"
"AF4 FsrRcasLoadF(ASU2 p) {\n"
"  return pt.Load(int3(clamp(p, int2(pl.xy), int2(pl.zw) - 1), 0));\n"
"}\n"
"void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}\n";
static const char s_fsr_main[] =
"float4 eps(float4 p : SV_Position) : SV_Target {\n"
"  AF3 c;\n"
"  FsrEasuF(c, AU2(p.xy - po.xy), asuint(pk), asuint(pl), asuint(pa),\n"
"           asuint(pc));\n"
"  return float4(c, 1.0);\n"
"}\n"
"float4 rps(float4 p : SV_Position) : SV_Target {\n"
"  float4 c;\n"
"  FsrRcasF(c.r, c.g, c.b, c.a, AU2(p.xy - po.xy + pl.xy), asuint(pc));\n"
"  return c;\n"
"}\n";
extern const unsigned char postfx_text_ffx_a[];
extern const unsigned postfx_text_ffx_a_len;
extern const unsigned char postfx_text_ffx_fsr1[];
extern const unsigned postfx_text_ffx_fsr1_len;

static ID3D11Device          *s_dev;      /* the objects below are its */
static ID3D11VertexShader    *s_vs;
static ID3D11PixelShader     *s_ps;       /* picture */
static ID3D11PixelShader     *s_cas;      /* sharpen */
static ID3D11PixelShader     *s_shrink;   /* scale, bigger to smaller */
static ID3D11PixelShader     *s_crtps;    /* crt */
static ID3D11PixelShader     *s_blur;     /* crt's glow */
static ID3D11PixelShader     *s_film;     /* film, made on first use */
static int                    s_film_broken; /* not made, said once */
static ID3D11PixelShader     *s_easu;     /* scale (FSR), made on first use */
static ID3D11PixelShader     *s_rcas;     /* sharpen behind EASU, with it */
static int                    s_fsr_broken;  /* not made, said once */
static ID3D11PixelShader     *s_fxaa;     /* aa (FXAA), made on first use */
static ID3D11VertexShader    *s_svs[3];   /* aa (SMAA): edges, weights, */
static ID3D11PixelShader     *s_sps[3];   /* blending; made on first use */
static ID3D11Buffer          *s_cb;
static ID3D11SamplerState    *s_samp;     /* bilinear, s0 */
static ID3D11SamplerState    *s_point;    /* point, s1 (SMAA) */
static ID3D11RasterizerState *s_rs;
static int                    s_broken;   /* could not be made: copy */
static int                    s_aa_broken[AA_MODES];  /* none, said once */

/* SMAA's lookup images (third_party/smaa/AreaTex.h, SearchTex.h). */
#include "smaa/AreaTex.h"
#include "smaa/SearchTex.h"
static ID3D11ShaderResourceView *s_area, *s_search;

/* A texture the chain draws into or copies to: made at a size, again when
 * that changes. */
typedef struct {
    ID3D11Texture2D          *tex;
    ID3D11RenderTargetView   *rtv;      /* NULL for s_in */
    ID3D11ShaderResourceView *srv;
    ID3D11ShaderResourceView *srv2;     /* s_in for SMAA: the sRGB view */
    UINT                      w, h;
    DXGI_FORMAT               fmt;
} Surf;

static Surf s_mid[5];   /* stage i's output, when not the last */
static Surf s_in;       /* the source rectangle alone, for anti-aliasing */
static Surf s_edges;    /* SMAA's edges and blend weights */
static Surf s_blend;
static Surf s_glow[2];  /* CRT's glow: shrunk, blurred across, down */

static ID3DBlob *compile(const char *src, size_t len, const char *entry,
                         const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, len, "postfx_d3d11", NULL, NULL, entry,
                            target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
                            &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] postfx: shader %s failed: %s%c", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?",
                10);
        if (code) ID3D10Blob_Release(code);
        code = NULL;
    }
    if (err)
        ID3D10Blob_Release(err);
    return code;
}

static HRESULT make_ps_from(ID3D11Device *dev, const char *src, size_t len,
                            const char *entry, const char *target,
                            ID3D11PixelShader **ps)
{
    ID3DBlob *code = compile(src, len, entry, target);
    HRESULT hr;

    if (!code)
        return E_FAIL;
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
            ID3D10Blob_GetBufferSize(code), NULL, ps);
    ID3D10Blob_Release(code);
    return hr;
}

static HRESULT make_ps(ID3D11Device *dev, const char *entry,
                       ID3D11PixelShader **ps)
{
    return make_ps_from(dev, s_hlsl, sizeof s_hlsl - 1, entry, "ps_4_0", ps);
}

/* s_hlsl, then the n parts (part[i], size[i] bytes) in order: one shader
 * source around vendored text, *len bytes, for free(). NULL when out of
 * memory. */
static char *join_source(const void *const *part, const size_t *size, int n,
                         size_t *len)
{
    size_t total = sizeof s_hlsl - 1, at;
    char *src;
    int i;

    for (i = 0; i < n; i++)
        total += size[i];
    src = (char *)malloc(total);
    if (src) {
        memcpy(src, s_hlsl, sizeof s_hlsl - 1);
        at = sizeof s_hlsl - 1;
        for (i = 0; i < n; i++) {
            memcpy(src + at, part[i], size[i]);
            at += size[i];
        }
    }
    *len = total;
    return src;
}

/* s_hlsl, then pre, the vendored text and main: one anti-aliasing
 * shader source (join_source). */
static char *aa_source(const char *pre, size_t n2, const unsigned char *text,
                       size_t n3, const char *main, size_t n4, size_t *len)
{
    const void *part[3];
    size_t size[3];

    part[0] = pre;
    size[0] = n2;
    part[1] = text;
    size[1] = n3;
    part[2] = main;
    size[2] = n4;
    return join_source(part, size, 3, len);
}

/* FSR's EASU and RCAS shaders, the first time the FSR upscaler is used
 * (they take a moment to compile). 0 (said once) when they cannot be made:
 * the stretch is then bilinear. */
static int fsr_setup(ID3D11Device *dev)
{
    const void *part[5];
    size_t size[5], len;
    char *src;
    DWORD t0;
    HRESULT hr;

    if (s_rcas)
        return 1;
    if (s_fsr_broken)
        return 0;
    t0 = GetTickCount();
    part[0] = s_fsr_pre;
    size[0] = sizeof s_fsr_pre - 1;
    part[1] = postfx_text_ffx_a;
    size[1] = postfx_text_ffx_a_len;
    part[2] = s_fsr_mid;
    size[2] = sizeof s_fsr_mid - 1;
    part[3] = postfx_text_ffx_fsr1;
    size[3] = postfx_text_ffx_fsr1_len;
    part[4] = s_fsr_main;
    size[4] = sizeof s_fsr_main - 1;
    src = join_source(part, size, 5, &len);
    hr = src ? make_ps_from(dev, src, len, "eps", "ps_5_0", &s_easu)
             : E_OUTOFMEMORY;
    if (SUCCEEDED(hr))
        hr = make_ps_from(dev, src, len, "rps", "ps_5_0", &s_rcas);
    free(src);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] postfx: FSR 1 could not be made (hr 0x%08lX);"
                " the upscaler is bilinear%c", (unsigned long)hr, 10);
        if (s_easu) {
            ID3D11PixelShader_Release(s_easu);
            s_easu = NULL;
        }
        s_fsr_broken = 1;
        return 0;
    }
    fprintf(stderr, "[GPU] postfx: fsr ready (%lu ms)%c",
            (unsigned long)(GetTickCount() - t0), 10);
    return 1;
}

/* The film stage's shader, the first time grain or fringing is on. 0 (said
 * once) when it cannot be made: the stage is then left out. */
static int film_setup(ID3D11Device *dev)
{
    if (s_film)
        return 1;
    if (s_film_broken)
        return 0;
    if (FAILED(make_ps_from(dev, s_film_hlsl, sizeof s_film_hlsl - 1, "nps",
                            "ps_4_0", &s_film))) {
        fprintf(stderr, "[GPU] postfx: the film shader could not be made; no"
                " grain or colour fringing%c", 10);
        s_film_broken = 1;
        return 0;
    }
    return 1;
}

/* The FXAA shader, the first time it is chosen (it takes a moment to
 * compile). */
static HRESULT fxaa_make(ID3D11Device *dev)
{
    size_t len;
    char *src = aa_source(s_fxaa_pre, sizeof s_fxaa_pre - 1,
                          postfx_text_fxaa, postfx_text_fxaa_len,
                          s_fxaa_main, sizeof s_fxaa_main - 1, &len);
    HRESULT hr;

    if (!src)
        return E_OUTOFMEMORY;
    hr = make_ps_from(dev, src, len, "fps", "ps_5_0", &s_fxaa);
    free(src);
    return hr;
}

/* An immutable texture from one of SMAA's lookup images. */
static HRESULT lut_make(ID3D11Device *dev, const unsigned char *bytes,
                        UINT w, UINT h, UINT pitch, DXGI_FORMAT fmt,
                        ID3D11ShaderResourceView **srv)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *tex = NULL;
    HRESULT hr;

    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = bytes;
    sd.SysMemPitch = pitch;
    sd.SysMemSlicePitch = 0;
    hr = ID3D11Device_CreateTexture2D(dev, &td, &sd, &tex);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex,
                                                   NULL, srv);
    if (tex)
        ID3D11Texture2D_Release(tex);
    return hr;
}

/* SMAA's three shader pairs, its point sampler and lookup images, the
 * first time it is chosen. */
static HRESULT smaa_make(ID3D11Device *dev)
{
    static const char *const vs[3] = { "sevs", "sbvs", "snvs" };
    static const char *const ps[3] = { "seps", "sbps", "snps" };
    D3D11_SAMPLER_DESC sd;
    size_t len;
    char *src = aa_source(s_smaa_pre, sizeof s_smaa_pre - 1,
                          postfx_text_smaa, postfx_text_smaa_len,
                          s_smaa_main, sizeof s_smaa_main - 1, &len);
    HRESULT hr = src ? S_OK : E_OUTOFMEMORY;
    int i;

    for (i = 0; i < 3 && SUCCEEDED(hr); i++) {
        ID3DBlob *code = compile(src, len, vs[i], "vs_5_0");
        hr = code ? S_OK : E_FAIL;
        if (code) {
            hr = ID3D11Device_CreateVertexShader(dev,
                    ID3D10Blob_GetBufferPointer(code),
                    ID3D10Blob_GetBufferSize(code), NULL, &s_svs[i]);
            ID3D10Blob_Release(code);
        }
        if (SUCCEEDED(hr))
            hr = make_ps_from(dev, src, len, ps[i], "ps_5_0", &s_sps[i]);
    }
    free(src);
    if (SUCCEEDED(hr)) {
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = ID3D11Device_CreateSamplerState(dev, &sd, &s_point);
    }
    if (SUCCEEDED(hr))
        hr = lut_make(dev, areaTexBytes, AREATEX_WIDTH, AREATEX_HEIGHT,
                      AREATEX_PITCH, DXGI_FORMAT_R8G8_UNORM, &s_area);
    if (SUCCEEDED(hr))
        hr = lut_make(dev, searchTexBytes, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                      SEARCHTEX_PITCH, DXGI_FORMAT_R8_UNORM, &s_search);
    return hr;
}

/* The chosen anti-aliasing's objects, the first time it is on (they take
 * a moment to compile). 0 (said once) when they cannot be made: that
 * anti-aliasing is then skipped. */
static int aa_setup(ID3D11Device *dev, int aa)
{
    DWORD t0;
    HRESULT hr;

    /* s_search is the last of SMAA's objects made. */
    if (aa == AA_FXAA ? s_fxaa != NULL : s_search != NULL)
        return 1;
    if (s_aa_broken[aa])
        return 0;
    t0 = GetTickCount();
    hr = aa == AA_FXAA ? fxaa_make(dev) : smaa_make(dev);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] postfx: %s could not be made (hr 0x%08lX);"
                " anti-aliasing skipped%c", s_aa_name[aa], (unsigned long)hr,
                10);
        s_aa_broken[aa] = 1;
        return 0;
    }
    fprintf(stderr, "[GPU] postfx: %s ready (%lu ms)%c", s_aa_name[aa],
            (unsigned long)(GetTickCount() - t0), 10);
    return 1;
}

/* The pipeline objects, made on first use. 0 (said once) when they cannot
 * be: the frame is then copied unfiltered. */
static int setup(ID3D11Device *dev)
{
    ID3DBlob *vs;
    D3D11_BUFFER_DESC bd;
    D3D11_SAMPLER_DESC sd;
    D3D11_RASTERIZER_DESC rd;
    HRESULT hr;

    if (s_dev == dev && s_rs)
        return 1;
    if (s_broken)
        return 0;
    s_dev = dev;
    vs = compile(s_hlsl, sizeof s_hlsl - 1, "pvs", "vs_4_0");
    hr = vs ? S_OK : E_FAIL;
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateVertexShader(dev,
                ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs),
                NULL, &s_vs);
    if (vs) ID3D10Blob_Release(vs);
    if (SUCCEEDED(hr))
        hr = make_ps(dev, "pps", &s_ps);
    if (SUCCEEDED(hr))
        hr = make_ps(dev, "cps", &s_cas);
    if (SUCCEEDED(hr))
        hr = make_ps(dev, "zps", &s_shrink);
    if (SUCCEEDED(hr))
        hr = make_ps(dev, "tps", &s_crtps);
    if (SUCCEEDED(hr))
        hr = make_ps(dev, "gps", &s_blur);
    if (SUCCEEDED(hr)) {
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 80;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_cb);
    }
    if (SUCCEEDED(hr)) {
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = ID3D11Device_CreateSamplerState(dev, &sd, &s_samp);
    }
    if (SUCCEEDED(hr)) {
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        hr = ID3D11Device_CreateRasterizerState(dev, &rd, &s_rs);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[GPU] postfx: setup failed (hr 0x%08lX); frames are"
                " shown unfiltered%c", (unsigned long)hr, 10);
        s_broken = 1;
        return 0;
    }
    fprintf(stderr, "[GPU] postfx: filter chain ready%c", 10);
    return 1;
}

static void surf_free(Surf *s)
{
    if (s->srv2) ID3D11ShaderResourceView_Release(s->srv2);
    if (s->srv) ID3D11ShaderResourceView_Release(s->srv);
    if (s->rtv) ID3D11RenderTargetView_Release(s->rtv);
    if (s->tex) ID3D11Texture2D_Release(s->tex);
    memset(s, 0, sizeof *s);
}

/* A view of s's texture in format view. */
static HRESULT surf_view(ID3D11Device *dev, Surf *s, DXGI_FORMAT view,
                         ID3D11ShaderResourceView **srv)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;

    memset(&vd, 0, sizeof vd);
    vd.Format = view;
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
    return ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)s->tex,
                                                 &vd, srv);
}

/* s at w x h in format fmt, a render target too when rt. A typeless fmt
 * (only B8G8R8A8_TYPELESS here, for SMAA's s_in) gets its UNORM view as
 * srv and its sRGB one as srv2. 0 (said once) when it cannot be made. */
static int surf_fit(ID3D11Device *dev, Surf *s, UINT w, UINT h,
                    DXGI_FORMAT fmt, int rt)
{
    D3D11_TEXTURE2D_DESC td;
    HRESULT hr;
    int typeless = fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS;

    if (s->tex && s->w == w && s->h == h && s->fmt == fmt)
        return 1;
    surf_free(s);
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE
                 | (rt ? D3D11_BIND_RENDER_TARGET : 0);
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &s->tex);
    if (SUCCEEDED(hr) && rt)
        hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)s->tex,
                                                 NULL, &s->rtv);
    if (SUCCEEDED(hr) && typeless) {
        hr = surf_view(dev, s, DXGI_FORMAT_B8G8R8A8_UNORM, &s->srv);
        if (SUCCEEDED(hr))
            hr = surf_view(dev, s, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, &s->srv2);
    } else if (SUCCEEDED(hr)) {
        hr = ID3D11Device_CreateShaderResourceView(dev,
                (ID3D11Resource *)s->tex, NULL, &s->srv);
    }
    if (FAILED(hr)) {
        static int said;
        if (!said++)
            fprintf(stderr, "[GPU] postfx: no %ux%u texture (format %d, hr"
                    " 0x%08lX) for the chain; stages skipped%c", w, h,
                    (int)fmt, (unsigned long)hr, 10);
        surf_free(s);
        return 0;
    }
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    return 1;
}

/* One draw: shaders vs (NULL = the plain full-screen triangle) and ps
 * over the rectangle dx0,dy0 dw x dh of dst, reading srv[0..nsrv-1] from
 * t0 on, with constants k (see s_hlsl). Sets every piece of pipeline
 * state it uses and leaves no target or view bound. */
static int run_draw(ID3D11DeviceContext *ctx, ID3D11VertexShader *vs,
                    ID3D11PixelShader *ps,
                    ID3D11ShaderResourceView *const *srv, UINT nsrv,
                    ID3D11RenderTargetView *dst, float dx0, float dy0,
                    float dw, float dh, const float *k)
{
    static ID3D11ShaderResourceView *const none[5] = { NULL, NULL, NULL,
                                                       NULL, NULL };
    ID3D11SamplerState *samp[2];
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_VIEWPORT vp;
    D3D11_RECT sc;

    samp[0] = s_samp;
    samp[1] = s_point;

    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)s_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return 0;
    memcpy(m.pData, k, 20 * sizeof *k);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)s_cb, 0);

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
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &dst, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs ? vs : s_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_GSSetShader(ctx, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, nsrv, srv);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, s_point ? 2 : 1, samp);
    ID3D11DeviceContext_RSSetState(ctx, s_rs);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, nsrv, none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    return 1;
}

/* One draw of the plain triangle, reading srv alone. */
static int run_pass(ID3D11DeviceContext *ctx, ID3D11PixelShader *ps,
                    ID3D11ShaderResourceView *srv, ID3D11RenderTargetView *dst,
                    float dx0, float dy0, float dw, float dh, const float *k)
{
    return run_draw(ctx, NULL, ps, &srv, 1, dst, dx0, dy0, dw, dh, k);
}

/* SMAA's three draws: in (s_in, its UNORM view; srgb its sRGB one or
 * NULL) at w x h, into dst's rectangle dx0,dy0 of that size. */
static int smaa_run(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                    ID3D11ShaderResourceView *in,
                    ID3D11ShaderResourceView *srgb, UINT w, UINT h,
                    ID3D11RenderTargetView *dst, float dx0, float dy0)
{
    static const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D11ShaderResourceView *srv[4];
    float k[20];

    if (!surf_fit(dev, &s_edges, w, h, DXGI_FORMAT_R8G8_UNORM, 1)
        || !surf_fit(dev, &s_blend, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1))
        return 0;
    memset(k, 0, sizeof k);
    k[0] = 1.0f / (float)w;
    k[1] = 1.0f / (float)h;
    k[2] = (float)w;
    k[3] = (float)h;
    k[17] = srgb ? 1.0f : 0.0f;
    ID3D11DeviceContext_ClearRenderTargetView(ctx, s_edges.rtv, zero);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, s_blend.rtv, zero);
    srv[0] = in;
    if (!run_draw(ctx, s_svs[0], s_sps[0], srv, 1, s_edges.rtv, 0.0f, 0.0f,
                  (float)w, (float)h, k))
        return 0;
    srv[0] = s_edges.srv;
    srv[1] = s_area;
    srv[2] = s_search;
    if (!run_draw(ctx, s_svs[1], s_sps[1], srv, 3, s_blend.rtv, 0.0f, 0.0f,
                  (float)w, (float)h, k))
        return 0;
    srv[0] = s_blend.srv;
    srv[1] = NULL;
    srv[2] = NULL;
    srv[3] = srgb ? srgb : in;
    return run_draw(ctx, s_svs[2], s_sps[2], srv, 4, dst, dx0, dy0,
                    (float)w, (float)h, k);
}

#define CRT_LINES  480.0f   /* the title's own lines: the scanlines' count */
#define GLOW_LINES 240u     /* the glow's height before its blur */

/* CRT's glow: the input rectangle (k[8..11], as for the stage) shrunk by
 * area to GLOW_LINES, keeping its shape, then blurred across and down,
 * into s_glow[0]. Its view; NULL (no glow) when it could not be made. */
static ID3D11ShaderResourceView *glow_make(ID3D11Device *dev,
                                           ID3D11DeviceContext *ctx,
                                           ID3D11ShaderResourceView *in,
                                           const float *k, float cw, float ch)
{
    float g[20];
    UINT gh = ch < (float)GLOW_LINES ? (UINT)ch : GLOW_LINES;
    UINT gw = (UINT)(cw * (float)gh / ch + 0.5f);

    if (gh < 1 || gw < 1
        || !surf_fit(dev, &s_glow[0], gw, gh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1)
        || !surf_fit(dev, &s_glow[1], gw, gh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1))
        return NULL;
    memset(g, 0, sizeof g);
    g[0] = cw / (float)gw;
    g[1] = ch / (float)gh;
    memcpy(g + 8, k + 8, 4 * sizeof *g);
    if (!run_pass(ctx, s_shrink, in, s_glow[0].rtv, 0.0f, 0.0f, (float)gw,
                  (float)gh, g))
        return NULL;
    memset(g, 0, sizeof g);
    g[2] = 1.0f;
    g[10] = (float)gw;
    g[11] = (float)gh;
    if (!run_pass(ctx, s_blur, s_glow[0].srv, s_glow[1].rtv, 0.0f, 0.0f,
                  (float)gw, (float)gh, g))
        return NULL;
    g[2] = 0.0f;
    g[3] = 1.0f;
    if (!run_pass(ctx, s_blur, s_glow[1].srv, s_glow[0].rtv, 0.0f, 0.0f,
                  (float)gw, (float)gh, g))
        return NULL;
    return s_glow[0].srv;
}

enum { ST_AA, ST_SCALE, ST_SHARPEN, ST_PICTURE, ST_CRT, ST_FILM, ST_COUNT };
enum { SC_NONE, SC_SHRINK, SC_BILINEAR, SC_FSR };

/* pps's stretch (po.z zero) of the rectangle ix0,iy0 cw x ch of a tw x th
 * texture over vw x vh target pixels, into k (see s_hlsl). */
static void stretch_k(float *k, float ix0, float iy0, float cw, float ch,
                      float tw, float th, float vw, float vh)
{
    k[0] = cw / (vw * tw);
    k[1] = ch / (vh * th);
    k[2] = ix0 / tw;
    k[3] = iy0 / th;
    k[6] = 0.0f;
    k[10] = k[11] = 0.0f;               /* pl.zw: no look (the picture stage sets its own) */
    k[16] = (ix0 + 0.5f) / tw;
    k[17] = (iy0 + 0.5f) / th;
    k[18] = (ix0 + cw - 0.5f) / tw;
    k[19] = (iy0 + ch - 0.5f) / th;
}

static int s_skip_aa;       /* postfx_skip_aa; the executor's own */

void postfx_skip_aa(int on)
{
    s_skip_aa = on;
}

void postfx_trim(void)
{
    int i;

    for (i = 0; i < (int)(sizeof s_mid / sizeof s_mid[0]); i++)
        surf_free(&s_mid[i]);
    surf_free(&s_in);
    surf_free(&s_edges);
    surf_free(&s_blend);
    surf_free(&s_glow[0]);
    surf_free(&s_glow[1]);
}

int postfx_draw(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                ID3D11Texture2D *src, float sx0, float sy0, float sw,
                float sh, ID3D11RenderTargetView *dst, float dx0, float dy0,
                float dw, float dh)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11ShaderResourceView *srv = NULL, *in;
    float k[20], sharpen, crt_s;
    float tw, th, ix0, iy0, cw, ch;
    UINT mw = (UINT)(sw + 0.5f), mh = (UINT)(sh + 0.5f);
    UINT ow = (UINT)(dw + 0.5f), oh = (UINT)(dh + 0.5f);
    int aa, crt, scale = SC_NONE, whole, pic, film, n = 0, i, ok = 1;
    int stage[ST_COUNT];

    /* The values, read here too: a frame of another size comes here
     * without postfx_active having been asked, and unread values are 0
     * (contrast 0 is a flat grey). */
    params();
    sharpen = fval(&s_sharpen);
    aa = s_skip_aa ? AA_OFF : (int)s_aa;
    crt = crt_mode();
    crt_s = fval(&s_crt_strength) / 100.0f;
    if (!src || !dst || dw < 1.0f || dh < 1.0f || sw <= 0.0f || sh <= 0.0f
        || !setup(dev))
        return 0;
    film = film_on() && film_setup(dev);
    if (s_fsr_prepare && s_upscale == UP_FSR) {
        InterlockedExchange(&s_fsr_prepare, 0);
        fsr_setup(dev);
    }
    ID3D11Texture2D_GetDesc(src, &td);
    if (FAILED(ID3D11Device_CreateShaderResourceView(dev,
            (ID3D11Resource *)src, NULL, &srv)))
        return 0;
    in = srv;
    tw = (float)td.Width;
    th = (float)td.Height;
    ix0 = sx0;
    iy0 = sy0;
    whole = sx0 == 0.0f && sy0 == 0.0f && mw == td.Width && mh == td.Height;

    if (aa != AA_OFF && !aa_setup(dev, aa))
        aa = AA_OFF;
    if (mw != ow || mh != oh) {
        if (mw >= ow && mh >= oh)
            scale = SC_SHRINK;
        else if (s_upscale == UP_FSR && fsr_setup(dev))
            scale = SC_FSR;
        else
            scale = SC_BILINEAR;
    }
    if ((aa != AA_OFF && (aa == AA_SMAA || !whole))
        || (aa == AA_OFF && scale == SC_FSR && !whole)) {
        /* The rectangle alone, so that sampling around its edge clamps
         * there instead of reading what lies next to it; for SMAA with
         * an sRGB view too (srv2) when the source is 8-bit BGRA. */
        DXGI_FORMAT f = td.Format;
        if (aa == AA_SMAA && f == DXGI_FORMAT_B8G8R8A8_UNORM)
            f = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        if (surf_fit(dev, &s_in, mw, mh, f, 0)) {
            D3D11_BOX box;
            box.left = (UINT)sx0;
            box.top = (UINT)sy0;
            box.front = 0;
            box.right = box.left + mw;
            box.bottom = box.top + mh;
            box.back = 1;
            ID3D11DeviceContext_CopySubresourceRegion(ctx,
                    (ID3D11Resource *)s_in.tex, 0, 0, 0, 0,
                    (ID3D11Resource *)src, 0, &box);
            in = s_in.srv;
            tw = (float)mw;
            th = (float)mh;
            ix0 = iy0 = 0.0f;
        } else {
            aa = AA_OFF;
            if (scale == SC_FSR)
                scale = SC_BILINEAR;
        }
    }

    /* The stages that are on; every one but the last draws into s_mid. A
     * bilinear stretch with nothing between it and the picture stage is
     * the picture stage's own. The crt stage reads its input at the
     * target's size: the stage before it, or the frame when it is that
     * size already; the film stage likewise. */
    pic = picture_on();
    if (aa != AA_OFF)
        stage[n++] = ST_AA;
    if (scale == SC_BILINEAR && sharpen == 0.0f)
        pic = 1;
    else if (scale != SC_NONE)
        stage[n++] = ST_SCALE;
    if (sharpen != 0.0f)
        stage[n++] = ST_SHARPEN;
    if (pic || (n == 0 && crt == CRT_OFF && !film))
        stage[n++] = ST_PICTURE;
    if (crt != CRT_OFF)
        stage[n++] = ST_CRT;
    if (film)
        stage[n++] = ST_FILM;
    for (i = 0; i < n - 1; i++) {
        /* Before the scale stage the source's size, from it on the
         * target's. */
        int before = stage[i] == ST_AA;
        if (!surf_fit(dev, &s_mid[i], before ? mw : ow, before ? mh : oh,
                      DXGI_FORMAT_R16G16B16A16_FLOAT, 1))
            break;
    }
    if (i < n - 1) {
        /* Only the picture stage, from the source itself. */
        n = 0;
        stage[n++] = ST_PICTURE;
        in = srv;
        tw = (float)td.Width;
        th = (float)td.Height;
        ix0 = sx0;
        iy0 = sy0;
    }

    cw = (float)mw;                     /* the input rectangle's size */
    ch = (float)mh;
    for (i = 0; ok && i < n; i++) {
        int last = i == n - 1;
        Surf *o = last ? NULL : &s_mid[i];
        ID3D11RenderTargetView *rtv = last ? dst : o->rtv;
        float ox = last ? dx0 : 0.0f, oy = last ? dy0 : 0.0f;
        float vw = last ? dw : (float)o->w, vh = last ? dh : (float)o->h;

        memset(k, 0, sizeof k);
        k[4] = ox;
        k[5] = oy;
        k[8] = ix0;
        k[9] = iy0;
        k[10] = ix0 + cw;
        k[11] = iy0 + ch;
        switch (stage[i]) {
        case ST_AA:
            if (aa == AA_SMAA) {
                /* Always from s_in (copied above). */
                ok = smaa_run(dev, ctx, in, s_in.srv2, mw, mh, rtv, ox, oy);
                break;
            }
            k[0] = 1.0f / tw;
            k[1] = 1.0f / th;
            ok = run_pass(ctx, s_fxaa, in, rtv, ox, oy, vw, vh, k);
            break;
        case ST_SCALE:
            if (scale == SC_SHRINK) {
                k[0] = cw / vw;
                k[1] = ch / vh;
                ok = run_pass(ctx, s_shrink, in, rtv, ox, oy, vw, vh, k);
            } else if (scale == SC_FSR) {
                /* FsrEasuCon(con0..con3, cw, ch, tw, th, vw, vh); the
                 * input is its whole texture here (s_in or s_mid). */
                k[0] = cw / vw;
                k[1] = ch / vh;
                k[2] = 0.5f * cw / vw - 0.5f;
                k[3] = 0.5f * ch / vh - 0.5f;
                k[8] = 1.0f / tw;
                k[9] = 1.0f / th;
                k[10] = 1.0f / tw;
                k[11] = -1.0f / th;
                k[12] = -1.0f / tw;
                k[13] = 2.0f / th;
                k[14] = 1.0f / tw;
                k[15] = 2.0f / th;
                k[16] = 0.0f;
                k[17] = 4.0f / th;
                ok = run_pass(ctx, s_easu, in, rtv, ox, oy, vw, vh, k);
            } else {
                stretch_k(k, ix0, iy0, cw, ch, tw, th, vw, vh);
                k[12] = k[13] = k[14] = 1.0f;
                ok = run_pass(ctx, s_ps, in, rtv, ox, oy, vw, vh, k);
            }
            break;
        case ST_SHARPEN:
            if (scale == SC_FSR) {
                /* FsrRcasCon's con[0], exp2(-stops): 100 % = 0 stops
                 * (RCAS at its strongest), each 50 % less one stop less
                 * sharp; AMD's default, 0.2 stops, is 90 %. */
                k[16] = exp2f(-2.0f * (1.0f - sharpen / 100.0f));
                ok = run_pass(ctx, s_rcas, in, rtv, ox, oy, vw, vh, k);
                break;
            }
            /* 100 % = CasSetup's sharpness 1 (-1/5); AMD's default,
             * sharpness 0 (-1/8), is 62.5 %. */
            k[16] = -0.2f * sharpen / 100.0f;
            ok = run_pass(ctx, s_cas, in, rtv, ox, oy, vw, vh, k);
            break;
        case ST_CRT: {
            /* The scanlines fade out between 2 and 1 target pixels per
             * line (a 960 to 480 pixel tall picture): at fewer they
             * cannot show, and would only darken. CRT: at 100 % about
             * the curve of Timothy Lottes' CRT shader (1/32 across, 1/24
             * down), glow a fifth of the light added. */
            ID3D11ShaderResourceView *t[5];
            float lines = vh / CRT_LINES - 1.0f;
            t[0] = in;
            t[1] = t[2] = t[3] = t[4] = NULL;
            k[0] = 1.0f / tw;
            k[1] = 1.0f / th;
            k[6] = vw;
            k[7] = vh;
            k[12] = CRT_LINES;
            k[13] = crt_s * (lines < 0.0f ? 0.0f : lines > 1.0f ? 1.0f
                                                                 : lines);
            if (crt == CRT_CRT) {
                k[14] = 0.04f * crt_s;
                t[4] = glow_make(dev, ctx, in, k, cw, ch);
                k[15] = t[4] ? 0.2f * crt_s : 0.0f;
                k[16] = 0.06f * crt_s;
            } else if (crt == CRT_N64) {
                /* The N64 look (the game's to-do 505): the picture in cells of the N64's 240 lines (square, so
                 * 320 across at 4:3, more on a wider picture), each the average of its part of the frame, in
                 * 15-bit colour with a 4 x 4 ordered dither (the N64's 16-bit frame buffer). No scanlines. */
                k[13] = 0.0f;
                k[17] = 240.0f;         /* pc.y */
            }
            ok = run_draw(ctx, NULL, s_crtps, t, 5, rtv, ox, oy, vw, vh, k);
            break;
        }
        case ST_FILM:
            k[0] = 1.0f / tw;
            k[1] = 1.0f / th;
            k[6] = vw;
            k[7] = vh;
            k[12] = 0.004f * vw * fval(&s_fringe) / 100.0f;
            k[13] = 0.25f * fval(&s_grain) / 100.0f;
            k[14] = vh > 1080.0f ? vh / 1080.0f : 1.0f;
            k[15] = (float)s_grain_frame;
            ok = run_pass(ctx, s_film, in, rtv, ox, oy, vw, vh, k);
            break;
        default:
            if (cw == vw && ch == vh)
                k[6] = 1.0f;            /* pixel for pixel */
            else
                stretch_k(k, ix0, iy0, cw, ch, tw, th, vw, vh);
            k[12] = fval(&s_gamma);
            k[13] = fval(&s_contrast);
            k[14] = fval(&s_saturation);
            k[15] = fval(&s_black) / 100.0f;
            k[7] = cvd_const();         /* po.w: the colour-blind filter */
            k[10] = look_on() ? (float)s_look : 0.0f;   /* pl.zw: the look */
            k[11] = fval(&s_look_strength) / 100.0f;
            ok = run_pass(ctx, s_ps, in, rtv, ox, oy, vw, vh, k);
            break;
        }
        if (!last) {
            in = o->srv;
            tw = cw = (float)o->w;
            th = ch = (float)o->h;
            ix0 = iy0 = 0.0f;
        }
    }
    ID3D11ShaderResourceView_Release(srv);
    return ok;
}

/* ---- movie frames ----------------------------------------------------------- */

/* Movie upscaling (nv2a_draw_d3d11.c movie_stage): yps turns the raw 4:2:2
 * words of a movie frame (t0, an R8G8B8A8_UINT texture with one texel per
 * pixel pair: Y0 U Y1 V, or U Y0 V Y1 when pk.y is set; pk.x the pairs a
 * line, pk.w the lines) into colour, BT.601 limited range with the
 * software sampler's numbers (pb_tex_texel case 0x24): an even pixel comes
 * out exactly as there. An odd one takes the mean of its own pair's chroma
 * and the next pair's (the chroma is sited with the even pixel), where the
 * sampler repeats its own pair's: no colour steps two pixels wide. With
 * pk.z set the frame's chroma comes in row pairs (a 4:2:0 source written
 * out as 4:2:2: lines 2j and 2j+1 the same), so each line also takes a
 * quarter of the pair across its nearer edge (the chroma sited between the
 * two lines): no colour steps two lines tall either. */
static const char s_yuv_hlsl[] =
"cbuffer P : register(b0) {\n"
"  float4 pk; float4 po; float4 pl; float4 pa; float4 pc;\n"
"};\n"
"Texture2D<uint4> yt : register(t0);\n"
"float2 ych(int i, int y, bool odd) {\n"
"  uint4 g = yt.Load(int3(i, y, 0));\n"
"  uint4 n = yt.Load(int3(min(i + 1, int(pk.x) - 1), y, 0));\n"
"  if (pk.y != 0.0) { g = g.yxwz; n = n.yxwz; }\n"
"  float2 uv = float2(g.yw) - 128.0;\n"
"  if (odd) uv = 0.5 * (uv + float2(n.yw) - 128.0);\n"
"  return uv;\n"
"}\n"
"float4 yps(float4 p : SV_Position) : SV_Target {\n"
"  int2 q = int2(p.xy - po.xy);\n"
"  int i = q.x >> 1;\n"
"  bool odd = (q.x & 1) != 0;\n"
"  uint4 g = yt.Load(int3(i, q.y, 0));\n"
"  if (pk.y != 0.0) g = g.yxwz;\n"
"  float c = float(odd ? g.z : g.x) - 16.0;\n"
"  float2 uv = ych(i, q.y, odd);\n"
"  [branch] if (pk.z != 0.0) {\n"
"    int ny = clamp((q.y & 1) != 0 ? q.y + 1 : q.y - 1, 0, int(pk.w) - 1);\n"
"    uv = 0.75 * uv + 0.25 * ych(i, ny, odd);\n"
"  }\n"
"  float3 v = floor((298.0 * c + float3(409.0 * uv.y,\n"
"                    -100.0 * uv.x - 208.0 * uv.y, 516.0 * uv.x) + 128.0)\n"
"                   / 256.0);\n"
"  return float4(saturate(v / 255.0), 1.0);\n"
"}\n";

static ID3D11PixelShader *s_yuv;        /* yps, made on first use */
static int                s_yuv_broken; /* not made, said once */
static Surf               s_mv_rgb;     /* a movie frame in colour */
static Surf               s_mv_mid;     /* EASU's output when RCAS follows */

int postfx_movie(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                 ID3D11ShaderResourceView *yuv, unsigned flags, UINT w,
                 UINT h, ID3D11RenderTargetView *dst, UINT ow, UINT oh,
                 float sharpen)
{
    float k[20];
    int rcas;

    if (!yuv || !dst || w < 2 || !h || ow < w || oh < h || s_yuv_broken
        || !setup(dev))
        return 0;
    if (!s_yuv && FAILED(make_ps_from(dev, s_yuv_hlsl, sizeof s_yuv_hlsl - 1,
                                      "yps", "ps_4_0", &s_yuv))) {
        fprintf(stderr, "[GPU] postfx: the movie colour shader could not be"
                " made; movies decoded as before%c", 10);
        s_yuv_broken = 1;
        return 0;
    }
    memset(k, 0, sizeof k);
    k[0] = (float)(w / 2);
    k[1] = (flags & POSTFX_MOVIE_UYVY) ? 1.0f : 0.0f;
    k[2] = (flags & POSTFX_MOVIE_ROW_PAIRS) ? 1.0f : 0.0f;
    k[3] = (float)h;
    if (ow == w && oh == h)             /* the colour alone */
        return run_pass(ctx, s_yuv, yuv, dst, 0.0f, 0.0f, (float)w,
                        (float)h, k);
    if (!fsr_setup(dev)
        || !surf_fit(dev, &s_mv_rgb, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1)
        || !run_pass(ctx, s_yuv, yuv, s_mv_rgb.rtv, 0.0f, 0.0f, (float)w,
                     (float)h, k))
        return 0;
    rcas = sharpen > 0.0f
           && surf_fit(dev, &s_mv_mid, ow, oh, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
    /* FsrEasuCon(con0..con3, w, h, w, h, ow, oh): the input is its whole
     * texture, as in postfx_draw's scale stage. */
    memset(k, 0, sizeof k);
    k[0] = (float)w / (float)ow;
    k[1] = (float)h / (float)oh;
    k[2] = 0.5f * (float)w / (float)ow - 0.5f;
    k[3] = 0.5f * (float)h / (float)oh - 0.5f;
    k[8] = 1.0f / (float)w;
    k[9] = 1.0f / (float)h;
    k[10] = 1.0f / (float)w;
    k[11] = -1.0f / (float)h;
    k[12] = -1.0f / (float)w;
    k[13] = 2.0f / (float)h;
    k[14] = 1.0f / (float)w;
    k[15] = 2.0f / (float)h;
    k[17] = 4.0f / (float)h;
    if (!run_pass(ctx, s_easu, s_mv_rgb.srv, rcas ? s_mv_mid.rtv : dst, 0.0f,
                  0.0f, (float)ow, (float)oh, k))
        return 0;
    if (!rcas)
        return 1;
    /* RCAS over the whole output, at the chain's own scale: 100 % = 0
     * stops, each 50 % less one stop less sharp. */
    memset(k, 0, sizeof k);
    k[10] = (float)ow;
    k[11] = (float)oh;
    k[16] = exp2f(-2.0f * (1.0f - sharpen / 100.0f));
    return run_pass(ctx, s_rcas, s_mv_mid.srv, dst, 0.0f, 0.0f, (float)ow,
                    (float)oh, k);
}

/* ---- HDR output ------------------------------------------------------------ */

/* hps, the HDR step (postfx_hdr; hdr_d3d11.c): t0 the SDR picture, t1 the
 * overlay (premultiplied: drawn with straight alpha over transparent black),
 * t2 / t3 the shown frame and its copy at the scene end (unbound: no 2D
 * layer known, all of it 2D). hm: the frame's uv = pixel * hm.xy + hm.zw;
 * hr: the frame's rectangle on the target (x0 y0 x1 y1); hl: paper white
 * (nits), peak / paper white (>= 1), stretch (0..1), the knee (linear, of
 * SDR white); ho: output (0 SDR, 1 PQ, 2 scRGB), frame and copy bound, mask
 * view; ht: the difference that starts / completes "2D" (0..1).
 *
 * The picture is made linear with a plain 2.2 gamma, as an SDR monitor
 * shows it (Windows' own SDR-in-HDR uses the sRGB curve, which lifts the
 * darkest greys). The stretch works on the brightest channel v (so a
 * saturated light stretches as much as a white one) and scales all three by
 * f(v) / v, hue and saturation kept: f(v) = v below the knee, above it
 * v + s (P - 1) t^2 with t going 0..1 from the knee to white, so SDR white
 * lands at 1 + s (P - 1) times the paper white (P at 100 %) and the curve
 * leaves the knee smoothly. The 2D share m (0..1, from how much the frame
 * differs from its copy, the larger of the three channels) takes the
 * stretch away. The overlay goes over it in gamma 2.2 terms relative to the
 * paper white, so it blends exactly as it did over the SDR picture.
 * PQ: SMPTE ST 2084's constants, 10000 nits = 1. */
static const char s_hdr_hlsl[] =
"cbuffer P : register(b0) {\n"
"  float4 hm; float4 hr; float4 hl; float4 ho; float4 ht;\n"
"};\n"
"Texture2D hs : register(t0); Texture2D hu : register(t1);\n"
"Texture2D hf : register(t2); Texture2D hc : register(t3);\n"
"SamplerState hsm : register(s0);\n"
"static const float3x3 to2020 = {\n"
"  0.6274040, 0.3292820, 0.0433136,\n"
"  0.0690970, 0.9195400, 0.0113612,\n"
"  0.0163916, 0.0880132, 0.8955950 };\n"
"float3 pq(float3 n) {\n"
"  float3 y = pow(saturate(n / 10000.0), 0.1593017578125);\n"
"  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y),\n"
"             78.84375);\n"
"}\n"
"float4 hps(float4 p : SV_Position) : SV_Target {\n"
"  int2 q = int2(p.xy);\n"
"  float3 x = pow(saturate(hs.Load(int3(q, 0)).rgb), 2.2);\n"
"  float4 u = hu.Load(int3(q, 0));\n"
"  float m = 1.0;\n"
"  [branch] if (ho.y != 0.0 && all(p.xy >= hr.xy) && all(p.xy < hr.zw)) {\n"
"    float2 t = p.xy * hm.xy + hm.zw;\n"
"    float3 d = abs(hf.SampleLevel(hsm, t, 0).rgb\n"
"                   - hc.SampleLevel(hsm, t, 0).rgb);\n"
"    m = smoothstep(ht.x, ht.y, max(max(d.r, d.g), d.b));\n"
"  }\n"
"  float v = max(max(x.r, x.g), x.b);\n"
"  float k = saturate((v - hl.w) / (1.0 - hl.w));\n"
"  x *= 1.0 + (1.0 - m) * hl.z * (hl.y - 1.0) * k * k / max(v, 1e-4);\n"
"  [branch] if (u.a > 0.0 || any(u.rgb > 0.0))\n"
"    x = pow(max(u.rgb + pow(x, 1.0 / 2.2) * (1.0 - u.a), 0.0), 2.2);\n"
"  [branch] if (ho.z != 0.0)\n"
"    x = lerp(x, float3(0.25 + 0.75 * dot(saturate(x),\n"
"                       float3(0.2126, 0.7152, 0.0722)), 0.0, 0.0),\n"
"             0.6 * m);\n"
"  [branch] if (ho.x == 0.0)\n"
"    return float4(pow(saturate(x), 1.0 / 2.2), 1.0);\n"
"  float3 n = x * hl.x;\n"
"  [branch] if (ho.x == 2.0)\n"
"    return float4(n / 80.0, 1.0);\n"
"  return float4(pq(mul(to2020, n)), 1.0);\n"
"}\n";

#define HDR_KNEE      0.6121f     /* 0.8 ^ 2.2: from 80 % of SDR white */
#define HDR_DIFF_LO   (0.5f / 255.0f)
#define HDR_DIFF_HI   (6.0f / 255.0f)

static ID3D11PixelShader *s_hdrps;      /* hps, made on first use */
static int                s_hdr_broken;

int postfx_hdr(ID3D11Device *dev, ID3D11DeviceContext *ctx,
               const PostfxHdr *h, ID3D11RenderTargetView *dst, float w,
               float hgt)
{
    ID3D11ShaderResourceView *t[4];
    float k[20], ratio;
    int mask;

    if (!h || !h->sdr || !dst || w < 1.0f || hgt < 1.0f || s_hdr_broken
        || !setup(dev))
        return 0;
    if (!s_hdrps && FAILED(make_ps_from(dev, s_hdr_hlsl, sizeof s_hdr_hlsl - 1,
                                        "hps", "ps_4_0", &s_hdrps))) {
        fprintf(stderr, "[GPU] postfx: the HDR step's shader could not be"
                " made%c", 10);
        s_hdr_broken = 1;
        return 0;
    }
    mask = h->frame && h->scene;
    ratio = h->paper > 0.0f ? h->peak / h->paper : 1.0f;
    memset(k, 0, sizeof k);
    if (mask) {
        memcpy(&k[0], h->map, 4 * sizeof *k);
        memcpy(&k[4], h->rect, 4 * sizeof *k);
    }
    k[8] = h->paper;
    k[9] = ratio > 1.0f ? ratio : 1.0f;
    k[10] = h->stretch < 0.0f ? 0.0f : h->stretch > 1.0f ? 1.0f : h->stretch;
    k[11] = HDR_KNEE;
    k[12] = (float)h->out;
    k[13] = mask ? 1.0f : 0.0f;
    k[14] = h->mask_view ? 1.0f : 0.0f;
    k[16] = HDR_DIFF_LO;
    k[17] = HDR_DIFF_HI;
    t[0] = h->sdr;
    t[1] = h->ui;
    t[2] = mask ? h->frame : NULL;
    t[3] = mask ? h->scene : NULL;
    return run_draw(ctx, NULL, s_hdrps, t, 4, dst, 0.0f, 0.0f, w, hgt, k);
}

#else

int xbox_SetPicture(float gamma, float contrast, float saturation)
{
    (void)gamma; (void)contrast; (void)saturation;
    return 0;
}

int xbox_SetBlackLevel(float percent)
{
    (void)percent;
    return 0;
}

int xbox_SetSharpen(float percent)
{
    (void)percent;
    return 0;
}

int xbox_SetAntiAlias(int mode)
{
    (void)mode;
    return 0;
}

int xbox_SetUpscaler(int mode)
{
    (void)mode;
    return 0;
}

void xbox_PrepareUpscaler(void)
{
}

int xbox_SetCrt(int mode, float strength)
{
    (void)mode; (void)strength;
    return 0;
}

int xbox_SetColourBlind(int mode, float strength)
{
    (void)mode; (void)strength;
    return 0;
}

int xbox_SetLook(int look, float strength)
{
    (void)look; (void)strength;
    return 0;
}

int xbox_SetGrain(float percent)
{
    (void)percent;
    return 0;
}

void xbox_SetGrainFrame(unsigned frame)
{
    (void)frame;
}

int xbox_SetFringe(float percent)
{
    (void)percent;
    return 0;
}

#endif
