/**
 * Frame interpolation (RECOMP_FRAME_INTERP=<n>): n pictures per title frame,
 * the title's own timing left alone.
 *
 * The executor records each frame as it runs it: every method word and run of
 * draw words between two flips (the stream), the front end's state and the
 * vertex unit's (program, constants) where the frame began, and at each draw
 * a key that names it and the vertex constants it drew with. At frame N's flip
 * the stream is run again n - 1 times from N's start, with the title's side
 * effects off (fences, flips, visibility reports), and before each draw the
 * constants are set to a blend of N's and those of the same draw in frame N-1,
 * at t = k / n. Running the front end again rather than the back end's calls
 * redoes everything a frame is drawn with in order -- clears, copies of
 * surfaces read as textures, depth reads, the host's depth of field -- and a
 * batch the CPU transforms (a program that writes constants, points) runs
 * through the interpreter on the blended constants too.
 *
 * A paired draw whose partner drew the same vertex array with another
 * index list (Conker builds its ground pieces' lists each frame from what
 * that frame sees) is drawn with the partner's list too, if it is opaque:
 * the in-between camera sees triangles either frame may have left out.
 * (Also taking partners with other arrays drew shards: not the same
 * pieces.)
 *
 * A replay's colour clear of the shown surface starts from the frame
 * before's picture instead (NV_INTERP_UNDER): where the newer frame drew
 * nothing (culled past its view, seen by an in-between camera), that shows
 * instead of the clear colour.
 *
 * Each picture is copied out of the frame's surface (the back end's
 * NV_INTERP_SAVE); the first is presented in place of N at the flip, N goes
 * back into its surface, and the rest -- N last -- are presented at even
 * times through the next frame (nv2a_interp_tick, from the executor's waits
 * and its walk). So the title still waits only for its own frames, and what
 * is shown runs about one frame behind it.
 *
 * Pairs: draws of N and N-1 with the same key, in their order among draws
 * with that key. The key is the program, the position array, the index
 * count, texture stage 0 and the colour target's shape. A draw without a pair, and a
 * frame with too few pairs (a load), one the title marks as a camera cut
 * (NV_HOST_FX_INTERP_CUT in its stream), or one whose camera jumped
 * (camera_jumped: a cut the title does not mark; RECOMP_INTERP_AUTOCUT=0
 * off) is drawn as N. Constants
 * that are the same in both, or all zero in one of them, are N's. A pair
 * whose own matrices jumped (pair_jumped: turned > 30 degrees, moved by over
 * half its translation -- a character put somewhere else between two shots,
 * a fast spin) is drawn as N too (RECOMP_INTERP_JUMPS=0: blended).
 *
 * Guest memory the frame read (vertex arrays, textures) is read again when
 * the stream runs again; what the title has rewritten since is drawn as it is
 * now.
 *
 * RECOMP_INTERP_LOG=1: an [INTERP] line every 10 s (frames, draws, pairs,
 * replay time, pictures shown late or dropped). RECOMP_INTERP_MODE (tests):
 * 1 = every picture is N (pacing only, nothing drawn again), 2 = drawn again
 * with N's own constants (must come out as N), 3 = the first picture is N-1
 * drawn again as it was (must come out as N-1). RECOMP_INTERP_TRACE=<file>:
 * when that file appears, the next interpolated frame's draws are listed
 * ([ITRACE]: key parts and the constants that differ from the frame before).
 * RECOMP_INTERP_CTL_DIR=<dir> (tests): files only_<prog hex> / skip_<prog
 * hex> there, looked for at every frame, limit blending to those vertex
 * programs or leave them out.
 */
#include "nv2a_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
/* Night 5 (native Linux): LONG, LARGE_INTEGER, QueryPerformanceCounter,
 * InterlockedExchange, FindFirstFileA from the toolkit's POSIX layer, as the
 * other kernel files get them. */
#include "platform/xbox_winnt.h"
#endif

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
int nv2a_pb_exec_draw_words(uint32_t method, const uint32_t *p, uint32_t n);
void nv2a_pb_merge_flush(void);

#define INTERP_MAX_N      4             /* two frames' pictures in 8 slots */
#define INTERP_MAX_DRAWS  40000u        /* a frame with more is shown as is */
#define INTERP_MAX_WORDS  (64u << 20)   /* ditto, stream words (256 MB) */
#define INTERP_MIN_PAIRED 0.5           /* fewer draws paired: a cut */

/* Stream entries: a tag in the top 3 bits of the first word. */
#define TAG_METHOD 1u                   /* subch << 16 | method, param */
#define TAG_WORDS  2u                   /* method, n, n words */
#define TAG_FLUSH  3u                   /* the walk's merge flush */

typedef float VshConsts[NV2A_VSH_CONSTANTS][4];

typedef struct {
    uint32_t *words;
    size_t    nwords, capwords;
    uint64_t *key;
    uint64_t (*loose)[2];               /* keys for draws left over: without
                                         * index count and texture; and
                                         * program and target only */
    uint32_t (*part)[6];                /* for traces: prog, attr0, n, prim,
                                         * tex0, target */
    uint32_t (*shape)[3];               /* for traces: the key's target shape:
                                         * pitch << 16 | format, clip w << 16
                                         * | h, clip x << 16 | y */
    uint32_t (*ix)[2];                  /* each draw's index list: start, count */
    VertexAttr (*attr)[NV_VERTEX_ATTRS]; /* and its vertex arrays */
    uint8_t  *inl;                      /* drawn from INLINE_ARRAY / immediate */
    uint16_t *prog;                     /* s_prog entry, or PROG_NONE */
    uint64_t *vh;                       /* RECOMP_INTERP_VCHECK: vertex bytes */
    uint8_t  *held;                     /* drawn between HOLD_ON and _OFF */
    float   (*spos)[3];                 /* first vertex on the target: x, y
                                         * (0..1 of the clip), valid (0/1) */
    uint32_t *idx;                      /* in here */
    size_t    nidx, capidx;
    float   (*ivx)[2][4];               /* CPU-written draws' vertices (from
                                         * INLINE_ARRAY / immediate): each
                                         * one's position and texture
                                         * coordinate (inline_blend) */
    size_t    nivx, capivx;
    uint32_t (*iv)[2];                  /* each draw's: start in ivx, count
                                         * (0: none recorded) */
    VshConsts *consts;
    int32_t  *pair;                     /* N's draw j -> N-1's, or -1 */
    uint32_t  ndraws, capdraws;
    int       valid;                    /* recorded from its start */
    int       overflow;
    Nv2aPbState *start_pb;
    void     *start_vsh;
} Frame;

static int s_n = -1;
static volatile LONG s_n_req = -1;      /* xbox_SetFrameInterp: applied at the
                                         * next flip (nv2a_interp_flip_apply) */
static int s_env_n;                     /* RECOMP_FRAME_INTERP given: it wins */
static int s_log = -1;
static int s_mode;                      /* RECOMP_INTERP_MODE */
static int s_unique;                    /* RECOMP_INTERP_UNIQUE (test) */
static int s_strict;                    /* RECOMP_INTERP_STRICT: no loose keys */
static int s_underlay;                  /* RECOMP_INTERP_UNDER=1: replays' clears
                                         * start from the frame before's
                                         * picture. Off: where a title draws
                                         * no background (Conker's night
                                         * sky is the clear colour), every
                                         * in-between showed the frame
                                         * before there, its lamp halos too,
                                         * and the glow picked them up */
static int s_carry = 1;                 /* RECOMP_INTERP_CARRY=0: no
                                         * NV_INTERP_KEEP / _PUT */
static int s_near = 1;                  /* RECOMP_INTERP_NEAR=0: always frame N */
static int s_union = 1;                 /* RECOMP_INTERP_UNION=0: no index unions */
static double s_autocut = 0.5;          /* RECOMP_INTERP_AUTOCUT=0: no cut test */
static uint8_t s_all_rows[NV2A_VSH_CONSTANTS];
static int s_teleport = 1;              /* RECOMP_INTERP_JUMPS=0: blend them too */
static int s_both;                      /* RECOMP_INTERP_BOTH: 1 (default) middle
                                         * from both while replays leave room
                                         * (delay < 14 ms), 2 all, 3 middle
                                         * always, 0 off */
static int s_texwrap = 1;               /* RECOMP_INTERP_TEXWRAP=0: texture
                                         * matrices blended straight */
static int s_nearest = 1;               /* RECOMP_INTERP_NEAREST=0: by order */
static int s_jumplog;                   /* RECOMP_INTERP_JUMPLOG=1 (test) */
static int s_hold_on = 1;               /* RECOMP_INTERP_HOLD=0: ignored */
static int s_rot = 1;                   /* RECOMP_INTERP_ROT=0: plain lerp */
static int s_adapt = 1;                 /* RECOMP_INTERP_ADAPT=0: always n */
static int s_n_eff = 99;                /* pictures a frame while adapting */
static double s_rep_ema = -1.0;         /* replay ms, averaged */
static int s_both_rest;                 /* frames without both-frame middles */
static int s_pivot = 1;                 /* RECOMP_INTERP_PIVOT=0: translation
                                         * blended straight */
static float s_spos_max = 0.3f;         /* RECOMP_INTERP_SPOS_MAX (0 = off) */
static uint64_t s_spos_refused;
static int s_quad_rule = 1;             /* RECOMP_INTERP_QUAD=0: CPU-written
                                         * single quads as before (night 5:
                                         * inline_blend) */
static int s_quad_pair;                 /* RECOMP_INTERP_QUAD_PAIR=1: and they
                                         * skip the screen-move refusal (night
                                         * 5: off, see quad_pair) */
static float s_nearcam = 4.0f;          /* RECOMP_INTERP_NEARCAM (near_cam) */
static uint64_t s_nearcam_refused;
static int s_copy_jump = 1;             /* RECOMP_INTERP_COPY_JUMP=0: off */
static uint64_t s_copy_refused;
static int s_loose_count = 1;           /* RECOMP_INTERP_LOOSE_COUNT=0: off */
static float s_coh_min = 0.0f;          /* RECOMP_INTERP_COH=<least move>, e.g. 0.2 (default 0 = off: no gain in the menu A/B, 2026-11-15) */
static uint64_t s_coh_refused;
#define SPOS_MAX_DRAWS 6000u            /* per frame: the rest go without */
static uint32_t s_rot_fixed;            /* matrices rescaled (10 s) */
static float s_pair_max = 1.0f;         /* RECOMP_INTERP_PAIR_MAX: strict
                                         * pairs less alike are refused */
static uint64_t s_pair_refused;
static float s_loose_max = 1.0f;        /* RECOMP_INTERP_LOOSE_MAX: loose pairs
                                         * less alike are refused (draw_dist) */
static int s_inline = 1;                /* RECOMP_INTERP_INLINE=0: CPU-written
                                         * vertices as their frame drew them */
static float s_inline_dev = 0.25f;      /* RECOMP_INTERP_INLINE_DEV: how far a
                                         * vertex may move apart from the
                                         * draw's mean move, x its size */
static uint64_t s_ib_done, s_ib_shift, s_ib_shape, s_ib_far, s_ib_other;
#define IVX_MAX_DRAW 4096u              /* vertices a draw, more: not blended */
#define IVX_MAX_FRAME (1u << 20)        /* a frame */
static int s_vcheck;                    /* RECOMP_INTERP_VCHECK=1 (test) */
static uint32_t s_vdiff, s_vsaid;       /* replayed draws whose vertices
                                         * changed since recorded (10 s) */
ptrdiff_t xbox_GetMemoryOffset(void);   /* xbox_memory_layout.h */

/* RECOMP_INTERP_VCHECK: a hash of the vertex bytes the current draw reads
 * from guest memory (every array, the elements its indices reach); 0 for
 * vertices in the pushbuffer (recorded with the stream). */
static uint64_t vtx_hash(void)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint64_t h = 1469598103934665603ull;
    uint32_t mn = ~0u, mx = 0, i, a;

    if (g_pb.inline_active || g_pb.imm_count || g_pb.inline_count
        || !g_pb.idx_count)
        return 0;
    for (i = 0; i < g_pb.idx_count; i++) {
        if (g_pb.idx[i] < mn) mn = g_pb.idx[i];
        if (g_pb.idx[i] > mx) mx = g_pb.idx[i];
    }
    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        const VertexAttr *v = &g_pb.attr[a];
        const uint8_t *p, *e;
        if (!v->size || !v->stride || !v->offset)
            continue;
        p = mem + v->offset + (size_t)mn * v->stride;
        e = mem + v->offset + (size_t)mx * v->stride
            + (v->stride < 16 ? v->stride : 16);
        h ^= a * 0x9E3779B97F4A7C15ull;
        for (; p + 8 <= e; p += 8) {
            uint64_t w;
            memcpy(&w, p, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; p < e; p++)
            h = (h ^ *p) * 0x100000001B3ull;
    }
    return h | 1;
}

/* What a vertex program does with its constants, worked out once per
 * program from its instructions (prog_info): which registers are texture
 * matrices -- read by an instruction whose other input comes from a texture
 * coordinate (v9-v12) and whose result reaches oT0-oT3. A title scrolls a
 * texture by moving such a matrix's translation and wraps it back by a whole
 * repeat now and then (Conker: u, v jump by 2 past +-2, 0x003F91D0); the
 * texture looks the same either side, but a straight blend crosses half the
 * texture for a picture. */
#define PROG_MAX 1024u
typedef struct {
    uint64_t hash;
    uint64_t texmat[3];                 /* bit r: c[r] (192 bits) */
    uint64_t reads[3];                  /* registers it reads (relative:
                                         * from the base to the end) */
    int8_t uvin;                        /* the input written to oT0 (or the
                                         * first oT), or -1 (uv_input) */
    int used;
} ProgInfo;
static ProgInfo s_prog[PROG_MAX];
static uint32_t s_nprog;
#define PROG_NONE 0xFFFFu
static Frame s_fr[2];
static int s_cur;                       /* s_fr[s_cur] is being recorded */
static int s_recording;
static int s_rep;                       /* replaying */
static Frame *s_rep_f, *s_rep_prev;     /* run, and its partner frame */
static const int32_t *s_rep_map;        /* s_rep_f's draw -> partner's, or -1 */
static const int32_t *s_rep_donor;      /* unpaired draw -> paired one it
                                         * borrows the camera from, or -1 */
static int32_t *s_donor_f, *s_donor_p;  /* for N's draws, N-1's */
static uint32_t s_donor_fcap, s_donor_pcap;
static int s_borrow = 1;                /* RECOMP_INTERP_BORROW=0: off */
static int s_borrow_any;                /* RECOMP_INTERP_BORROW_ANY=1: on (off:
                                         * worse in gameplay, Tank Tunnel and
                                         * Canyon, 2026-11-15 A/B) */
static int s_donors_ok, s_donors_p_ok;  /* this frame's donor lists made */
static uint32_t s_borrowed;             /* draws that borrowed (10 s) */
static VshConsts s_tmp2;
static int32_t *s_inv;                  /* N-1's draws -> N's (replaying N-1) */
static uint32_t s_inv_cap;
static uint32_t s_rep_j;
static float s_rep_t;
static int s_rep_blend;                 /* this frame blends (not a cut) */
static VshConsts s_tmp;
#define CTL_MAX 32
static uint32_t s_only[CTL_MAX], s_skip[CTL_MAX];
static int s_nonly, s_nskip;
static int s_dump_progs;                /* the next frame's programs, once each */
static int s_cut;                       /* this frame is a camera cut */
static Nv2aPbState *s_end_pb;
static void *s_end_vsh;
static size_t s_vsh_size;

/* Pictures waiting to be shown: slot and when (QPC); two frames' worth (the
 * next frame's replays run while the last pictures of this one are due). */
static int s_q_slot[2 * INTERP_MAX_N];
static LONGLONG s_q_at[2 * INTERP_MAX_N];
static int s_base;                      /* this frame's picture slots: 0 or 4 */
static int s_q_shown_base = -1;         /* the slots just queued (flip_after) */
static int s_q_old;                     /* queue entries below: the frame before's */
static double s_lat_ms = -1.0;          /* flip -> first picture, ms (EMA) */
void xbox_Nv2aIdle(DWORD ms);           /* xbox_memory_layout.c */
static void show_due(int all);
static int s_q_n, s_q_next;
static volatile LONG s_q_pending;
static const Nv2aPbBackend *s_be;
static LARGE_INTEGER s_freq;
static LONGLONG s_last_flip, s_period;  /* QPC; s_period: EMA of flip gaps */

static struct {
    uint32_t frames, interpolated, cuts, game_cuts, auto_cuts, overflows;
    uint32_t unpaired_frames;
    uint64_t draws, paired, diverged, dup_draws, loose1, loose2, unions;
    uint64_t teleports, both;
    uint32_t pics;                      /* pictures planned, all frames */
    double replay_ms, replay_max;
    uint32_t shown, late, dropped;
} s_st;
static LONGLONG s_st_at;
/* Gaps between pictures shown, ms: < 5, 5-7, 7-9.5, 9.5-12, 12-17, > 17
 * (at 4 a frame each should be 8.3). */
static uint32_t s_gap[6];
static LONGLONG s_gap_last;

