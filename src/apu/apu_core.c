/*
 * MCPX APU Core - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_state.h"
#include "apu.h"
#include "apu_fx.h"
#include "apu_xaudio2.h"
#include "fpconv.h"
#include "apu_host.h"

/* The runtime, through the table the .exe hands xemu_apu.dll (apu_dll.c). */
extern const ApuHost *g_apu_host;

/* ============================================================
 * Globals
 * ============================================================ */

uint8_t *g_apu_ram_ptr = NULL;

MCPXAPUState *g_state = NULL;

/* Forward declarations for software mixer */
static void mixer_init(void);
static void mixer_render(int16_t frame_buf[][2], int num_samples);
static APUMixerVoice g_mixer_voices[APU_MIXER_MAX_VOICES];
static volatile int g_mixer_active_count = 0;
static CRITICAL_SECTION g_mixer_cs;
static bool g_mixer_initialized = false;
struct McpxApuDebug g_dbg;
struct McpxApuDebug g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4] = { 0 };

/* Global audio mute — disables all AWD/mixer sound playback */
volatile int g_audio_muted = 0;  /* 0 = audio enabled */

/* RECOMP_APU_MUTE=1: silence at the speakers only. Everything is mixed as
 * usual (voices advance, streams complete, the title's waits on sounds end
 * as they would) and the finished samples are zeroed before output. For
 * runs nobody listens to, such as a title's shader pre-compile pass. */
static int g_out_muted;

/* xbox_ApuSetOutputGain: a gain on the finished samples, for a host volume
 * setting (a master volume, a boost in some scenes). The target is set from
 * any thread; the frame thread glides to it (time constant OUT_GAIN_MS) so
 * a change never clicks. At exactly 1 the samples are untouched. Above 1 a
 * peak limiter keeps them under OUT_LIMIT_CEIL of full scale: a peak that
 * would pass it turns both channels down at once by just enough, and they
 * come back up over OUT_LIMIT_MS. (A soft clip, the first try, flattened
 * every gunshot of It's War's opening at +12 dB: distortion.) */
#define OUT_GAIN_MS    15.0f
#define OUT_GAIN_MAX   8.0f      /* +18 dB */
#define OUT_LIMIT_CEIL 0.95f
#define OUT_LIMIT_MS   150.0f
static volatile float g_out_gain_target = 1.0f;
static float g_out_gain = 1.0f;
static float g_out_limit = 1.0f;   /* the limiter's gain now, 0..1 */
static unsigned g_out_limited;     /* samples it turned down (log) */

/* xbox_ApuSetPaused: the frame thread idles while this is set. */
static volatile LONG g_host_paused = 0;

/* Channels the output stage makes (to-do 50 step 4), fixed at the start:
 * 2, or 6 (FL FR C LFE BL BR) when RECOMP_APU_OUTPUT=surround and the
 * device has six speakers (or RECOMP_APU_CHANNELS=6 forces it). */
static int g_out_ch = 2;

int apu_out_channels(void)
{
    return g_out_ch;
}

/* ============================================================
 * RECOMP_APU_PROFILE
 *
 * Every 5 s: how many frames the frame thread ran (real time is 1500/s,
 * 32 samples each), how many stream samples the voice processor consumed
 * (48000/s per playing stream), how many segment-list completions it
 * signalled, and how many of the resulting interrupts reached the title's
 * service routine -- plus where the thread's time went. A title whose stream
 * packets complete slowly stalls at one of those steps; this says which.
 * ============================================================ */

struct ApuProfile g_apu_prof;
int g_apu_prof_on;

/* ============================================================
 * Output pacing (on; RECOMP_APU_PACE=0 = off, the old wall-clock pacing;
 * Conker 0.4.0 Linux Findings 28-30)
 *
 * throttle() keeps the wall clock and the sound device keeps its own; the
 * two differ by a few hundred ppm and wander, so XAudio2's queue drifts
 * until it runs dry (a gap) or overflows (a dropped buffer), and nothing
 * steered it back (Windows and Proton alike: one buffer of cushion at
 * almost every submit). With pacing on, the queue may hold 6 buffers and
 * the frame time is nudged by up to PACE_MAX_PPM so that the depth found at
 * a submit averages PACE_AIM: about one buffer more cushion than before
 * (~21 ms more latency). The nudge moves the queue by at most ~96 samples a
 * second, so it settles in ~10 s and no sample is played faster or slower.
 * ============================================================ */
#define PACE_AIM       2.0      /* buffers queued at a submit, on average */
#define PACE_GAIN_PPM  2000.0   /* nudge per buffer away from the aim */
#define PACE_MAX_PPM   2000.0   /* 0.2 %: the most the frame time moves */
#define PACE_AVG_K     (1.0 / 128.0)            /* ~2.7 s of submits */
#define PACE_FRAME_US  (256.0 * 1e6 / 48000.0)  /* EP_FRAME_US unrounded */

static int    g_apu_pace = -1;     /* -1: not read yet */
static double g_pace_avg = -1.0;   /* depth average; < 0: no submit yet */
static double g_pace_ppm;          /* + = longer frames (slower) */
static double g_pace_frac_us;      /* throttle's part of a microsecond */

static int apu_pace_on(void)
{
    if (g_apu_pace < 0) {
        const char *e = getenv("RECOMP_APU_PACE");
        g_apu_pace = !(e && *e && atoi(e) == 0);
        if (g_apu_pace)
            fprintf(stderr, "[APU] output pacing on: queue up to 6 buffers,"
                    " depth at a submit held at %.1f by up to %.1f %% on the"
                    " frame time (RECOMP_APU_PACE=0 = off)\n", PACE_AIM,
                    PACE_MAX_PPM / 1e4);
        else
            fprintf(stderr, "[APU] output pacing off (RECOMP_APU_PACE=0):"
                    " 3 buffers, wall-clock frame time\n");
    }
    return g_apu_pace;
}

/* A submit found q buffers queued. */
static void pace_update(int q)
{
    double ppm;

    if (g_pace_avg < 0.0)
        g_pace_avg = (double)q;
    else
        g_pace_avg += ((double)q - g_pace_avg) * PACE_AVG_K;
    ppm = (g_pace_avg - PACE_AIM) * PACE_GAIN_PPM;
    if (ppm > PACE_MAX_PPM)
        ppm = PACE_MAX_PPM;
    if (ppm < -PACE_MAX_PPM)
        ppm = -PACE_MAX_PPM;
    g_pace_ppm = ppm;
    if (g_apu_prof_on) {
        if (!g_apu_prof.pace_seen || ppm < g_apu_prof.pace_ppm_min)
            g_apu_prof.pace_ppm_min = ppm;
        if (!g_apu_prof.pace_seen || ppm > g_apu_prof.pace_ppm_max)
            g_apu_prof.pace_ppm_max = ppm;
        g_apu_prof.pace_seen++;
    }
}

static double prof_now_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static void prof_report(void)
{
    static double start;
    struct ApuProfile *p = &g_apu_prof;
    double now;

    if (!g_apu_prof_on)
        return;
    now = prof_now_ms();
    if (start == 0.0)
        start = now;
    if (now - start < 5000.0)
        return;
    fprintf(stderr, "  [APUPROF] %.1fs: %lu loops, %lu frames, %lu idle"
            " | voices %lu stream %lu, stream samples %lu, ssl done %lu"
            " empty %lu, voice off %lu | irq up %lu held %lu delivered %lu"
            " claimed %lu | ms wait %.0f vp %.0f mon %.0f isr %.0f/%.1f\n",
            (now - start) / 1000.0, p->loops, p->se_frames, p->idle_frames,
            p->voices, p->stream_voices, p->stream_samples, p->ssl_done,
            p->ssl_empty, p->voice_offs, p->irq_up, p->irq_held,
            p->irq_delivered, p->irq_claimed, p->t_wait, p->t_vp, p->t_mon,
            p->t_isr, p->max_isr);
    if (g_state) {
        const uint32_t *r = g_state->regs;
        fprintf(stderr, "  [APUPROF] stream paused %lu, fe traps %lu, guest"
                " writes ISTS %lu FECTL %lu | now ISTS=%08X IEN=%08X"
                " FECTL=%08X SECTL=%08X FETFORCE0=%08X FETFORCE1=%08X\n",
                p->stream_paused, p->fe_traps, p->ists_writes,
                p->fectl_writes, r[NV_PAPU_ISTS], r[NV_PAPU_IEN],
                r[NV_PAPU_FECTL], r[NV_PAPU_SECTL], r[NV_PAPU_FETFORCE0],
                r[NV_PAPU_FETFORCE1]);
        {
            /* HRTF coefficients left as denormals (apu_fp_begin), by their
             * bits: a float compare reads them as 0 in that mode. */
            int dn = 0, dv = 0;
            for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
                const HrtfFilter *f = &g_state->vp.filters[v].hrtf;
                int was = dn;
                for (int k = 0; k < 2 * HRTF_NUM_TAPS; k++) {
                    uint32_t u;
                    memcpy(&u, &f->ch[k / HRTF_NUM_TAPS]
                                   .hrir_coeff_cur[k % HRTF_NUM_TAPS], 4);
                    dn += !(u & 0x7F800000u) && (u & 0x007FFFFFu);
                }
                dv += dn > was;
            }
            fprintf(stderr, "  [APUPROF] denormal filter coefficients %d in"
                    " %d voices\n", dn, dv);
        }
    }
    {
        char bins[NUM_MIXBINS * 24] = "";
        size_t len = 0;
        for (int b = 0; b < NUM_MIXBINS; b++) {
            if (!p->bin_frames[b])
                continue;
            len += (size_t)snprintf(bins + len, sizeof(bins) - len,
                                    " %d:%lu/%.2f", b, p->bin_frames[b],
                                    p->bin_peak[b]);
            if (len >= sizeof(bins))
                break;
        }
        mcpx_apu_vp_prof_voices();
        fprintf(stderr, "  [APUPROF] out: xa2 starved %lu dropped %lu | throttle"
                " resets %lu, %.0f ms given up | waits: isr gate %.0f ms (max"
                " %.1f, busy %lu), d->lock %.0f ms (max %.1f), longest loop"
                " %.1f ms | fe trap waits %lu (%.0f ms, max %.1f), given up"
                " %lu | stream refill waits %lu (%.0f ms, max %.1f), given up"
                " %lu | title waited for d->lock max %.1f ms, let in %lu,"
                " given up %lu\n",
                p->xa2_starved, p->xa2_dropped, p->throttle_resets,
                p->throttle_lost_ms, p->t_gate, p->max_gate, p->gate_busy,
                p->t_relock, p->max_relock, p->max_loop, p->trap_waits,
                p->t_trap, p->max_trap, p->trap_timeouts, p->ssl_waits,
                p->t_ssl_wait, p->max_ssl_wait, p->ssl_wait_timeouts,
                p->max_voice_wait, p->lock_yields, p->lock_yield_timeouts);
        {
            /* 0..the most the queue may hold (3, or 6 with pacing). */
            char depth[7 * 24] = "";
            size_t dl = 0;
            int top = xa2_max_buffers();
            if (top < 3)
                top = 3;
            if (top > 6)
                top = 6;
            for (int i = 0; i <= top && dl < sizeof(depth); i++)
                dl += (size_t)snprintf(depth + dl, sizeof(depth) - dl,
                                       "%s%d:%lu", i ? " " : "", i,
                                       p->xa2_depth[i]);
            fprintf(stderr, "  [APUPROF] xa2 queue at submit %s"
                    " | played between submits min %llu max %llu samples"
                    " (%lu) | longest gap between submits %.1f ms\n",
                    depth, p->xa2_bite_min, p->xa2_bite_max,
                    p->xa2_bites, p->xa2_gap_max);
        }
        if (apu_pace_on() && p->pace_seen)
            fprintf(stderr, "  [APUPROF] pace: depth average %.2f (aim %.1f)"
                    " | frame time %+.0f ppm now, %+.0f to %+.0f in this"
                    " report\n", g_pace_avg, PACE_AIM, g_pace_ppm,
                    p->pace_ppm_min, p->pace_ppm_max);
        double n = p->mix_samples ? (double)p->mix_samples : 1.0;
        double rl = sqrt(p->mix_l2 / n), rr = sqrt(p->mix_r2 / n);
        fprintf(stderr, "  [APUPROF] mix: %lu of %lu samples clipped, peak %.2f"
                " | rms L %.4f R %.4f (L-R %+.1f dB)"
                " | bins (frames/peak):%s\n", p->mix_clipped, p->mix_samples,
                p->mix_peak, rl, rr,
                (rl > 0 && rr > 0) ? 20.0 * log10(rl / rr) : 0.0,
                bins[0] ? bins : " none");
    }
    fflush(stderr);
    memset(p, 0, sizeof(*p));
    start = now;
}

