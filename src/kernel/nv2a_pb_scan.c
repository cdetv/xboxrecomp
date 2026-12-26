/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>

#ifndef XBOX_CONTIG_BASE
#define XBOX_CONTIG_BASE 0x80000000u   /* physical P is at this + P */
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern size_t g_xbox_total_ram;

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;
static uint32_t s_tot_calls;
static uint32_t s_tot_jumped, s_tot_jumped_back, s_tot_jumped_lost;
static uint32_t s_tot_jumped_stale;   /* buffer's return was another run's */
static uint32_t s_tot_jumped_open;    /* buffer ran off with no jump back */
static uint32_t s_tot_jumped_chained; /* record found with no NOP code */
static uint32_t s_tot_jumped_skipped; /* failed the dry run, not executed */

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_draw_words(uint32_t method, const uint32_t *p,
                                   uint32_t n);
extern void nv2a_pb_merge_flush(void);
extern void nv2a_interp_rec_flush(void);  /* nv2a_interp.c */
extern void nv2a_interp_tick(void);
extern void xbox_Nv2aAnswerVblank(void);  /* xbox_memory_layout.c */
extern void nv2a_pb_exec_report(void);
extern void xbox_Nv2aSoftwareMethod(uint32_t subch, uint32_t param);
static int s_exec_enabled = -1;

/* s_seen slot + 1 of each (subch, method), 0 = not seen yet. note() runs for
 * every method word the walk decodes, and searching s_seen for it made the
 * walk a tenth of the GPU thread's time in Conker. */
/* An incrementing run starting near 0x1FFC reaches 0x3FF4. */
static uint16_t s_seen_slot[8][0x4000 / 4];

/* RECOMP_PB_SCAN: the inventory is only printed then, so only kept then;
 * counting every word for nothing was ~6% of Conker's executor at 240 fps
 * (field, 2026-11-11). Set by pb_scan_segment before any walk. */
static int s_scan = -1;