int nv2a_interp_n(void)
{
    if (s_n < 0) {
        const char *e = getenv("RECOMP_FRAME_INTERP");
        int n = e ? atoi(e) : 1;
        s_env_n = e && *e;
        if (n < 1)
            n = 1;
        if (n > INTERP_MAX_N)
            n = INTERP_MAX_N;
        s_log = getenv("RECOMP_INTERP_LOG") ? atoi(getenv("RECOMP_INTERP_LOG"))
                                            : 0;
        e = getenv("RECOMP_INTERP_MODE");
        s_mode = e ? atoi(e) : 0;
        e = getenv("RECOMP_INTERP_UNIQUE");
        s_unique = e && *e && *e != '0';
        e = getenv("RECOMP_INTERP_STRICT");
        s_strict = e && *e && *e != '0';
        e = getenv("RECOMP_INTERP_TEXWRAP");
        s_texwrap = !(e && *e == '0');
        s_jumplog = getenv("RECOMP_INTERP_JUMPLOG") != NULL;
        e = getenv("RECOMP_INTERP_PAIR_MAX");
        if (e)
            s_pair_max = (float)atof(e);
        e = getenv("RECOMP_INTERP_LOOSE_MAX");
        if (e)
            s_loose_max = (float)atof(e);
        e = getenv("RECOMP_INTERP_SPOS_MAX");
        if (e)
            s_spos_max = (float)atof(e);
        e = getenv("RECOMP_INTERP_QUAD");
        if (e)
            s_quad_rule = atoi(e) != 0;
        e = getenv("RECOMP_INTERP_QUAD_PAIR");
        if (e)
            s_quad_pair = atoi(e) != 0;
        e = getenv("RECOMP_INTERP_NEARCAM");
        if (e)
            s_nearcam = (float)atof(e);
        e = getenv("RECOMP_INTERP_COPY_JUMP");
        s_copy_jump = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_LOOSE_COUNT");
        s_loose_count = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_COH");
        if (e)
            s_coh_min = (float)atof(e);
        e = getenv("RECOMP_INTERP_BORROW");
        s_borrow = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_BORROW_ANY");
        s_borrow_any = e && *e && *e != '0';
        e = getenv("RECOMP_INTERP_HOLD");
        s_hold_on = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_INLINE");
        s_inline = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_INLINE_DEV");
        if (e)
            s_inline_dev = (float)atof(e);
        e = getenv("RECOMP_INTERP_ADAPT");
        s_adapt = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_PIVOT");
        s_pivot = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_ROT");
        s_rot = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_NEAREST");
        s_nearest = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_VCHECK");
        s_vcheck = e && *e && *e != '0';
        e = getenv("RECOMP_INTERP_UNDER");
        s_underlay = e && *e && *e != '0';
        e = getenv("RECOMP_INTERP_CARRY");
        s_carry = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_NEAR");
        s_near = !(e && *e == '0');
        e = getenv("RECOMP_INTERP_UNION");
        s_union = e ? atoi(e) : 1;      /* night 5: 1 = single-pass geometry
                                         * only, 2 = every draw (before) */
        e = getenv("RECOMP_INTERP_AUTOCUT");
        if (e)
            s_autocut = atof(e);
        e = getenv("RECOMP_INTERP_JUMPS");
        s_teleport = e ? atoi(e) : 1;
        e = getenv("RECOMP_INTERP_BOTH");
        s_both = e ? atoi(e) : 1;
        memset(s_all_rows, 1, sizeof s_all_rows);
        QueryPerformanceFrequency(&s_freq);
        s_period = s_freq.QuadPart / 30;
        if (n > 1)
            fprintf(stderr, "[INTERP] %d pictures per title frame%c", n, 10);
        s_n = n;
    }
    return s_n;
}

int nv2a_interp_replaying(void)
{
    return s_rep;
}

static unsigned s_rep_id;

unsigned nv2a_interp_replay_id(void)
{
    return s_rep_id;
}

static int s_hold;                      /* NV_HOST_FX_INTERP_HOLD_ON .. _OFF */
static uint32_t s_held;                 /* draws drawn as their frame (10 s) */

void nv2a_interp_hold(int on)
{
    s_hold = on && s_hold_on;
}

void nv2a_interp_note_cut(void)
{
    if (!s_rep)
        s_cut = 1;
}

/* Video memory (night 5): set by the back end when a copy would take the
 * process past its budget (nv2a_interp_mem_off); interpolation is then off
 * from the next flip, its copies released, until the title asks again. */
static volatile LONG s_mem_off;

void nv2a_interp_mem_off(void)
{
    if (InterlockedExchange(&s_mem_off, 1))
        return;
    InterlockedExchange(&s_n_req, 1);
}

int nv2a_interp_mem_is_off(void)
{
    return s_mem_off != 0;
}

/* For a title's menu: 1 = interpolation was turned off for video memory
 * (its note says why); xbox_FrameInterpMemRetry lets it try again (the
 * title calls it when the player picks the method or a frame rate anew). */
int xbox_FrameInterpMemOff(void)
{
    return s_mem_off != 0;
}

void xbox_FrameInterpMemRetry(void)
{
    InterlockedExchange(&s_mem_off, 0);
}

/* The title's settings (a menu): n pictures per title frame from the next
 * flip on, 1 = off. RECOMP_FRAME_INTERP, when given, wins (tests). */
void xbox_SetFrameInterp(int n)
{
    if (n < 1)
        n = 1;
    if (n > INTERP_MAX_N)
        n = INTERP_MAX_N;
    InterlockedExchange(&s_n_req, n);
}

/* Pictures per title frame now (1 = off), for a title's own counters. */
int xbox_FrameInterpPictures(void)
{
    return s_n > 0 ? s_n : 1;
}

/* At a flip, before nv2a_interp_flip_before: a count asked for since is
 * taken here, between two frames, so flip_before / _after and every draw of
 * a frame see one count. Pictures still waiting are dropped, the recorded
 * frames forgotten (the next pair starts two frames on: a frame recorded
 * before an off spell would pair with one minutes later) and the adaptive
 * count starts again. */
void nv2a_interp_flip_apply(void)
{
    int was = nv2a_interp_n(), want = (int)s_n_req;

    if (want < 1 || s_env_n || want == was)
        return;
    s_q_n = s_q_next = s_q_old = 0;
    InterlockedExchange(&s_q_pending, 0);
    s_q_shown_base = -1;
    s_recording = 0;
    s_fr[0].valid = s_fr[1].valid = 0;
    s_n_eff = 99;
    s_rep_ema = -1.0;
    s_lat_ms = -1.0;
    s_both_rest = 0;
    s_hold = 0;
    s_cut = 0;
    s_last_flip = 0;
    s_period = s_freq.QuadPart / 30;
    s_n = want;
    fprintf(stderr, "[INTERP] %d picture%s per title frame (%s)%c",
            want, want == 1 ? " (off)" : "s",
            s_mem_off && want == 1 ? "video memory" : "set by the title", 10);
    /* Off: the copies kept for it go (night 5: 1080p kept ~0.6 GB, 4K
     * ~2.3 GB of video memory after it was turned off). */
    if (want == 1 && was > 1 && s_be)
        s_be->interp(NV_INTERP_FREE, 0);
}

static int grow_words(Frame *f, size_t more)
{
    if (f->overflow)
        return 0;
    if (f->nwords + more > f->capwords) {
        size_t cap = f->capwords ? f->capwords * 2 : (1u << 20);
        uint32_t *w;
        while (cap < f->nwords + more)
            cap *= 2;
        if (cap > INTERP_MAX_WORDS || !(w = realloc(f->words, cap * 4))) {
            f->overflow = 1;
            return 0;
        }
        f->words = w;
        f->capwords = cap;
    }
    return 1;
}

void nv2a_interp_rec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    Frame *f = &s_fr[s_cur];

    if (!s_recording || !grow_words(f, 2))
        return;
    f->words[f->nwords++] = TAG_METHOD << 29 | (subch & 7u) << 16
                          | (method & 0xFFFFu);
    f->words[f->nwords++] = param;
}

void nv2a_interp_rec_words(uint32_t method, const uint32_t *p, uint32_t n)
{
    Frame *f = &s_fr[s_cur];

    if (!s_recording || !grow_words(f, 2 + (size_t)n))
        return;
    f->words[f->nwords++] = TAG_WORDS << 29 | (method & 0xFFFFu);
    f->words[f->nwords++] = n;
    memcpy(f->words + f->nwords, p, (size_t)n * 4);
    f->nwords += n;
}

void nv2a_interp_rec_flush(void)
{
    Frame *f = &s_fr[s_cur];

    if (!s_recording || !grow_words(f, 1))
        return;
    f->words[f->nwords++] = TAG_FLUSH << 29;
}

static uint64_t fnv(uint64_t h, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) {
        h ^= (v >> (i * 8)) & 0xFF;
        h *= 1099511628211ull;
    }
    return h;
}

/* What names a draw from one frame to the next; loose (may be NULL): the
 * looser keys draws left over are paired by (Frame.loose). */
static uint64_t draw_key_loose(uint64_t loose[2])
{
    uint64_t h = 1469598103934665603ull, prog = 0, t;
    uint32_t count;

    if ((g_pb.xf_mode & 3) == 2)
        nv2a_vsh_decoded(&count, &prog);
    h = fnv(h, prog);
    /* The target by its shape, not its address: a double-buffered frame
     * draws into the other buffer each time. */
    h = fnv(h, (uint64_t)g_pb.pitch << 32 | g_pb.format);
    h = fnv(h, (uint64_t)g_pb.clip_w << 32 | g_pb.clip_h);
    /* A small target by its address too: Conker's menu room and
     * characters draw many 32x32 lighting maps of one shape, a few each
     * frame in turn, and by shape alone map X paired with map Y (their
     * matrices "jumped", drawn unblended among blended ones). Full-screen
     * ones by shape only: the back buffers take turns. */
    if (g_pb.clip_w < 320 || g_pb.clip_h < 240)
        h = fnv(h, g_pb.color_offset);
    t = h;
    h = fnv(h, g_pb.attr[0].offset);
    if (loose) {
        loose[0] = h;
        loose[1] = t;
    }
    h = fnv(h, (uint64_t)g_pb.idx_count << 32 | g_pb.prim);
    h = fnv(h, g_pb.texs[0].offset);
    return h;
}

static uint64_t draw_key(void)
{
    return draw_key_loose(NULL);
}

static int all_zero(const float *v)
{
    return v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f;
}

/* Texture matrix registers of program ins (count instructions), into
 * texmat: a register an instruction reads together with a texture
 * coordinate input (v9-v12 read directly), when that instruction's result
 * reaches oT0-oT3 (o[9]-o[12]), directly or through temps, and the register
 * plays no part in the position (oPos). Not through temps on the input side:
 * Conker's skinned programs feed v9 into the position and then project the
 * position into a texture coordinate with c104-c107, whose translation is
 * the camera's (a "wrap" there moved the picture). Temps are followed whole
 * (a partial write adds to what the temp carried). */
static void texmat_regs(const Nv2aVshIns *ins, uint32_t count,
                        uint64_t texmat[3], uint64_t reads[3])
{
    uint64_t via[16][3];                /* texture matrix candidates in it */
    uint64_t all[16][3];                /* every constant that went into it */
    uint64_t pos[3] = {0, 0, 0};
    uint32_t i, s, w;

    memset(via, 0, sizeof via);
    memset(all, 0, sizeof all);
    texmat[0] = texmat[1] = texmat[2] = 0;
    reads[0] = reads[1] = reads[2] = 0;
    for (i = 0; i < count; i++) {
        const Nv2aVshIns *I = &ins[i];
        uint64_t c[3] = {0, 0, 0}, a[3] = {0, 0, 0}, cc[3] = {0, 0, 0};
        int texin = 0;
        for (s = 0; s < 3; s++) {
            const Nv2aVshSrc *S = &I->src[s];
            if (!(I->need & (1u << s)))
                continue;
            if (S->mux == 3 && I->cidx < NV2A_VSH_CONSTANTS) {
                uint32_t r = I->cidx, e = I->rel ? NV2A_VSH_CONSTANTS : r + 1;
                for (; r < e; r++)
                    reads[r >> 6] |= 1ull << (r & 63);
            }
            if (S->mux == 2) {
                if (I->iidx >= 9 && I->iidx <= 12)
                    texin = 1;
            } else if (S->mux == 1) {
                if (S->reg < 16)
                    for (w = 0; w < 3; w++) {
                        c[w] |= via[S->reg][w];
                        a[w] |= all[S->reg][w];
                    }
            } else if (S->mux == 3 && !I->rel
                       && I->cidx < NV2A_VSH_CONSTANTS) {
                /* Relative reads (a bone palette) are left out: never a
                 * texture matrix, and their range can't be named. */
                cc[I->cidx >> 6] |= 1ull << (I->cidx & 63);
            }
        }
        for (w = 0; w < 3; w++) {
            a[w] |= cc[w];
            if (texin)
                c[w] |= cc[w];
        }
        /* The temp written: the MAC's, or R1 for the ILU beside a MAC. */
        if (I->mac && I->mac_mask && I->tdst < 16) {
            if (I->mac_mask == 0xF) {
                memset(via[I->tdst], 0, sizeof via[I->tdst]);
                memset(all[I->tdst], 0, sizeof all[I->tdst]);
            }
            for (w = 0; w < 3; w++) {
                via[I->tdst][w] |= c[w];
                all[I->tdst][w] |= a[w];
            }
            if (I->tdst == 12)          /* R12 is oPos */
                for (w = 0; w < 3; w++)
                    pos[w] |= a[w];
        }
        if (I->ilu && I->ilu_mask) {
            uint32_t d = I->mac ? 1 : I->tdst;
            if (d < 16)
                for (w = 0; w < 3; w++) {
                    via[d][w] |= c[w];
                    all[d][w] |= a[w];
                }
        }
        if (I->out_o && I->omask) {
            if (I->oaddr >= 9 && I->oaddr <= 12)
                for (w = 0; w < 3; w++)
                    texmat[w] |= c[w];
            else if (I->oaddr == 0)
                for (w = 0; w < 3; w++)
                    pos[w] |= a[w];
        }
    }
    for (w = 0; w < 3; w++)
        texmat[w] &= ~pos[w];
}

/* The input register a program writes to a texture coordinate output
 * directly (oT0 first, else the first of oT1-oT3), or -1: for CPU-written
 * vertices, what tells one glyph or sprite from another (inline_blend).
 * Only straight from an input (a mov, or a dp4 against a texture matrix):
 * the programs that draw such vertices do no more. */
static int uv_input(const Nv2aVshIns *ins, uint32_t count)
{
    uint32_t i, s;
    int any = -1;

    for (i = 0; i < count; i++) {
        const Nv2aVshIns *I = &ins[i];
        if (!I->out_o || !I->omask || I->oaddr < 9 || I->oaddr > 12)
            continue;
        for (s = 0; s < 3; s++)
            if ((I->need & (1u << s)) && I->src[s].mux == 2
                && I->iidx < 16) {
                if (I->oaddr == 9)
                    return (int)I->iidx;
                if (any < 0)
                    any = (int)I->iidx;
            }
    }
    return any;
}

/* The s_prog entry of the current program (made on first sight), or
 * PROG_NONE. */
static uint16_t prog_info(void)
{
    const Nv2aVshIns *ins;
    uint32_t count, i, h;
    uint64_t hash = 0;

    if ((g_pb.xf_mode & 3) != 2 || !(ins = nv2a_vsh_decoded(&count, &hash)))
        return PROG_NONE;
    /* Open addressing on the hash; the table never empties. */
    h = (uint32_t)(hash ^ hash >> 29) & (PROG_MAX - 1);
    for (i = 0; i < PROG_MAX; i++, h = (h + 1) & (PROG_MAX - 1)) {
        if (!s_prog[h].used)
            break;
        if (s_prog[h].hash == hash)
            return (uint16_t)h;
    }
    if (i == PROG_MAX || s_nprog >= PROG_MAX * 3 / 4)
        return PROG_NONE;
    s_prog[h].hash = hash;
    s_prog[h].used = 1;
    texmat_regs(ins, count, s_prog[h].texmat, s_prog[h].reads);
    s_prog[h].uvin = (int8_t)uv_input(ins, count);
    s_nprog++;
    if (s_log && (s_prog[h].texmat[0] | s_prog[h].texmat[1]
                  | s_prog[h].texmat[2])) {
        uint32_t r;
        fprintf(stderr, "[ITEXMAT] program %08X: texture matrices", (uint32_t)hash);
        for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
            if (s_prog[h].texmat[r >> 6] >> (r & 63) & 1)
                fprintf(stderr, " c%u", r);
        fprintf(stderr, "%c", 10);
    }
    return (uint16_t)h;
}

static uint32_t s_wraps, s_wrap_snaps;  /* this 10 s: wraps blended short */

/* Length of x, y, z of a row. */
static float len3(const float *v)
{
    return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

/* Whether rows m[0..2] look like a rotation, maybe scaled: x, y, z of each
 * longer than 1e-3, lengths within 1.5x of each other, near orthogonal. */
static int rot_rows(const float (*m)[4], float l[3])
{
    int i, j;
    for (i = 0; i < 3; i++)
        if (!((l[i] = len3(m[i])) > 1e-3f) || !isfinite(l[i]))
            return 0;
    for (i = 0; i < 3; i++)
        for (j = i + 1; j < 3; j++) {
            float a = l[i] > l[j] ? l[i] : l[j], b = l[i] > l[j] ? l[j] : l[i];
            float d = m[i][0] * m[j][0] + m[i][1] * m[j][1] + m[i][2] * m[j][2];
            if (a > 1.5f * b || fabsf(d) > 0.1f * l[i] * l[j])
                return 0;
        }
    return 1;
}

/* The translation of a turned matrix (rows m[0..2]: rotation, translation in
 * w), from the point both frames agree on most: the model-space h with
 * a h + ta = b h + tb (least squares, regularised: a pure move gives h = 0,
 * the plain blend). Its world place is blended, and the turned rotation put
 * back around it: out t = lerp(a h + ta, b h + tb) - out_R h. A wheel
 * spinning about its hub (It's War's valve) kept its hub in place; a camera
 * turning in place turns about its eye. */
static void pivot_fix(float (*out)[4], const float (*a)[4],
                      const float (*b)[4], float w)
{
    double M[3][3], d[3], g[3], h[3], tr = 0.0, det;
    int i, j, k;

    for (i = 0; i < 3; i++)
        d[i] = (double)b[i][3] - (double)a[i][3];
    /* M = A^T A + lambda I, g = A^T d, A = a - b (3x3). */
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            double sum = 0.0;
            for (k = 0; k < 3; k++)
                sum += ((double)a[k][i] - b[k][i]) * ((double)a[k][j] - b[k][j]);
            M[i][j] = sum;
        }
        tr += M[i][i];
    }
    if (!(tr > 1e-8))
        return;                         /* no turn: the plain blend */
    for (i = 0; i < 3; i++) {
        M[i][i] += 1e-3 * tr;
        g[i] = 0.0;
        for (k = 0; k < 3; k++)
            g[i] += ((double)a[k][i] - b[k][i]) * d[k];
    }
    det = M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1])
        - M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0])
        + M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0]);
    if (!(fabs(det) > 1e-30))
        return;
    for (i = 0; i < 3; i++) {           /* Cramer's rule */
        double C[3][3];
        memcpy(C, M, sizeof C);
        for (k = 0; k < 3; k++)
            C[k][i] = g[k];
        h[i] = (C[0][0] * (C[1][1] * C[2][2] - C[1][2] * C[2][1])
              - C[0][1] * (C[1][0] * C[2][2] - C[1][2] * C[2][0])
              + C[0][2] * (C[1][0] * C[2][1] - C[1][1] * C[2][0])) / det;
        if (!isfinite(h[i]))
            return;
    }
    for (i = 0; i < 3; i++) {
        double pa = a[i][3], pb = b[i][3], rh = 0.0;
        for (k = 0; k < 3; k++) {
            pa += (double)a[i][k] * h[k];
            pb += (double)b[i][k] * h[k];
            rh += (double)out[i][k] * h[k];
        }
        {
            float t = (float)(pa + (pb - pa) * w - rh);
            if (isfinite(t))
                out[i][3] = t;
        }
    }
}