/* ============================================================
 * Debug frame markers (minimal stubs)
 * ============================================================ */

void mcpx_debug_begin_frame(void) {}
void mcpx_debug_end_frame(void) {}

/* ============================================================
 * IRQ handling (stubbed - no PCI bus in standalone)
 * ============================================================ */

/* Physical addresses, resolved the way every other bus master here does it
 * (pb_dma_resolve in nv2a_pb_exec.c, bus_resolve in usb/ohci.c).
 *
 * DirectSound builds its voice, SGE and notifier structures in
 * MmAllocateContiguousMemory and hands the APU their physical addresses.
 * Physical P and the contiguous window's 0x80000000 + P are the same bytes on
 * hardware; here the window is separate storage. Reading every address as low
 * RAM meant the voice processor walked zeroes and wrote each "voice done"
 * notification into ordinary RAM, where DirectSound never looked -- so a
 * buffer never reported that it had stopped, and Burnout 3's frontend waits
 * on exactly that (IDirectSoundBuffer::GetStatus, polled forever). */
uint8_t *mcpx_apu_phys(uint64_t addr)
{
    const ApuHost *h = g_apu_host;
    uint32_t a = (uint32_t)addr & 0x0FFFFFFFu;
    /* A stand-in page MmGetPhysicalAddress gave heap memory: the VA it
     * stands for (kernel_memory.c). Stream packets in heap memory read as
     * contiguous memory were noise. */
    uint32_t va;
    if (h->phys_alias_to_va(a, &va))
        return g_apu_ram_ptr + va;
    if (a >= *h->image_lo && a < *h->image_hi)
        return g_apu_ram_ptr + a;
    if (a < h->contiguous_allocated_bytes())
        return g_apu_ram_ptr + 0x80000000u + a;
    return g_apu_ram_ptr + (a & 0x03FFFFFFu);
}

/* The interrupt line, as the frame thread sees it. update_irq used to call
 * pci_irq_assert, which is an empty stub here, so DirectSound's service
 * routine never ran and no voice completion ever reached it. */
static volatile LONG s_irq_line;

static void update_irq(MCPXAPUState *d)
{
    if (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    }
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) &
         d->regs[NV_PAPU_IEN])) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 1);
    } else {
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 0);
    }
}

/* ---- delivering it ---------------------------------------------------- */

/* HalGetInterruptVector(5) -- the APU's IRQ -- is what DirectSound connects
 * its service routine to (0x002F8E81 in Burnout 3). */
#define APU_VECTOR 5

/* Call the connected service routine while the line is up, from the frame
 * thread, the way the OHCI model delivers USB interrupts (ohci_call_isr):
 * a worker stack for the call, a TIB of this thread's own, and a hold-off
 * while a guest thread sits at raised IRQL, which is when the single-CPU
 * console could not have taken the interrupt. The routine acknowledges by
 * writing ISTS, which drops the line through update_irq. The guest call
 * itself is the .exe's (g_apu_host->isr_*, apu_host.c): it runs on the
 * runtime's thread-local guest registers. */
/* RECOMP_APU_GATE_WAIT=1: wait for the ISR gate as before instead of
 * retrying next frame; RECOMP_APU_THREAD_PRIO=0: leave the frame thread at
 * normal priority. Both default to the new behaviour (see their uses). */
static int apu_gate_nowait(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RECOMP_APU_GATE_WAIT");
        v = !(e && *e && atoi(e));
    }
    return v;
}

/* RECOMP_APU_FTZ=0: compute with denormals as before (apu_fp_begin). */
static int apu_ftz_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RECOMP_APU_FTZ");
        v = !(e && *e == '0');
    }
    return v;
}

/* The frame thread's float mode before apu_fp_begin. */
static unsigned s_title_fp;

volatile long g_apu_lock_waiters;

/* Called with d->lock free, once per frame: step back until the title's
 * threads that wait for the lock have had it. One SwitchToThread is not
 * enough: on Linux it is sched_yield(), which returns before a waiter has
 * woken up, and the frame thread has the lock again. Behind real time
 * throttle() never waits either, and the title stood in voice_lock for
 * seconds. At most LOCK_YIELD_US, so a waiter the host doesn't run can't
 * hold the sound up. RECOMP_APU_LOCK_YIELD=0: the one yield as before. */
#define LOCK_YIELD_US 2000
static void apu_yield_lock(void)
{
    static int on = -1;
    int64_t t0;

    if (on < 0) {
        const char *e = getenv("RECOMP_APU_LOCK_YIELD");
        on = !(e && *e == '0');
    }
    SwitchToThread();
    if (!on || qatomic_read(&g_apu_lock_waiters) <= 0)
        return;
    if (g_apu_prof_on) g_apu_prof.lock_yields++;
    t0 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    while (qatomic_read(&g_apu_lock_waiters) > 0) {
        if (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - t0 > LOCK_YIELD_US) {
            if (g_apu_prof_on) g_apu_prof.lock_yield_timeouts++;
            break;
        }
        SwitchToThread();
    }
}

static void apu_deliver_irq(MCPXAPUState *d)
{
    static unsigned held_off;
    const ApuHost *h = g_apu_host;
    ApuIsrCall c;
    uint32_t eax;

    if (!InterlockedCompareExchange(&s_irq_line, 0, 0))
        return;
    if (g_apu_prof_on) g_apu_prof.irq_up++;
    if (h->irql_blocks_interrupts() && ++held_off <= 50) {
        if (g_apu_prof_on) g_apu_prof.irq_held++;
        return;
    }
    held_off = 0;
    if (!h->isr_prepare(APU_VECTOR, &c))
        return;

    qemu_mutex_unlock(&d->lock);
    /* The hold-off above only asks; the gate makes it so for the whole call
     * (see xbox_IsrGateEnter). Taken after dropping d->lock: a raised guest
     * thread may be in the middle of an APU register write. */
    double tg = g_apu_prof_on ? prof_now_ms() : 0.0;
    if (apu_gate_nowait()) {
        /* Busy: leave the line up and try on the next frame (0.67 ms) rather
         * than stop producing audio until a descheduled guest thread lowers
         * IRQL (xbox_IsrGateTryEnter). */
        if (!h->isr_gate_try_enter()) {
            if (g_apu_prof_on) g_apu_prof.gate_busy++;
            h->isr_release(&c);
            qemu_mutex_lock(&d->lock);
            return;
        }
    } else {
        h->isr_gate_enter();
    }
    if (g_apu_prof_on) {
        double ms = prof_now_ms() - tg;
        g_apu_prof.t_gate += ms;
        if (ms > g_apu_prof.max_gate) g_apu_prof.max_gate = ms;
    }
    {
        double t0 = g_apu_prof_on ? prof_now_ms() : 0.0;
        /* The title's code: with the float mode it has on its own threads. */
        if (apu_ftz_on()) apu_fp_end(s_title_fp);
        eax = h->isr_call(&c);
        if (apu_ftz_on()) s_title_fp = apu_fp_begin();
        if (g_apu_prof_on) {
            double ms = prof_now_ms() - t0;
            g_apu_prof.irq_delivered++;
            if (eax & 1) g_apu_prof.irq_claimed++;
            g_apu_prof.t_isr += ms;
            if (ms > g_apu_prof.max_isr) g_apu_prof.max_isr = ms;
        }
    }
    h->isr_gate_leave();
    h->isr_release(&c);
    double tl = g_apu_prof_on ? prof_now_ms() : 0.0;
    qemu_mutex_lock(&d->lock);
    if (g_apu_prof_on) {
        double ms = prof_now_ms() - tl;
        g_apu_prof.t_relock += ms;
        if (ms > g_apu_prof.max_relock) g_apu_prof.max_relock = ms;
    }

    {
        static unsigned n;
        if (n++ < 3) {
            fprintf(stderr, "[APU] interrupt delivered to 0x%08X -> %s\n",
                    c.routine, (eax & 1) ? "claimed" : "declined");
            fflush(stderr);
        }
    }
}

/* ============================================================
 * MMIO Read / Write
 * ============================================================ */