static void note(uint32_t subch, uint32_t method, uint32_t n)
{
    uint16_t *slot;

    if (!s_scan)
        return;
    slot = &s_seen_slot[subch & 7u][(method >> 2) & 0xFFFu];
    if (*slot) {
        s_seen[*slot - 1].count += n;
        return;
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = n;
        s_seen_count++;
        *slot = (uint16_t)s_seen_count;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1808 x412" only means something once it reads
 * ARRAY_ELEMENT32 -- and only if the name is right. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0130, "SET_FLIP_READ" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_CLEAR_DEPTH" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_ZSTENCIL_CLEAR" },
    { 0x0B80, "SET_TRANSFORM_PROGRAM" },
    { 0x0B00, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "ARRAY_ELEMENT32" },
    { 0x1818, "INLINE_ARRAY" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B14, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

    if (s_exec_enabled > 0) {
        nv2a_pb_exec_report();
        fprintf(stderr, "[PB] %u pushbuffer calls followed; %u jumps to recorded"
                        " pushbuffers: %u came back, %u lost (%u held another"
                        " run's return, %u had none, %u chained records),"
                        " %u skipped as not commands\n",
                s_tot_calls, s_tot_jumped, s_tot_jumped_back,
                s_tot_jumped_lost, s_tot_jumped_stale, s_tot_jumped_open,
                s_tot_jumped_chained, s_tot_jumped_skipped);
    }
    if (!s_seen_count || !getenv("RECOMP_PB_SCAN"))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u calls,"
                    " %u unrecognised -- %d distinct (subchannel, method)"
                    " pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_calls,
            s_tot_unknown, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Walk commands from va to end_va. Returns the words consumed.
 *
 * A CALL runs a subroutine -- a pushbuffer somewhere else in memory -- up to
 * its RETURN, then carries on after the CALL. This used to skip CALLs, which
 * was invisible until a title used them for real: RenderWare on the Xbox
 * compiles static geometry into pushbuffers and draws it with a CALL, so the
 * whole race track went missing from Burnout 3's main view while the
 * geometry it submits inline (environment maps, the HUD) drew fine.
 * The NV2A has one level of subroutine, so a CALL inside a call is not
 * followed. Addresses are physical, like PUT's, and reach guest memory the
 * same way: through the contiguous window.
 *
 * A JUMP in the ring used to end the walk, on the theory that the only jump
 * there is the one back to the ring's start. Xbox D3D also jumps OUT:
 * RunPushBuffer writes a JUMP to the recorded pushbuffer, whose last dword
 * D3D patches into a JUMP back to the word after it. Stopping there lost the
 * recorded buffer and the rest of the segment -- Conker's whole front-end
 * scene, leaving most frames with a clear and nothing else. So a jump to
 * somewhere outside the ring is followed (jumps between recorded buffers
 * too) until a jump lands back in the ring, and the walk resumes there if
 * that is still ahead in this segment.
 *
 * Where it resumes is not taken from the buffer's last dword, though. That
 * dword holds the return of whichever run D3D patched last, and the walk
 * runs after the title moved PUT -- by then a buffer run twice holds the
 * second run's return, or one D3D patched late. When the buffer may still be
 * in use, RunPushBuffer puts NO_OPERATION before the JUMP with a software
 * method parameter, and on hardware the GPU stops there while an interrupt
 * patches the return for this run; the toolkit raises no such interrupt.
 * So the return this run wants is worked out from the ring, as D3D wrote it:
 *   NOP param (rec << 5) | 0xC or 0xE: rec is a record in the ring, just
 *       after the JUMP, whose first dword is the return (past the record);
 *   NOP param 0 (a run chained onto an earlier deferred one; the earlier
 *       one's interrupt patches both): the record after the JUMP is still
 *       there, found by its contents (pb_is_return_record); the return is
 *       past it;
 *   otherwise (param 0xD with the record in the device, or no NOP): the
 *       word after the JUMP.
 * A return that is not ahead in this segment is counted as lost and ends
 * the walk as before. */
#define PB_RING   0
#define PB_CALL   1
#define PB_JUMPED 2

static uint32_t s_ring_lo, s_ring_hi;          /* learned ring bounds (VAs) */

void nv2a_pb_scan_ring(uint32_t lo_va, uint32_t hi_va)
{
    s_ring_lo = lo_va;
    s_ring_hi = hi_va;
}

/* Learned bounds trail the true ones (the base sits at or below the lowest
 * PUT, the end above the highest), hence the slack. */
static int pb_in_ring(uint32_t va)
{
    return va + 0x10000u >= s_ring_lo && va <= s_ring_hi + 0x10000u;
}

/* RunPushBuffer's return record, as it writes it after the JUMP:
 * { return phys | flags, next, last-dword VA, fixups, data VA }. The return
 * is the word past the record and the data is where the JUMP goes, so a
 * record for this jump is recognised by those two, not by the NOP before it
 * (whose parameter is 0 when the run is chained onto another). */
#define PB_RECORD_BYTES 20u

static int pb_is_return_record(const uint8_t *mem, uint32_t va, uint32_t tva,
                               uint32_t ram_end)
{
    const uint32_t *r;
    if (va + PB_RECORD_BYTES > ram_end)
        return 0;
    r = (const uint32_t *)(mem + va);
    return (r[0] & 0x0FFFFFFFu) == ((va + PB_RECORD_BYTES) & 0x0FFFFFFFu)
        && (r[4] & 0x0FFFFFFFu) == (tva & 0x0FFFFFFFu);
}

/* Dry run of a recorded pushbuffer before it is executed: decode it as
 * pb_walk would, executing nothing, and say whether it gets back to the ring
 * cleanly -- every word a command, every jump and call inside RAM, and, when
 * RunPushBuffer's record says where the buffer's last dword is, the jump back
 * found right there. Returns 0 if so, else the VA where it went wrong.
 *
 * Conker's multiplayer character select loads the next character into its
 * own memory pool on top of a model it still draws for a few frames: the old
 * buffer reads as zeros, then fills with texture bytes (2026-10-21). Zeros
 * are harmless count-0 headers, but texture bytes are not: walked as
 * commands, ~1M of them set a fixed-function transform that stayed (every
 * later batch skipped, a black screen) or wrote reports and fences into
 * random guest memory (crashes). Executing only buffers that pass, and
 * skipping the rest like a draw that drew nothing, keeps all of that out. */
static uint32_t pb_check_jumped(const uint8_t *mem, uint32_t va, uint32_t last,
                                uint32_t ram_end)
{
    uint32_t end_va = va + 0x400000u, words = 0;

    if (end_va > ram_end)
        end_va = ram_end;
    while (va < end_va) {
        uint32_t w = *(const uint32_t *)(mem + va);
        if (++words > 0x100000u)
            return va;
        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            uint32_t tva = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
            if (pb_in_ring(tva))
                return (!last || va == last) ? 0 : va;
            if (tva >= ram_end)
                return va;
            va = tva;
            end_va = va + 0x400000u;
            if (end_va > ram_end)
                end_va = ram_end;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {  /* RETURN */
            va += 4;
            continue;
        }
        if ((w & 3u) == 2u) {                    /* CALL */
            if ((XBOX_CONTIG_BASE | (w & 0x0FFFFFFCu)) >= ram_end)
                return va;
            va += 4;
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            va += 4 + ((w >> 18) & 0x7FFu) * 4u;
            continue;
        }
        return va;                               /* not a command */
    }
    return va;
}

/* Where the executor is reading: the parameter's address, and the start of
 * the buffer a jump or call took the walk into (0 in the ring). Read by
 * nv2a_pb_exec for RECOMP_VSH_SOURCE_LOG (which buffer a program came in). */
uint32_t g_nv2a_pb_word_va, g_nv2a_pb_buf_va;

/* How the last walk of the ring itself (not a buffer it jumped to) ended, for
 * the wrap report: a wrap whose start was not found says why its walk
 * stopped short of the ring's jump back (Conker to-do 485). */
#define PB_END_LIMIT  0   /* ran to its end address */
#define PB_END_WORDS  1   /* the word budget ran out */
#define PB_END_JUMP   2   /* left on a jump into the ring */
#define PB_END_LOST   3   /* a recorded buffer's return was not ahead */
static uint32_t s_ring_walk_from, s_ring_walk_at, s_ring_walk_words;
static int s_ring_walk_end;

/* The word budget (1M) stops a walk that has run off into data. It counts a
 * walk's own words: the recorded buffers it jumps to and calls have budgets
 * of their own. Counting theirs too let a segment holding several frames --
 * an executor that fell behind (CPU busy) -- spend the ring walk's budget on
 * the frames' recorded buffers and stop short of the ring's jump back, and a
 * wrap whose start was not found was walked from a guess (Conker to-do 485).
 * RECOMP_PB_BUDGET_ALL=1: as before, every word walked counts. */
static int s_budget_all = -1;

static uint32_t pb_walk(uint32_t va, uint32_t end_va, int mode,
                        uint32_t *jumps, uint32_t *unknown, uint32_t *exit_va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0, nested = 0, from = va;
    int ended = PB_END_LIMIT;
    uint32_t nop_param = 0, nop_end = 0;  /* last NO_OPERATION, and where it ended */
    /* A buffer with no jump back -- one being recorded again, say -- reads on
     * through whatever follows it; past the end of RAM that is a host fault. */
    uint32_t ram_end = XBOX_CONTIG_BASE + (uint32_t)g_xbox_total_ram;

    if (va < XBOX_CONTIG_BASE || va >= ram_end)
        return 0;
    if (end_va > ram_end)
        end_va = ram_end;
    if (s_budget_all < 0) {
        const char *e = getenv("RECOMP_PB_BUDGET_ALL");
        s_budget_all = e && *e && *e != '0';
    }
    while (va < end_va
           && words - (s_budget_all ? 0u : nested) < 0x100000u) {
        uint32_t w;
        /* DMA_GET follows the walk through the ring, as the GPU's does.
         * Moving it only after the whole segment left it far behind while
         * the executor was in fact part-way through, and D3D_BlockOnTime
         * picks the place for its NOP 5 by that distance: it wrote the NOP
         * into words already walked, and waited for good on an event that
         * NOP would have set (run 115). Inside a recorded pushbuffer GET
         * stays at the jump, which is where D3D looks for it. */
        if (mode == PB_RING && s_exec_enabled)
            *(volatile uint32_t *)((uint8_t *)mem + 0xFD800044u) =
                va & 0x0FFFFFFFu;
        w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;

        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            uint32_t tva = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
            (*jumps)++;
            if (mode == PB_RING) {
                uint32_t back = 0, site = va - 4, want = va, code = 0;
                uint32_t last = 0, bad;   /* buffer's last dword, if known */
                if (!s_ring_hi || pb_in_ring(tva)) {
                    /* Forward within the words still to walk: D3D jumps
                     * over the rest of a reserved block (often just to
                     * the next dword), and the GPU simply follows. Taking
                     * that for the wrap ended the segment there, so
                     * everything up to the real wrap -- fences included
                     * -- was never run, and the title waited for good on
                     * a fence it had submitted (runs 125-126). */
                    if (s_ring_hi && tva >= va && tva <= end_va) {
                        va = tva;
                        continue;
                    }
                    if (exit_va)              /* the ring wrapping: where to */
                        *exit_va = tva;
                    ended = PB_END_JUMP;
                    break;
                }
                if (nop_end == site) {
                    code = nop_param & 0x1Fu;
                    uint32_t rec = XBOX_CONTIG_BASE
                                 | ((nop_param >> 5) & 0x0FFFFFFFu);
                    /* D3D writes the record straight after the JUMP;
                     * anything else is not one of its NOPs. */
                    if ((code == 0xCu || code == 0xEu) && rec == va) {
                        want = XBOX_CONTIG_BASE
                             | (*(const uint32_t *)(mem + rec) & 0x0FFFFFFFu);
                        last = XBOX_CONTIG_BASE
                             | (*(const uint32_t *)(mem + rec + 8) & 0x0FFFFFFFu);
                    }
                }
                /* A record after the JUMP with no code naming it: D3D
                 * chains a run onto the previous deferred one and leaves
                 * the NOP's parameter 0. Walked as commands, the record's
                 * buffer address read as a method header with ~126
                 * parameters, swallowing the real commands after it --
                 * the walk then took vertex floats for jumps (run 147). */
                if (want == va && pb_is_return_record(mem, va, tva,
                                                      ram_end)) {
                    want = va + PB_RECORD_BYTES;
                    last = XBOX_CONTIG_BASE
                         | (*(const uint32_t *)(mem + va + 8) & 0x0FFFFFFFu);
                    s_tot_jumped_chained++;
                }
                if (last && (last < tva || last >= ram_end))
                    last = 0;
                s_tot_jumped++;
                bad = pb_check_jumped(mem, tva, last, ram_end);
                if (bad) {
                    s_tot_jumped_skipped++;
                    if (s_tot_jumped_skipped <= 8)
                        fprintf(stderr, "[PB] jump at %08X to %08X: not"
                                " commands at %08X (%08X; last dword %08X),"
                                " skipped\n", site, tva, bad,
                                bad < ram_end ? *(const uint32_t *)(mem + bad)
                                              : 0u, last);
                    back = want;                 /* as if it drew nothing */
                } else {
                    uint32_t buf = g_nv2a_pb_buf_va;
                    g_nv2a_pb_buf_va = tva;
                    uint32_t n = pb_walk(tva, tva + 0x400000u, PB_JUMPED,
                                         jumps, unknown, &back);
                    words += n;
                    nested += n;
                    g_nv2a_pb_buf_va = buf;
                }
                if (!back) {
                    s_tot_jumped_open++;
                    if (s_tot_jumped_open <= 8)
                        fprintf(stderr, "[PB] jump at %08X to %08X: buffer"
                                " has no jump back\n", site, tva);
                } else if (back != want) {
                    s_tot_jumped_stale++;
                    if (s_tot_jumped_stale <= 8)
                        fprintf(stderr, "[PB] jump at %08X to %08X (NOP code"
                                " %X): buffer returns to %08X, this run to"
                                " %08X\n", site, tva, code, back, want);
                }
                if (want >= va && want <= end_va) {
                    s_tot_jumped_back++;
                    va = want;
                    continue;
                }
                s_tot_jumped_lost++;
                if (s_tot_jumped_lost <= 8)
                    fprintf(stderr, "[PB] jump at %08X to %08X: return %08X"
                            " not in this segment (segment ends %08X)\n",
                            site, tva, want, end_va);
                ended = PB_END_LOST;
                break;
            }
            if (mode == PB_JUMPED && pb_in_ring(tva)) {
                *exit_va = tva;               /* back to the ring */
                break;
            }
            va = tva;
            end_va = va + 0x400000u;
            if (va < XBOX_CONTIG_BASE || va >= ram_end)
                break;
            if (end_va > ram_end)
                end_va = ram_end;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {  /* RETURN */
            if (mode == PB_CALL)
                break;
            continue;
        }
        if ((w & 3u) == 2u) {                    /* CALL */
            if (mode != PB_CALL) {
                uint32_t sub = XBOX_CONTIG_BASE | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
                uint32_t buf = g_nv2a_pb_buf_va;
                s_tot_calls++;
                g_nv2a_pb_buf_va = sub;
                uint32_t n = pb_walk(sub, sub + 0x400000u, PB_CALL,
                                     jumps, unknown, NULL);
                words += n;
                nested += n;
                g_nv2a_pb_buf_va = buf;
            }
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;

            /* D3D's vblank DPC waits on it. Once a header, not a word: a
             * run is at most 2047 words, a few microseconds. */
            if (s_exec_enabled) {
                xbox_Nv2aAnswerVblank();
                nv2a_interp_tick();     /* an in-between picture due */
            }
            /* A header of draw data or plain NOPs, all one method: handed
             * over whole (nv2a_pb_exec_draw_words), not a call a word. */
            if (s_exec_enabled && subch == 0 && count
                && (noninc || count == 1) && va < end_va
                && count <= (end_va - va) / 4
                && nv2a_pb_exec_draw_words(method,
                                           (const uint32_t *)(mem + va),
                                           count)) {
                if (s_scan)
                    note(subch, method, count);
                if (method == 0x0100u) {
                    nop_param = 0;
                    nop_end = va + count * 4;
                }
                g_nv2a_pb_word_va = va + (count - 1) * 4;
                va += count * 4;
                words += count;
                continue;
            }
            for (uint32_t i = 0; i < count && va < end_va; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                if (s_scan)
                    note(subch, m, 1);
                if (m == 0x0100u) {
                    nop_param = *(const uint32_t *)(mem + va);
                    nop_end = va + 4;
                }
                /* Same walk, two consumers: the survey counts, the executor
                 * acts. Keeping them on one decode means they can never
                 * disagree about what the stream said. */
                g_nv2a_pb_word_va = va;
                if (s_exec_enabled)
                    nv2a_pb_exec_method(subch, m,
                                        *(const uint32_t *)(mem + va));
                /* A NOP with a parameter traps to the driver, and the GPU
                 * waits for it (xbox_Nv2aSoftwareMethod). What the driver
                 * does there -- patch the jump back out of a recorded
                 * pushbuffer, say -- is read by the words after this, so
                 * the walk reads on from memory only once it returns. */
                if (s_exec_enabled && m == 0x0100u && nop_param)
                    xbox_Nv2aSoftwareMethod(subch, nop_param);
                /* D3D's fence block opens with method 0x0310 on subchannel
                 * 5, the fence time in bits 2-6, which PGRAPH keeps at
                 * 0x400B10. Before waiting on the event a NOP 5 sets,
                 * D3D_BlockOnTime spins until those bits match the GPU-time
                 * word (0x0053C130 in Conker); with the register never
                 * written it spun for good once the time's low bits were
                 * not 0 (run 112). */
                if (s_exec_enabled && subch == 5u && m == 0x0310u)
                    *(volatile uint32_t *)((uint8_t *)mem + 0xFD400B10u) =
                        *(const uint32_t *)(mem + va);
                va += 4;
                words++;
            }
            continue;
        }
        (*unknown)++;
    }
    if (mode == PB_RING) {
        if (ended == PB_END_LIMIT && va < end_va)
            ended = PB_END_WORDS;
        s_ring_walk_from = from;
        s_ring_walk_at = va;
        s_ring_walk_words = words;
        s_ring_walk_end = ended;
    }
    return words;
}

/* RECOMP_PB_IDLE_DUMP: decode up to 64 KB past an idle PUT -- commands the
 * title wrote but has not kicked, then stale ones from the ring's last lap --
 * and list the fences (0x1D70) and NOPs with a parameter found there, so a
 * wait on a fence the GPU was never given shows as such. Read-only. */
void nv2a_pb_peek_ahead(uint32_t va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t start = va, end = va + 0x10000u, methods = 0, shown = 0;
    uint32_t ram_end = XBOX_CONTIG_BASE + (uint32_t)g_xbox_total_ram;

    if (va < XBOX_CONTIG_BASE || va >= ram_end)
        return;
    if (end > ram_end)
        end = ram_end;
    fprintf(stderr, "[PB] PUT idle at %08X; past it:\n", va);
    while (va < end && shown < 40) {
        uint32_t w = *(const uint32_t *)(mem + va);
        if (w && (w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;
            for (uint32_t i = 0; i < count && va + 4 + i * 4 < end; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                uint32_t p = *(const uint32_t *)(mem + va + 4 + i * 4);
                methods++;
                if (m == 0x1D70u || (m == 0x0100u && p)) {
                    fprintf(stderr, "[PB]   +%05X %u:%04X = %08X\n",
                            va + 4 + i * 4 - start, subch, m, p);
                    shown++;
                }
            }
            va += 4 + count * 4;
            continue;
        }
        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            fprintf(stderr, "[PB]   +%05X jump %08X\n", va - start, w);
            shown++;
        }
        va += 4;
    }
    fprintf(stderr, "[PB]   %u methods in %u bytes\n", methods, va - start);
    fflush(stderr);
}

/* Walks one ring segment; returns where the ring-wrap jump ending it goes,
 * or 0 if it did not end on one. */
static uint32_t pb_scan_segment(uint32_t start_va, uint32_t end_va)
{
    uint32_t words, jumps = 0, unknown = 0, wrap_to = 0;
    int long_seg = 0;

    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    if (s_scan < 0)
        s_scan = getenv("RECOMP_PB_SCAN") != NULL;
    if (!(s_scan || s_exec_enabled) || end_va <= start_va)
        return 0;
    if (end_va - start_va > 0x400000u) {      /* a sane single-frame bound */
        /* D3D moving from its boot pushbuffer to the ring looks like this
         * (Conker: 0x80003000 -> 0x80A03000), not a frame's work. */
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "[PB] segment %08X..%08X is over 4 MB: walked"
                    " the first 4 MB\n", start_va, end_va);
        end_va = start_va + 0x400000u;
        long_seg = 1;
    }

    words = pb_walk(start_va, end_va, PB_RING, &jumps, &unknown, &wrap_to);
    if (wrap_to && long_seg) {
        static unsigned shown_exit;
        if (shown_exit++ < 4)
            fprintf(stderr, "[PB] walk from %08X left on a jump to %08X\n",
                    start_va, wrap_to);
    }
    /* Batches held for merging draw now: the executor is about to report
     * this segment done (nv2a_pb_exec.c, draw merging). */
    if (s_exec_enabled) {
        nv2a_interp_rec_flush();
        nv2a_pb_merge_flush();
    }

    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
    return wrap_to;
}

void nv2a_pb_scan(uint32_t start_va, uint32_t end_va)
{
    (void)pb_scan_segment(start_va, end_va);
}

/* PUT came back round: walk on from where the last segment ended up to the
 * JUMP D3D wrote to wrap the ring, and return that jump's target -- the
 * ring's true start, where the new segment begins. 0 if no wrap jump was
 * found. See the caller in xbox_memory_layout.c for why the learned lowest
 * PUT is not good enough. */
uint32_t nv2a_pb_scan_wrap(uint32_t from_va)
{
    static const char *const why[] = {
        "ran to the end of its window", "used up its word budget",
        "left on a jump into the ring", "lost a recorded buffer's return"
    };
    uint32_t to = pb_scan_segment(from_va, from_va + 0x400000u);

    if (!to && s_ring_walk_from == from_va) {
        static unsigned shown;
        if (shown++ < 16)
            fprintf(stderr, "[PB] wrap walk from %08X stopped at %08X without"
                    " the ring's jump back: %s (%u words)\n", from_va,
                    s_ring_walk_at, why[s_ring_walk_end & 3],
                    s_ring_walk_words);
    }
    return to;
}