/* After a register-by-register blend: a matrix that turned shrinks (by
 * cos(angle/2): 30 % at 90 degrees), so a fast swinging limb or head of a
 * character collapsed for a picture and looked gone. Each row of a
 * rotation (three rows near orthogonal, of like lengths, in both frames)
 * is scaled back to its blended length; its direction stays the blend's
 * (halfway turned). The w (translation) is left alone. */
static void rot_fix(VshConsts out, const VshConsts own, const VshConsts partner,
                    float w, const uint64_t *reads)
{
    uint32_t r, i;
    float la[3], lb[3];

    for (r = 0; r + 2 < NV2A_VSH_CONSTANTS; r++) {
        if (reads && !(reads[r >> 6] >> (r & 63) & 1))
            continue;
        if (!memcmp(own[r], partner[r], 48))
            continue;                   /* all three the same: nothing */
        if (!rot_rows((const float (*)[4])own[r], la)
            || !rot_rows((const float (*)[4])partner[r], lb))
            continue;
        if ((!memcmp(out[r], own[r], 16) && !memcmp(out[r + 1], own[r + 1], 16)
             && !memcmp(out[r + 2], own[r + 2], 16))
            || (!memcmp(out[r], partner[r], 16)
                && !memcmp(out[r + 1], partner[r + 1], 16)
                && !memcmp(out[r + 2], partner[r + 2], 16))) {
            r += 2;                     /* kept as one frame had it */
            continue;
        }
        for (i = 0; i < 3; i++) {
            float *o = out[r + i], lo = len3(o), want;
            if (!(lo > 1e-6f))
                continue;
            want = la[i] + (lb[i] - la[i]) * w;
            o[0] *= want / lo;
            o[1] *= want / lo;
            o[2] *= want / lo;
        }
        if (s_pivot)
            pivot_fix(out + r, (const float (*)[4])own + r,
                      (const float (*)[4])partner + r, w);
        s_rot_fixed++;
        r += 2;                         /* past this matrix */
    }
}

/* out = own moved w of the way toward partner, register by register; a
 * register zero in either is own's. texmat (NULL: none): the program's
 * texture matrix registers, whose values that moved by about a whole number
 * (a scroll wrapped back by whole repeats) move the short way instead, and
 * that moved by more than half a repeat otherwise are the nearer frame's. */
static int s_keep_partner;              /* blend(): kept rows take partner's */

static void blend(VshConsts out, const VshConsts own, const VshConsts partner,
                  float w, const uint64_t *texmat, const uint8_t *keep,
                  const uint64_t *reads)
{
    uint32_t r, c;

    for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
        if (keep && keep[r] && s_keep_partner) {
            /* A matrix that jumped: the frame nearer in time, the same in
             * both replays of a middle picture (else the two were mixed
             * per pixel: It's War's spinning valve with two hubs). */
            memcpy(out[r], partner[r], sizeof out[r]);
            continue;
        }
        /* A register the program never reads: as it is (only speed). */
        if ((reads && !(reads[r >> 6] >> (r & 63) & 1))
            || !memcmp(own[r], partner[r], sizeof own[r]) || all_zero(own[r])
            || all_zero(partner[r]) || (keep && keep[r])) {
            memcpy(out[r], own[r], sizeof out[r]);
            continue;
        }
        if (texmat && (texmat[r >> 6] >> (r & 63) & 1)) {
            for (c = 0; c < 4; c++) {
                float d = partner[r][c] - own[r][c], v;
                /* Conker's scrolls stay within +-2 (and wrap there). */
                if (fabsf(d) >= 0.5f && fabsf(own[r][c]) <= 4.0f
                    && fabsf(partner[r][c]) <= 4.0f) {
                    float k = d - rintf(d);
                    if (fabsf(k) <= 0.25f) {
                        d = k;          /* wrapped: the short way */
                        s_wraps++;
                    } else {            /* a real jump: the nearer frame */
                        out[r][c] = w < 0.5f ? own[r][c] : partner[r][c];
                        s_wrap_snaps++;
                        continue;
                    }
                }
                v = own[r][c] + d * w;
                out[r][c] = isfinite(v) ? v : own[r][c];
            }
            continue;
        }
        for (c = 0; c < 4; c++) {
            float v = own[r][c] + (partner[r][c] - own[r][c]) * w;
            out[r][c] = isfinite(v) ? v : own[r][c];
        }
    }
    if (s_rot)
        rot_fix(out, own, partner, w, reads);
}

static int mats_jumped(const float (*a)[4], const float (*b)[4]);
static int mats_jumped_rows(const float (*a)[4], const float (*b)[4],
                            uint8_t *keep);

static int32_t s_extra = -1;            /* partner draw whose indices go next */

/* Night 5: draw j of the frame being replayed has a later draw on the same
 * vertex array (another pass over the same geometry: the ground's lighting
 * pass after its texture pass). The index union gives the partner's extra
 * triangles to one pass only (the later ones are blended, or merged, and get
 * none), so on such geometry they came out unlit: in a plain walk at Windy
 * one in-between in every run showed the ground relit. RECOMP_INTERP_UNION=1
 * (default) unions single-pass geometry only; 2 = every draw, as before. */
static uint8_t *s_later_pass;
static uint32_t s_later_cap;
static const Frame *s_later_for;

static void mark_later_passes(const Frame *f)
{
    enum { HB = 1 << 15 };
    static uint32_t key[HB], stamp[HB], cur;
    uint32_t j;

    s_later_for = NULL;
    if (f->ndraws > s_later_cap) {
        uint8_t *v = realloc(s_later_pass, f->ndraws);
        if (!v)
            return;
        s_later_pass = v;
        s_later_cap = f->ndraws;
    }
    if (++cur == 0) {                   /* stamps wrapped: start clean */
        memset(stamp, 0, sizeof stamp);
        cur = 1;
    }
    for (j = f->ndraws; j-- > 0;) {
        uint32_t a = f->part[j][1], h = (a * 2654435761u) >> 17, n;
        s_later_pass[j] = 0;
        if (!a)
            continue;
        for (n = 0; n < HB; n++, h = (h + 1) & (HB - 1)) {
            if (stamp[h] != cur) {      /* empty: the first use from the end */
                stamp[h] = cur;
                key[h] = a;
                break;
            }
            if (key[h] == a) {
                s_later_pass[j] = 1;
                break;
            }
        }
    }
    s_later_for = f;
}
static uint32_t s_extra_idx[NV_MAX_INDICES];
static VertexAttr s_extra_attr[NV_VERTEX_ATTRS];

/* After the back end drew a replayed draw: the partner frame's index list
 * for the same vertices, if the draw armed it (nv2a_interp_draw). */
void nv2a_interp_after_draw(const Nv2aPbBackend *be)
{
    const Frame *p = s_rep_prev;
    int32_t pj = s_extra;
    uint32_t n, keep, keep_prim, keep_np;
    const uint32_t *keep_part;

    if (!s_rep || pj < 0)
        return;
    s_extra = -1;
    n = p->ix[pj][1];
    keep = g_pb.idx_count;
    keep_prim = g_pb.prim;
    keep_np = g_pb.merge_nparts;
    keep_part = g_pb.merge_part;
    memcpy(s_extra_idx, g_pb.idx, (size_t)keep * 4);
    memcpy(s_extra_attr, g_pb.attr, sizeof g_pb.attr);
    memcpy(g_pb.idx, p->idx + p->ix[pj][0], (size_t)n * 4);
    memcpy(g_pb.attr, p->attr[pj], sizeof g_pb.attr);
    g_pb.idx_count = n;
    /* The partner's own primitive (a merged draw is a triangle list, the
     * title's own batches strips: drawn with this draw's type, a strip's
     * indices as a list made slabs across the picture), and a plain draw:
     * the merged parts belong to this draw's list, not the partner's. */
    {
        static int own = -1;            /* RECOMP_INTERP_UNION_PRIM=0: this
                                         * draw's type, as before 2026-11-15 */
        if (own < 0) {
            const char *e = getenv("RECOMP_INTERP_UNION_PRIM");
            own = !(e && *e == '0');
        }
        if (own) {
            g_pb.prim = p->part[pj][3] & 0xFFu;
            g_pb.merge_nparts = 0;
            g_pb.merge_part = NULL;
        }
    }
    pb_transform_forget();
    be->draw();
    pb_transform_forget();
    memcpy(g_pb.idx, s_extra_idx, (size_t)keep * 4);
    memcpy(g_pb.attr, s_extra_attr, sizeof g_pb.attr);
    g_pb.idx_count = keep;
    g_pb.prim = keep_prim;
    g_pb.merge_nparts = keep_np;
    g_pb.merge_part = keep_part;
    s_st.unions++;
}

/* RECOMP_INTERP_CTL_DIR: whether draws of program prog are blended. */
static int ctl_blends(uint32_t prog)
{
    int i;

    for (i = 0; i < s_nskip; i++)
        if (s_skip[i] == prog)
            return 0;
    if (!s_nonly)
        return 1;
    for (i = 0; i < s_nonly; i++)
        if (s_only[i] == prog)
            return 1;
    return 0;
}

static void ctl_read(void)
{
    static const char *dir = (const char *)-1;
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    if (dir == (const char *)-1)
        dir = getenv("RECOMP_INTERP_CTL_DIR");
    if (!dir)
        return;
    s_nonly = s_nskip = 0;
    snprintf(pat, sizeof pat, "%s/*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        uint32_t v;
        if (sscanf(fd.cFileName, "only_%x", &v) == 1 && s_nonly < CTL_MAX)
            s_only[s_nonly++] = v;
        else if (sscanf(fd.cFileName, "skip_%x", &v) == 1 && s_nskip < CTL_MAX)
            s_skip[s_nskip++] = v;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    {
        /* Say so when the set changes (the glitch scan reads it). */
        static uint64_t said;
        uint64_t sum = (uint64_t)s_nonly << 56 | (uint64_t)s_nskip << 48;
        int i;
        for (i = 0; i < s_nonly; i++)
            sum += s_only[i] * 0x9E3779B1ull;
        for (i = 0; i < s_nskip; i++)
            sum += s_skip[i] * 0x85EBCA77ull;
        if (sum != said) {
            said = sum;
            fprintf(stderr, "[ICTL] only");
            for (i = 0; i < s_nonly; i++)
                fprintf(stderr, " %08X", s_only[i]);
            fprintf(stderr, " skip");
            for (i = 0; i < s_nskip; i++)
                fprintf(stderr, " %08X", s_skip[i]);
            fprintf(stderr, "%c", 10);
        }
    }
}

/* Where the draw's first vertex lands on its target (the program run on
 * it once, as the title's constants are now), as x, y in 0..1 of the
 * clip; out[2] = its w when known (in front of the camera, finite), -1
 * when behind the camera (x, y not known), 0 when not run. Two
 * draws of one mesh pair by this: Conker's bar room has several of one
 * bottle, and as the camera turns one leaves at one side while another
 * comes in at the other -- paired by their constants, one flew across the
 * picture. Not for programs that write constants. */
static void spos_note(float out[3], uint32_t j)
{
    float in[NV2A_VSH_INPUTS][4];
    Nv2aVshOutput o;
    uint32_t a;

    out[0] = out[1] = out[2] = 0.0f;
    if (s_spos_max <= 0.0f || j >= SPOS_MAX_DRAWS || (g_pb.xf_mode & 3) != 2
        || nv2a_vsh_cxt_write() || !g_pb.idx_count || !g_pb.clip_w
        || !g_pb.clip_h || g_pb.merge_nparts)
        return;
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        if (a < NV_VERTEX_ATTRS)
            pb_fetch_attr(&g_pb.attr[a], g_pb.idx[0], in[a]);
        else
            in[a][0] = in[a][1] = in[a][2] = 0.0f, in[a][3] = 1.0f;
    }
    if (!nv2a_vsh_run((const float (*)[4])in, &o) || !isfinite(o.pos[0])
        || !isfinite(o.pos[1]) || !isfinite(o.pos[3]))
        return;
    if (!(o.pos[3] > 0.0f)) {
        out[2] = -1.0f;
        return;
    }
    out[0] = (o.pos[0] - (float)g_pb.clip_x) / (float)g_pb.clip_w;
    out[1] = (o.pos[1] - (float)g_pb.clip_y) / (float)g_pb.clip_h;
    out[2] = isfinite(out[0]) && isfinite(out[1]) ? o.pos[3] : 0.0f;
}

/* How far draw ia of f and ib of prev moved on their target (0..1 units of
 * the clip), or -1 when not known for both. */
static float spos_dist(const Frame *f, const Frame *prev, uint32_t ia,
                       uint32_t ib)
{
    float dx, dy;
    if (!f->spos || !prev->spos || !(f->spos[ia][2] > 0.0f)
        || !(prev->spos[ib][2] > 0.0f))
        return -1.0f;
    /* Only near the picture: a big mesh's first vertex beside or behind the
     * camera swings far for a small camera move. */
    if (f->spos[ia][0] < -0.25f || f->spos[ia][0] > 1.25f
        || f->spos[ia][1] < -0.25f || f->spos[ia][1] > 1.25f
        || prev->spos[ib][0] < -0.25f || prev->spos[ib][0] > 1.25f
        || prev->spos[ib][1] < -0.25f || prev->spos[ib][1] > 1.25f)
        return -1.0f;
    dx = f->spos[ia][0] - prev->spos[ib][0];
    dy = f->spos[ia][1] - prev->spos[ib][1];
    return sqrtf(dx * dx + dy * dy);
}

/* CPU-written vertices (FI-4). A title that places its own vertices --
 * Conker's menu text in screen pixels, the menu candles' flames and smoke
 * already in camera space, with only a projection in the program -- leaves
 * nothing in the constants for the blend to move: those draws stayed where
 * their own frame put them while the room turned under them. So a paired
 * draw from INLINE_ARRAY or immediate mode gets its positions blended with
 * its partner's, vertex by vertex, when both have as many vertices and the
 * move is one move: every vertex's within s_inline_dev x the draw's size of
 * the mean (a flame's quads, a glyph; not a particle list in another order),
 * and the mean move within 2 sizes if each vertex's texture coordinate is the
 * same in both frames (the same glyph), 1 otherwise (an animated flame).
 * RECOMP_INTERP_INLINE=0: off. */
static void inline_note(Frame *f, uint32_t j)
{
    uint32_t n = g_pb.idx_count, i;
    uint16_t pg;
    int uv;

    f->iv[j][0] = f->iv[j][1] = 0;
    if (!s_inline || !g_pb.inline_active || g_pb.merge_nparts
        || (g_pb.xf_mode & 3) != 2 || n < 3 || n > IVX_MAX_DRAW
        || g_pb.attr[0].type != 2 || g_pb.attr[0].size < 2
        || f->nivx + n > IVX_MAX_FRAME)
        return;
    if (f->nivx + n > f->capivx) {
        size_t cap = f->capivx ? f->capivx * 2 : 4096;
        float (*v)[2][4];
        while (cap < f->nivx + n)
            cap *= 2;
        v = realloc(f->ivx, cap * sizeof *v);
        if (!v)
            return;
        f->ivx = v;
        f->capivx = cap;
    }
    pg = f->prog[j] != PROG_NONE ? f->prog[j] : prog_info();
    uv = pg != PROG_NONE ? s_prog[pg].uvin : -1;
    for (i = 0; i < n; i++) {
        float (*v)[4] = f->ivx[f->nivx + i];
        if (!pb_fetch_attr(&g_pb.attr[0], g_pb.idx[i], v[0]))
            return;
        if (uv >= 0 && uv < NV_VERTEX_ATTRS && g_pb.attr[uv].size)
            pb_fetch_attr(&g_pb.attr[uv], g_pb.idx[i], v[1]);
        else
            v[1][0] = v[1][1] = v[1][2] = v[1][3] = 0.0f;
    }
    f->iv[j][0] = (uint32_t)f->nivx;
    f->iv[j][1] = n;
    f->nivx += n;
}

/* RECOMP_INTERP_INLINE_LOG=<program hex>[,<hex>..] (up to 4): inline_blend's
 * decisions for those programs' draws, with the first vertex in both frames
 * (test). */
static int ib_logged(uint32_t prog)
{
    static int logp = -1, all, said;
    static uint32_t lp[4];
    int i;
    if (logp < 0) {
        const char *e = getenv("RECOMP_INTERP_INLINE_LOG");
        char *x;
        logp = 0;
        all = e && !strcmp(e, "all");   /* night 5: every program, the first
                                         * 20,000 decisions */
        while (e && *e && !all && logp < 4) {
            lp[logp++] = (uint32_t)strtoul(e, &x, 16);
            e = *x == ',' ? x + 1 : NULL;
        }
    }
    if (all) {                          /* only while frames are dumped
                                         * (the RECOMP_FB_DUMP_FLIPS file is
                                         * there), looked at once a flip */
        static uint32_t at = ~0u;
        static int on;
        if (at != g_pb.flips) {
            const char *fl = getenv("RECOMP_FB_DUMP_FLIPS");
            FILE *t = fl ? fopen(fl, "rb") : NULL;
            at = g_pb.flips;
            on = t != NULL;
            if (t)
                fclose(t);
        }
        return on && said++ < 20000;
    }
    for (i = 0; i < logp; i++)
        if (lp[i] == prog)
            return 1;
    return 0;
}

/* A CPU-written draw whose vertices have no partners one by one (another
 * count, or not the same points): every vertex moved by w x the move of the
 * draw's centre (the mean of its vertices) between the frames, when that
 * move is within the draw's size and over 2 % of it (below: the centre's own
 * wobble, from a particle born or gone, not a move worth following). */