/* NV_PAPU_XGSCNT counts output samples at 48 kHz while the sample engine runs:
 * DirectSound zeroes it at reset (0x004CDABD and dsound_ep_reset in Conker),
 * XACT turns it into its clock as count * 10^7 / 48000 (100 ns units), and
 * the XPP voice code takes 48 counts per 1 ms USB frame. xemu returns
 * ns / 100 (a 10 MHz tick, marked "???" there) and ignores the write; with
 * that, XACT's clock ran ~208 times fast and the 32-bit count wrapped every
 * 7 minutes, and an interactive cue's transition never came due: Conker's
 * barn pit music (AD_CUE_windy_wires_inter) kept its next variation waiting
 * and so never acted on its stop. Counted by the frame thread, so it follows
 * the samples the VP actually produced, and stands still while the APU does.
 *
 * RECOMP_APU_XGSCNT=wall: the old ns / 100 read, for A/B. */
void mcpx_apu_xgscnt_advance(MCPXAPUState *d, uint32_t samples)
{
    qatomic_fetch_add(&d->regs[NV_PAPU_XGSCNT], samples);
}

static int xgscnt_wall(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_XGSCNT");
        on = e && !strcmp(e, "wall");
    }
    return on;
}

uint64_t mcpx_apu_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    uint64_t r = 0;

    switch (addr) {
    case NV_PAPU_XGSCNT:
        if (xgscnt_wall())
            r = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 100);
        else
            r = qatomic_read(&d->regs[NV_PAPU_XGSCNT]);
        break;
    default:
        if (addr < 0x20000) {
            r = qatomic_read(&d->regs[addr]);
        }
        break;
    }

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] read  [0x%05llX] size=%u -> 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)r);
     */
    (void)size;
    return r;
}

void mcpx_apu_write(void *opaque, hwaddr addr, uint64_t val,
                     unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] write [0x%05llX] size=%u <- 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)val);
     */
    (void)size;

    switch (addr) {
    case NV_PAPU_ISTS:
        if (g_apu_prof_on) g_apu_prof.ists_writes++;
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~(uint32_t)val);
        update_irq(d);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FECTL:
    case NV_PAPU_SECTL:
        if (g_apu_prof_on && addr == NV_PAPU_FECTL) g_apu_prof.fectl_writes++;
        qatomic_set(&d->regs[addr], (uint32_t)val);
        /* Starting the APU has to start the frame thread.
         *
         * The thread idles on pause_requested, which init sets and only the
         * test tone ever cleared -- so a title that enabled the APU through
         * these registers got an APU that stayed asleep. Nothing then advanced
         * the front end, and a title waiting on a notify completion (the
         * FEMEMDATA magic write, which is how completion reaches guest memory)
         * waited forever. Wreckless hangs exactly there during DirectSound
         * init, and because it initialises its whole engine behind a
         * successful DirectSound create, that hang is not confined to audio.
         *
         * Resume whenever the write is not switching the block off; the thread
         * re-checks FECTL itself and idles again if it is halted or trapped. */
        {
            uint32_t sectl = qatomic_read(&d->regs[NV_PAPU_SECTL]);
            uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
            bool running =
                ((sectl & NV_PAPU_SECTL_XCNTMODE) != NV_PAPU_SECTL_XCNTMODE_OFF)
                && ((fectl & NV_PAPU_FECTL_FEMETHMODE)
                    != NV_PAPU_FECTL_FEMETHMODE_HALTED);
            if (running && d->pause_requested) {
                d->pause_requested = false;
                fprintf(stderr, "[APU] started by the title"
                                " (SECTL=%08X FECTL=%08X)\n", sectl, fectl);
            }
        }
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FEMEMDATA:
        /* 'magic write' - value written to FEMEMADDR on notify completion */
        stl_le_phys(address_space_memory, d->regs[NV_PAPU_FEMEMADDR], (uint32_t)val);
        qatomic_set(&d->regs[addr], (uint32_t)val);
        break;
    default:
        if (addr < 0x20000) {
            qatomic_set(&d->regs[addr], (uint32_t)val);
        }
        break;
    }
}

/* ============================================================
 * Test tone state (used by monitor and test tone functions)
 * ============================================================ */

static struct {
    bool active;
    double phase;
    double phase_inc;
    int16_t amplitude;
} g_test_tone = { false, 0.0, 0.0, 0 };

/* ============================================================
 * Monitor - Audio output (XAudio2 primary, waveOut fallback)
 * ============================================================ */

#if defined(_WIN32)
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif
/* On Linux, waveOut* are inert stubs from win32_compat.h: the APU's
 * waveOut fallback path stays inactive and never produces audio. */

/* Ring of waveOut buffers for double-buffering */
#define WAVEOUT_NUM_BUFS 4
#define WAVEOUT_BUF_SAMPLES 2048  /* ~42.7ms at 48kHz, matches 8-frame delivery rate */
#define MIXER_FRAME_SAMPLES 256  /* Internal mixing frame size (matches frame_buf) */

typedef struct {
    HWAVEOUT hwo;
    WAVEHDR  hdrs[WAVEOUT_NUM_BUFS];
    int16_t  bufs[WAVEOUT_NUM_BUFS][WAVEOUT_BUF_SAMPLES][2];
    int      next_buf;
    bool     initialized;
    int      frames_written;
} WaveOutState;

static WaveOutState g_waveout = { 0 };

/* 5.1 surround (RECOMP_APU_OUTPUT=surround at the start; the game was told
 * so too, XC_AUDIO): six channels where the device has six speakers, else
 * Full DSP's stereo fold. RECOMP_APU_CHANNELS=6 makes six anyway (a 5.1 WAV
 * on a stereo PC: the capture is taken before our fold for the device),
 * =2 folds on any device. */
static void out_layout(int device51)
{
    const char *e = getenv("RECOMP_APU_CHANNELS");
    int force = (e && *e) ? atoi(e) : 0;
    g_out_ch = force == 6 ? 6 : force == 2 ? 2 : device51 ? 6 : 2;
    fprintf(stderr, "[APU] output: 5.1 surround (Full DSP), %d channels made%s\n", g_out_ch,
            force == 6 || force == 2 ? " (RECOMP_APU_CHANNELS)"
            : g_out_ch == 6 ? "" : ": the device has fewer speakers, our stereo fold");
}

void mcpx_apu_monitor_init(MCPXAPUState *d, Error **errp)
{
    const int surround = apu_fx_surround();
    (void)errp;
    d->monitor.stream = NULL;
    d->monitor.queued_bytes_low = 1024;
    d->monitor.queued_bytes_high = 3072;

    if (surround) {
        const char *e = getenv("RECOMP_APU_FOLD_LFE");
        xa2_set_channels(6);
        xa2_set_fold_lfe((e && *e) ? (float)atof(e) : 0.0f);
    }
    /* Try XAudio2 first (lower latency) */
    if (apu_pace_on())
        xa2_set_max_buffers(6);
    if (xa2_init()) {
#if defined(_WIN32)
        fprintf(stderr, "[APU] Using XAudio2 audio backend\n");
#else
        fprintf(stderr, "[APU] Using SDL3's audio (apu_out_sdl3.c)\n");
#endif
        if (surround)
            out_layout(xa2_source_channels() == 6);
        return;
    }
    if (surround)
        out_layout(0);
#if !defined(_WIN32)
    /* No waveOut outside Windows (win32_compat.h's do nothing). */
    fprintf(stderr, "[APU] no sound output: SDL3's audio did not start\n");
    return;
#endif
    fprintf(stderr, "[APU] XAudio2 unavailable, falling back to waveOut\n");

    WAVEFORMATEX wfx = { 0 };
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = 48000;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    MMRESULT mr = waveOutOpen(&g_waveout.hwo, WAVE_MAPPER, &wfx,
                               0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR) {
        fprintf(stderr, "[APU] waveOutOpen failed (error %u)\n", mr);
        g_waveout.initialized = false;
        return;
    }

    /* Prepare all headers */
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        memset(&g_waveout.hdrs[i], 0, sizeof(WAVEHDR));
        g_waveout.hdrs[i].lpData = (LPSTR)g_waveout.bufs[i];
        g_waveout.hdrs[i].dwBufferLength = WAVEOUT_BUF_SAMPLES * 2 * sizeof(int16_t);
        waveOutPrepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }

    g_waveout.next_buf = 0;
    g_waveout.initialized = true;
    g_waveout.frames_written = 0;

    fprintf(stderr, "[APU] waveOut audio output initialized (48kHz stereo 16-bit, %d buffers)\n",
            WAVEOUT_NUM_BUFS);
}

void mcpx_apu_monitor_finalize(MCPXAPUState *d)
{
    (void)d;
    if (xa2_is_active()) {
        xa2_shutdown();
        return;
    }
    if (!g_waveout.initialized) return;

    waveOutReset(g_waveout.hwo);
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        waveOutUnprepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }
    waveOutClose(g_waveout.hwo);
    g_waveout.initialized = false;
    fprintf(stderr, "[APU] waveOut audio output shut down (%d frames written)\n",
            g_waveout.frames_written);
}

/* Add one sample into a frame_buf slot, clamped to 16 bits. */
static inline void monitor_add(int16_t *slot, int32_t s)
{
    int32_t v = *slot + s;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    *slot = (int16_t)v;
}

/* RECOMP_APU_WAV=<file>: every sample the monitor hands to the output, as a
 * 48 kHz 16-bit stereo WAV. Tells a defect in the mix (it is in the file)
 * from one in the delivery (the file is clean, the speakers are not). The
 * header's sizes are rewritten every second, so a run killed by closing the
 * window still leaves a readable file. */
static FILE    *g_wav;
static uint32_t g_wav_frames;
static int      g_wav_ch = 2;      /* 6: a 5.1 WAV (WAVE_FORMAT_EXTENSIBLE) */

uint32_t mcpx_apu_wav_frames(void)
{
    return g_wav_frames;
}

/* A 5.1 WAV: FL FR C LFE + the side pair (Windows' 5.1), 16-bit PCM. */
static void wav_write_header6(void)
{
    static const uint8_t pcm[16] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
    uint32_t data = g_wav_frames * 12;
    uint8_t h[68];
    uint32_t v;
    uint16_t w;
    memcpy(h, "RIFF", 4);
    v = 60 + data;                     memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 40;                            memcpy(h + 16, &v, 4);
    w = 0xFFFE;                        memcpy(h + 20, &w, 2);  /* extensible */
    w = 6;                             memcpy(h + 22, &w, 2);
    v = 48000;                         memcpy(h + 24, &v, 4);
    v = 48000 * 12;                    memcpy(h + 28, &v, 4);
    w = 12;                            memcpy(h + 32, &w, 2);
    w = 16;                            memcpy(h + 34, &w, 2);
    w = 22;                            memcpy(h + 36, &w, 2);  /* cbSize */
    w = 16;                            memcpy(h + 38, &w, 2);  /* valid bits */
    v = 0x60F;                         memcpy(h + 40, &v, 4);  /* channel mask */
    memcpy(h + 44, pcm, 16);
    memcpy(h + 60, "data", 4);
    memcpy(h + 64, &data, 4);
    fseek(g_wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, g_wav);
    fseek(g_wav, 0, SEEK_END);
}

static void wav_write_header(void)
{
    if (g_wav_ch == 6) {
        wav_write_header6();
        return;
    }
    uint32_t data = g_wav_frames * 4;
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    uint32_t v = 36 + data;            memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16;                            memcpy(h + 16, &v, 4);
    uint16_t w = 1;                    memcpy(h + 20, &w, 2);  /* PCM */
    w = 2;                             memcpy(h + 22, &w, 2);  /* stereo */
    v = 48000;                         memcpy(h + 24, &v, 4);
    v = 48000 * 4;                     memcpy(h + 28, &v, 4);
    w = 4;                             memcpy(h + 32, &w, 2);
    w = 16;                            memcpy(h + 34, &w, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fseek(g_wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, g_wav);
    fseek(g_wav, 0, SEEK_END);
}

/* ch: 2, or 6 for the whole run (g_out_ch is fixed at the start). */
static void wav_append(const int16_t *buf, int frames, int ch)
{
    static int checked;
    if (!checked) {
        const char *path = getenv("RECOMP_APU_WAV");
        checked = 1;
        if (path && *path) {
            g_wav = fopen(path, "wb");
            if (g_wav) {
                g_wav_ch = ch;
                wav_write_header();
                fprintf(stderr, "[APU] writing output to %s%s\n", path,
                        ch == 6 ? " (5.1: FL FR C LFE SL SR)" : "");
            }
        }
    }
    if (!g_wav || ch != g_wav_ch)
        return;
    fwrite(buf, 2 * (size_t)ch, (size_t)frames, g_wav);
    uint32_t before = g_wav_frames / 48000;
    g_wav_frames += (uint32_t)frames;
    if (g_wav_frames / 48000 != before) {
        wav_write_header();
        fflush(g_wav);
    }
}

/* Samples produced but not yet handed to the output: XAudio2 and waveOut
 * take bigger buffers than the 256 samples one monitor frame makes. */
static int16_t g_xa2_stage[1024 * 6]; /* XA2_BUF_SAMPLES max, 2 or 6 channels */
static int     g_xa2_stage_fill = 0;
static int     g_waveout_fill = 0;

/* xbox_ApuSetOutputGain's gain on one monitor frame (48 kHz samples). */
static void out_gain_apply(int16_t (*buf)[2], int n)
{
    const float glide = 1.0f - expf(-1000.0f / (OUT_GAIN_MS * 48000.0f));
    const float release = 1.0f - expf(-1000.0f / (OUT_LIMIT_MS * 48000.0f));
    float target = g_out_gain_target;

    if (target == 1.0f && g_out_gain == 1.0f) {
        g_out_limit = 1.0f;
        return;
    }
    for (int i = 0; i < n; i++) {
        float l, r, peak, g;
        g_out_gain += (target - g_out_gain) * glide;
        if (fabsf(target - g_out_gain) < 1e-5f)
            g_out_gain = target;
        l = (float)buf[i][0] * (g_out_gain / 32768.0f);
        r = (float)buf[i][1] * (g_out_gain / 32768.0f);
        if (g_out_gain > 1.0f || g_out_limit < 1.0f) {
            g_out_limit += (1.0f - g_out_limit) * release;
            peak = fmaxf(fabsf(l), fabsf(r));
            if (peak * g_out_limit > OUT_LIMIT_CEIL) {
                g_out_limit = OUT_LIMIT_CEIL / peak;
                g_out_limited++;
            }
            l *= g_out_limit;
            r *= g_out_limit;
        }
        /* x 32768: a sample at gain 1 comes back exactly as it was. */
        g = 32768.0f;
        buf[i][0] = (int16_t)fmaxf(-32768.0f, fminf(32767.0f, l * g));
        buf[i][1] = (int16_t)fmaxf(-32768.0f, fminf(32767.0f, r * g));
    }
}

/* Output Mono (apu_fx_mono, any processing): both sides 0.5 x (L + R), on
 * the stereo frame before the output gain. 0.5 never clips; against Stereo
 * the field opening plays 0.9 dB quieter (median of 5 s windows), within
 * the 2 dB planned. A switch either way glides over MONO_GLIDE samples (no
 * click); Stereo / Headphones leave the samples untouched. The game is not
 * told (on the console its mono setting changes nothing it makes for us). */
#define MONO_GLIDE 1024                 /* 21 ms at 48 kHz */
static float g_mono;                    /* Mono's share now, 0..1 */

static void mono_apply(int16_t (*buf)[2], int n)
{
    const float target = apu_fx_mono() ? 1.0f : 0.0f;
    static int last = -1;
    if (target != (float)last) {
        if (last >= 0)
            fprintf(stderr, "[APU] output: %s (over %d ms)\n",
                    target > 0.0f ? "mono, both sides 0.5 x (L + R)" : "stereo again",
                    MONO_GLIDE / 48);
        else if (target > 0.0f)
            fprintf(stderr, "[APU] output: mono, both sides 0.5 x (L + R)\n");
        if (last < 0)
            g_mono = target;            /* no glide at the start */
        last = (int)target;
    }
    if (g_mono == 0.0f && target == 0.0f)
        return;
    for (int i = 0; i < n; i++) {
        int32_t l = buf[i][0], r = buf[i][1];
        int32_t m = (l + r) / 2;
        if (g_mono != target) {
            g_mono += target > g_mono ? 1.0f / MONO_GLIDE : -1.0f / MONO_GLIDE;
            if (g_mono < 0.0f || g_mono > 1.0f || fabsf(g_mono - target) < 0.5f / MONO_GLIDE)
                g_mono = target;
        }
        if (g_mono >= 1.0f) {
            buf[i][0] = buf[i][1] = (int16_t)m;
        } else {
            buf[i][0] = (int16_t)lrintf((float)l + ((float)m - (float)l) * g_mono);
            buf[i][1] = (int16_t)lrintf((float)r + ((float)m - (float)r) * g_mono);
        }
    }
}

/* Speaker test (apu.h xbox_ApuSpeakerTest; Conker to-do 231). The sound is
 * kept at 48 kHz, scaled to the game's own level in play (SPK_GAIN: its
 * peaks ~0.3, as the game's); the subwoofer gets it an octave down and
 * low-passed below 120 Hz (a cash register has no bass of its own), as
 * loud. The frame thread mixes it into the finished frame before Mono and
 * the master volume, the game's output faded out under it. Untouched until
 * the first request: the frame's samples stay exactly as before. */
#define SPK_GAIN  0.3f
#ifdef _WIN32
#define SPK_BARRIER() MemoryBarrier()
#else
#define SPK_BARRIER() __sync_synchronize()
#endif
#define SPK_GAP   24000                 /* 0.5 s between speakers in turn */
#define SPK_DUCK  1024                  /* 21 ms fade of the game's output */
typedef struct { int16_t *pcm, *lfe; int n, lfe_n; } SpkSound;
static SpkSound *volatile g_spk_sound;
static volatile LONG g_spk_req = -100;  /* asked: -100 nothing new, -1 stop, 0-7 */
static volatile LONG g_spk_now = -1;    /* playing (read by any thread) */
static int   g_spk_pos;                 /* sample in the sound; < 0 = in a gap */
static int   g_spk_turn = -1;           /* in turn: index in the order, else -1 */
static float g_spk_duck = 1.0f;         /* the game's share of the output */

static int16_t *spk_resample(const int16_t *in, int n, double step, int *out_n, float gain)
{
    int m = (int)((n - 1) / step) + 1;
    int16_t *o = m > 0 ? malloc(sizeof *o * (size_t)m) : NULL;
    if (!o)
        return NULL;
    for (int i = 0; i < m; i++) {
        double p = i * step;
        int a = (int)p;
        float f = (float)(p - a), x0 = in[a], x1 = in[a + 1 < n ? a + 1 : a];
        float v = (x0 + (x1 - x0) * f) * gain;
        o[i] = (int16_t)(v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v);
    }
    *out_n = m;
    return o;
}

void xbox_ApuSpeakerTestSound(const int16_t *pcm, int frames, int rate)
{
    SpkSound *s;
    if (g_spk_sound || !pcm || frames < 2 || rate < 8000)
        return;                         /* once (the sound never changes) */
    s = calloc(1, sizeof *s);
    if (!s)
        return;
    s->pcm = spk_resample(pcm, frames, rate / 48000.0, &s->n, SPK_GAIN);
    /* Subwoofer: half speed (an octave down), two one-pole low passes at
     * 120 Hz, then as loud (RMS) as the sound itself. */
    s->lfe = s->pcm ? spk_resample(s->pcm, s->n, 0.5, &s->lfe_n, 1.0f) : NULL;
    if (!s->lfe) {
        free(s->pcm);
        free(s);
        return;
    }
    {
        const float a = 1.0f - expf(-2.0f * 3.14159265f * 120.0f / 48000.0f);
        float y1 = 0.0f, y2 = 0.0f, *t = malloc(sizeof *t * (size_t)s->lfe_n);
        double e0 = 0.0, e1 = 0.0;
        if (t) {
            for (int i = 0; i < s->lfe_n; i++) {
                y1 += a * ((float)s->lfe[i] - y1);
                y2 += a * (y1 - y2);
                t[i] = y2;
                e1 += (double)y2 * y2;
            }
            for (int i = 0; i < s->n; i++)
                e0 += (double)s->pcm[i] * s->pcm[i];
            {
                float k = e1 > 0.0 ? (float)sqrt(e0 / s->n / (e1 / s->lfe_n)) : 0.0f;
                for (int i = 0; i < s->lfe_n; i++) {
                    float v = t[i] * k;
                    s->lfe[i] = (int16_t)(v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v);
                }
            }
            free(t);
        }
    }
    fprintf(stderr, "[SPKTEST] sound: %d samples at %d Hz -> %.2f s at 48 kHz (subwoofer %.2f s)\n",
            frames, rate, s->n / 48000.0, s->lfe_n / 48000.0);
    SPK_BARRIER();
    g_spk_sound = s;
}

int xbox_ApuSpeakerTest(int speaker)
{
    if (speaker != APU_SPEAKER_ASK)
        InterlockedExchange(&g_spk_req, speaker >= 0 && speaker <= APU_SPEAKER_ALL ? speaker : -1);
    return (int)InterlockedCompareExchange(&g_spk_now, 0, 0x7FFFFFFF);
}

int xbox_ApuOutputChannels(void)
{
    return g_out_ch;
}

/* The order "in turn" plays the output's speakers in: Windows' own. */
static int spk_order(int k)
{
    static const int six[6] = { 0, 2, 1, 5, 4, 3 };   /* FL C FR BR BL LFE */
    return g_out_ch == 6 ? (k < 6 ? six[k] : -1) : (k < 2 ? k : -1);
}

static const char *const k_spk_name[8] = {
    "front left", "front right", "centre", "subwoofer", "back left", "back right",
    "both front", "all in turn"
};

/* buf: n frames of ch channels (2 or 6), the frame thread. */
static void spk_test_apply(int16_t *buf, int ch, int n)
{
    const SpkSound *s = g_spk_sound;
    LONG r = InterlockedExchange(&g_spk_req, -100);
    if (r != -100) {
        if (r < 0 || !s) {
            if (g_spk_now >= 0)
                fprintf(stderr, "[SPKTEST] stopped\n");
            else if (r >= 0)
                fprintf(stderr, "[SPKTEST] no sound handed over: nothing to play\n");
            InterlockedExchange(&g_spk_now, -1);
            g_spk_turn = -1;
        } else {
            g_spk_turn = r == APU_SPEAKER_ALL ? 0 : -1;
            InterlockedExchange(&g_spk_now, r == APU_SPEAKER_ALL ? spk_order(0) : r);
            g_spk_pos = -(SPK_DUCK / 2);    /* the game half faded out first */
            fprintf(stderr, "[SPKTEST] %s (%d channels out)\n", k_spk_name[r], ch);
        }
    }
    if (g_spk_now < 0 && g_spk_duck >= 1.0f)
        return;
    for (int i = 0; i < n; i++) {
        int16_t *f = buf + (size_t)i * ch;
        const int now = (int)g_spk_now;
        float v = 0.0f;
        if (now >= 0 && g_spk_duck > 0.0f)
            g_spk_duck = g_spk_duck > 1.0f / SPK_DUCK ? g_spk_duck - 1.0f / SPK_DUCK : 0.0f;
        else if (now < 0 && g_spk_duck < 1.0f)
            g_spk_duck = g_spk_duck < 1.0f - 1.0f / SPK_DUCK ? g_spk_duck + 1.0f / SPK_DUCK : 1.0f;
        if (g_spk_duck < 1.0f)
            for (int c = 0; c < ch; c++)
                f[c] = (int16_t)lrintf(f[c] * g_spk_duck);
        if (now < 0 || !s)
            continue;
        if (g_spk_pos >= 0) {
            const int lfe = now == 3, len = lfe ? s->lfe_n : s->n;
            if (g_spk_pos < len) {
                v = (float)(lfe ? s->lfe : s->pcm)[g_spk_pos];
            } else if (g_spk_turn >= 0 && spk_order(g_spk_turn + 1) >= 0) {
                g_spk_turn++;
                InterlockedExchange(&g_spk_now, spk_order(g_spk_turn));
                g_spk_pos = -SPK_GAP;
                fprintf(stderr, "[SPKTEST] %s\n", k_spk_name[spk_order(g_spk_turn)]);
                continue;
            } else {
                InterlockedExchange(&g_spk_now, -1);
                g_spk_turn = -1;
                fprintf(stderr, "[SPKTEST] done\n");
                continue;
            }
        }
        g_spk_pos++;
        if (v == 0.0f)
            continue;
        if (ch == 6) {
            if (now == APU_SPEAKER_BOTH) {
                monitor_add(&f[0], (int32_t)v);
                monitor_add(&f[1], (int32_t)v);
            } else {
                monitor_add(&f[now], (int32_t)v);
            }
        } else {
            /* Stereo: the six speakers as the stereo fold places them. */
            const float h = 0.70710678f;
            float l = 0.0f, rr = 0.0f;
            switch (now) {
            case 0: l = v; break;
            case 1: rr = v; break;
            case 2: l = rr = v * h; break;
            case 4: l = v * h; break;
            case 5: rr = v * h; break;
            case APU_SPEAKER_BOTH: l = rr = v; break;
            default: break;         /* the subwoofer: not in the fold */
            }
            monitor_add(&f[0], (int32_t)l);
            monitor_add(&f[1], (int32_t)rr);
        }
    }
}

/* The same for 6 channels (5.1): one limiter gain for all of them, from the
 * loudest. The stereo one above stays as it was (Standard + Stereo must
 * give the same samples as before 5.1 came). */
static void out_gain_apply6(int16_t (*buf)[6], int n)
{
    const float glide = 1.0f - expf(-1000.0f / (OUT_GAIN_MS * 48000.0f));
    const float release = 1.0f - expf(-1000.0f / (OUT_LIMIT_MS * 48000.0f));
    float target = g_out_gain_target;

    if (target == 1.0f && g_out_gain == 1.0f) {
        g_out_limit = 1.0f;
        return;
    }
    for (int i = 0; i < n; i++) {
        float x[6], peak = 0.0f;
        g_out_gain += (target - g_out_gain) * glide;
        if (fabsf(target - g_out_gain) < 1e-5f)
            g_out_gain = target;
        for (int c = 0; c < 6; c++) {
            x[c] = (float)buf[i][c] * (g_out_gain / 32768.0f);
            peak = fmaxf(peak, fabsf(x[c]));
        }
        if (g_out_gain > 1.0f || g_out_limit < 1.0f) {
            g_out_limit += (1.0f - g_out_limit) * release;
            if (peak * g_out_limit > OUT_LIMIT_CEIL) {
                g_out_limit = OUT_LIMIT_CEIL / peak;
                g_out_limited++;
            }
            for (int c = 0; c < 6; c++)
                x[c] *= g_out_limit;
        }
        for (int c = 0; c < 6; c++)
            buf[i][c] = (int16_t)fmaxf(-32768.0f, fminf(32767.0f, x[c] * 32768.0f));
    }
}

void xbox_ApuSetOutputGain(float gain)
{
    if (!(gain >= 0.0f))
        gain = 1.0f;
    if (gain > OUT_GAIN_MAX)
        gain = OUT_GAIN_MAX;
    if (gain == g_out_gain_target)
        return;
    fprintf(stderr, "[APU] output gain %.3f (%+.1f dB); limiter turned down "
            "%u samples at the gain before\n", gain,
            gain > 0.0f ? 20.0f * log10f(gain) : -100.0f, g_out_limited);
    g_out_limited = 0;
    g_out_gain_target = gain;
}

/* Called once every 8 se_frames, i.e. every 256 samples (EP_FRAME_US).
 *
 * frame_buf holds those 256 samples: mcpx_apu_dsp_frame wrote one 32-sample
 * slice per se_frame (or the VP monitor added into it). This used to clear
 * frame_buf and then render 1024 (XAudio2) or 2048 (waveOut) samples of test
 * tone and software mixer per call, so whatever the guest's voices produced
 * through the VP/DSP pipeline was wiped before it reached the speakers, and
 * the output was fed 4-8x more samples per call than real time made (the
 * surplus was dropped by xa2_submit_samples when its queue was full).
 *
 * Now: add test tone and software mixer on top of the 256 samples already
 * there, append them to the output buffer, submit it when full, and clear
 * frame_buf for the next 8 frames. */
void mcpx_apu_monitor_frame(MCPXAPUState *d)
{
    if ((d->ep_frame_div + 1) % 8) {
        return;
    }

    const int n = MIXER_FRAME_SAMPLES;
    /* What goes out: the stereo frame, or (5.1) the six channels. */
    const int ch = g_out_ch;
    int16_t *frame = &d->monitor.frame_buf[0][0];

    if (g_audio_muted) {
        memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
        memset(d->monitor.frame_buf6, 0, sizeof(d->monitor.frame_buf6));
    } else {
        if (g_test_tone.active) {
            for (int i = 0; i < n; i++) {
                int16_t s = (int16_t)(sin(g_test_tone.phase) * g_test_tone.amplitude);
                monitor_add(&d->monitor.frame_buf[i][0], s);
                monitor_add(&d->monitor.frame_buf[i][1], s);
                g_test_tone.phase += g_test_tone.phase_inc;
                if (g_test_tone.phase >= 2.0 * M_PI)
                    g_test_tone.phase -= 2.0 * M_PI;
            }
        }
        mixer_render(d->monitor.frame_buf, n);
    }
    if (ch == 6) {
        /* Full DSP wrote its six speakers into frame_buf6 (apu_dsp.c); what
         * still came in stereo -- the monitor mix before the effects image
         * is loaded or while Full DSP fades in, the software mixer, the test
         * tone -- plays on the front pair. */
        for (int i = 0; i < n; i++) {
            monitor_add(&d->monitor.frame_buf6[i][0], d->monitor.frame_buf[i][0]);
            monitor_add(&d->monitor.frame_buf6[i][1], d->monitor.frame_buf[i][1]);
        }
        frame = &d->monitor.frame_buf6[0][0];
        spk_test_apply(frame, 6, n);
        out_gain_apply6(d->monitor.frame_buf6, n);
        if (g_out_muted)
            memset(d->monitor.frame_buf6, 0, sizeof(d->monitor.frame_buf6));
    } else {
        spk_test_apply(&d->monitor.frame_buf[0][0], 2, n);
        mono_apply(d->monitor.frame_buf, n);
        out_gain_apply(d->monitor.frame_buf, n);
        if (g_out_muted) {
            memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
        }
    }
    wav_append(frame, n, ch);

    if (xa2_is_active()) {
        int buf_size = xa2_get_buffer_size();
        if (buf_size > 1024) buf_size = 1024;
        memcpy(g_xa2_stage + g_xa2_stage_fill * ch, frame,
               n * ch * sizeof(int16_t));
        g_xa2_stage_fill += n;
        if (g_xa2_stage_fill >= buf_size) {
            unsigned long long played = 0;
            int q = -1;
            if (g_apu_prof_on || apu_pace_on())
                q = xa2_queue_probe(&played);
            if (q >= 0 && apu_pace_on())
                pace_update(q);
            if (g_apu_prof_on) {
                /* How far ahead of XAudio2 we are, how much it played since
                 * the last submit and how long that took (Proton's starving:
                 * we keep time, so who runs dry?). */
                static unsigned long long last_played;
                static double last_t;
                double t = prof_now_ms();
                if (q == 0)
                    g_apu_prof.xa2_starved++;
                if (q >= 0)
                    g_apu_prof.xa2_depth[q > 6 ? 6 : q]++;
                if (q >= 0 && last_t > 0.0 && played >= last_played) {
                    unsigned long long bite = played - last_played;
                    if (!g_apu_prof.xa2_bites || bite < g_apu_prof.xa2_bite_min)
                        g_apu_prof.xa2_bite_min = bite;
                    if (bite > g_apu_prof.xa2_bite_max)
                        g_apu_prof.xa2_bite_max = bite;
                    g_apu_prof.xa2_bites++;
                    if (t - last_t > g_apu_prof.xa2_gap_max)
                        g_apu_prof.xa2_gap_max = t - last_t;
                }
                last_played = played;
                last_t = q >= 0 ? t : 0.0;
            }
            if (!xa2_submit_samples_ch(g_xa2_stage, buf_size, ch)
                && g_apu_prof_on)
                g_apu_prof.xa2_dropped++;
            g_xa2_stage_fill = 0;
        }
    } else if (g_waveout.initialized) {
        int idx = g_waveout.next_buf;
        WAVEHDR *hdr = &g_waveout.hdrs[idx];

        /* Before starting a buffer, wait if it is still playing (with timeout) */
        if (g_waveout_fill == 0) {
            int wait_loops = 0;
            while (!(hdr->dwFlags & WHDR_DONE) && (hdr->dwFlags & WHDR_INQUEUE)) {
                qemu_mutex_unlock(&d->lock);
                Sleep(1);
                qemu_mutex_lock(&d->lock);
                if (++wait_loops > 50) break;
            }
        }

        if (ch == 6) {
            static float lfe = -1.0f;   /* RECOMP_APU_FOLD_LFE, as XAudio2's fold */
            if (lfe < 0.0f) {
                const char *e = getenv("RECOMP_APU_FOLD_LFE");
                lfe = (e && *e) ? (float)atof(e) : 0.0f;
            }
            xa2_fold6(frame, g_waveout.bufs[idx][g_waveout_fill], n, lfe);
        } else {
            memcpy(g_waveout.bufs[idx][g_waveout_fill], d->monitor.frame_buf,
                   n * 2 * sizeof(int16_t));
        }
        g_waveout_fill += n;
        if (g_waveout_fill >= WAVEOUT_BUF_SAMPLES) {
            hdr->dwFlags &= ~WHDR_DONE;
            waveOutWrite(g_waveout.hwo, hdr, sizeof(WAVEHDR));
            g_waveout.next_buf = (idx + 1) % WAVEOUT_NUM_BUFS;
            g_waveout.frames_written++;
            g_waveout_fill = 0;
        }
    }

    memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
    if (ch == 6)
        memset(d->monitor.frame_buf6, 0, sizeof(d->monitor.frame_buf6));
}

/* ============================================================
 * Throttle (timing control for frame pacing)
 * ============================================================ */

static void throttle(MCPXAPUState *d)
{
    if (d->ep_frame_div % 8) {
        return;
    }

    int64_t now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);

    /* A late wakeup is caught up: the next frames run back to back until the
     * clock is reached. This used to give the time up as soon as the thread
     * was one frame (5.3 ms) late, so every late wakeup -- frequent while the
     * title's 3D scenes load the CPU -- produced 256 samples fewer than real
     * time. The output queue lost that much for good, ran dry, and from then
     * on every late wakeup was a gap (Conker: Live & Reloaded, crackling in
     * menus and in game, 6200-7400 frames per 5 s instead of 7504; its movie
     * audio, played while the CPU is idle, was clean). Up to APU_MAX_LAG_US
     * behind -- about what the XAudio2 queue holds -- is made up; beyond
     * that the gap is already audible and the clock restarts. */
    const int64_t APU_MAX_LAG_US = 8 * EP_FRAME_US;
    if (d->next_frame_time_us == 0) {
        d->next_frame_time_us = now_us;
    } else if (now_us - d->next_frame_time_us > APU_MAX_LAG_US) {
        if (g_apu_prof_on) {
            g_apu_prof.throttle_resets++;
            g_apu_prof.throttle_lost_ms +=
                (now_us - d->next_frame_time_us) / 1000.0;
        }
        d->next_frame_time_us = now_us;
    }

    double t0 = g_apu_prof_on ? prof_now_ms() : 0.0;
    while (!d->pause_requested) {
        now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        int64_t remaining_ms = (d->next_frame_time_us - now_us) / 1000;
        if (remaining_ms > 0) {
            qemu_cond_timedwait(&d->cond, &d->lock, (int)remaining_ms);
        } else {
            break;
        }
    }
    if (apu_pace_on()) {
        /* The unrounded frame time (EP_FRAME_US is 62.5 ppm short), nudged
         * to hold XAudio2's queue (pace_update). */
        int64_t whole;
        g_pace_frac_us += PACE_FRAME_US * (1.0 + g_pace_ppm * 1e-6);
        whole = (int64_t)g_pace_frac_us;
        g_pace_frac_us -= (double)whole;
        d->next_frame_time_us += whole;
    } else {
        d->next_frame_time_us += EP_FRAME_US;
    }
    if (g_apu_prof_on) g_apu_prof.t_wait += prof_now_ms() - t0;

    d->sleep_acc_us += (int)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) - now_us);
}