static void inline_shift(const Frame *f, uint32_t j, const Frame *p,
                         int32_t pj, float w, const char *why)
{
    const VertexAttr *pa = &g_pb.attr[0];
    const float (*a)[2][4], (*b)[2][4];
    uint32_t n = f->iv[j][1], pn = p->iv[pj][1], i, c, ncomp;
    float ca[3] = {0.0f, 0.0f, 0.0f}, cb[3] = {0.0f, 0.0f, 0.0f}, lo[3], hi[3];
    float d[3], size, mv;

    if (!g_pb.inline_active || g_pb.idx_count != n || pa->type != 2
        || pa->size < 3) {
        s_ib_other++;
        return;
    }
    a = (const float (*)[2][4])f->ivx + f->iv[j][0];
    b = (const float (*)[2][4])p->ivx + p->iv[pj][0];
    for (c = 0; c < 3; c++)
        lo[c] = hi[c] = a[0][0][c];
    for (i = 0; i < n; i++)
        for (c = 0; c < 3; c++) {
            ca[c] += a[i][0][c];
            if (a[i][0][c] < lo[c]) lo[c] = a[i][0][c];
            if (a[i][0][c] > hi[c]) hi[c] = a[i][0][c];
        }
    for (i = 0; i < pn; i++)
        for (c = 0; c < 3; c++)
            cb[c] += b[i][0][c];
    for (c = 0; c < 3; c++)
        d[c] = cb[c] / (float)pn - ca[c] / (float)n;
    size = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0])
                 + (hi[1] - lo[1]) * (hi[1] - lo[1])
                 + (hi[2] - lo[2]) * (hi[2] - lo[2]));
    mv = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (ib_logged(f->part[j][0]))
        fprintf(stderr, "[IINLINE] flip %u draw %u<-%d n %u <- %u tex0 %08X"
                " w %.2f %s centre move %.3f size %.3f -> %s%c", g_pb.flips,
                j, pj, n, pn, f->part[j][4], w, why, mv, size,
                !(size > 0.0f) || !isfinite(mv) || mv > size ? "kept"
                : mv < 0.02f * size ? "still" : "shifted", 10);
    if (!(size > 0.0f) || !isfinite(size) || !isfinite(mv) || mv > size) {
        s_ib_far++;
        return;
    }
    if (mv < 0.02f * size)
        return;
    ncomp = 3;
    for (i = 0; i < n; i++) {
        size_t at = (size_t)pa->offset + (size_t)g_pb.idx[i] * pa->stride;
        float v[3];
        if (at + ncomp * 4 > (size_t)g_pb.inline_count * 4)
            return;
        for (c = 0; c < ncomp; c++)
            v[c] = a[i][0][c] + d[c] * w;
        memcpy((uint8_t *)g_pb.inline_buf + at, v, ncomp * 4);
    }
    s_ib_shift++;
}

static void inline_blend(const Frame *f, uint32_t j, const Frame *p,
                         int32_t pj, float w)
{
    const VertexAttr *pa = &g_pb.attr[0];
    const float (*a)[2][4], (*b)[2][4];
    uint32_t n, i, c, ncomp;
    float m[3] = {0.0f, 0.0f, 0.0f}, lo[3], hi[3], dev = 0.0f, size, mv;
    int same_uv = 1;

    if (!s_inline || !f->iv || !p->iv)
        return;
    n = f->iv[j][1];
    if (!n || !p->iv[pj][1])
        return;
    if (p->iv[pj][1] != n) {
        /* Another number of vertices (a flame drawn with 3 quads, then 4,
         * then 2: Conker's candles flicker that way): no vertex has a
         * partner, but the draw as a whole moved by the move of its
         * centre (inline_shift). */
        inline_shift(f, j, p, pj, w, "COUNT");
        return;
    }
    if (!g_pb.inline_active || g_pb.idx_count != n || pa->type != 2
        || pa->size < 2) {
        s_ib_other++;
        return;
    }
    a = (const float (*)[2][4])f->ivx + f->iv[j][0];
    b = (const float (*)[2][4])p->ivx + p->iv[pj][0];
    for (c = 0; c < 3; c++)
        lo[c] = hi[c] = a[0][0][c];
    for (i = 0; i < n; i++) {
        for (c = 0; c < 3; c++) {
            m[c] += b[i][0][c] - a[i][0][c];
            if (a[i][0][c] < lo[c]) lo[c] = a[i][0][c];
            if (a[i][0][c] > hi[c]) hi[c] = a[i][0][c];
        }
        if (same_uv && memcmp(a[i][1], b[i][1], sizeof a[i][1]))
            same_uv = 0;
    }
    for (c = 0; c < 3; c++)
        m[c] /= (float)n;
    size = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0])
                 + (hi[1] - lo[1]) * (hi[1] - lo[1])
                 + (hi[2] - lo[2]) * (hi[2] - lo[2]));
    mv = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    if (!(size > 0.0f) || !isfinite(size) || !isfinite(mv)) {
        s_ib_other++;
        return;
    }
    if (mv == 0.0f)
        return;                         /* nothing moved: as drawn */
    for (i = 0; i < n; i++) {
        float d2 = 0.0f;
        for (c = 0; c < 3; c++) {
            float d = b[i][0][c] - a[i][0][c] - m[c];
            d2 += d * d;
        }
        if (d2 > dev)
            dev = d2;
    }
    {
        if (ib_logged(f->part[j][0]))
            fprintf(stderr, "[IINLINE] flip %u draw %u<-%d n %u tex0 %08X w %.2f"
                    " mv %.3f size %.3f dev %.3f uv %d %s a0 %.2f,%.2f,%.2f,%.2f"
                    " b0 %.2f,%.2f,%.2f,%.2f uv0 %.3f,%.3f / %.3f,%.3f%c",
                    g_pb.flips, j, pj, n, f->part[j][4], w, mv, size,
                    sqrtf(dev), same_uv,
                    sqrtf(dev) > s_inline_dev * size ? "SHAPE"
                    : mv > (same_uv ? 2.0f : 1.0f) * size ? "FAR" : "blend",
                    a[0][0][0], a[0][0][1], a[0][0][2], a[0][0][3],
                    b[0][0][0], b[0][0][1], b[0][0][2], b[0][0][3],
                    a[0][1][0], a[0][1][1], b[0][1][0], b[0][1][1], 10);
    }
    /* Night 5: one quad whose four corners keep their texture coordinates is
     * the same sprite, corner by corner, whatever it did: the pause board's
     * prompts and icons zoom, tilt and slide 2-5 of their own sizes a frame
     * as it swings in, and left as drawn (FAR) or moved by their centre
     * (SHAPE) they parted from the text beside them in the in-betweens.
     * Up to 6 sizes; RECOMP_INTERP_QUAD=0: as before. */
    const int quad_rule = s_quad_rule;
    /* ... or the same size of texture area in both frames (a button's
     * picture animated across its atlas: the pause board's B) */
    int same_quad = same_uv;
    if (quad_rule && n == 4 && !same_uv) {
        float ua[2][2], ub[2][2];       /* [u|v][lo|hi] */
        int k2;
        for (c = 0; c < 2; c++) {
            ua[c][0] = ua[c][1] = a[0][1][c];
            ub[c][0] = ub[c][1] = b[0][1][c];
        }
        for (k2 = 1; k2 < 4; k2++)
            for (c = 0; c < 2; c++) {
                if (a[k2][1][c] < ua[c][0]) ua[c][0] = a[k2][1][c];
                if (a[k2][1][c] > ua[c][1]) ua[c][1] = a[k2][1][c];
                if (b[k2][1][c] < ub[c][0]) ub[c][0] = b[k2][1][c];
                if (b[k2][1][c] > ub[c][1]) ub[c][1] = b[k2][1][c];
            }
        same_quad = 1;
        for (c = 0; c < 2; c++) {
            float ea = ua[c][1] - ua[c][0], eb = ub[c][1] - ub[c][0];
            if (!(ea > 0.0f) || fabsf(ea - eb) > 0.01f * ea)
                same_quad = 0;
        }
    }
    if (quad_rule && n == 4 && same_quad) {
        if (mv > 6.0f * size) {
            s_ib_far++;
            return;
        }
    } else {
        if (sqrtf(dev) > s_inline_dev * size) {
            /* Vertex i is not the same point in both (a particle list in
             * another order, a flame reshaped): the centre's move only. */
            s_ib_shape++;
            inline_shift(f, j, p, pj, w, "SHAPE");
            return;
        }
        if (mv > (same_uv ? 2.0f : 1.0f) * size) {
            s_ib_far++;
            return;
        }
    }
    ncomp = pa->size < 4 ? pa->size : 4;
    for (i = 0; i < n; i++) {
        size_t at = (size_t)pa->offset + (size_t)g_pb.idx[i] * pa->stride;
        float v[4];
        if (at + ncomp * 4 > (size_t)g_pb.inline_count * 4)
            return;
        for (c = 0; c < ncomp; c++) {
            v[c] = a[i][0][c] + (b[i][0][c] - a[i][0][c]) * w;
            if (!isfinite(v[c]))
                v[c] = a[i][0][c];
        }
        memcpy((uint8_t *)g_pb.inline_buf + at, v, ncomp * 4);
    }
    s_ib_done++;
}

void nv2a_interp_draw(void)
{
    if (s_rep) {
        Frame *f = s_rep_f;
        uint32_t j = s_rep_j++;
        if (j >= f->ndraws || draw_key() != f->key[j]) {
            /* The run went another way than the recording (it should not):
             * the rest of the frame draws as it comes. */
            if (j <= f->ndraws)
                s_st.diverged++;
            s_rep_j = f->ndraws + 1;
            return;
        }
        if (s_vcheck && f->vh && f->vh[j]) {
            uint64_t h = vtx_hash();
            if (h != f->vh[j]) {
                s_vdiff++;
                if (s_vsaid++ < 40)
                    fprintf(stderr, "[IVDIFF] flip %u draw %u prog %08X attr0"
                            " %08X stride %u n %u: vertices changed since"
                            " recorded%c", g_pb.flips, j, f->part[j][0],
                            g_pb.attr[0].offset, g_pb.attr[0].stride,
                            g_pb.idx_count, 10);
            }
        }
        s_extra = -1;
        if (s_hold)
            s_held++;
        if (s_rep_blend && s_rep_map[j] >= 0 && ctl_blends(f->part[j][0])
            && !(s_teleport == 2
                 && mats_jumped((const float (*)[4])f->consts[j],
                                (const float (*)[4])
                                    s_rep_prev->consts[s_rep_map[j]])
                 && ++s_st.teleports)) {
            int32_t pj = s_rep_map[j];
            /* A matrix that jumped (turned > 30 degrees, moved far) keeps
             * the drawn frame's value; the rest still blends. Conker's
             * characters carry a light's matrix (c159-c161) that changes
             * light every frame: drawing the whole character unblended slid
             * it against the blended room. RECOMP_INTERP_JUMPS=2: the whole
             * draw as its frame (as before), 0: blend everything. */
            static uint8_t keep[NV2A_VSH_CONSTANTS];
            int jumped = s_teleport == 1
                && mats_jumped_rows((const float (*)[4])f->consts[j],
                                    (const float (*)[4])s_rep_prev->consts[pj],
                                    keep);
            if (jumped)
                s_st.teleports++;
            /* Nearer in time: the frame drawn is the newer one (N) when it
             * is s_fr[s_cur]; the frame before otherwise. */
            s_keep_partner = f == &s_fr[s_cur] ? s_rep_t > 0.5f
                                               : s_rep_t >= 0.5f;
            blend(s_tmp, (const float (*)[4])f->consts[j],
                  (const float (*)[4])s_rep_prev->consts[pj],
                  s_rep_t, f->prog[j] != PROG_NONE
                           ? s_prog[f->prog[j]].texmat : NULL,
                  jumped ? keep : NULL,
                  f->prog[j] != PROG_NONE ? s_prog[f->prog[j]].reads : NULL);
            nv2a_vsh_constants_set_all((const float (*)[4])s_tmp);
            inline_blend(f, j, s_rep_prev, pj, s_rep_t);
            /* The same vertices drawn with another index list in the
             * partner frame (a ground's pieces, each frame only what that
             * frame sees): its triangles too, opaque draws only. */
            /* Not merged draws: the extra triangles get this pass but
             * not the later ones that cover only this frame's own list (a
             * Tank Tunnel floor plate came out unlit in the middle
             * picture). The primitive types may differ (the partner's own
             * is used, nv2a_interp_after_draw): requiring one type left the
             * field's cliff cracked white at 16:9. */
            if (s_union && !g_pb.blend_enable && !g_pb.merge_nparts
                && (s_union >= 2 || (s_later_for == f && !s_later_pass[j]))
                && !f->inl[j] && !s_rep_prev->inl[pj]
                && f->part[j][0] == s_rep_prev->part[pj][0]
                && f->part[j][1] && f->part[j][1] == s_rep_prev->part[pj][1]
                && (f->ix[j][1] != s_rep_prev->ix[pj][1]
                    || memcmp(f->idx + f->ix[j][0],
                              s_rep_prev->idx + s_rep_prev->ix[pj][0],
                              (size_t)f->ix[j][1] * 4))
                && s_rep_prev->ix[pj][1]
                && s_rep_prev->ix[pj][1] <= NV_MAX_INDICES)
                s_extra = pj;
        } else if (s_rep_blend && s_rep_map[j] < 0 && s_rep_donor
                   && s_rep_donor[j] >= 0 && ctl_blends(f->part[j][0])) {
            /* No partner (culled in the other frame, new, gone): it moves
             * with the camera at least -- the registers it shares bit for
             * bit with a paired draw of its program take that draw's
             * blend, the rest stay its own. Without this, the pieces the
             * newer frame culled at the edge of a turn stayed where the
             * older frame saw them, and the sky showed beside them. */
            int32_t d = s_rep_donor[j], pd = s_rep_map[d];
            uint32_t r;
            blend(s_tmp2, (const float (*)[4])f->consts[d],
                  (const float (*)[4])s_rep_prev->consts[pd], s_rep_t,
                  NULL, NULL, NULL);
            for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
                memcpy(s_tmp[r], !memcmp(f->consts[j][r], f->consts[d][r], 16)
                                 ? s_tmp2[r] : f->consts[j][r], 16);
            nv2a_vsh_constants_set_all((const float (*)[4])s_tmp);
            s_borrowed++;
        } else {
            nv2a_vsh_constants_set_all((const float (*)[4])f->consts[j]);
        }
        return;
    }
    if (s_recording) {
        Frame *f = &s_fr[s_cur];
        if (f->overflow)
            return;
        if (f->ndraws == f->capdraws) {
            uint32_t cap = f->capdraws ? f->capdraws * 2 : 1024;
            uint64_t *k;
            VshConsts *c;
            int32_t *p;
            if (cap > INTERP_MAX_DRAWS) {
                f->overflow = 1;
                return;
            }
            k = realloc(f->key, cap * sizeof *k);
            if (k)
                f->key = k;
            c = realloc(f->consts, cap * sizeof *c);
            if (c)
                f->consts = c;
            p = realloc(f->pair, cap * sizeof *p);
            if (p)
                f->pair = p;
            {
                uint32_t (*pt)[6] = realloc(f->part, cap * sizeof *pt);
                uint64_t (*lk)[2] = realloc(f->loose, cap * sizeof *lk);
                uint32_t (*ix)[2] = realloc(f->ix, cap * sizeof *ix);
                VertexAttr (*at)[NV_VERTEX_ATTRS] = realloc(f->attr,
                                                            cap * sizeof *at);
                uint8_t *il = realloc(f->inl, cap);
                uint16_t *pg = realloc(f->prog, cap * sizeof *pg);
                uint64_t *vh = realloc(f->vh, cap * sizeof *vh);
                float (*sp)[3] = realloc(f->spos, cap * sizeof *sp);
                uint8_t *hd = realloc(f->held, cap);
                uint32_t (*iv)[2] = realloc(f->iv, cap * sizeof *iv);
                uint32_t (*sh)[3] = realloc(f->shape, cap * sizeof *sh);
                if (iv)
                    f->iv = iv;
                if (sh)
                    f->shape = sh;
                if (sp)
                    f->spos = sp;
                if (hd)
                    f->held = hd;
                if (pg)
                    f->prog = pg;
                if (vh)
                    f->vh = vh;
                if (pt)
                    f->part = pt;
                if (lk)
                    f->loose = lk;
                if (ix)
                    f->ix = ix;
                if (at)
                    f->attr = at;
                if (il)
                    f->inl = il;
                if (!pt || !lk || !ix || !at || !il || !pg || !vh || !sp || !hd
                    || !iv || !sh)
                    p = NULL;
            }
            if (!k || !c || !p) {
                f->overflow = 1;
                return;
            }
            f->capdraws = cap;
        }
        f->key[f->ndraws] = draw_key_loose(f->loose[f->ndraws]);
        f->prog[f->ndraws] = s_texwrap ? prog_info() : PROG_NONE;
        f->vh[f->ndraws] = s_vcheck ? vtx_hash() : 0;
        spos_note(f->spos[f->ndraws], f->ndraws);
        f->held[f->ndraws] = (uint8_t)s_hold;
        {
            /* Its index list and arrays, for the union below
             * (nv2a_interp_after_draw). */
            uint32_t n = g_pb.idx_count;
            memcpy(f->attr[f->ndraws], g_pb.attr, sizeof g_pb.attr);
            f->inl[f->ndraws] = (uint8_t)(g_pb.inline_active || g_pb.imm_count
                                          || g_pb.inline_count);
            if (f->nidx + n > f->capidx) {
                size_t cap = f->capidx ? f->capidx * 2 : (1u << 20);
                uint32_t *x;
                while (cap < f->nidx + n)
                    cap *= 2;
                x = realloc(f->idx, cap * 4);
                if (x) {
                    f->idx = x;
                    f->capidx = cap;
                }
            }
            if (f->nidx + n <= f->capidx) {
                memcpy(f->idx + f->nidx, g_pb.idx, (size_t)n * 4);
                f->ix[f->ndraws][0] = (uint32_t)f->nidx;
                f->ix[f->ndraws][1] = n;
                f->nidx += n;
            } else {
                f->ix[f->ndraws][0] = 0;
                f->ix[f->ndraws][1] = 0;
            }
        }
        inline_note(f, f->ndraws);
        {
            uint64_t prog = 0;
            uint32_t count;
            if ((g_pb.xf_mode & 3) == 2)
                nv2a_vsh_decoded(&count, &prog);
            if (s_dump_progs && prog) {
                static uint32_t seen[256];
                static int nseen;
                int i;
                for (i = 0; i < nseen && seen[i] != (uint32_t)prog; i++)
                    ;
                if (i == nseen && nseen < 256) {
                    seen[nseen++] = (uint32_t)prog;
                    fprintf(stderr, "[ITRACE] program %08X:%c", (uint32_t)prog,
                            10);
                    nv2a_vsh_dump_current();
                }
            }
            f->part[f->ndraws][0] = (uint32_t)prog;
            f->part[f->ndraws][1] = g_pb.attr[0].offset;
            f->part[f->ndraws][2] = g_pb.idx_count;
            f->part[f->ndraws][3] = g_pb.prim | nv2a_vsh_cxt_write() << 8
                                  | (g_pb.xf_mode & 3) << 12;
            f->part[f->ndraws][4] = g_pb.texs[0].offset;
            f->part[f->ndraws][5] = g_pb.color_offset;
            f->shape[f->ndraws][0] = g_pb.pitch << 16 | (g_pb.format & 0xFFFF);
            f->shape[f->ndraws][1] = g_pb.clip_w << 16 | (g_pb.clip_h & 0xFFFF);
            f->shape[f->ndraws][2] = g_pb.clip_x << 16 | (g_pb.clip_y & 0xFFFF);
        }
        memcpy(f->consts[f->ndraws], nv2a_vsh_constants_all(),
               sizeof f->consts[0]);
        f->ndraws++;
    }
}

/* Sort (key, index) pairs: the draws of each key in their order. */
typedef struct { uint64_t key; uint32_t i; } KeyIdx;

static int cmp_keyidx(const void *a, const void *b)
{
    const KeyIdx *x = a, *y = b;
    if (x->key != y->key)
        return x->key < y->key ? -1 : 1;
    return x->i < y->i ? -1 : x->i > y->i;
}

static KeyIdx *s_ka, *s_kb;

/* Nearest-constants pairing (RECOMP_INTERP_NEAREST, on): the draws of one
 * key in both frames are paired by how alike their constants are, nearest
 * first, not by their order. One mesh drawn several times (Conker's menu
 * room: one model eight times in a row) comes in another order once the
 * camera turns, and by order copy 3 paired with copy 5: matrices "jumped",
 * drawn unblended among blended ones (doubled heads, a candle left behind).
 * Only the registers that vary within the group count (the per-object ones;
 * the camera's are the same for all), each component as
 * |a - b| / (1 + |a| + |b|). Groups bigger than NEAR_MAX x NEAR_MAX pair by
 * order. */
#define NEAR_MAX 64
static uint8_t *s_taken;                /* below: prev's draws paired */
typedef struct { float d; uint16_t a, b; } NearCand;
static NearCand s_near_c[NEAR_MAX * NEAR_MAX];
static uint64_t s_near_groups, s_near_moved;

/* How unlike two draws' constants are: the sum over the components that
 * differ of |a - b| / (1 + |a| + |b|), over 16 (a whole four-row matrix
 * changed completely counts about 1). Small for one object moved; big for
 * two different objects (other bones, another place). */
static float draw_dist(const float (*a)[4], const float (*b)[4],
                       const uint64_t *reads)
{
    uint32_t r, c;
    float d = 0.0f;

    for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
        if (reads && !(reads[r >> 6] >> (r & 63) & 1)) {
            if (!(reads[r >> 6] >> (r & 63)))
                r |= 63;                /* none left in this word */
            continue;
        }
        if (!memcmp(a[r], b[r], 16))
            continue;
        for (c = 0; c < 4; c++) {
            float e = fabsf(a[r][c] - b[r][c])
                      / (1.0f + fabsf(a[r][c]) + fabsf(b[r][c]));
            d += isfinite(e) ? e : 1.0f;
        }
    }
    return d / 16.0f;
}

/* s_loose_max: above (switches) */
static uint64_t s_loose_refused;

/* N's draw ia paired with N-1's ib by key k (0 strict, 1-2 loose): 1, or 0
 * when a loose pair is too unlike (two different objects that only share
 * a program: a character coming into view paired with another, drawn
 * halfway between them). */
static uint32_t s_dhist[2][8];          /* strict / loose pairs by distance */

/* The frame's yardsticks for refusing pairs (pair_refuse): each program's
 * median strict-pair distance (-1: none), and the median screen move. In a
 * camera turn every ground piece's constants change a lot (point lights in
 * view space swing round), so a fixed limit refused them all: drawn
 * unblended beside blended neighbours, the ground cracked white. A pair is
 * refused only when it is far less alike than its program's typical one. */
static float s_prog_med[PROG_MAX];
static float s_sd_med;

static float pair_limit(const Frame *f, uint32_t ia, float abs_max)
{
    float m = f->prog[ia] != PROG_NONE ? s_prog_med[f->prog[ia]] : -1.0f;
    return m >= 0.0f && 4.0f * m > abs_max ? 4.0f * m : abs_max;
}

/* RECOMP_INTERP_NEARCAM (on; the depth ratio, 0 = off): a pair whose first
 * vertex is behind the camera in one frame and in front in the other, or
 * whose depth (w) changed more than this many times over, is at the camera
 * in one of them. Blended, its vertices pass through the camera plane in
 * the in-between and blow up across the picture (the main menu's board
 * zoom: a fur character beside the lens filled the middle picture). Such a
 * pair is not made; each frame draws it as it was. */
static int near_cam(const Frame *f, const Frame *prev, uint32_t ia,
                    uint32_t ib)
{
    float a, b;
    if (s_nearcam <= 0.0f || !f->spos || !prev->spos || ia >= SPOS_MAX_DRAWS
        || ib >= SPOS_MAX_DRAWS)
        return 0;
    a = f->spos[ia][2];
    b = prev->spos[ib][2];
    if (a == 0.0f || b == 0.0f)
        return 0;                       /* not known */
    if ((a < 0.0f) != (b < 0.0f))
        return 1;
    if (a < 0.0f)
        return 0;                       /* behind in both */
    return a > s_nearcam * b || b > s_nearcam * a;
}

static float spos_limit(void)
{
    return 4.0f * s_sd_med > s_spos_max ? 4.0f * s_sd_med : s_spos_max;
}

/* Night 5: a CPU-written single quad on both sides (a menu's sprite) skips
 * the screen-move refusal: the pause board's prompts and icons swing 40-80 %
 * of the picture a frame as it opens, over a still world (median ~0), and
 * unpaired they stayed at their frame's place while the text beside them
 * moved. Their own blend (inline_blend's quad rule) still checks the move
 * against their size. OFF by default (RECOMP_INTERP_QUAD_PAIR=1): in a
 * conversation, as a reply bubble went away, the Queen Bee's bubble paired
 * with it and slid away from her text in the in-between (cutscene Windmill 2;
 * the pairing takes the first of identical quads, not the nearest). */
static int quad_pair(const Frame *f, const Frame *prev, uint32_t ia,
                     uint32_t ib)
{
    return s_quad_rule && s_quad_pair && !f->part[ia][1] && !prev->part[ib][1]
        && f->part[ia][2] == 4 && prev->part[ib][2] == 4;
}

/* N's draw ia paired with N-1's ib by key k (0 strict, 1-2 loose): 1, or 0
 * when a loose pair is too unlike (pair_limit, spos_limit). Strict pairs
 * are all made, and refused afterwards with the frame's medians
 * (pair_refuse). */
static int pair_set(Frame *f, const Frame *prev, uint32_t ia, uint32_t ib,
                    int k)
{
    if (k) {
        float d = draw_dist((const float (*)[4])f->consts[ia],
                            (const float (*)[4])prev->consts[ib],
                            f->prog[ia] != PROG_NONE
                            ? s_prog[f->prog[ia]].reads : NULL);
        float sd = spos_dist(f, prev, ia, ib);
        /* CPU-written vertices on both sides (attr0 0), a count more
         * than 8x the other is another mesh: the main
         * menu's fur (1404 vertices) paired with a 24-vertex draw took its
         * matrices and streaked across the middle picture
         * (RECOMP_INTERP_LOOSE_COUNT=0: off). */
        /* CPU-written on both sides only: a level piece seen in one
         * frame pairs loosely with another piece of its program, which
         * still moves it with the camera; refusing those cracked the
         * field's cliff white at 16:9 (2026-11-15). */
        uint32_t na = f->part[ia][2], nb = prev->part[ib][2];
        int counts_off = s_loose_count && !f->part[ia][1] && !prev->part[ib][1]
                         && na && nb && (na > 8 * nb || nb > 8 * na);
        int refuse = d > pair_limit(f, ia, s_loose_max)
                     || (s_spos_max > 0.0f && sd > spos_limit()
                         && !quad_pair(f, prev, ia, ib)) || counts_off
                     || near_cam(f, prev, ia, ib);
        if (s_log)
            s_dhist[1][d < 0.01f ? 0 : d < 0.05f ? 1 : d < 0.1f ? 2
                       : d < 0.25f ? 3 : d < 0.5f ? 4 : d < 1.0f ? 5
                       : d < 2.0f ? 6 : 7]++;
        if (s_jumplog)
            fprintf(stderr, "[ILOOSE] flip %u key %d d %.3f sd %.3f prog %08X"
                    " attr0 %08X <- %08X n %u <- %u tex0 %08X target %08X%s%c",
                    g_pb.flips, k, d, sd, f->part[ia][0], f->part[ia][1],
                    prev->part[ib][1], f->part[ia][2], prev->part[ib][2],
                    f->part[ia][4], f->part[ia][5],
                    refuse ? counts_off ? " REFUSED (count)" : " REFUSED"
                           : "", 10);
        if (refuse) {
            s_loose_refused++;
            return 0;
        }
    }
    f->pair[ia] = (int32_t)ib;
    s_taken[ib] = 1;
    return 1;
}

static int cmp_near(const void *x, const void *y)
{
    float a = ((const NearCand *)x)->d, b = ((const NearCand *)y)->d;
    return a < b ? -1 : a > b;
}

/* Pairs the group s_ka[a0..a1) with s_kb[b0..b1); the draws paired. */
/* The registers the copy test (pair_nearest) looks at: those that tell the
 * copies apart -- that vary among the group's draws in either frame (each
 * bottle's own matrix) -- and that the program reads; or every register with
 * RECOMP_INTERP_COPY_READS=0 (before 2026-11-22). Every register included
 * the camera, the same in every copy: in a fast turn (over 30 degrees a
 * frame) whole groups of a ground piece's passes and Conker's were refused
 * as "crossed copies", found no partner and nothing to borrow the camera
 * from, and stayed where their own frame drew them: holes along every edge
 * they share, Conker left behind. */
static uint64_t s_copy_mask[3];

static const uint64_t *copy_reads(const Frame *f, uint32_t j,
                                  const uint8_t *vary)
{
    static int on = -1;
    uint32_t r;
    if (on < 0) {
        const char *e = getenv("RECOMP_INTERP_COPY_READS");
        on = !(e && *e == '0');
    }
    if (!on)
        return NULL;
    s_copy_mask[0] = s_copy_mask[1] = s_copy_mask[2] = 0;
    for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
        if (vary[r])
            s_copy_mask[r >> 6] |= 1ull << (r & 63);
    if (f->prog[j] != PROG_NONE)
        for (r = 0; r < 3; r++)
            s_copy_mask[r] &= s_prog[f->prog[j]].reads[r];
    return s_copy_mask;
}

/* Below (with mats_jumped); declared before its first use here (night 5:
 * MSVC only warned, GCC refuses an undeclared function). */
static int mats_jumped_in(const float (*a)[4], const float (*b)[4],
                          const uint64_t *reads);

static uint32_t pair_nearest(Frame *f, const Frame *prev, uint32_t a0,
                             uint32_t a1, uint32_t b0, uint32_t b1, int kk)
{
    static uint8_t vary[NV2A_VSH_CONSTANTS];
    static uint16_t rows[NV2A_VSH_CONSTANTS];
    static uint8_t useda[NEAR_MAX], usedb[NEAR_MAX];
    const float (*ref)[4] = (const float (*)[4])f->consts[s_ka[a0].i];
    uint32_t na = a1 - a0, nb = b1 - b0, nr = 0, n = 0, r, x, y, c, paired = 0;
    const uint64_t *cmask;

    for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
        vary[r] = 0;
        for (x = a0 + 1; x < a1 && !vary[r]; x++)
            vary[r] = memcmp(f->consts[s_ka[x].i][r], ref[r], 16) != 0;
        for (x = b0 + 1; x < b1 && !vary[r]; x++)
            vary[r] = memcmp(prev->consts[s_kb[x].i][r],
                             prev->consts[s_kb[b0].i][r], 16) != 0;
        if (vary[r])
            rows[nr++] = (uint16_t)r;
    }
    for (x = 0; x < na; x++)
        for (y = 0; y < nb; y++) {
            const float (*p)[4] = (const float (*)[4])f->consts[s_ka[a0 + x].i];
            const float (*q)[4] = (const float (*)[4])prev->consts[s_kb[b0 + y].i];
            float d = 0.0f;
            for (r = 0; r < nr; r++)
                for (c = 0; c < 4; c++) {
                    float u = p[rows[r]][c], v = q[rows[r]][c];
                    float e = fabsf(u - v) / (1.0f + fabsf(u) + fabsf(v));
                    d += isfinite(e) ? e : 1.0f;
                }
            /* Ties (nothing varies) keep the order. */
            s_near_c[n].d = d + (float)(x > y ? x - y : y - x) * 1e-6f;
            s_near_c[n].a = (uint16_t)x;
            s_near_c[n].b = (uint16_t)y;
            n++;
        }
    qsort(s_near_c, n, sizeof *s_near_c, cmp_near);
    memset(useda, 0, na);
    memset(usedb, 0, nb);
    cmask = copy_reads(f, s_ka[a0].i, vary);
    for (x = 0; x < n && paired < na && paired < nb; x++) {
        const NearCand *k = &s_near_c[x];
        if (useda[k->a] || usedb[k->b])
            continue;
        /* Copies of one mesh (more than one draw on a side): a pair whose
         * matrices jumped is two different copies. The main menu's bar
         * shelves: a row of ten bottles off the picture's left in one frame,
         * another row off its right in the frame before, paired anyway as
         * the nearest left; each bottle stretched across the middle
         * picture. A lone draw that spins (It's War's valve) still pairs.
         * RECOMP_INTERP_COPY_JUMP=0: off. */
        if (s_copy_jump && (na > 1 || nb > 1)
            && mats_jumped_in((const float (*)[4])f->consts[s_ka[a0 + k->a].i],
                              (const float (*)[4])prev->consts[s_kb[b0 + k->b].i],
                              cmask)) {
            s_copy_refused++;
            continue;
        }
        if (!pair_set(f, prev, s_ka[a0 + k->a].i, s_kb[b0 + k->b].i, kk))
            continue;
        useda[k->a] = usedb[k->b] = 1;
        paired++;
        s_near_moved += k->a != k->b;
    }
    s_near_groups++;
    return paired;
}
static uint32_t s_kcap;

/* Whether the registers rows marks jumped between a and b. A row whose
 * x, y, z is a unit vector in both (a rotation's row) turned by more than 30
 * degrees (a camera turning fast does 12 a frame): 1. With all (only the
 * camera's shared rows): a projection-like row (one or two values, 1.5-100)
 * scaled by more than half, 2; a translation (|v| >= 100) moved by more than
 * half the largest translation among those rows, 3. 0 = no jump. Colours,
 * fog and light values are left out: they flicker (It's War's gunfire). */
static int pair_jumped(const float (*a)[4], const float (*b)[4],
                       const uint8_t *rows, int all)
{
    uint32_t r, c;
    float tmax = 0.0f;

    if (all)
        for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
            for (c = 0; rows[r] && c < 4; c++) {
                if (fabsf(a[r][c]) >= 100.0f && fabsf(a[r][c]) > tmax)
                    tmax = fabsf(a[r][c]);
                if (fabsf(b[r][c]) >= 100.0f && fabsf(b[r][c]) > tmax)
                    tmax = fabsf(b[r][c]);
            }
    for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
        float la, lb, d;
        int nz = 0;
        if (!rows[r] || !memcmp(a[r], b[r], sizeof a[r]) || all_zero(a[r])
            || all_zero(b[r]))
            continue;
        la = a[r][0] * a[r][0] + a[r][1] * a[r][1] + a[r][2] * a[r][2];
        lb = b[r][0] * b[r][0] + b[r][1] * b[r][1] + b[r][2] * b[r][2];
        if (la > 0.9f && la < 1.1f && lb > 0.9f && lb < 1.1f) {
            d = (a[r][0] * b[r][0] + a[r][1] * b[r][1] + a[r][2] * b[r][2])
                / sqrtf(la * lb);
            if (d < 0.866f)
                return 1;
        }
        if (!all)
            continue;
        for (c = 0; c < 4; c++)
            nz += a[r][c] != 0.0f;
        for (c = 0; c < 4; c++) {
            float x = a[r][c], y = b[r][c], ax = fabsf(x), ay = fabsf(y);
            if (!isfinite(x) || !isfinite(y) || (ax <= 1.5f && ay <= 1.5f))
                continue;
            if (ax < 100.0f && ay < 100.0f) {
                if (nz <= 2 && fabsf(y - x) > (ax > ay ? ax : ay) / 2.0f)
                    return 2;
            } else if (fabsf(y - x) > tmax / 2.0f) {
                return 3;
            }
        }
    }
    return 0;
}

/* The rows of a draw's matrices that jumped between a and b, as mats_jumped
 * finds them, marked in keep (cleared first): the number of matrices. */
static int mats_jumped_rows(const float (*a)[4], const float (*b)[4],
                            uint8_t *keep)
{
    uint32_t r, k;
    int n = 0;

    memset(keep, 0, NV2A_VSH_CONSTANTS);
    for (r = 0; r + 2 < NV2A_VSH_CONSTANTS; r++) {
        float ta[3], tb[3], la = 0, lb = 0, d = 0;
        int unit = 1, turned = 0;
        for (k = 0; k < 3 && unit; k++) {
            const float *x = a[r + k], *y = b[r + k];
            float lx = x[0] * x[0] + x[1] * x[1] + x[2] * x[2];
            float ly = y[0] * y[0] + y[1] * y[1] + y[2] * y[2];
            if (!(lx > 0.9f && lx < 1.1f && ly > 0.9f && ly < 1.1f)) {
                unit = 0;
                break;
            }
            if ((x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) / sqrtf(lx * ly)
                < 0.866f)
                turned = 1;
            ta[k] = x[3];
            tb[k] = y[3];
        }
        if (!unit)
            continue;
        if (!turned) {
            for (k = 0; k < 3; k++) {
                la += ta[k] * ta[k];
                lb += tb[k] * tb[k];
                d += (tb[k] - ta[k]) * (tb[k] - ta[k]);
            }
            la = sqrtf(la > lb ? la : lb);
            d = sqrtf(d);
            turned = d > 100.0f && d > la / 2.0f;
        }
        if (turned) {
            keep[r] = keep[r + 1] = keep[r + 2] = 1;
            n++;
        }
        r += 2;                         /* past this matrix */
    }
    return n;
}