/* ============================================================
 * se_frame - Process one audio frame (VP -> GP -> EP pipeline)
 * ============================================================ */

static void se_frame(MCPXAPUState *d)
{
    mcpx_apu_update_dsp_preference(d);
    mcpx_debug_begin_frame();
    g_dbg.gp_realtime = d->gp.realtime;
    g_dbg.ep_realtime = d->ep.realtime;

    int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t elapsed_ms = now_ms - d->frame_count_time_ms;
    if (elapsed_ms >= 1000) {
        g_dbg.utilization = 1.0f - d->sleep_acc_us / (elapsed_ms * 1000.0f);
        g_dbg.frames_processed = (int)(d->frame_count * 1000.0 / elapsed_ms + 0.5);
        d->frame_count_time_ms = now_ms;
        d->frame_count = 0;
        d->sleep_acc_us = 0;
    }
    d->frame_count++;

    /* Buffer for all mixbins for this frame */
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    memset(mixbins, 0, sizeof(mixbins));

    {
        double t0 = g_apu_prof_on ? prof_now_ms() : 0.0;
        mcpx_apu_vp_frame(d, mixbins);
        mcpx_apu_dsp_frame(d, mixbins);
        mcpx_apu_xgscnt_advance(d, NUM_SAMPLES_PER_FRAME);
        double t1 = g_apu_prof_on ? prof_now_ms() : 0.0;
        mcpx_apu_monitor_frame(d);
        if (g_apu_prof_on) {
            g_apu_prof.t_vp += t1 - t0;
            g_apu_prof.t_mon += prof_now_ms() - t1;
            g_apu_prof.se_frames++;
        }
    }

    d->ep_frame_div++;

    mcpx_debug_end_frame();
}