/* Whether a draw's matrices jumped between a and b: each run of three rows
 * whose x, y, z are unit vectors in both (a rotation, the translation in w:
 * camera, object, bone) turned by more than 30 degrees in a row, or had its
 * translation (the three w) move by more than half its length and more than
 * 100 units. A character put somewhere else between two shots, a camera cut
 * this draw sees, a fast spin. */
static int mats_jumped_in(const float (*a)[4], const float (*b)[4],
                          const uint64_t *reads);

static int mats_jumped(const float (*a)[4], const float (*b)[4])
{
    return mats_jumped_in(a, b, NULL);
}

/* As mats_jumped, only matrices whose three rows the program reads (reads:
 * its s_prog bits; NULL = every register). */
static int mats_jumped_in(const float (*a)[4], const float (*b)[4],
                          const uint64_t *reads)
{
    uint32_t r, k;

    for (r = 0; r + 2 < NV2A_VSH_CONSTANTS; r++) {
        float ta[3], tb[3], la = 0, lb = 0, d = 0;
        int unit = 1, turned = 0;
        if (reads)
            for (k = 0; k < 3; k++)
                if (!(reads[(r + k) >> 6] >> ((r + k) & 63) & 1))
                    unit = 0;
        for (k = 0; k < 3 && unit; k++) {
            const float *x = a[r + k], *y = b[r + k];
            float lx = x[0] * x[0] + x[1] * x[1] + x[2] * x[2];
            float ly = y[0] * y[0] + y[1] * y[1] + y[2] * y[2];
            if (!(lx > 0.9f && lx < 1.1f && ly > 0.9f && ly < 1.1f)) {
                unit = 0;
                break;
            }
            if ((x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) / sqrtf(lx * ly)
                < 0.866f)
                turned = 1;
            ta[k] = x[3];
            tb[k] = y[3];
        }
        if (!unit)
            continue;
        if (turned)
            return 1;
        for (k = 0; k < 3; k++) {
            la += ta[k] * ta[k];
            lb += tb[k] * tb[k];
            d += (tb[k] - ta[k]) * (tb[k] - ta[k]);
        }
        la = sqrtf(la > lb ? la : lb);
        d = sqrtf(d);
        if (d > 100.0f && d > la / 2.0f)
            return 2;
        r += 2;                         /* past this matrix */
    }
    return 0;
}

/* Whether the camera jumped between prev and f: the registers nearly every
 * paired draw shares, in both frames, and that changed (the camera's
 * matrices: the same in every draw of a frame), by pair_jumped. Without
 * such registers: no (the title's own cut marker still counts). */
static int camera_jumped(const Frame *f, const Frame *prev)
{
    static uint32_t same[NV2A_VSH_CONSTANTS];
    static uint8_t rows[NV2A_VSH_CONSTANTS];
    uint32_t j, r, n = 0, nrows = 0;
    int32_t j0 = -1;
    int why;

    memset(same, 0, sizeof same);
    /* The reference: a paired draw from the middle of the frame (the first
     * ones are often a shadow picture, drawn from the light). */
    for (j = f->ndraws / 2; j < f->ndraws && j0 < 0; j++)
        if (f->pair[j] >= 0)
            j0 = (int32_t)j;
    for (j = 0; j < f->ndraws && j0 < 0; j++)
        if (f->pair[j] >= 0)
            j0 = (int32_t)j;
    for (j = 0; j < f->ndraws; j++) {
        int32_t pj = f->pair[j];
        if (pj < 0)
            continue;
        n++;
        for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
            if (!memcmp(f->consts[j][r], f->consts[j0][r], 16)
                && !memcmp(prev->consts[pj][r], prev->consts[f->pair[j0]][r],
                           16))
                same[r]++;
    }
    if (j0 < 0 || n < 8)
        return 0;
    for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
        rows[r] = same[r] * 10 >= n * 8
                  && memcmp(f->consts[j0][r], prev->consts[f->pair[j0]][r], 16);
        nrows += rows[r];
    }
    /* A camera is at least a 3-row view matrix (Uga Buga shares 2 rows of
     * something else, which jumped in half its frames). */
    why = nrows >= 3
          ? pair_jumped((const float (*)[4])prev->consts[f->pair[j0]],
                        (const float (*)[4])f->consts[j0], rows, 1) : 0;
    {
        /* The eye itself: from three shared rows that are a rotation in
         * both frames (the view matrix, translation in w), eye = -sum t_i
         * R_i. A step far beyond the last one (more than 60 units and 4x
         * the last + 20) is a cut: Conker past a wall, the camera snapping
         * close, sat an in-between camera where neither frame drew. */
        static float vlast[3];
        static int have;
        const float (*a)[4] = (const float (*)[4])prev->consts[f->pair[j0]];
        const float (*b)[4] = (const float (*)[4])f->consts[j0];
        uint32_t r0;
        for (r0 = 0; r0 + 2 < NV2A_VSH_CONSTANTS; r0++) {
            float ea[3] = {0, 0, 0}, eb[3] = {0, 0, 0}, v[3], vl, ll;
            uint32_t i, c;
            int ok = rows[r0] && rows[r0 + 1] && rows[r0 + 2];
            for (i = 0; ok && i < 3; i++) {
                float la = len3(a[r0 + i]), lb = len3(b[r0 + i]);
                ok = la > 0.98f && la < 1.02f && lb > 0.98f && lb < 1.02f;
            }
            if (!ok)
                continue;
            for (i = 0; i < 3; i++)
                for (c = 0; c < 3; c++) {
                    ea[c] -= a[r0 + i][3] * a[r0 + i][c];
                    eb[c] -= b[r0 + i][3] * b[r0 + i][c];
                }
            for (c = 0; c < 3; c++)
                v[c] = eb[c] - ea[c];
            vl = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            ll = sqrtf(vlast[0] * vlast[0] + vlast[1] * vlast[1]
                       + vlast[2] * vlast[2]);
            /* Opt-in (RECOMP_INTERP_EYECUT=1): in Sunny Days the rows at
             * c96 gave 80-100 units a frame while running, so they are not
             * a pure view matrix there; unverified. */
            if (have && !why && vl > 60.0f && vl > 4.0f * ll + 20.0f
                && getenv("RECOMP_INTERP_EYECUT"))
                why = 4;
            if (s_log >= 2)
                fprintf(stderr, "[IEYE] flip %u rows c%u: eye %.1f,%.1f,%.1f"
                        " step %.1f (last %.1f)%c", g_pb.flips, r0, eb[0],
                        eb[1], eb[2], vl, ll, 10);
            memcpy(vlast, v, sizeof v);
            have = 1;
            break;
        }
    }

    if (s_log >= 2) {
        /* RECOMP_INTERP_LOG=2: the camera's change every frame. */
        const float (*a)[4] = (const float (*)[4])prev->consts[f->pair[j0]];
        const float (*b)[4] = (const float (*)[4])f->consts[j0];
        float rot = 0, tr = 0, tmax = 0, sc = 0;
        uint32_t c;
        for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
            for (c = 0; rows[r] && c < 4; c++) {
                float x = a[r][c], y = b[r][c], m = fabsf(x) > fabsf(y)
                                                    ? fabsf(x) : fabsf(y);
                if (m <= 1.5f) {
                    if (fabsf(y - x) > rot) rot = fabsf(y - x);
                } else if (m < 100.0f) {
                    if (fabsf(y - x) / m > sc) sc = fabsf(y - x) / m;
                } else {
                    if (m > tmax) tmax = m;
                    if (fabsf(y - x) > tr) tr = fabsf(y - x);
                }
            }
        static uint8_t all[NV2A_VSH_CONSTANTS];
        uint32_t changed = 0, jumped = 0;
        if (!all[0])
            memset(all, 1, sizeof all);
        for (j = 0; j < f->ndraws; j++) {
            int32_t pj = f->pair[j];
            if (pj < 0 || !memcmp(f->consts[j], prev->consts[pj],
                                   sizeof f->consts[j]))
                continue;
            changed++;
            jumped += pair_jumped((const float (*)[4])prev->consts[pj],
                                  (const float (*)[4])f->consts[j], all, 0) != 0;
        }
        fprintf(stderr, "[ICAM] flip %u: rows %u, turn %.3f, scale %.3f, move"
                " %.1f of %.1f%s; pairs jumped %u of %u changed%c", g_pb.flips,
                nrows, rot, sc, tr, tmax, why ? " CUT" : "", jumped, changed,
                10);
    }
    if (why && s_log)
        fprintf(stderr, "[ICUT] flip %u: camera jumped (%s, %u shared"
                " registers)%c", g_pb.flips, why == 1 ? "turned"
                : why == 2 ? "projection" : why == 3 ? "moved"
                : why == 4 ? "eye jumped" : "?", nrows, 10);
    return why != 0;
}

static uint8_t *s_taken;                /* prev's draws already paired */
static uint32_t s_taken_cap;

/* One pass of pairing on the draws still without a pair, by key k: 0 the
 * strict key, 1-2 the loose ones. The draws paired. */
static uint32_t pair_pass(Frame *f, const Frame *prev, int k);

/* f->pair from prev; the number of draws paired. */
typedef struct { uint16_t prog; float d; } ProgDist;

static int cmp_progdist(const void *x, const void *y)
{
    const ProgDist *a = x, *b = y;
    if (a->prog != b->prog)
        return a->prog < b->prog ? -1 : 1;
    return a->d < b->d ? -1 : a->d > b->d;
}

static int cmp_float(const void *x, const void *y)
{
    float a = *(const float *)x, b = *(const float *)y;
    return a < b ? -1 : a > b;
}

/* After the strict pass: the frame's medians (s_prog_med, s_sd_med), then
 * the strict pairs far less alike than their program's typical one
 * (RECOMP_INTERP_PAIR_MAX, at least, 1.0), or whose first vertex moved far
 * more across the picture than the frame's typical one
 * (RECOMP_INTERP_SPOS_MAX, at least, 0.3), unpaired: one mesh in two unlike
 * places (a model reused, a teleport, identical bottles leaving and coming
 * in) flew through the picture. The draws unpaired. */
/* Moves that disagree with their neighbours (RECOMP_INTERP_COH=0.2 turns it on, off by default; the
 * least move refused, 0 = off): each pair's first vertex's move on the
 * picture against the median move of the paired draws drawn just before
 * and after it on the same target (a character's other pieces, the room
 * around a prop). A camera turn moves them all alike, so a pair crossed
 * between two copies of one mesh (Conker's bar room: one character's
 * bottle paired with another's, a bottle flying through the middle
 * picture) stands out where the frame-wide median (spos_limit) cannot see
 * it. */
#define COH_W 10
static float (*s_mv)[2];
static uint8_t *s_mv_ok;
static uint32_t s_mv_cap;

static int cmp_float(const void *x, const void *y);

static void coh_moves(const Frame *f, const Frame *prev)
{
    uint32_t j;

    if (s_coh_min <= 0.0f || !f->spos || !prev->spos)
        return;
    if (s_mv_cap < f->ndraws) {
        float (*m)[2] = realloc(s_mv, f->ndraws * sizeof *m);
        uint8_t *o = realloc(s_mv_ok, f->ndraws);
        if (m) s_mv = m;
        if (o) s_mv_ok = o;
        if (!m || !o)
            return;
        s_mv_cap = f->ndraws;
    }
    for (j = 0; j < f->ndraws; j++) {
        int32_t pj = f->pair[j];
        const float *a, *b;
        s_mv_ok[j] = 0;
        if (pj < 0 || j >= SPOS_MAX_DRAWS || (uint32_t)pj >= SPOS_MAX_DRAWS)
            continue;
        a = prev->spos[pj];
        b = f->spos[j];
        if (!(a[2] > 0.0f) || !(b[2] > 0.0f) || a[0] < -1.0f || a[0] > 2.0f || a[1] < -1.0f
            || a[1] > 2.0f || b[0] < -1.0f || b[0] > 2.0f || b[1] < -1.0f
            || b[1] > 2.0f)
            continue;
        s_mv[j][0] = b[0] - a[0];
        s_mv[j][1] = b[1] - a[1];
        s_mv_ok[j] = 1;
    }
}

/* 1 when draw j's move is far from its neighbours' (coh_moves first). */
static int coh_off(const Frame *f, const Frame *prev, uint32_t j)
{
    float xs[2 * COH_W], ys[2 * COH_W], ds[2 * COH_W], mx, my, dev, spread;
    uint32_t k, lo, hi, n = 0;

    if (s_coh_min <= 0.0f || !s_mv_ok || j >= s_mv_cap || !s_mv_ok[j])
        return 0;
    /* Only a draw near the picture in both frames (as spos_dist): a big
     * mesh's first vertex beside the camera swings far for a small turn. */
    if (spos_dist(f, prev, j, (uint32_t)f->pair[j]) < 0.0f)
        return 0;
    lo = j > COH_W ? j - COH_W : 0;
    hi = j + COH_W < f->ndraws ? j + COH_W : f->ndraws - 1;
    for (k = lo; k <= hi; k++)
        if (k != j && s_mv_ok[k] && f->part[k][5] == f->part[j][5]) {
            xs[n] = s_mv[k][0];
            ys[n] = s_mv[k][1];
            n++;
        }
    if (n < 3)
        return 0;
    {
        float sx[2 * COH_W], sy[2 * COH_W];
        memcpy(sx, xs, n * sizeof *sx);
        memcpy(sy, ys, n * sizeof *sy);
        qsort(sx, n, sizeof *sx, cmp_float);
        qsort(sy, n, sizeof *sy, cmp_float);
        mx = sx[n / 2];
        my = sy[n / 2];
    }
    for (k = 0; k < n; k++)
        ds[k] = sqrtf((xs[k] - mx) * (xs[k] - mx) + (ys[k] - my) * (ys[k] - my));
    qsort(ds, n, sizeof *ds, cmp_float);
    spread = ds[n / 2];
    dev = sqrtf((s_mv[j][0] - mx) * (s_mv[j][0] - mx)
                + (s_mv[j][1] - my) * (s_mv[j][1] - my));
    if (s_jumplog && dev > 0.1f)
        fprintf(stderr, "[ICOH] flip %u draw %u pair %d prog %08X attr0 %08X n %u"
                " tex0 %08X: %.3f,%.3f -> %.3f,%.3f move %.3f,%.3f, neighbours"
                " %.3f,%.3f (%u, spread %.3f) off %.3f%s%c", g_pb.flips, j,
                f->pair[j], f->part[j][0], f->part[j][1], f->part[j][2],
                f->part[j][4], prev->spos[f->pair[j]][0],
                prev->spos[f->pair[j]][1], f->spos[j][0], f->spos[j][1],
                s_mv[j][0], s_mv[j][1], mx, my, n, spread, dev,
                dev > s_coh_min && dev > 4.0f * spread + 0.05f ? " REFUSED"
                                                                : "", 10);
    return dev > s_coh_min && dev > 4.0f * spread + 0.05f;
}

static uint32_t pair_refuse(Frame *f, const Frame *prev)
{
    static ProgDist *pd;
    static float *dd, *sds;
    static uint32_t cap;
    uint32_t j, n = 0, ns = 0, a, b, refused = 0;

    for (j = 0; j < PROG_MAX; j++)
        s_prog_med[j] = -1.0f;
    s_sd_med = 0.0f;
    if (cap < f->ndraws) {
        ProgDist *x = realloc(pd, f->ndraws * sizeof *x);
        float *y = realloc(dd, f->ndraws * sizeof *y);
        float *z = realloc(sds, f->ndraws * sizeof *z);
        if (x) pd = x;
        if (y) dd = y;
        if (z) sds = z;
        if (!x || !y || !z)
            return 0;
        cap = f->ndraws;
    }
    for (j = 0; j < f->ndraws; j++) {
        int32_t pj = f->pair[j];
        float sd;
        dd[j] = 0.0f;
        if (pj < 0)
            continue;
        dd[j] = draw_dist((const float (*)[4])f->consts[j],
                          (const float (*)[4])prev->consts[pj],
                          f->prog[j] != PROG_NONE ? s_prog[f->prog[j]].reads
                                                  : NULL);
        if (s_log)
            s_dhist[0][dd[j] < 0.01f ? 0 : dd[j] < 0.05f ? 1
                       : dd[j] < 0.1f ? 2 : dd[j] < 0.25f ? 3
                       : dd[j] < 0.5f ? 4 : dd[j] < 1.0f ? 5
                       : dd[j] < 2.0f ? 6 : 7]++;
        if (f->prog[j] != PROG_NONE) {
            pd[n].prog = f->prog[j];
            pd[n++].d = dd[j];
        }
        if ((sd = spos_dist(f, prev, j, (uint32_t)pj)) >= 0.0f)
            sds[ns++] = sd;
    }
    qsort(pd, n, sizeof *pd, cmp_progdist);
    for (a = 0; a < n; a = b) {
        for (b = a; b < n && pd[b].prog == pd[a].prog; b++)
            ;
        s_prog_med[pd[a].prog] = pd[a + (b - a) / 2].d;
    }
    if (ns) {
        qsort(sds, ns, sizeof *sds, cmp_float);
        s_sd_med = sds[ns / 2];
        if (s_log >= 2)
            fprintf(stderr, "[ISPOSMED] flip %u: %u draws, screen move median"
                    " %.3f, 75%% %.3f, 90%% %.3f%c", g_pb.flips, ns, s_sd_med,
                    sds[ns * 3 / 4], sds[ns * 9 / 10], 10);
    }
    coh_moves(f, prev);
    for (j = 0; j < f->ndraws; j++) {
        int32_t pj = f->pair[j];
        float sd;
        int why;
        if (pj < 0)
            continue;
        sd = spos_dist(f, prev, j, (uint32_t)pj);
        why = dd[j] > pair_limit(f, j, s_pair_max) ? 1
            : s_spos_max > 0.0f && sd > spos_limit()
              && !quad_pair(f, prev, j, (uint32_t)pj) ? 2
            : coh_off(f, prev, j) ? 3
            : near_cam(f, prev, j, (uint32_t)pj) ? 4 : 0;
        if (!why)
            continue;
        if (s_jumplog)
            fprintf(stderr, "[IREFUSE] flip %u draw %u %s: d %.3f (median %.3f)"
                    " sd %.3f (median %.3f) prog %08X attr0 %08X n %u tex0"
                    " %08X target %08X%c", g_pb.flips, j,
                    why == 1 ? "unlike" : why == 2 ? "moved" : why == 3
                    ? "apart from its neighbours" : "at the camera", dd[j],
                    f->prog[j] != PROG_NONE ? s_prog_med[f->prog[j]] : -1.0f,
                    sd, s_sd_med, f->part[j][0], f->part[j][1], f->part[j][2],
                    f->part[j][4], f->part[j][5], 10);
        if (why == 1)
            s_pair_refused++;
        else if (why == 2)
            s_spos_refused++;
        else if (why == 3)
            s_coh_refused++;
        else
            s_nearcam_refused++;
        s_taken[pj] = 0;
        f->pair[j] = -1;
        refused++;
    }
    return refused;
}

static uint32_t pair_frames(Frame *f, const Frame *prev)
{
    uint32_t i, paired;

    for (i = 0; i < f->ndraws; i++)
        f->pair[i] = -1;
    if (!prev->ndraws || !f->ndraws)
        return 0;
    if (s_taken_cap < prev->ndraws) {
        uint8_t *t = realloc(s_taken, prev->ndraws);
        if (!t)
            return 0;
        s_taken = t;
        s_taken_cap = prev->ndraws;
    }
    memset(s_taken, 0, prev->ndraws);
    paired = pair_pass(f, prev, 0);
    paired -= pair_refuse(f, prev);
    if (s_hold_on) {
        /* Held draws (a game's particles and effects, HOLD_ON .. _OFF):
         * no partner -- each frame's own per-particle values, only the
         * camera borrowed (find_donors), so they follow a turn smoothly
         * without mixing different particles. */
        uint32_t j;
        for (j = 0; j < f->ndraws; j++)
            if (f->held[j] && f->pair[j] >= 0) {
                s_taken[f->pair[j]] = 1;    /* not for a loose pair either */
                f->pair[j] = -1;
                paired--;
            }
    }
    if (!s_strict) {
        uint32_t p1 = pair_pass(f, prev, 1);
        uint32_t p2 = pair_pass(f, prev, 2);
        s_st.loose1 += p1;
        s_st.loose2 += p2;
        paired += p1 + p2;
    }
    return paired;
}

static uint32_t pair_pass(Frame *f, const Frame *prev, int k)
{
    uint32_t i, a, b, na = 0, nb = 0, paired = 0;
    if (s_kcap < f->ndraws || s_kcap < prev->ndraws) {
        uint32_t cap = f->ndraws > prev->ndraws ? f->ndraws : prev->ndraws;
        KeyIdx *x = realloc(s_ka, cap * sizeof *x), *y;
        if (!x)
            return 0;
        s_ka = x;
        y = realloc(s_kb, cap * sizeof *y);
        if (!y)
            return 0;
        s_kb = y;
        s_kcap = cap;
    }
    for (i = 0; i < f->ndraws; i++) {
        if (f->pair[i] >= 0)
            continue;
        s_ka[na].key = k ? f->loose[i][k - 1] : f->key[i];
        s_ka[na++].i = i;
    }
    for (i = 0; i < prev->ndraws; i++) {
        if (s_taken[i])
            continue;
        s_kb[nb].key = k ? prev->loose[i][k - 1] : prev->key[i];
        s_kb[nb++].i = i;
    }
    qsort(s_ka, na, sizeof *s_ka, cmp_keyidx);
    qsort(s_kb, nb, sizeof *s_kb, cmp_keyidx);
    for (a = b = 0; a < na && b < nb; ) {
        uint32_t a1, b1;
        if (s_ka[a].key < s_kb[b].key) {
            a++;
            continue;
        }
        if (s_ka[a].key > s_kb[b].key) {
            b++;
            continue;
        }
        /* A group: the draws of one key in both frames. */
        for (a1 = a; a1 < na && s_ka[a1].key == s_ka[a].key; a1++)
            ;
        for (b1 = b; b1 < nb && s_kb[b1].key == s_kb[b].key; b1++)
            ;
        if (!k && (a1 - a > 1 || b1 - b > 1))
            s_st.dup_draws += a1 - a;
        if (s_nearest && (a1 - a > 1 || b1 - b > 1)
            && a1 - a <= NEAR_MAX && b1 - b <= NEAR_MAX && !s_unique)
            paired += pair_nearest(f, prev, a, a1, b, b1, k);
        else if (!(s_unique && (a1 - a > 1 || b1 - b > 1)))
            for (; a < a1 && b < b1; a++, b++)
                paired += pair_set(f, prev, s_ka[a].i, s_kb[b].i, k);
        a = a1;
        b = b1;
    }
    return paired;
}

static void run_stream(const Frame *f)
{
    size_t i = 0;
    uint32_t e = 0;

    while (i < f->nwords) {
        uint32_t w = f->words[i];
        if (!(++e & 63) && s_q_pending)
            show_due(0);                /* the frame before's last pictures */
        switch (w >> 29) {
        case TAG_METHOD:
            nv2a_pb_exec_method((w >> 16) & 7u, w & 0xFFFFu, f->words[i + 1]);
            i += 2;
            break;
        case TAG_WORDS: {
            uint32_t m = w & 0xFFFFu, n = f->words[i + 1], k;
            const uint32_t *p = f->words + i + 2;
            if (!nv2a_pb_exec_draw_words(m, p, n))
                for (k = 0; k < n; k++)
                    nv2a_pb_exec_method(0, m, p[k]);
            i += 2 + n;
            break;
        }
        case TAG_FLUSH:
            nv2a_pb_merge_flush();
            i++;
            break;
        default:
            return;                     /* cannot happen */
        }
    }
    nv2a_pb_merge_flush();
}

/* Generations of the surfaces carried between frames (NV_INTERP_KEEP):
 * taken at every flip, numbered; s_gen_seq[g] is the flip count generation g
 * was taken at (0: none). A frame starts as the frame before ended. */
static uint32_t s_keep_seq, s_gen_seq[3];
static int s_keep_gen;

static void put_seq(uint32_t seq)
{
    int g;
    for (g = 0; g < 3 && seq; g++)
        if (s_gen_seq[g] == seq) {
            s_be->interp(NV_INTERP_PUT, g);
            return;
        }
}

/* Frame f run again from its start (start_seq: the generation it started
 * from, put back first), each paired draw's constants moved w of the way
 * toward its partner's in frame partner (map: f's draw -> partner's). */
static void replay(Frame *f, Frame *partner, const int32_t *map, float w,
                   uint32_t start_seq, const int32_t *donor)
{
    put_seq(start_seq);
    s_rep_donor = donor;
    if (s_union == 1)
        mark_later_passes(f);           /* every replay: frames are reused */
    memcpy(&g_pb, f->start_pb, sizeof g_pb);
    nv2a_vsh_state_load(f->start_vsh);
    pb_transform_forget();
    s_rep_id++;
    s_hold = 0;
    s_rep_f = f;
    s_rep_prev = partner;
    s_rep_map = map;
    s_rep_j = 0;
    s_rep_t = w;
    s_rep = 1;
    run_stream(f);
    s_rep = 0;
    s_hold = 0;
    pb_transform_forget();
}