/* ============================================================
 * Trapped front end: wait, don't play silence
 * ============================================================ */

/* RECOMP_APU_TRAP_WAIT=<ms>: how long the frame thread waits for a trapped
 * or halted front end before it plays silence (default 40, about what
 * throttle() can catch up; 0 = never wait: the old silent frames). */
static int64_t apu_trap_wait_us(void)
{
    static int64_t v = -1;
    if (v < 0) {
        const char *e = getenv("RECOMP_APU_TRAP_WAIT");
        int ms = (e && *e) ? atoi(e) : 40;
        if (ms < 0) ms = 0;
        if (ms > 1000) ms = 1000;
        v = (int64_t)ms * 1000;
    }
    return v;
}

static bool fe_stopped(MCPXAPUState *d)
{
    uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
    return (fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) ||
           (fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED);
}

/* The front end is trapped -- the title's service routine has to answer a
 * notification, e.g. the idle-voice one after every sound that ends -- or
 * halted. The voice processor must not run then (a second notification would
 * overwrite the trapped method and argument), and this thread used to hand
 * that frame's 32 samples to the output anyway, as silence: 0.67 ms of
 * digital zero in the middle of whatever was playing, 4-16 frames in a row
 * while the interrupt was held off by a guest thread at raised IRQL. That was
 * the crackle, at any frame rate (Conker: Live & Reloaded, worst in busy
 * scenes: many short sounds, many traps). xemu waits instead, its output
 * paced by the audio device. So do we now: no frame is made, the interrupt
 * keeps being offered, and once the front end runs again throttle() renders
 * the missed frames back to back while the XAudio2 queue bridges the wait.
 * A trap longer than RECOMP_APU_TRAP_WAIT still turns into silence, with the
 * clock running on (what a long stop sounded like before too). *since_us is
 * when the front end was first seen stopped (0 = running). Returns with
 * d->lock held; the caller re-reads FECTL. */
static void wait_fe_trap(MCPXAPUState *d, int64_t *since_us)
{
    const int64_t limit = apu_trap_wait_us();
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    double t0 = 0.0;
    bool waited = false;

    if (limit <= 0)
        return;
    if (*since_us == 0)
        *since_us = now;
    if (now - *since_us >= limit)
        return;                       /* given up on this one already */
    if (g_apu_prof_on) t0 = prof_now_ms();

    while (!qatomic_read(&d->exiting) && !d->pause_requested &&
           !qatomic_read(&g_host_paused)) {
        mcpx_apu_dsp_ack_poll(d);
        if (d->set_irq) {
            update_irq(d);
            d->set_irq = false;
        }
        apu_deliver_irq(d);           /* the routine that clears the trap */
        if (!fe_stopped(d))
            break;
        now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        if (now - *since_us >= limit) {
            if (g_apu_prof_on) g_apu_prof.trap_timeouts++;
            break;
        }
        /* d->lock is free meanwhile: guest register writes get in. */
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
        waited = true;
    }
    if (g_apu_prof_on && waited) {
        double ms = prof_now_ms() - t0;
        g_apu_prof.trap_waits++;
        g_apu_prof.t_trap += ms;
        if (ms > g_apu_prof.max_trap) g_apu_prof.max_trap = ms;
    }
}