static LONGLONG qpc(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static void stats_line(LONGLONG now)
{
    if (!s_log)
        return;
    if (!s_st_at) {
        s_st_at = now + s_freq.QuadPart * 10;
        return;
    }
    if (now < s_st_at)
        return;
    s_st_at = now + s_freq.QuadPart * 10;
    fprintf(stderr, "[INTERP] 10 s: %u frames, %u interpolated, %u cuts"
            " (%u the title's, %u seen), %u too big, %u without the frame"
            " before; %.1f draws a frame, %.1f %%"
            " paired (%.1f %% by the loose keys), %.1f %% of one key drawn"
            " more than once, %llu runs went another way, %llu index unions,"
            " %llu draws jumped (as N), %llu middles from both, %u texture"
            " wraps (%u snapped); replays %.2f"
            " ms a frame"
            " (most %.2f); %u pictures shown, %u late, %u dropped; %.2f pictures"
            " a frame%c",
            s_st.frames, s_st.interpolated, s_st.cuts, s_st.game_cuts,
            s_st.auto_cuts, s_st.overflows,
            s_st.unpaired_frames,
            s_st.frames ? (double)s_st.draws / s_st.frames : 0.0,
            s_st.draws ? 100.0 * (double)s_st.paired / (double)s_st.draws : 0.0,
            s_st.draws ? 100.0 * (double)(s_st.loose1 + s_st.loose2)
                         / (double)s_st.draws : 0.0,
            s_st.draws ? 100.0 * (double)s_st.dup_draws / (double)s_st.draws
                       : 0.0,
            (unsigned long long)s_st.diverged,
            (unsigned long long)s_st.unions,
            (unsigned long long)s_st.teleports,
            (unsigned long long)s_st.both, s_wraps, s_wrap_snaps,
            s_st.interpolated ? s_st.replay_ms / s_st.interpolated : 0.0,
            s_st.replay_max, s_st.shown, s_st.late, s_st.dropped,
            s_st.interpolated ? (double)s_st.pics / s_st.frames : 0.0, 10);
    if (s_vcheck)
        fprintf(stderr, "[INTERP] %u replayed draws read vertices changed since"
                " they were recorded%c", s_vdiff, 10);
    fprintf(stderr, "[INTERP] nearest pairing: %llu groups, %llu draws paired"
            " out of order; %llu strict and %llu loose pairs refused as too"
            " unlike, %llu as moved across the picture, %llu as moved apart"
            " from their neighbours, %llu copies as jumped, %llu at the camera;"
            " %u held draws; %u"
            " unpaired draws moved with the camera; %u"
            " turned matrices kept their size%c",
            (unsigned long long)s_near_groups,
            (unsigned long long)s_near_moved,
            (unsigned long long)s_pair_refused,
            (unsigned long long)s_loose_refused,
            (unsigned long long)s_spos_refused,
            (unsigned long long)s_coh_refused,
            (unsigned long long)s_copy_refused,
            (unsigned long long)s_nearcam_refused, s_held, s_borrowed,
            s_rot_fixed, 10);
    if (s_inline)
        fprintf(stderr, "[INTERP] CPU-written vertices: %llu draws moved"
                " part-way vertex by vertex, %llu by their centre (%llu of"
                " them not one move); left as drawn: %llu moved too far, %llu"
                " other%c",
                (unsigned long long)s_ib_done, (unsigned long long)s_ib_shift,
                (unsigned long long)s_ib_shape, (unsigned long long)s_ib_far,
                (unsigned long long)s_ib_other, 10);
    s_ib_done = s_ib_shift = s_ib_shape = s_ib_far = s_ib_other = 0;
    s_borrowed = 0;
    s_pair_refused = s_spos_refused = s_coh_refused = s_copy_refused =
        s_nearcam_refused = 0;
    s_held = 0;
    fprintf(stderr, "[INTERP] pair distances <.01 <.05 <.1 <.25 <.5 <1 <2"
            " more: strict %u %u %u %u %u %u %u %u, loose %u %u %u %u %u %u"
            " %u %u%c", s_dhist[0][0], s_dhist[0][1], s_dhist[0][2],
            s_dhist[0][3], s_dhist[0][4], s_dhist[0][5], s_dhist[0][6],
            s_dhist[0][7], s_dhist[1][0], s_dhist[1][1], s_dhist[1][2],
            s_dhist[1][3], s_dhist[1][4], s_dhist[1][5], s_dhist[1][6],
            s_dhist[1][7], 10);
    memset(s_dhist, 0, sizeof s_dhist);
    s_near_groups = s_near_moved = s_loose_refused = 0;
    s_rot_fixed = 0;
    s_vdiff = 0;
    fprintf(stderr, "[INTERP] gaps between pictures (ms) <5: %u, 5-7: %u, 7-9.5:"
            " %u, 9.5-12: %u, 12-17: %u, >17: %u%c", s_gap[0], s_gap[1],
            s_gap[2], s_gap[3], s_gap[4], s_gap[5], 10);
    fflush(stderr);
    memset(&s_st, 0, sizeof s_st);
    memset(s_gap, 0, sizeof s_gap);
    s_wraps = s_wrap_snaps = 0;
}

static void note_shown(void)
{
    LONGLONG now = qpc();
    if (s_gap_last) {
        double ms = (double)(now - s_gap_last) * 1000.0 / (double)s_freq.QuadPart;
        s_gap[ms < 5.0 ? 0 : ms < 7.0 ? 1 : ms < 9.5 ? 2 : ms < 12.0 ? 3
              : ms < 17.0 ? 4 : 5]++;
    }
    s_gap_last = now;
}

static void show_due(int all)
{
    while (s_q_next < s_q_n) {
        LONGLONG now = qpc();
        if (!all && now < s_q_at[s_q_next])
            return;
        if (now - s_q_at[s_q_next] > s_freq.QuadPart / 500)
            s_st.late++;
        s_be->interp(NV_INTERP_SHOW, s_q_slot[s_q_next]);
        note_shown();
        s_st.shown++;
        s_q_next++;
    }
    s_q_n = s_q_next = s_q_old = 0;
    InterlockedExchange(&s_q_pending, 0);
}

/* The frame before's pictures still waiting go out now, before anything of
 * this frame (a frame that flips early -- a late one catching up -- would
 * otherwise show the frame before's last picture after its own first: at a
 * cut, the old shot for a picture). */
static void flush_old(void)
{
    while (s_q_next < s_q_old && s_q_next < s_q_n) {
        s_st.late++;
        s_be->interp(NV_INTERP_SHOW, s_q_slot[s_q_next]);
        note_shown();
        s_st.shown++;
        s_q_next++;
    }
    if (s_q_next >= s_q_n) {
        s_q_n = s_q_next = 0;
        InterlockedExchange(&s_q_pending, 0);
    }
    s_q_old = 0;
}

void nv2a_interp_tick(void)
{
    if (!s_q_pending)
        return;
    show_due(0);
}

/* Until QPC time t: pictures due meanwhile go out, the GPU's handshakes go
 * on (xbox_Nv2aIdle). */
static void wait_until(LONGLONG t)
{
    for (;;) {
        LONGLONG now = qpc();
        if (s_q_pending)
            show_due(0);
        if (now >= t)
            return;
        if (t - now > s_freq.QuadPart * 3 / 2000)
            xbox_Nv2aIdle(1);
        else
            YieldProcessor();
    }
}

int nv2a_interp_due_ms(void)
{
    LONGLONG d;

    if (!s_q_pending || s_q_next >= s_q_n)
        return -1;
    d = s_q_at[s_q_next] - qpc();
    return d <= 0 ? 0 : (int)(d * 1000 / s_freq.QuadPart);
}

/* RECOMP_INTERP_TRACE: frame f's draws against prev's. */
static void trace_frame(const Frame *f, const Frame *prev)
{
    uint32_t j, r, c;

    fprintf(stderr, "[ITRACE] frame: %u draws, %u before%c", f->ndraws,
            prev->ndraws, 10);
    for (j = 0; j < f->ndraws; j++) {
        const uint32_t *pt = f->part[j];
        int32_t pj = f->pair[j];
        uint32_t ndiff = 0;
        char line[8192];
        int len;
        len = snprintf(line, sizeof line, "[ITRACE] %4u pair %5d prog %08X"
                       " attr0 %08X n %5u prim %X tex0 %08X target %08X:",
                       j, pj, pt[0], pt[1], pt[2], pt[3], pt[4], pt[5]);
        if (pj >= 0) {
            int why = mats_jumped((const float (*)[4])f->consts[j],
                                  (const float (*)[4])prev->consts[pj]);
            if (why)
                len += snprintf(line + len, sizeof line - len, " JUMPED(%s)",
                                why == 1 ? "turned" : "moved");
        }
        if (pj >= 0 && f->key[j] != prev->key[pj])
            len += snprintf(line + len, sizeof line - len, " LOOSE (before:"
                            " attr0 %08X n %u tex0 %08X)", prev->part[pj][1],
                            prev->part[pj][2], prev->part[pj][4]);
        {
            /* RECOMP_INTERP_TRACE_LITE=1: no constants, the first vertex's
             * place in both frames instead (cheap enough for every frame). */
            static int lite = -1;
            if (lite < 0)
                lite = getenv("RECOMP_INTERP_TRACE_LITE") != NULL;
            if (lite) {
                if (f->spos && j < SPOS_MAX_DRAWS && f->spos[j][2] > 0.0f)
                    len += snprintf(line + len, sizeof line - len,
                                    " at %.3f,%.3f", f->spos[j][0],
                                    f->spos[j][1]);
                if (pj >= 0 && prev->spos && (uint32_t)pj < SPOS_MAX_DRAWS
                    && prev->spos[pj][2] > 0.0f)
                    len += snprintf(line + len, sizeof line - len,
                                    " before %.3f,%.3f", prev->spos[pj][0],
                                    prev->spos[pj][1]);
                if (f->held && f->held[j])
                    len += snprintf(line + len, sizeof line - len, " HELD");
                if (f->shape)
                    len += snprintf(line + len, sizeof line - len,
                                    " shape %08X %08X %08X", f->shape[j][0],
                                    f->shape[j][1], f->shape[j][2]);
                fprintf(stderr, "%s%c", line, 10);
                continue;
            }
        }
        if (pj >= 0) {
            const float (*a)[4] = (const float (*)[4])prev->consts[pj];
            const float (*b)[4] = (const float (*)[4])f->consts[j];
            for (r = 0; r < NV2A_VSH_CONSTANTS; r++) {
                if (!memcmp(a[r], b[r], sizeof a[r]))
                    continue;
                ndiff++;
                if (len < (int)sizeof line - 120) {
                    len += snprintf(line + len, sizeof line - len, " c%u", r);
                    for (c = 0; c < 4; c++)
                        len += snprintf(line + len, sizeof line - len,
                                        "%s%.4g>%.4g", c ? "," : "(",
                                        a[r][c], b[r][c]);
                    len += snprintf(line + len, sizeof line - len, ")");
                }
            }
        }
        fprintf(stderr, "%s [%u differ]%c", line, ndiff, 10);
    }
    {
        /* The frame before's draws this frame has no pair for: what it
         * stopped drawing (culled, gone). */
        uint8_t *taken = calloc(prev->ndraws ? prev->ndraws : 1, 1);
        for (j = 0; taken && j < f->ndraws; j++)
            if (f->pair[j] >= 0)
                taken[f->pair[j]] = 1;
        for (j = 0; taken && j < prev->ndraws; j++) {
            const uint32_t *pt = prev->part[j];
            if (taken[j])
                continue;
            fprintf(stderr, "[ITRACE] gone %4u prog %08X attr0 %08X n %5u prim"
                    " %X tex0 %08X target %08X shape %08X %08X %08X%c", j,
                    pt[0], pt[1], pt[2], pt[3], pt[4], pt[5],
                    prev->shape ? prev->shape[j][0] : 0,
                    prev->shape ? prev->shape[j][1] : 0,
                    prev->shape ? prev->shape[j][2] : 0, 10);
        }
        free(taken);
    }
    fflush(stderr);
}

/* For each draw of a without a partner (map[j] < 0), the nearest paired
 * draw of the same program in draw order (within 256) that shares with it,
 * bit for bit, a register its own pair changed (the camera's): out[j], or
 * -1. */
static void find_donors(const Frame *a, const int32_t *map, const Frame *b,
                        int32_t *out)
{
    uint32_t j, k, r;

    for (j = 0; j < a->ndraws; j++) {
        out[j] = -1;
        if (map[j] >= 0)
            continue;
        for (k = 1; k <= 256 && out[j] < 0; k++) {
            int s2;
            for (s2 = 0; s2 < 2 && out[j] < 0; s2++) {
                int64_t d = s2 ? (int64_t)j + k : (int64_t)j - k;
                const float (*x)[4], (*y)[4];
                if (d < 0 || d >= a->ndraws || map[d] < 0
                    || a->part[d][0] != a->part[j][0])
                    continue;
                x = (const float (*)[4])a->consts[d];
                y = (const float (*)[4])b->consts[map[d]];
                for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
                    if (memcmp(x[r], y[r], 16)
                        && !memcmp(x[r], a->consts[j][r], 16)) {
                        out[j] = (int32_t)d;
                        break;
                    }
            }
        }
        /* None of its own program: any program's paired draw nearby that
         * shares a changed register with it bit for bit (the camera's rows
         * at the same place). The main menu's candle flames (a program of
         * their own) stayed where the newer frame drew them while the
         * candles moved with the camera. RECOMP_INTERP_BORROW_ANY=1 (off
         * by default: in gameplay it made more bad pictures than it fixed,
         * a level piece taking another program's blend). */
        for (k = 1; s_borrow_any && k <= 64 && out[j] < 0; k++) {
            int s2;
            for (s2 = 0; s2 < 2 && out[j] < 0; s2++) {
                int64_t d = s2 ? (int64_t)j + k : (int64_t)j - k;
                const float (*x)[4], (*y)[4];
                uint32_t same = 0;
                if (d < 0 || d >= a->ndraws || map[d] < 0)
                    continue;
                x = (const float (*)[4])a->consts[d];
                y = (const float (*)[4])b->consts[map[d]];
                /* At least three rows (a matrix), so a lone shared value
                 * (a colour, 1.0) is no camera. */
                for (r = 0; r < NV2A_VSH_CONSTANTS; r++)
                    if (memcmp(x[r], y[r], 16) && !all_zero(x[r])
                        && !memcmp(x[r], a->consts[j][r], 16))
                        same++;
                if (same >= 3)
                    out[j] = (int32_t)d;
            }
        }
    }
}

static void flip_before(const Nv2aPbBackend *be);

void nv2a_interp_flip_before(const Nv2aPbBackend *be)
{
    flip_before(be);
    if (s_be && s_q_old)
        flush_old();                    /* before this frame's own present */
}

static void flip_before(const Nv2aPbBackend *be)
{
    Frame *f = &s_fr[s_cur], *prev = &s_fr[s_cur ^ 1];
    LONGLONG now = qpc(), t0;
    uint32_t paired, k;
    int n, inv_ok;

    if (nv2a_interp_n() < 2 || !be->interp)
        return;
    s_be = be;
    /* Pictures of the frame before still waiting stay queued (they are due
     * while this frame is drawn again); compacted to the front. */
    if (s_q_pending && s_q_next < s_q_n) {
        int i, m = s_q_n - s_q_next;
        for (i = 0; i < m; i++) {
            s_q_slot[i] = s_q_slot[s_q_next + i];
            s_q_at[i] = s_q_at[s_q_next + i];
        }
        s_q_n = m;
        s_q_next = 0;
        s_q_old = m;
    } else {
        s_q_n = s_q_next = s_q_old = 0;
        InterlockedExchange(&s_q_pending, 0);
    }
    if (s_last_flip) {
        LONGLONG gap = now - s_last_flip;
        if (gap > s_freq.QuadPart / 10)
            gap = s_freq.QuadPart / 10;
        s_period += (gap - s_period) / 8;
    }
    s_last_flip = now;
    stats_line(now);
    /* The surfaces carried from frame to frame, as this frame leaves them:
     * the next one's start. */
    s_keep_seq++;
    s_keep_gen = (s_keep_gen + 1) % 3;
    s_gen_seq[s_keep_gen] = s_carry && be->interp(NV_INTERP_KEEP, s_keep_gen)
                            ? s_keep_seq : 0;
    if (!s_recording)
        return;
    s_st.frames++;
    s_st.draws += f->ndraws;
    if (f->overflow) {
        s_st.overflows++;
        return;
    }
    if (!f->valid || !prev->valid || prev->overflow) {
        s_st.unpaired_frames++;
        return;
    }
    paired = pair_frames(f, prev);
    s_st.paired += paired;
    s_rep_blend = f->ndraws && paired >= INTERP_MIN_PAIRED * f->ndraws;
    if (!s_rep_blend)
        s_st.cuts++;
    if (s_cut) {
        s_rep_blend = 0;
        s_st.game_cuts++;
    } else if (s_rep_blend && s_autocut > 0.0
               && camera_jumped(f, prev)) {
        s_rep_blend = 0;
        s_st.auto_cuts++;
    }
    if (s_mode == 2)
        s_rep_blend = 0;
    {
        /* RECOMP_INTERP_JUMPLOG=1 (test): a line per paired draw whose
         * matrices jumped (drawn as its own frame among blended ones). */
        static int jl = -1;
        uint32_t j;
        if (jl < 0)
            jl = getenv("RECOMP_INTERP_JUMPLOG") != NULL;
        for (j = 0; jl && s_rep_blend && j < f->ndraws; j++) {
            int32_t pj = f->pair[j], why;
            if (pj < 0)
                continue;
            why = mats_jumped((const float (*)[4])f->consts[j],
                              (const float (*)[4])prev->consts[pj]);
            if (why)
                fprintf(stderr, "[IJUMP] flip %u draw %u/%u pair %d %s prog"
                        " %08X attr0 %08X n %u tex0 %08X target %08X%s%c",
                        g_pb.flips, j, f->ndraws, pj,
                        why == 1 ? "turned" : "moved", f->part[j][0],
                        f->part[j][1], f->part[j][2], f->part[j][4],
                        f->part[j][5], f->key[j] != prev->key[pj]
                        ? " (loose pair)" : "", 10);
        }
    }
    ctl_read();
    {
        static const char *tr = (const char *)-1;
        static int armed = 1;
        if (tr == (const char *)-1)
            tr = getenv("RECOMP_INTERP_TRACE");
        {
            /* RECOMP_INTERP_TRACE_FLIPS=<a>-<b>: every frame in that range. */
            static int lo = -2, hi = -1;
            if (lo == -2) {
                const char *e = getenv("RECOMP_INTERP_TRACE_FLIPS");
                lo = -1;
                if (e)
                    sscanf(e, "%d-%d", &lo, &hi);
            }
            if (lo >= 0 && (int)g_pb.flips >= lo && (int)g_pb.flips <= hi) {
                fprintf(stderr, "[ITRACE] flip %u%c", g_pb.flips, 10);
                trace_frame(f, prev);
            }
        }
        if (tr) {
            FILE *t = fopen(tr, "rb");
            if (t) {
                fclose(t);
                if (armed) {
                    trace_frame(f, prev);
                    s_dump_progs = 1;
                } else {
                    s_dump_progs = 0;
                }
                armed = 0;
            } else {
                armed = 1;
                s_dump_progs = 0;
            }
        }
    }
    /* As many pictures as make n x 30 a second at the title's own rate: a
     * 60 Hz part (menus, the opening movies) gets half as many. */
    n = (int)((double)s_n * (double)s_period * 30.0 / (double)s_freq.QuadPart
              + 0.5);
    if (n > s_n)
        n = s_n;
    /* Fewer pictures while the replays do not fit (s_n_eff, below). */
    if (s_adapt && s_n_eff >= 2 && n > s_n_eff)
        n = s_n_eff;
    if (n < 2)
        return;
    s_st.pics += (uint32_t)n;
    if (!be->interp(NV_INTERP_SAVE, s_base))
        return;                         /* nothing shown this frame */
    if (!s_end_pb) {
        s_end_pb = malloc(sizeof *s_end_pb);
        s_end_vsh = malloc(s_vsh_size);
        if (!s_end_pb || !s_end_vsh)
            return;
    }
    memcpy(s_end_pb, &g_pb, sizeof g_pb);
    nv2a_vsh_state_save(s_end_vsh);
    t0 = qpc();
    be->interp(NV_INTERP_UNDER, s_underlay);
    /* A picture nearer the frame before is that frame drawn again, moved
     * toward this one (RECOMP_INTERP_NEAR, on): what this frame culled at
     * its edge, and the frame before still drew, stays in the picture. The
     * others are this frame moved back. The map from the frame before's
     * draws to this one's is made for every frame that blends, whatever n
     * is: the middle picture from both frames uses it at n = 2 too (a menu
     * at 60 Hz), where an older frame's map paired wrong draws. */
    inv_ok = 0;
    if (s_rep_blend && prev->start_pb) {
        uint32_t i;
        if (s_inv_cap < prev->ndraws) {
            int32_t *v = realloc(s_inv, prev->ndraws * sizeof *v);
            if (v) {
                s_inv = v;
                s_inv_cap = prev->ndraws;
            }
        }
        if (s_inv_cap >= prev->ndraws) {
            for (i = 0; i < prev->ndraws; i++)
                s_inv[i] = -1;
            for (i = 0; i < f->ndraws; i++)
                if (f->pair[i] >= 0)
                    s_inv[f->pair[i]] = (int32_t)i;
            inv_ok = 1;
        }
    }
    {
        /* Who unpaired draws borrow the camera from (find_donors). */
        int ok = s_borrow && s_rep_blend;
        if (ok && s_donor_fcap < f->ndraws) {
            int32_t *v = realloc(s_donor_f, f->ndraws * sizeof *v);
            if (v) { s_donor_f = v; s_donor_fcap = f->ndraws; } else ok = 0;
        }
        if (ok && inv_ok && s_donor_pcap < prev->ndraws) {
            int32_t *v = realloc(s_donor_p, prev->ndraws * sizeof *v);
            if (v) { s_donor_p = v; s_donor_pcap = prev->ndraws; } else ok = 0;
        }
        if (ok) {
            find_donors(f, f->pair, prev, s_donor_f);
            if (inv_ok)
                find_donors(prev, s_inv, f, s_donor_p);
        }
        if (!ok || !inv_ok) {
            /* None this frame: replay() is given NULL below. */
        }
        s_donors_ok = ok;
        s_donors_p_ok = ok && inv_ok;
    }
    for (k = 1; k < (uint32_t)n; k++) {
        float t = (float)k / (float)n;
        int older = s_near && s_rep_blend && n > 2 && 2 * k < (uint32_t)n
                  && inv_ok;
        if (s_mode == 3 && k == 1) {
            older = 1;                  /* test: N-1 again, as it was */
            s_rep_blend = 0;
        }
        if (s_mode != 1 && s_both && s_rep_blend && !s_both_rest
            && s_lat_ms < (s_both == 3 ? 99.0 : 14.0)
            && (s_both == 2 || 2 * k == (uint32_t)n) && inv_ok) {
            /* The middle picture from both frames, the nearer of the two
             * per pixel (RECOMP_INTERP_BOTH): each fills what the other
             * culled past its edge. */
            replay(prev, f, s_inv, t, s_keep_seq - 2, s_donors_p_ok ? s_donor_p : NULL);
            if (be->interp(NV_INTERP_SAVE, s_base + (int)k)
                && be->interp(NV_INTERP_DEPTH, 0)) {
                replay(f, prev, f->pair, 1.0f - t, s_keep_seq - 1, s_donors_ok ? s_donor_f : NULL);
                /* Ties to the frame nearer in time: N-1's picture before
                 * the middle, N's from it on. */
                if (be->interp(NV_INTERP_BOTH, (s_base + (int)k)
                               | (2 * k < (uint32_t)n ? NV_INTERP_PREFER_OLD
                                                      : 0))) {
                    s_st.both++;
                    continue;
                }
            }
            replay(f, prev, f->pair, 1.0f - t, s_keep_seq - 1, s_donors_ok ? s_donor_f : NULL);
        } else if (s_mode != 1) {
            if (older)
                replay(prev, f, s_inv, t, s_keep_seq - 2, s_donors_p_ok ? s_donor_p : NULL);
            else
                replay(f, prev, f->pair, 1.0f - t, s_keep_seq - 1, s_donors_ok ? s_donor_f : NULL);
        }
        if (s_mode == 3 && k == 1)
            s_rep_blend = 1;
        if (!be->interp(NV_INTERP_SAVE, s_base + (int)k))
            break;
    }
    be->interp(NV_INTERP_UNDER, 0);
    put_seq(s_keep_seq);                /* the real end, for the next frame */
    memcpy(&g_pb, s_end_pb, sizeof g_pb);
    nv2a_vsh_state_load(s_end_vsh);
    {
        double ms = (double)(qpc() - t0) * 1000.0 / (double)s_freq.QuadPart;
        s_st.replay_ms += ms;
        if (ms > s_st.replay_max)
            s_st.replay_max = ms;
        /* The delay from the flip to the first picture: a little more than
         * drawing them takes, the same every frame, so every picture is a
         * period / n after the one before even when drawing takes most of
         * the period (the mansion: 17 ms of 33). */
        if (s_lat_ms < 0.0)
            s_lat_ms = ms * 1.05 + 0.7;
        else
            s_lat_ms += (ms * 1.05 + 0.7 - s_lat_ms) / 16.0;
        if (s_lat_ms > 28.0)
            s_lat_ms = 28.0;
        {
            /* Adaptive picture count (RECOMP_INTERP_ADAPT, on): replays
             * over ~half the title's frame (with the real frame's own work
             * besides) slowed the title: It's War's gunfire, 680 draws,
             * 27 ms of replays, the game at 19-24 fps. One picture fewer
             * while the replays (an average over ~8 frames) stay over 45 %
             * of the period; one more when the extra one (ms / (n - 1)
             * each) still keeps them under 33 %. */
            double per = (double)s_period * 1000.0 / (double)s_freq.QuadPart;
            /* Replays a frame of n pictures: n - 1, and one more for a
             * middle picture drawn from both frames (even n). */
            int both = s_both && s_lat_ms < 14.0;
            double r_now = n - 1 + (n % 2 == 0 && both);
            double r_dn = n - 2 + ((n - 1) % 2 == 0 && both);
            double r_up = n + ((n + 1) % 2 == 0 && both);
            s_rep_ema = s_rep_ema < 0.0 ? ms : s_rep_ema + (ms - s_rep_ema) / 8.0;
            if (s_adapt && n >= 2) {
                /* Down while the title falls behind with replays taking a
                 * good share (its 30 fps matter more than the 4th picture),
                 * or while replays take most of the frame; up while it keeps
                 * pace and the next count's replays still fit half of it. */
                static int hold_off;    /* frames before a step up */
                if (hold_off > 0)
                    hold_off--;
                /* The title falling behind: the middle picture from one
                 * frame only for 2 s (its second replay is the costliest
                 * thing to drop: It's War's gunfire). */
                if (s_adapt && per > 34.5 && s_rep_ema > 0.25 * per)
                    s_both_rest = 60;
                else if (s_both_rest > 0)
                    s_both_rest--;
                if (n > 2 && ((per > 34.5 && s_rep_ema > 0.25 * per)
                              || s_rep_ema > 0.6 * per)) {
                    s_n_eff = n - 1;
                    s_rep_ema *= r_dn / r_now;
                    hold_off = 60;      /* 2 s: no flapping 2 <-> 3 */
                } else if (n < s_n && !hold_off && per < 33.8
                           && s_rep_ema * r_up / r_now < 0.5 * per) {
                    s_n_eff = n + 1;
                    s_rep_ema *= r_up / r_now;
                }
            }
        }
    }
    if (k < (uint32_t)n) {
        be->interp(NV_INTERP_LOAD, s_base);  /* shown as it is */
        return;
    }
    s_st.interpolated++;
    /* The first in-between goes out at flip + the delay, in N's place (the
     * back end's own present follows); the rest, N last, a period / n
     * apart. The next frame's slots are the other four. */
    wait_until(now + (LONGLONG)(s_lat_ms * (double)s_freq.QuadPart / 1000.0));
    if (s_q_old)
        flush_old();
    be->interp(NV_INTERP_LOAD, s_base + 1);
    {
        LONGLONG step = s_period / n, at = qpc();
        for (k = 2; k <= (uint32_t)n && s_q_n < 2 * INTERP_MAX_N; k++) {
            s_q_slot[s_q_n] = s_base + (k < (uint32_t)n ? (int)k : 0);
            s_q_at[s_q_n] = at + step * (LONGLONG)(k - 1);
            s_q_n++;
        }
    }
    s_q_shown_base = s_base;
    s_base ^= 4;
}

void nv2a_interp_flip_after(void)
{
    Frame *f;

    if (nv2a_interp_n() < 2 || !s_be)
        return;
    note_shown();                       /* the frame's own present */
    if (s_q_shown_base >= 0) {
        /* N back into its surface (the next frame may read it). */
        s_be->interp(NV_INTERP_LOAD, s_q_shown_base);
        s_q_shown_base = -1;
    }
    if (s_q_n > s_q_next)
        InterlockedExchange(&s_q_pending, 1);
    /* Frame N+1 starts here. */
    s_cut = 0;
    s_hold = 0;
    s_cur ^= 1;
    f = &s_fr[s_cur];
    f->nwords = 0;
    f->nidx = 0;
    f->nivx = 0;
    f->ndraws = 0;
    f->overflow = 0;
    if (!s_vsh_size)
        s_vsh_size = nv2a_vsh_state_size();
    if (!f->start_pb) {
        f->start_pb = malloc(sizeof *f->start_pb);
        f->start_vsh = malloc(s_vsh_size);
    }
    f->valid = f->start_pb && f->start_vsh;
    if (f->valid) {
        memcpy(f->start_pb, &g_pb, sizeof g_pb);
        nv2a_vsh_state_save(f->start_vsh);
    }
    s_recording = 1;
}