/* A stream voice about to run out of a short packet before the title has
 * refilled its other one (mcpx_apu_vp_ssl_wait_needed): wait for the refill
 * with d->lock free, as wait_fe_trap waits for a trap's routine, so the
 * voice plays on into the new packet instead of the old one. The time comes
 * back afterwards (throttle runs the frames back to back; the XAudio2 queue
 * bridges a few ms). */
static void wait_ssl_refill(MCPXAPUState *d)
{
    const int64_t limit = mcpx_apu_vp_ssl_wait_limit_us();
    int64_t start;
    double t0;

    if (limit <= 0 || !mcpx_apu_vp_ssl_wait_needed(d))
        return;
    start = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    t0 = g_apu_prof_on ? prof_now_ms() : 0.0;
    for (;;) {
        if (d->set_irq) {
            update_irq(d);
            d->set_irq = false;
        }
        apu_deliver_irq(d);           /* the done interrupt, if held */
        if (!mcpx_apu_vp_ssl_wait_needed(d))
            break;
        if (qatomic_read(&d->exiting) || d->pause_requested ||
            qatomic_read(&g_host_paused))
            break;                    /* asked again on the next frame */
        if (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - start >= limit) {
            mcpx_apu_vp_ssl_wait_give_up(d);
            if (g_apu_prof_on) g_apu_prof.ssl_wait_timeouts++;
            break;
        }
        /* d->lock is free meanwhile: the title's refill gets in. */
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
    }
    if (g_apu_prof_on) {
        double ms = prof_now_ms() - t0;
        g_apu_prof.ssl_waits++;
        g_apu_prof.t_ssl_wait += ms;
        if (ms > g_apu_prof.max_ssl_wait) g_apu_prof.max_ssl_wait = ms;
    }
}

/* ============================================================
 * APU frame thread (background processing)
 * ============================================================ */

static void *mcpx_apu_frame_thread(void *arg)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(arg);
    int64_t fe_stop_since = 0;      /* wait_fe_trap: 0 = front end running */
    s_title_fp = apu_ftz_on() ? apu_fp_begin() : 0;
    qemu_mutex_lock(&d->lock);

    while (!qatomic_read(&d->exiting)) {
        if (d->pause_requested && !g_test_tone.active && !g_mixer_active_count) {
            d->is_idle = true;
            qemu_cond_signal(&d->idle_cond);
            qemu_cond_wait(&d->cond, &d->lock);
            d->is_idle = false;
            continue;
        }

        /* A host pause (xbox_ApuSetPaused): no voice advances, no
         * interrupt is raised, so every sound carries on from the same
         * sample afterwards. The title is held too and does not notice.
         * The clock restarts after it rather than catching up. Polled: the
         * caller does not take d->lock. */
        if (qatomic_read(&g_host_paused)) {
            qemu_cond_timedwait(&d->cond, &d->lock, 10);
            d->next_frame_time_us = 0;
            continue;
        }

        /* Always run the audio output loop — the software mixer and test tone
         * need continuous frame delivery regardless of APU register state.
         * The VP/DSP pipeline (se_frame) only runs when registers allow it. */
        throttle(d);

        /* The doorbell ack stands in for the GP DSP, which on hardware runs
         * whatever the front end is doing. Tying it to se_frame stopped it
         * whenever FECTL was trapped or halted, and DirectSound then waits
         * forever to post its next command: Burnout 3 stalls in
         * sub_002F805E polling the same doorbell it was acked on at init. */
        mcpx_apu_dsp_ack_poll(d);

        int xcntmode = GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                                NV_PAPU_SECTL_XCNTMODE);
        if (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF && !g_test_tone.active &&
            fe_stopped(d)) {
            /* Wait for the title's service routine rather than play
             * silence (wait_fe_trap). Inside this frame's slot, after
             * throttle(), so the clock is not advanced twice. */
            wait_fe_trap(d, &fe_stop_since);
            xcntmode = GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                                NV_PAPU_SECTL_XCNTMODE);
        }
        bool apu_active = (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF) &&
                          !fe_stopped(d);
        if (apu_active)
            fe_stop_since = 0;

        if (apu_active && !g_test_tone.active) {
            wait_ssl_refill(d);
            /* Full pipeline: VP voices → DSP → monitor → waveOut */
            se_frame(d);
        } else {
            /* Lightweight: just monitor frame (test tone + software mixer).
             * A silent 32-sample slice of the output: the APU switched off,
             * or a front end stopped longer than RECOMP_APU_TRAP_WAIT. */
            mcpx_apu_monitor_frame(d);
            d->ep_frame_div++;
            if (g_apu_prof_on) g_apu_prof.idle_frames++;
        }

        /* What xemu's frame thread does after each frame: turn a pending
         * notification (set by the voice processor or a trapped method) into
         * the interrupt line. Nothing here ever did, so the line never rose
         * even before there was anything to deliver it to. */
        if (d->set_irq) {
            update_irq(d);
            d->set_irq = false;
        }
        apu_deliver_irq(d);
        if (g_apu_prof_on) {
            static double last;
            double now = prof_now_ms();
            if (last > 0.0 && now - last > g_apu_prof.max_loop)
                g_apu_prof.max_loop = now - last;
            last = now;
            g_apu_prof.loops++;
        }
        prof_report();

        /* Let the guest in once per frame.
         *
         * The thread holds d->lock for its whole loop and only drops it inside
         * throttle()'s wait. Once voices really play, processing can run
         * behind real time, throttle never waits, and the lock is never
         * released -- while every VOICE_ON/OFF/RELEASE the title writes needs
         * it (voice_lock). A critical section is not fair, so the title's
         * thread starved there indefinitely: Burnout 3 froze on its vehicle
         * select, blocked in voice_lock at raised IRQL, which in turn held
         * off every USB interrupt. */
        qemu_mutex_unlock(&d->lock);
        apu_yield_lock();
        {
            double tl = g_apu_prof_on ? prof_now_ms() : 0.0;
            qemu_mutex_lock(&d->lock);
            if (g_apu_prof_on) {
                double ms = prof_now_ms() - tl;
                g_apu_prof.t_relock += ms;
                if (ms > g_apu_prof.max_relock) g_apu_prof.max_relock = ms;
            }
        }
    }

    qemu_mutex_unlock(&d->lock);
    return NULL;
}

/* ============================================================
 * Wait for idle / resume helpers
 * ============================================================ */

static void mcpx_apu_wait_for_idle(MCPXAPUState *d)
{
    d->pause_requested = true;
    qemu_cond_signal(&d->cond);
    while (!d->is_idle) {
        qemu_cond_wait(&d->idle_cond, &d->lock);
    }
}

static void mcpx_apu_resume(MCPXAPUState *d)
{
    d->pause_requested = false;
    qemu_cond_signal(&d->cond);
}

void xbox_ApuSetPaused(int on)
{
    if (InterlockedExchange(&g_host_paused, on ? 1 : 0) == (on ? 1 : 0))
        return;
    /* The output keeps what it has queued and plays it on resume. */
    if (xa2_is_active())
        xa2_set_paused(on);
    else if (g_waveout.initialized && on)
        waveOutPause(g_waveout.hwo);
    else if (g_waveout.initialized)
        waveOutRestart(g_waveout.hwo);
    fprintf(stderr, "[APU] host pause %s\n", on ? "on" : "off");
}

/* ============================================================
 * Reset
 * ============================================================ */

static void mcpx_apu_reset_locked(MCPXAPUState *d)
{
    memset(d->regs, 0, sizeof(d->regs));
    mcpx_apu_vp_reset(d);

    if (d->gp.dsp) {
        memset((void *)d->gp.dsp->core.pram_opcache, 0,
               sizeof(d->gp.dsp->core.pram_opcache));
    }
    if (d->ep.dsp) {
        memset((void *)d->ep.dsp->core.pram_opcache, 0,
               sizeof(d->ep.dsp->core.pram_opcache));
    }
    d->set_irq = false;
}

/* ============================================================
 * Public API: Init / Shutdown
 * ============================================================ */

/* The DLL's init (ApuApi.init); the .exe's mcpx_apu_init_standalone
 * (apu_loader.c) loads the DLL and calls it. */
MCPXAPUState *mcpx_apu_init_core(uint8_t *ram_ptr)
{
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(MCPXAPUState));
    if (!d) {
        fprintf(stderr, "[APU] Failed to allocate MCPXAPUState\n");
        return NULL;
    }

    g_apu_ram_ptr = ram_ptr;
    g_state = d;
    g_apu_prof_on = getenv("RECOMP_APU_PROFILE") != NULL;
    {
        const char *e = getenv("RECOMP_APU_MUTE");
        g_out_muted = e && atoi(e) != 0;
        if (g_out_muted) {
            fprintf(stderr, "[APU] output muted (RECOMP_APU_MUTE)\n");
        }
    }
    d->ram_ptr = ram_ptr;

    d->set_irq = false;
    d->exiting = false;
    d->is_idle = false;
    d->pause_requested = true;

    qemu_mutex_init(&d->lock);
    qemu_mutex_lock(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);

    /* Init VP (voice processor) */
    mcpx_apu_vp_init(d);

    /* Init DSP (GP/EP - stubbed) */
    mcpx_apu_dsp_init(d);

    /* Init software mixer for DirectSound bridge */
    mixer_init();

    /* Init monitor (waveOut output) */
    Error *local_err = NULL;
    mcpx_apu_monitor_init(d, &local_err);
    if (local_err) {
        warn_reportf_err(local_err, "mcpx_apu_monitor_init failed: ");
    }

    /* Start background frame thread */
    qemu_thread_create(&d->apu_thread, "mcpx.apu_thread",
                       mcpx_apu_frame_thread, d, QEMU_THREAD_JOINABLE);
    /* Above the guest's threads, like any audio thread: it sleeps ~93% of
     * the time in throttle(), but when the host is overloaded a normal-
     * priority frame thread got the CPU 30 ms late per loop and fell to
     * ~900 of 7504 frames per 5 s (Conker field, 16 busy host processes):
     * the clock restarts and the output runs dry -- pops. */
    {
        const char *e = getenv("RECOMP_APU_THREAD_PRIO");
        if (!(e && *e == '0') &&
            SetThreadPriority(d->apu_thread.thread, THREAD_PRIORITY_TIME_CRITICAL))
            fprintf(stderr, "[APU] frame thread at time-critical priority\n");
    }
    mcpx_apu_wait_for_idle(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU] MCPX APU initialized (standalone)\n");
    fprintf(stderr, "[APU]   RAM pointer: %p\n", (void *)ram_ptr);
    fprintf(stderr, "[APU]   MMIO base: 0xFE800000 (512KB)\n");
    fprintf(stderr, "[APU]   VP: %d max voices, %d samples/frame\n",
            MCPX_HW_MAX_VOICES, NUM_SAMPLES_PER_FRAME);
    return d;
}

void mcpx_apu_shutdown(MCPXAPUState *d)
{
    if (!d) return;

    fprintf(stderr, "[APU] Shutting down MCPX APU...\n");

    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    qatomic_set(&d->exiting, true);
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);

    qemu_thread_join(&d->apu_thread);
    mcpx_apu_vp_finalize(d);
    mcpx_apu_monitor_finalize(d);

    free(d);
    g_state = NULL;
    fprintf(stderr, "[APU] Shutdown complete\n");
}

/* ============================================================
 * VP MMIO handlers (sub-region at +0x20000)
 *
 * These are called when the game writes to the VP PIO registers
 * to configure voices, SSL, etc.
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size);
void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size);

/* Dispatch a VP-region access (offset 0x20000-0x2FFFF from APU base) */
void mcpx_apu_dispatch_mmio(MCPXAPUState *d, hwaddr addr, uint64_t val,
                             unsigned int size, bool is_write)
{
    if (addr >= 0x20000 && addr < 0x30000) {
        /* VP region */
        hwaddr vp_addr = addr - 0x20000;
        if (is_write) {
            mcpx_apu_vp_write(d, vp_addr, val, size);
        }
        /* VP reads handled by caller if needed */
    } else if (addr < 0x20000) {
        /* Main APU registers */
        if (is_write) {
            mcpx_apu_write(d, addr, val, size);
        }
    }
    else if (is_write) {
        /* GP (0x30000) and EP (0x50000) regions */
        mcpx_apu_gp_ep_write(d, addr, (uint32_t)val);
    }
}

/* ============================================================
 * Public MMIO API (called from VEH or MMIO hook)
 * addr is offset from APU base (0xFE800000)
 * ============================================================ */

uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size)
{
    if (!d) return 0;
    if (addr >= 0x20000 && addr < 0x30000) {
        return mcpx_apu_vp_read(d, addr - 0x20000, size);
    } else if (addr < 0x20000) {
        return mcpx_apu_read(d, (hwaddr)addr, size);
    }
    return mcpx_apu_gp_ep_read(d, (hwaddr)addr);
}

void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size)
{
    if (!d) return;
    mcpx_apu_dispatch_mmio(d, (hwaddr)addr, val, size, true);
}

/* ============================================================
 * APU Test Tone - Direct waveOut sine generator
 *
 * Bypasses the VP pipeline entirely and writes a 440Hz sine wave
 * directly to the monitor frame_buf. This verifies that waveOut
 * output works correctly.
 * ============================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void mcpx_apu_play_test_tone(MCPXAPUState *d)
{
    if (!d) {
        fprintf(stderr, "[APU-TEST] No APU state\n");
        return;
    }

    if (g_test_tone.active) {
        /* Toggle off */
        g_test_tone.active = false;
        fprintf(stderr, "[APU-TEST] Test tone OFF\n");
        return;
    }

    /* 440Hz at 48kHz sample rate */
    g_test_tone.phase = 0.0;
    g_test_tone.phase_inc = 2.0 * M_PI * 440.0 / 48000.0;
    g_test_tone.amplitude = 6000;  /* ~18% of full scale */
    g_test_tone.active = true;

    /* Make sure waveOut is running - enable SECTL and resume APU thread */
    qemu_mutex_lock(&d->lock);
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE & ~NV_PAPU_SECTL_XCNTMODE_OFF;
    d->regs[NV_PAPU_FECTL] = NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING;
    /* Initialize empty voice lists so VP frame doesn't crash */
    d->regs[NV_PAPU_TVL2D] = 0xFFFF;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    mcpx_apu_resume(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU-TEST] Test tone ON - 440Hz sine, amplitude=%d\n",
            g_test_tone.amplitude);
}

/* ============================================================
 * Software mixer - mixes DirectSound buffers to waveOut
 *
 * This bypasses the VP hardware voice pipeline entirely.
 * DirectSound buffers register PCM data here, and the APU
 * frame thread mixes them into the monitor frame_buf.
 * ============================================================ */

static void mixer_init(void)
{
    if (g_mixer_initialized) return;
    InitializeCriticalSection(&g_mixer_cs);
    memset(g_mixer_voices, 0, sizeof(g_mixer_voices));
    g_mixer_initialized = true;
}

int apu_mixer_alloc_voice(void)
{
    if (!g_mixer_initialized) mixer_init();
    EnterCriticalSection(&g_mixer_cs);
    for (int i = 0; i < APU_MIXER_MAX_VOICES; i++) {
        if (!g_mixer_voices[i].active && !g_mixer_voices[i].pcm_data) {
            g_mixer_voices[i].volume = 1.0f;
            g_mixer_voices[i].sample_rate = 44100;
            g_mixer_voices[i].num_channels = 2;
            LeaveCriticalSection(&g_mixer_cs);
            return i;
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
    return -1;
}

void apu_mixer_free_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    apu_mixer_stop(slot);
    g_mixer_voices[slot].pcm_data = NULL;
    g_mixer_voices[slot].pcm_bytes = 0;
    g_mixer_voices[slot].play_offset = 0;
    LeaveCriticalSection(&g_mixer_cs);
}

APUMixerVoice *apu_mixer_get_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return NULL;
    return &g_mixer_voices[slot];
}

int apu_mixer_set_position(int slot, uint32_t byte_offset)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return 0;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    uint32_t frame_bytes = v->num_channels * sizeof(int16_t);
    int valid = (v->num_channels == 1 || v->num_channels == 2) &&
                byte_offset < v->pcm_bytes &&
                byte_offset / frame_bytes < v->pcm_bytes / frame_bytes;
    if (valid) v->play_offset = ((uint64_t)(byte_offset / frame_bytes)) << 16;
    LeaveCriticalSection(&g_mixer_cs);
    return valid;
}

void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping)
{
    if (byte_offset) *byte_offset = 0;
    if (active) *active = 0;
    if (looping) *looping = 0;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (byte_offset) *byte_offset = (uint32_t)(v->play_offset >> 16) *
                                    v->num_channels * sizeof(int16_t);
    if (active) *active = v->active;
    if (looping) *looping = v->active && v->looping;
    LeaveCriticalSection(&g_mixer_cs);
}

void apu_mixer_play(int slot, int looping)
{
    if (g_audio_muted) return;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (!v->pcm_data || (v->num_channels != 1 && v->num_channels != 2) ||
        v->pcm_bytes < v->num_channels * sizeof(int16_t)) {
        LeaveCriticalSection(&g_mixer_cs);
        return;
    }
    v->looping = looping;
    if (!v->active) InterlockedIncrement((volatile LONG *)&g_mixer_active_count);
    v->active = 1;

    static int play_log_count = 0;
    if (play_log_count < 20) {
        fprintf(stderr, "[APU-MIX] Play voice %d: %u bytes, %u ch, %u Hz, vol=%.2f, loop=%d\n",
                slot, v->pcm_bytes, v->num_channels, v->sample_rate, v->volume, looping);
        play_log_count++;
    }
    LeaveCriticalSection(&g_mixer_cs);

    /* The frame thread takes the APU lock before the mixer lock. */
    extern MCPXAPUState *g_state;
    if (g_state) {
        qemu_mutex_lock(&g_state->lock);
        g_state->pause_requested = false;
        qemu_cond_signal(&g_state->cond);
        qemu_mutex_unlock(&g_state->lock);
    }
}

void apu_mixer_stop(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    if (g_mixer_voices[slot].active) {
        g_mixer_voices[slot].active = 0;
        InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
    }
    LeaveCriticalSection(&g_mixer_cs);
}

/* Mix all active voices into frame_buf. Called from mcpx_apu_monitor_frame.
 * Keep 16 fractional bits in a wide offset so buffers can exceed 65536 frames. */
static void mixer_render(int16_t frame_buf[][2], int num_samples)
{
    if (!g_mixer_initialized) return;
    EnterCriticalSection(&g_mixer_cs);

    for (int v = 0; v < APU_MIXER_MAX_VOICES; v++) {
        APUMixerVoice *voice = &g_mixer_voices[v];
        if (!voice->active || !voice->pcm_data || voice->pcm_bytes == 0)
            continue;

        uint32_t total_frames = voice->pcm_bytes / sizeof(int16_t);
        if (voice->num_channels == 2) total_frames /= 2;
        if (total_frames == 0) continue;

        /* Fixed-point 16.16 increment per output sample */
        uint64_t inc = ((uint64_t)voice->sample_rate << 16) / 48000;
        uint64_t pos = voice->play_offset;
        uint64_t end = (uint64_t)total_frames << 16;
        float vol = voice->volume;

        for (int i = 0; i < num_samples; i++) {
            uint32_t src_frame = pos >> 16;

            if (src_frame >= total_frames) {
                if (voice->looping) {
                    pos %= end;
                    src_frame = (uint32_t)(pos >> 16);
                } else {
                    pos = 0;
                    voice->active = 0;
                    InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
                    break;
                }
            }

            int32_t left, right;
            if (voice->num_channels >= 2) {
                left  = (int32_t)(voice->pcm_data[src_frame * 2] * vol);
                right = (int32_t)(voice->pcm_data[src_frame * 2 + 1] * vol);
            } else {
                left = right = (int32_t)(voice->pcm_data[src_frame] * vol);
            }

            /* Accumulate (mix) into frame_buf with clamping */
            int32_t mixed_l = frame_buf[i][0] + left;
            int32_t mixed_r = frame_buf[i][1] + right;
            if (mixed_l > 32767) mixed_l = 32767;
            if (mixed_l < -32768) mixed_l = -32768;
            if (mixed_r > 32767) mixed_r = 32767;
            if (mixed_r < -32768) mixed_r = -32768;
            frame_buf[i][0] = (int16_t)mixed_l;
            frame_buf[i][1] = (int16_t)mixed_r;

            pos += inc;
        }

        voice->play_offset = pos;
        uint32_t end_frame = pos >> 16;
        if (end_frame >= total_frames) {
            if (voice->looping) {
                voice->play_offset = pos % end;
            } else if (voice->active) {
                voice->play_offset = 0;
                voice->active = 0;
                InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
            }
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
}
