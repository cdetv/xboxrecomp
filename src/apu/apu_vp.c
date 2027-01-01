/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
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
#include "apu_fx.h"
#include "fpconv.h"

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    stb_phys(address_space_memory, notify_offset, (uint8_t)status);
    stb_phys(address_space_memory, notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

static void voice_resample_reset(uint16_t v);

/* RECOMP_APU_PROFILE: clicks per voice. A click is a jump in the voice's own
 * resampled output (second difference > 0.18 of full scale) -- what made
 * Conker's menu music crackle while its movie audio was clean. Kept with the
 * voice's format so the guilty decode path can be named. */
static float         s_clk_hist[MCPX_HW_MAX_VOICES][2];
static unsigned long s_clk_count[MCPX_HW_MAX_VOICES];
static unsigned long s_clk_frames[MCPX_HW_MAX_VOICES];
static uint32_t      s_clk_fmt[MCPX_HW_MAX_VOICES];
static float         s_clk_rate[MCPX_HW_MAX_VOICES];
static int           s_clk_segcs[MCPX_HW_MAX_VOICES];   /* stream: SSL segment's */

static void prof_voice_clicks(uint16_t v, float samples[][2], uint32_t fmt,
                              float rate)
{
    float *h = s_clk_hist[v];
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float x = samples[i][0];
        float d2 = x - 2.0f * h[1] + h[0];
        if (fabsf(d2) > 0.18f && s_clk_frames[v]) s_clk_count[v]++;
        h[0] = h[1];
        h[1] = x;
    }
    s_clk_frames[v]++;
    s_clk_fmt[v] = fmt;
    s_clk_rate[v] = rate;
}

/* RECOMP_APU_PROFILE: where each voice goes. Per voice and mixbin, the
 * largest gain (envelope x volume / headroom) seen in the window, and the
 * voice's own peak sample, so the stereo mixdown can be checked against
 * what the guest routed (dialogue to the centre bin, 3D sends, reverb). */
static float         s_route_gain[MCPX_HW_MAX_VOICES][NUM_MIXBINS];
static float         s_route_peak[MCPX_HW_MAX_VOICES];
/* Stereo voices: which sample columns feed each bin (bit 0 = column 0 from
 * the even slots, bit 1 = column 1 from the odd), printed as /0, /1, /01. */
static uint8_t       s_route_cols[MCPX_HW_MAX_VOICES][NUM_MIXBINS];

static void prof_voice_route(uint16_t v, const int bin[8], const float gain[8],
                             float samples[][2], unsigned int channels)
{
    for (int b = 0; b < 8; b++) {
        if (gain[b] > s_route_gain[v][bin[b]])
            s_route_gain[v][bin[b]] = gain[b];
        if (channels == 2 && gain[b] > 0.0f)
            s_route_cols[v][bin[b]] |= (uint8_t)(1u << (b & 1));
    }
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        for (unsigned int c = 0; c < channels; c++)
            if (fabsf(samples[i][c]) > s_route_peak[v])
                s_route_peak[v] = fabsf(samples[i][c]);
}

static void prof_voices_routing(void)
{
    char line[2048];
    size_t len = 0;
    int shown = 0;
    line[0] = 0;
    for (int v = 0; v < MCPX_HW_MAX_VOICES && shown < 16; v++) {
        if (s_route_peak[v] <= 0.0f)
            continue;
        len += (size_t)snprintf(line + len, sizeof(line) - len, " v%d%s(%.2f)",
                                v, v < MCPX_HW_MAX_3D_VOICES ? "/3d" : "",
                                s_route_peak[v]);
        for (int b = 0; b < NUM_MIXBINS && len < sizeof(line); b++)
            if (s_route_gain[v][b] > 0.0f) {
                static const char *const cols[4] = { "", "/0", "/1", "/01" };
                len += (size_t)snprintf(line + len, sizeof(line) - len, " %d:%.0f%s",
                                        b, 20.0f * log10f(s_route_gain[v][b]),
                                        cols[s_route_cols[v][b] & 3]);
            }
        if (len < sizeof(line))
            len += (size_t)snprintf(line + len, sizeof(line) - len, " |");
        shown++;
        if (len >= sizeof(line)) break;
    }
    if (g_state)
        fprintf(stderr, "  [APUPROF] hrtf submixes %d,%d,%d,%d headroom %d\n",
                g_state->vp.hrtf_submix[0], g_state->vp.hrtf_submix[1],
                g_state->vp.hrtf_submix[2], g_state->vp.hrtf_submix[3],
                g_state->vp.hrtf_headroom);
    fprintf(stderr, "  [APUPROF] routing (voice(peak) bin:dB):%s\n",
            line[0] ? line : " none");
    memset(s_route_gain, 0, sizeof(s_route_gain));
    memset(s_route_peak, 0, sizeof(s_route_peak));
    memset(s_route_cols, 0, sizeof(s_route_cols));
}

/* Printed by prof_report every 5 s: the voices that clicked most. */
void mcpx_apu_vp_prof_voices(void)
{
    char line[1024];
    size_t len = 0;
    line[0] = 0;
    for (int k = 0; k < 6; k++) {
        int best = -1;
        for (int v = 0; v < MCPX_HW_MAX_VOICES; v++)
            if (s_clk_frames[v] && (best < 0 || s_clk_count[v] > s_clk_count[best]))
                best = v;
        if (best < 0 || !s_clk_frames[best])
            break;
        uint32_t f = s_clk_fmt[best];
        bool stream = (f & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
        int cs = stream ? s_clk_segcs[best] : (int)GET_MASK(f, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
        len += (size_t)snprintf(line + len, sizeof(line) - len,
            " v%d:%lu clicks/%lu fr [%s%s cs%d ss%d spb%d%s rate %.3f fmt %08X]",
            best, s_clk_count[best], s_clk_frames[best],
            stream ? "stream" : "buffer",
            (f & NV_PAVS_VOICE_CFG_FMT_STEREO) ? " stereo" : " mono", cs,
            (int)GET_MASK(f, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE),
            (int)GET_MASK(f, NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK) + 1,
            (f & NV_PAVS_VOICE_CFG_FMT_LOOP) ? " loop" : "",
            s_clk_rate[best], f);
        s_clk_frames[best] = 0;   /* taken; cleared below with the rest */
        if (len >= sizeof(line)) break;
    }
    fprintf(stderr, "  [APUPROF] voices by clicks:%s\n", line[0] ? line : " none");
    prof_voices_routing();
    memset(s_clk_count, 0, sizeof(s_clk_count));
    memset(s_clk_frames, 0, sizeof(s_clk_frames));
}

/* RECOMP_APU_HRTF: HRTF filtering of 3D voices, default on (see
 * voice_process). Replaces the xemu config flag the shim pins to false. */
static bool apu_hrtf_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        on = (e && *e) ? (atoi(e) != 0) : 1;
        fprintf(stderr, "[APU] HRTF for 3D voices: %s\n", on ? "on" : "off");
    }
    return on != 0;
}

/* RECOMP_APU_DECLICK: smooth the steps the frame-based mix makes, default
 * on (0 = off, the xemu output, for A/B). A voice's gains (volume per bin,
 * amplitude envelope) are set once per 32-sample frame, so every change was
 * a step; a voice that stops (VOICE_OFF, a forced release, a pause) left the
 * output at once from whatever value it had; and a voice whose data ended
 * inside a frame lost that whole frame. Each is a click (Conker: a few a
 * minute in the It's War opening once the silent frames were gone). Now:
 *  - gains ramp across the frame from last frame's value (a voice that
 *    played last frame; a new voice starts at its gain, as on hardware);
 *  - a voice that ended inside a frame keeps the samples it made, and the
 *    rest of the frame decays from its last one;
 *  - a voice that played last frame and not in this one hands its last
 *    output sample to a tail that decays to zero (~1.5 ms time constant)
 *    instead of dropping to it (monitor mix, the default output).
 * The last two change the sound by less than 1 ms of fade; hardware has
 * neither, but the clicks are worth more than the match. */
static bool apu_declick_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_DECLICK");
        on = (e && *e) ? (atoi(e) != 0) : 1;
        fprintf(stderr, "[APU] declick (gain ramps, stop fades): %s\n",
                on ? "on" : "off");
    }
    return on != 0;
}

/* A 2D voice of two channels plays without its DLS2 low-pass. xemu's
 * table runs it for filter mode 1, but the console plays such voices
 * clear: Conker's BrontoThroat music (AD_SEQ_bronto_lowpass, a stereo
 * stream) gets a 100 Hz cutoff from XACT and came out as a bass rumble,
 * 12-20 dB down at 150-400 Hz, where the console (videos, giacomozama's
 * report) has the tune as in the cavern. Mono 2D voices and 3D voices
 * keep their filters. RECOMP_APU_STEREO_LPF=1 = xemu's rule (A/B). */
static bool apu_stereo_lpf_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_STEREO_LPF");
        on = (e && *e) ? (atoi(e) != 0) : 0;
        if (on)
            fprintf(stderr, "[APU] stereo 2D voices low-pass filtered as"
                    " xemu (RECOMP_APU_STEREO_LPF=1)\n");
    }
    return on != 0;
}

#define DECLICK_DECAY 0.98620f            /* exp(-1/72): 1.5 ms at 48 kHz */
static uint32_t s_dc_frame[MCPX_HW_MAX_VOICES];     /* frame a voice last mixed */
static float    s_dc_bin_g[MCPX_HW_MAX_VOICES][8];  /* its bin gains then */
static float    s_dc_mon_g[MCPX_HW_MAX_VOICES][6];  /* its monitor gains then */
static float    s_dc_last[MCPX_HW_MAX_VOICES][2];   /* its last monitor sample */
static float    s_dc_tail[2];                       /* stopped voices, decaying */
static uint32_t s_mon_frame;              /* last frame the monitor mix ran */
/* Full DSP (apu_fx.c) hears the bins, so its stop tail is per bin: each
 * voice's last sample in each of its 8 bins, and the decaying sum per bin. */
static float    s_dc_bin_last[MCPX_HW_MAX_VOICES][8];
static uint8_t  s_dc_bin_to[MCPX_HW_MAX_VOICES][8];
static float    s_bin_tail[NUM_MIXBINS];

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

static float attenuate(uint16_t vol)
{
    vol &= 0xFFF;
    return (vol == 0xFFF) ? 0.0f : powf(10.0f, vol / (64.0f * -20.0f));
}

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ldl_le_phys(address_space_memory, voice + offset) & mask) >>
           ctz32(mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    uint32_t v = ldl_le_phys(address_space_memory, voice + offset) & ~mask;
    stl_le_phys(address_space_memory, voice + offset,
                v | ((val << ctz32(mask)) & mask));
}

/* RECOMP_APU_PROFILE event trace: what happened to stream voices, in order,
 * with the time since the first event. The 5 s totals say stream voices sit
 * idle; this says who paused them and what they were waiting for. */
static uint8_t s_prof_was_empty[MCPX_HW_MAX_VOICES];

/* RECOMP_APU_EV_VOICE=<n>: the trace below for voice n only (no 6000-line
 * cap), each line with the RECOMP_APU_WAV sample it falls in, and "short"
 * lines: a frame the voice filled only partly (arg = samples it made). */
static int apu_ev_voice(void)
{
    static int ev = -2;
    if (ev == -2) {
        const char *e = getenv("RECOMP_APU_EV_VOICE");
        ev = (e && *e) ? atoi(e) : -1;
        if (ev >= 0)
            fprintf(stderr, "[APU] event trace for voice %d only\n", ev);
    }
    return ev;
}

/* RECOMP_APU_EV_DUMP=<file> with RECOMP_APU_EV_VOICE: every frame the voice
 * makes, as a record of u32 vp frame, u32 wav sample (RECOMP_APU_WAV), u32
 * samples made, then 32 x 2 float (its samples before gains). */
static uint32_t s_vp_frame;               /* mcpx_apu_vp_frame count */
static void ev_dump(uint16_t v, int got, float samples[][2])
{
    static FILE *f;
    static int checked;
    (void)v;
    if (!checked) {
        const char *p = getenv("RECOMP_APU_EV_DUMP");
        checked = 1;
        if (p && *p)
            f = fopen(p, "wb");
        fprintf(stderr, "[APU] voice dump to %s: %s\n", p ? p : "(none)",
                f ? "open" : "not open");
    }
    if (!f)
        return;
    uint32_t hdr[3] = { s_vp_frame, mcpx_apu_wav_frames(), (uint32_t)got };
    fwrite(hdr, sizeof hdr, 1, f);
    fwrite(samples, sizeof(float) * 2, NUM_SAMPLES_PER_FRAME, f);
}

static void prof_event(MCPXAPUState *d, const char *what, unsigned int v,
                       uint32_t arg)
{
    static unsigned int n;
    static int64_t t0;
    int64_t now;
    const int only = apu_ev_voice();

    if (!g_apu_prof_on || v >= MCPX_HW_MAX_VOICES)
        return;
    if (only >= 0 ? (int)v != only : n >= 6000)
        return;
    if (only < 0 && !voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_DATA_TYPE))
        return;
    now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (!t0)
        t0 = now;
    n++;
    if (only >= 0)
        fprintf(stderr, "  [APUEV] %8.3f %-7s v%-3u 0x%08X wav %u\n",
                (now - t0) / 1000.0, what, v, arg, mcpx_apu_wav_frames());
    else
        fprintf(stderr, "  [APUEV] %8.3f %-7s v%-3u 0x%08X\n",
                (now - t0) / 1000.0, what, v, arg);
}

/* ============================================================
 * Stream packet refills (RECOMP_APU_SSL_WAIT)
 *
 * A stream voice plays two packet lists in turn, SSL A and SSL B. When one
 * is done the APU interrupts, and DirectSound refills that list with the
 * next packet while the voice plays the other. On the console that refill
 * comes within microseconds of the interrupt; here the title's service
 * thread writes it a few ms later. A packet shorter than that delay ran out
 * first, and the voice went on into the other list as it still stood: the
 * packet it had just played, again. Conker's Rock Solid loop outside the
 * Uga Buga club (a 22 kHz stream, packets of 8192 samples and a 50-sample
 * tail at the loop end) replayed 0.2 s of old sound at some of its loop
 * ends: a pop every few loops, a "bouncing" crackle through room reverb.
 *
 * Now a list is marked used when the voice finishes it and ready again
 * when the title writes it with packets in it. Before each frame, a voice
 * that entered its list moments ago (a short packet: the title cannot have
 * missed a long one), has less than this frame's samples left in it and
 * finds the other list still holding the packet it played (not emptied:
 * an emptied list is a stream ending) makes the frame thread wait for the
 * refill, d->lock free, up to RECOMP_APU_SSL_WAIT_MS (default 20; Conker's
 * refills came 4-12 ms after the interrupt). A
 * stream that has really ended times out once and is left alone until its
 * next refill. RECOMP_APU_SSL_WAIT=0: no wait (the old replay, for A/B).
 * ============================================================ */

static uint8_t  s_ssl_used[MCPX_HW_MAX_VOICES][2];  /* played, not refilled */
static uint8_t  s_ssl_given_up[MCPX_HW_MAX_VOICES]; /* timed out until refill */
static uint32_t s_ssl_enter[MCPX_HW_MAX_VOICES];    /* vp frame it entered its list */
static uint8_t  s_ssl_recent[MCPX_HW_MAX_VOICES];   /* entered one lately */
#define SSL_WAIT_RECENT_FRAMES 30u                  /* 20 ms of output */

static bool ssl_wait_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_SSL_WAIT");
        on = (e && *e) ? (atoi(e) != 0) : 1;
        fprintf(stderr, "[APU] stream refill wait (short packets): %s\n",
                on ? "on" : "off (RECOMP_APU_SSL_WAIT=0)");
    }
    return on != 0;
}

int64_t mcpx_apu_vp_ssl_wait_limit_us(void)
{
    static int64_t us = -1;
    if (us < 0) {
        const char *e = getenv("RECOMP_APU_SSL_WAIT_MS");
        int ms = (e && *e) ? atoi(e) : 20;
        if (ms < 1) ms = 1;
        if (ms > 100) ms = 100;
        us = (int64_t)ms * 1000;
    }
    return ssl_wait_on() ? us : 0;
}

/* The title wrote a list: with packets in it, it is ready again. */
static void ssl_written(int v, int ssl, unsigned int count)
{
    if (count) {
        s_ssl_used[v][ssl] = 0;
        s_ssl_given_up[v] = 0;
    }
}

/* Samples (source frames) left in voice v's current list. */
static uint32_t ssl_samples_left(MCPXAPUState *d, uint16_t v)
{
    int cur = d->vp.ssl[v].ssl_index;
    int count = d->vp.ssl[v].count[cur];
    uint32_t left = 0;
    uint32_t cbo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    for (int seg = d->vp.ssl[v].ssl_seg; seg < count; seg++) {
        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] +
                      (hwaddr)(d->vp.ssl[v].base[cur] + seg) * 8;
        uint32_t len = ldl_le_phys(address_space_memory, addr + 4) & 0xFFFF;
        if (seg == d->vp.ssl[v].ssl_seg)
            len = len > cbo ? len - cbo : 0;
        left += len;
    }
    return left;
}

static bool ssl_voice_waits(MCPXAPUState *d, uint16_t v)
{
    if (!s_ssl_recent[v] || s_ssl_given_up[v])
        return false;
    if (s_vp_frame - s_ssl_enter[v] > SSL_WAIT_RECENT_FRAMES) {
        s_ssl_recent[v] = 0;           /* a long packet: no race to fear */
        return false;
    }
    if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) ||
        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_PAUSED) ||
        !voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                        NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) ||
        !voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                        NV_PAVS_VOICE_CFG_FMT_PERSIST)) {
        s_ssl_recent[v] = 0;
        return false;
    }
    int other = 1 - d->vp.ssl[v].ssl_index;
    /* Only a list still holding the packet just played: one the title has
     * emptied (count 0) is a stream that ended, or a refill under way, and
     * plays as before (an empty frame), with no wait. */
    if (!d->vp.ssl[v].count[other] || !s_ssl_used[v][other])
        return false;
    /* This frame's source frames at the voice's pitch, with room for the
     * envelope's pitch swing and the resampler's look-ahead. */
    int16_t p = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                        NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    float step = powf(2.0f, p / 4096.0f);
    if (step > 16.0f) step = 16.0f;          /* RS_MAX_STEP */
    uint32_t need = (uint32_t)(NUM_SAMPLES_PER_FRAME * step * 1.5f) + 4;
    return ssl_samples_left(d, v) < need;
}

bool mcpx_apu_vp_ssl_wait_needed(MCPXAPUState *d)
{
    if (!ssl_wait_on())
        return false;
    for (uint16_t v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_ssl_recent[v] && ssl_voice_waits(d, v))
            return true;
    return false;
}

void mcpx_apu_vp_ssl_wait_give_up(MCPXAPUState *d)
{
    for (uint16_t v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_ssl_recent[v] && ssl_voice_waits(d, v)) {
            s_ssl_given_up[v] = 1;
            prof_event(d, "giveup", v, 0);
            if (g_apu_prof_on) {
                int cur = d->vp.ssl[v].ssl_index;
                fprintf(stderr, "  [APUPROF] stream refill wait given up: v%u, %u samples"
                        " left in list %c (%d segments), list %c %s, entered %u frames ago\n",
                        v, ssl_samples_left(d, v), 'A' + cur, d->vp.ssl[v].count[cur],
                        'A' + (1 - cur), d->vp.ssl[v].count[1 - cur] ? "played" : "empty",
                        s_vp_frame - s_ssl_enter[v]);
            }
        }
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (g_apu_prof_on) g_apu_prof.voice_offs++;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);
    /* Counted while it waits, so the frame thread lets it in (apu_yield_lock). */
    int64_t t0 = g_apu_prof_on ? qemu_clock_get_us(QEMU_CLOCK_REALTIME) : 0;
    qatomic_fetch_add(&g_apu_lock_waiters, 1);
    qemu_mutex_lock(&d->lock);
    qatomic_fetch_add(&g_apu_lock_waiters, -1);
    if (g_apu_prof_on) {
        double ms = (qemu_clock_get_us(QEMU_CLOCK_REALTIME) - t0) / 1000.0;
        if (ms > g_apu_prof.max_voice_wait) g_apu_prof.max_voice_wait = ms;
    }

    uint64_t mask = 1ULL << (v % 64);
    if (lock) {
        d->vp.voice_locked[v / 64] |= mask;
    } else {
        d->vp.voice_locked[v / 64] &= ~mask;
    }

    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    uint64_t mask = 1ULL << (v % 64);
    return (qatomic_read(&d->vp.voice_locked[v / 64]) & mask) != 0;
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               int8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] = int8_to_float(value);
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;

    d->regs[NV_PAPU_FEDECMETH] = method;
    d->regs[NV_PAPU_FEDECPARAM] = argument;
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        prof_event(d, "on", selected_handle, argument);

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
            assert(antecedent_voice != 0xFFFF);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;
        s_ssl_used[selected_handle][0] = s_ssl_used[selected_handle][1] = 0;
        s_ssl_given_up[selected_handle] = 0;
        s_ssl_recent[selected_handle] = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_resample_reset((uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        prof_event(d, "release", selected_handle, argument);

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_OFF:
        prof_event(d, "off", argument & NV1BA0_PIO_VOICE_OFF_HANDLE, argument);
        voice_off(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_OFF_HANDLE));
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        prof_event(d, (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) ? "pause"
                                                                   : "resume",
                   argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE, argument);
        voice_set_mask(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE),
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        int current_voice = d->regs[NV_PAPU_FECV];
        voice_set_mask(d, (uint16_t)current_voice,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE) {
            assert(handle < HRTF_ENTRY_COUNT);
            hrtf_filter_set_target_params(&d->vp.filters[current_voice].hrtf,
                                          d->vp.hrtf.entries[handle].hrir,
                                          d->vp.hrtf.entries[handle].itd);
        }
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        prof_event(d, "ssl_a", current_voice, argument);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        ssl_written(current_voice, ssl, d->vp.ssl[current_voice].count[ssl]);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        prof_event(d, "ssl_b", current_voice, argument);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        ssl_written(current_voice, ssl, d->vp.ssl[current_voice].count[ssl]);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        assert((argument & 0x3f) == 0);
        assert(argument < (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FETRAPREASON;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            d->set_irq = true;
            if (g_apu_prof_on) g_apu_prof.fe_traps++;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
            int8_t left0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            int8_t right0 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            int8_t left1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            int8_t right1 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            int8_t left30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            int8_t right30 = (int8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            assert((method & 0x3) == 0);
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            if (g_apu_prof_on) {
                uint32_t rel = (uint32_t)(addr - d->regs[NV_PAPU_VPSSLADDR]);
                prof_event(d, "wr.page", d->regs[NV_PAPU_FECV], rel / 8);
                prof_event(d, (rel & 4) ? " .len" : " .addr",
                           d->regs[NV_PAPU_FECV], argument);
            }
            stl_le_phys(address_space_memory, addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            assert((method & 3) == 0);
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        return 0x80; /* Always pretend queue is empty */
    default:
        break;
    }
    return 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    /* Dispatch known methods through fe_method */
    fe_method(d, (uint32_t)addr, (uint32_t)val);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ldl_le_phys(address_space_memory, sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = (uint8_t)voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0x00);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            (uint16_t)voice_get_mask(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        float value;
        if (attack_rate == 0) {
            value = 255.0f;
        } else {
            if (count <= (uint32_t)(attack_rate * 16)) {
                value = (count * 0xFF) / (float)(attack_rate * 16);
            } else {
                value = 255.0f;
            }
        }
        voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        if (count == (uint32_t)(attack_rate * 16)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16;
        } else {
            count++;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate =
                (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            (uint16_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            value = 255.0f * powf(0.99988799f, (decay_rate * 16 - count) *
                                                   4096.0f / decay_rate);
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            voice_set_mask(d, v, lvl_reg, lvl_mask, (uint32_t)value);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            (uint8_t)voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0x00);
        voice_set_mask(d, v, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = (uint16_t)voice_get_mask(d, v, rr_reg, rr_mask);
        if (release_rate == 0) count = 0;
        float value = 0;
        if (count == 0) {
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            float pos = clampf(1 - count / (release_rate * 16.0f), 0, 1);
            uint8_t lvl = (uint8_t)voice_get_mask(d, v, lvl_reg, lvl_mask);
            value = powf((float)M_E, -6.91f * pos) * lvl;
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v);
        }
        return 0.0f;

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = voice_get_mask(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    uint32_t adpcm_block[36 * 2 / 4];
    int16_t adpcm_decoded[65 * 2];

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = voice_get_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        assert(!loop);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        if (count == 0) {
            if (g_apu_prof_on) g_apu_prof.ssl_empty++;
            if (!s_prof_was_empty[v]) {     /* once per run of empty frames */
                s_prof_was_empty[v] = 1;
                prof_event(d, "empty", v, (uint32_t)ssl_index);
            }
            voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, (uint16_t)v);
            } else {
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ldl_le_phys(address_space_memory, addr);
        segment_length = ldl_le_phys(address_space_memory, addr + 4);
        if (g_apu_prof_on && cbo == 0) {     /* a segment starting */
            prof_event(d, "seg", v, ((uint32_t)ssl_index << 16) | (uint32_t)page);
            prof_event(d, " .len", v, segment_length);
            prof_event(d, " .addr", v, (uint32_t)segment_offset);
        }
        assert(segment_offset != 0);
        assert(segment_length != 0);
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        s_clk_segcs[v] = seg_cs;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        assert(seg_len > 0);
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        block_size = 36;
    } else {
        block_size = container_size;
    }
    block_size *= samples_per_block;

    int sample_count = 0;
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != (int)block_index) {
                uint32_t linear_addr = block_index * (uint32_t)block_size;
                if (stream) {
                    hwaddr addr = segment_offset + linear_addr;
                    memcpy(adpcm_block, mcpx_apu_phys(addr),
                           block_size);
                } else {
                    linear_addr += ba;
                    for (unsigned int word_index = 0;
                         word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                                   0xFFFFFFFF, linear_addr);
                        adpcm_block[word_index] =
                            ldl_le_phys(address_space_memory, addr);
                        linear_addr += 4;
                    }
                }
                adpcm_decode_block(adpcm_decoded, (uint8_t *)adpcm_block,
                                   block_size, channels);
                adpcm_block_index = block_index;
            }

            samples[sample_count][0] =
                int16_to_float(adpcm_decoded[block_position * channels]);
            if (stereo) {
                samples[sample_count][1] = int16_to_float(
                    adpcm_decoded[block_position * channels + 1]);
            }
        } else {
            hwaddr addr;
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
                addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF,
                                    linear_addr);
            }

            for (unsigned int channel = 0; channel < channels; channel++) {
                uint32_t ival;
                float fval;
                switch (sample_size) {
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                    ival = ldub_phys(address_space_memory, addr);
                    fval = uint8_to_float((uint8_t)(ival & 0xff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                    ival = lduw_le_phys(address_space_memory, addr);
                    fval = int16_to_float((int16_t)(ival & 0xffff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int24_to_float(ival);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int32_to_float(ival);
                    break;
                default:
                    fval = 0.0f;
                    break;
                }
                samples[sample_count][channel] = fval;
                addr += container_size;
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    if (stream && g_apu_prof_on) {
        g_apu_prof.stream_samples += sample_count;
        if (sample_count) s_prof_was_empty[v] = 0;
    }

    if (cbo >= ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                s_ssl_used[v][ssl_index] = 1;
                s_ssl_enter[v] = s_vp_frame;
                s_ssl_recent[v] = 1;
                if (g_apu_prof_on) g_apu_prof.ssl_done++;
                prof_event(d, "done", v, (uint32_t)ssl_index);
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                if (apu_ev_voice() == (int)v) {
                    prof_event(d, "loop", v, cbo);
                    prof_event(d, " .ebo", v, ebo);
                    prof_event(d, " .lbo", v, lbo);
                }
                cbo = lbo;
            } else {
                cbo = ebo;
                voice_off(d, (uint16_t)v);
            }
        }
    }

    voice_set_mask(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * Voice resampling (linear interpolation, no libsamplerate)
 *
 * This used to fetch source samples one for one and ignore `rate`, so every
 * voice played at 48 kHz whatever its pitch: a 22.05 kHz sound ran 2.2x fast
 * and an octave high, and a stream voice drained its packets twice as fast
 * as the title refilled them (SSL "empty" underruns -> gaps and crackle).
 * Conker: Live & Reloaded's 48 kHz movie audio sounded right; its menu and
 * in-game sound was a crackly mess.
 *
 * xemu feeds libsamplerate with src_ratio = rate. Here: linear interpolation
 * between source frames, keeping each voice's fractional read position and
 * the frames it has fetched but not yet passed, so consecutive se_frames join
 * up. Source frames are fetched only as interpolation needs them (at most one
 * frame ahead), so CBO and stream packet completion stay where they were.
 * VOICE_ON resets a voice's state.
 * ============================================================ */

#define RS_MAX_STEP 16.0f   /* 4 octaves up; NV pitch reaches 2^(+-8) */
#define RS_BUF      (2 + (int)(NUM_SAMPLES_PER_FRAME * RS_MAX_STEP) + 2)

typedef struct {
    float  buf[RS_BUF][2];  /* fetched source frames; buf[0] is at position 0 */
    int    n;               /* frames in buf */
    double pos;             /* read position in frames, relative to buf[0] */
} VoiceResampler;

static VoiceResampler s_rs[MCPX_HW_MAX_VOICES];

static void voice_resample_reset(uint16_t v)
{
    s_rs[v].n = 0;
    s_rs[v].pos = 0.0;
}

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    VoiceResampler *r = &s_rs[v];
    double step = (rate > 0.0f) ? 1.0 / rate : 1.0;
    if (step > RS_MAX_STEP) step = RS_MAX_STEP;
    if (step < 1.0 / 256.0) step = 1.0 / 256.0;

    int out = 0;
    while (out < requested_num) {
        /* Drop frames the read position has passed. */
        int drop = (int)r->pos;
        if (drop > r->n) drop = r->n;
        if (drop > 0) {
            memmove(r->buf, r->buf + drop, (size_t)(r->n - drop) * sizeof(r->buf[0]));
            r->n -= drop;
            r->pos -= drop;
        }

        int idx = (int)r->pos;
        if (idx + 1 >= r->n) {
            /* Fetch what the rest of this request needs: frames up to
             * floor(pos + (left - 1) * step) + 1. */
            int left = requested_num - out;
            int need = (int)(r->pos + (left - 1) * step) + 2 - r->n;
            if (need < 1) need = 1;
            if (need > RS_BUF - r->n) need = RS_BUF - r->n;
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) break;
            int count = voice_get_samples(d, v, &r->buf[r->n], need);
            if (count <= 0) break;  /* ended, or underrun */
            r->n += count;
            continue;
        }

        float t = (float)(r->pos - idx);
        samples[out][0] = r->buf[idx][0] + (r->buf[idx + 1][0] - r->buf[idx][0]) * t;
        samples[out][1] = r->buf[idx][1] + (r->buf[idx + 1][1] - r->buf[idx][1]) * t;
        out++;
        r->pos += step;
    }
    return out > 0 ? out : -1;
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

/* RECOMP_APU_MONITOR_RULES=old: the monitor mix as xemu places voices (each
 * at its loudest bin, sends included), for A/B against the speaker rules
 * (mcpx_apu_monitor_place_speakers). RECOMP_APU_MONITOR_RULES_FILE=<path>:
 * live A/B by ear, the old rules while that file exists (checked every
 * ~0.5 s of audio). */
static bool monitor_rules_old(void)
{
    static int old = -1;
    static const char *file;
    static uint32_t checked;
    if (old < 0) {
        const char *e = getenv("RECOMP_APU_MONITOR_RULES");
        old = (e && !strcmp(e, "old")) ? 1 : 0;
        file = getenv("RECOMP_APU_MONITOR_RULES_FILE");
        if (file && !*file)
            file = NULL;
        checked = s_vp_frame;
        fprintf(stderr, "[APU] monitor mix rules: %s%s\n",
                old ? "old (xemu: loudest bin, sends included)"
                    : "speakers (sends and LFE left out, centre -3 dB a side)",
                file ? " (live switch file: old rules while it exists)" : "");
    }
    if (file && s_vp_frame - checked >= 750) {
        checked = s_vp_frame;
        FILE *f = fopen(file, "rb");
        int now = f != NULL;
        if (f)
            fclose(f);
        if (now != old) {
            old = now;
            fprintf(stderr, "[APU] monitor mix rules now %s\n",
                    old ? "old (xemu)" : "speakers");
        }
    }
    return old != 0;
}

/* xemu's peek_ahead_multipass_bin: from v along the list, the bin of the
 * first multipass voice after it (-1 if v is multipass itself or none). */
static int peek_ahead_multipass_bin(MCPXAPUState *d, uint16_t v)
{
    uint16_t h = v;
    for (int n = 0; h != 0xFFFF && n < MCPX_HW_MAX_VOICES; n++) {
        if (voice_get_mask(d, h, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_MULTIPASS)) {
            if (h == v)
                return -1;
            return (int)voice_get_mask(d, h, NV_PAVS_VOICE_CFG_FMT,
                                       NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        }
        h = (uint16_t)voice_get_mask(d, h, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                     NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
    }
    return -1;
}

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    bool paused = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    float rate = 1.0f / powf(2.0f, (p + ps * 32 * ef_value) / 4096.0f);
    dbg->rate = rate;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));
    const bool dc = apu_declick_on();
    /* Played last frame: its gains ramp from there (apu_declick_on). */
    const bool dc_ramp = dc && s_dc_frame[v] == s_vp_frame - 1;
    int got = 0;                              /* samples this frame */

    bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;

    if (multipass) {
        /* Read from multipass bin */
        int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        bool clear_mix = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        int empty = 0;
        while (got < NUM_SAMPLES_PER_FRAME) {
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) {
                if (!dc) return;
                break;                    /* keep what it made (declick) */
            }
            int count = voice_resample(d, v, &samples[got],
                                       NUM_SAMPLES_PER_FRAME - got, rate);
            if (count < 0) break;
            /* An active voice that keeps producing nothing is an underrun,
             * not a reason to spin. Asking it again at once cannot change the
             * answer, and this loop holds d->lock: Burnout 3's vehicle select
             * sat here indefinitely while the title waited in voice_lock. */
            if (count == 0 && ++empty > 4) break;
            got += count;
        }
        if (got < NUM_SAMPLES_PER_FRAME && apu_ev_voice() == (int)v)
            prof_event(d, "short", v, (uint32_t)got);
        /* Ended (or ran dry) inside the frame: decay from the last sample
         * rather than drop to zero. */
        if (dc && got > 0 && got < NUM_SAMPLES_PER_FRAME) {
            float y0 = samples[got - 1][0], y1 = samples[got - 1][1];
            for (int i = got; i < NUM_SAMPLES_PER_FRAME; i++) {
                y0 *= DECLICK_DECAY;
                y1 *= DECLICK_DECAY;
                samples[i][0] = y0;
                samples[i][1] = y1;
            }
        }
    }
    if (apu_ev_voice() == (int)v)      /* multipass: 1000 + its bin */
        ev_dump(v, multipass ? 1000 + (int)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN) : got, samples);

    int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    /* A voice that ended this frame is mixed once more with the samples it
     * made (declick); one with none is left to the stop tail. */
    if (!active && !(dc && !multipass && got > 0)) return;

    if (g_apu_prof_on && !multipass)
        prof_voice_clicks(v, samples,
                          voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu),
                          rate);

    /* Get volume bins */
    int bin[8];
    bin[0] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    uint16_t vol[8];
    vol[0] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }

    if (voice_should_mute(v)) return;

    /* Low-pass filter */
    int fmode = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        lpf = (fmode == 1);
    } else {
        lpf = stereo ? (fmode == 1 && apu_stereo_lpf_on())
                     : (fmode & 1) != 0;
    }
    if (lpf) {
        for (int ch = 0; ch < 2; ch++) {
            int16_t fc = (int16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC0);
            float fc_f = clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f);
            uint16_t q = (uint16_t)voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4,
                NV_PAVS_VOICE_TAR_FCA_FC1);
            float q_f = clampf(q / (1.0f * 0x8000), 0.079407f, 1.0f);
            sv_filter *filter = &d->vp.filters[v].svf[ch];
            setup_svf(filter, fc_f, q_f, F_LP);
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][ch] = run_svf(filter, samples[i][ch]);
                samples[i][ch] = fminf(fmaxf(samples[i][ch], -1.0f), 1.0f);
            }
        }
    }

    /* HRTF processing for 3D voices.
     *
     * A 3D voice's first four bins are the HRTF submixes (SET_HRTF_SUBMIXES:
     * DirectSound points them at the XTLK front/back left/right bins) and
     * the filter turns the mono voice into a left-ear/right-ear pair. The
     * xemu code this came from mixed bins with samples[i][b % channels],
     * which for a mono voice feeds the left-ear output to all four, so the
     * direction was lost (xemu only hears it in its no-DSP monitor mix).
     * DirectSound sets the submixes in the order front-left, back-left,
     * front-right, back-right (Conker: 6,8,7,9), so HRTF slots 0-1 take
     * the left ear and 2-3 the right; the voice's other bins (centre, LFE,
     * I3DL2 sends) take the dry signal. DirectSound gives both XTLK fronts
     * the same volume, so without this every 3D sound is dead centre.
     *
     * The filter output is scaled so the two ears together keep the dry
     * voice's power (white-noise gain of the current HRIRs): with the
     * coefficients as int8/128, Conker's HRIRs came out ~10 dB down, while
     * xemu's monitor mix, the reference players hear, still carries each
     * source dry at full level beside it.
     *
     * On by default (as xemu's audio.hrtf); RECOMP_APU_HRTF=0 turns it off. */
    float dry[NUM_SAMPLES_PER_FRAME][2];
    bool hrtf_on = false;
    if (v < MCPX_HW_MAX_3D_VOICES && apu_hrtf_enabled()) {
        uint16_t hrtf_handle =
            (uint16_t)voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                     NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (hrtf_handle != HRTF_NULL_HANDLE) {
            HrtfFilter *hf = &d->vp.filters[v].hrtf;
            memcpy(dry, samples, sizeof(dry));
            hrtf_filter_process(hf, samples, samples);
            float e = 0.0f;
            for (int ch = 0; ch < 2; ch++)
                for (int k = 0; k < HRTF_NUM_TAPS; k++)
                    e += hf->ch[ch].hrir_coeff_cur[k] * hf->ch[ch].hrir_coeff_cur[k];
            float norm = e > 1e-6f ? fminf(sqrtf(2.0f / e), 8.0f) : 1.0f;
            /* Raw HRTF ears: xemu's monitor mix, and Full DSP as the
             * console (unless RECOMP_APU_DSP_HRTF_NORM=1). */
            if (apu_fx_full() ? apu_fx_raw_ears()
                              : d->monitor.point == MCPX_APU_DEBUG_MON_VP)
                norm = 1.0f;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][0] *= norm;
                samples[i][1] *= norm;
            }
            hrtf_on = true;
        }
    }

    /* Mix into bins */
    float bin_gain[8];
    for (int b = 0; b < 8; b++) {
        float g = ea_value;
        float hr;
        if ((v < MCPX_HW_MAX_3D_VOICES) && (b < 4)) {
            hr = (float)(1 << d->vp.hrtf_headroom);
        } else {
            hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
        }
        g *= attenuate(vol[b]) / hr;
        bin_gain[b] = g;
        /* Ramp from last frame's gain (apu_declick_on): gi reaches g on
         * the frame's last sample. */
        float gi = dc_ramp ? s_dc_bin_g[v][b] : g;
        float dg = (g - gi) / NUM_SAMPLES_PER_FRAME;
        s_dc_bin_g[v][b] = g;
        /* What it put in the bin last, for Full DSP's stop tail. */
        s_dc_bin_to[v][b] = (uint8_t)bin[b];
        if (hrtf_on) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                gi += dg;
                mixbins[bin[b]][i] += gi * (b < 4 ? samples[i][b >> 1]
                                                  : dry[i][b % channels]);
            }
            s_dc_bin_last[v][b] = g * (b < 4 ? samples[NUM_SAMPLES_PER_FRAME - 1][b >> 1]
                                             : dry[NUM_SAMPLES_PER_FRAME - 1][b % channels]);
            continue;
        }
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            gi += dg;
            mixbins[bin[b]][i] += gi * samples[i][b % channels];
        }
        s_dc_bin_last[v][b] = g * samples[NUM_SAMPLES_PER_FRAME - 1][b % channels];
    }

    if (g_apu_prof_on)
        prof_voice_route(v, bin, bin_gain, samples, channels);

    /* VP monitor mix: what xemu plays with audio.use_dsp off (its default),
     * RECOMP_APU_MIXDOWN=xemu. Each voice at its loudest bin gain on both
     * channels; a voice in the MP list skips the bin the next multipass voice
     * reads, as xemu does, so a submix is not heard twice. */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int mp_bin = -1;
        if (voice_list == NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_MP_TOP - 1)
            mp_bin = peek_ahead_multipass_bin(d, v);
        float raw[8], place[2][2], dry_place[2] = { 0.0f, 0.0f };
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
            raw[b] = attenuate(vol[b]) / hr;
        }
        if (monitor_rules_old()) {
            /* An HRTF voice's columns are ears, not source channels. */
            mcpx_apu_monitor_place(bin, raw, hrtf_on ? 1 : channels, mp_bin,
                                   place);
        } else {
            mcpx_apu_monitor_place_speakers(bin, raw, channels, hrtf_on,
                                            mp_bin, place, dry_place);
        }
        /* Envelope and placement as one gain per column and side (and for
         * an HRTF voice's dry signal), ramped from last frame's
         * (apu_declick_on). */
        float gm[6] = { ea_value * place[0][0], ea_value * place[0][1],
                        ea_value * place[1][0], ea_value * place[1][1],
                        ea_value * dry_place[0], ea_value * dry_place[1] };
        float gc[6], gd[6];
        /* (Last frame's gains only if the monitor mix ran then: it rests
         * while only Full DSP is heard.) */
        const bool mon_ramp = dc_ramp && s_mon_frame == s_vp_frame - 1;
        for (int k = 0; k < 6; k++) {
            gc[k] = mon_ramp ? s_dc_mon_g[v][k] : gm[k];
            gd[k] = (gm[k] - gc[k]) / NUM_SAMPLES_PER_FRAME;
            s_dc_mon_g[v][k] = gm[k];
        }
        const bool with_dry = hrtf_on && (gm[4] != 0.0f || gm[5] != 0.0f ||
                                          gc[4] != 0.0f || gc[5] != 0.0f);
        float o0 = 0.0f, o1 = 0.0f;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            for (int k = 0; k < 6; k++)
                gc[k] += gd[k];
            o0 = gc[0] * samples[i][0] + gc[2] * samples[i][1];
            o1 = gc[1] * samples[i][0] + gc[3] * samples[i][1];
            if (with_dry) {
                o0 += gc[4] * dry[i][0];
                o1 += gc[5] * dry[i][0];
            }
            sample_buf[i][0] += o0;
            sample_buf[i][1] += o1;
        }
        s_dc_last[v][0] = o0;            /* for the stop tail */
        s_dc_last[v][1] = o1;
    }
    s_dc_frame[v] = s_vp_frame;
}

/* RECOMP_APU_MONITOR_STEREO=old: stereo voices as xemu plays them (A/B). */
static bool monitor_stereo_old(void)
{
    static int old = -1;
    if (old < 0) {
        const char *e = getenv("RECOMP_APU_MONITOR_STEREO");
        old = (e && !strcmp(e, "old")) ? 1 : 0;
        if (old)
            fprintf(stderr, "[APU] monitor mix: stereo voices as xemu "
                            "(centre channel on the left)\n");
    }
    return old != 0;
}

/* xemu's monitor mix plays every voice at its loudest bin gain, sample
 * column 0 on the left and column 1 on the right. For a mono voice (both
 * columns the same) that is the centre, and it stays so. A title's 5.1
 * music, though, is three stereo voices: front L/R to bins 0/1, centre +
 * LFE to bins 2/3, back L/R to bins 4/5 (Conker's Great Mighty Poo song,
 * vocals on the centre). xemu put the centre on the left only and the LFE,
 * whose bin the title keeps silent, on the right at the centre's gain. Here
 * each column of a stereo voice takes the loudest gain of its own slots
 * (even slots column 0, odd column 1, as the bin mix reads them) and goes
 * to the side of that bin: 0/4 left, 1/5 right, centre/LFE (2/3) both at
 * -3 dB (same power), anything else (effect sends) by its column as xemu. */
void mcpx_apu_monitor_place(const int bin[8], const float gain[8],
                            unsigned int channels, int skip_bin,
                            float out[2][2])
{
    float g[2] = { 0.0f, 0.0f };
    int gb[2] = { -1, -1 };
    if (channels < 1) channels = 1;
    if (channels > 2) channels = 2;
    for (int b = 0; b < 8; b++) {
        if (bin[b] == skip_bin)
            continue;
        unsigned int c = (unsigned int)b % channels;
        if (gain[b] > g[c]) {
            g[c] = gain[b];
            gb[c] = bin[b];
        }
    }
    memset(out, 0, sizeof(float) * 4);
    if (channels == 1 || monitor_stereo_old()) {
        float m = g[0] > g[1] ? g[0] : g[1];
        out[0][0] = m;
        out[1][1] = m;
        return;
    }
    for (int c = 0; c < 2; c++) {
        switch (gb[c]) {
        case 0: case 4: out[c][0] = g[c]; break;
        case 1: case 5: out[c][1] = g[c]; break;
        case 2: case 3:
            out[c][0] = out[c][1] = g[c] * 0.70710678f;
            break;
        default: out[c][c] = g[c]; break;
        }
    }
}

/* Where a mix bin sits for the speaker rules: 0 left (front, back, XTLK
 * left), 1 right, 2 both at -3 dB (centre), -1 not a speaker (LFE 3, the
 * I3DL2 reverb send 10, effect sends 11-30, submix 31). */
static int monitor_side(int bin)
{
    switch (bin) {
    case 0: case 4: case 6: case 8: return 0;
    case 1: case 5: case 7: case 9: return 1;
    case 2: return 2;
    default: return -1;
    }
}

/* The monitor mix's default rules (to-do 7, effects too loud next to
 * music). xemu's monitor mix (mcpx_apu_monitor_place) plays a voice at its
 * loudest bin, sends included. That favours effects over music:
 * - a 3D sound's source voice sends to submix 31 (read by a multipass HRTF
 *   voice) and to the I3DL2 reverb send 10 at the same level. With 31
 *   skipped, it was heard dry, centred, at its reverb-send level, on top of
 *   its HRTF copy. On the console bin 10 only feeds the reverb (wet).
 * - the multipass HRTF voice was placed at its loudest bin, which is its
 *   LFE / I3DL2 send (0 dB), not its XTLK (ears) level, and its dry centre
 *   send was left out;
 * - a centre-only mono voice played full on both sides (+3 dB against a
 *   -3 dB centre split), a single-speaker one on both (position lost).
 * Here only speaker bins count: sends, LFE and the submix are left out
 * (the sound reaches the speakers through the multipass voice or not at
 * all, as without the DSP's reverb). Each side takes its loudest speaker
 * bin, the centre at -3 dB on both. An HRTF voice (hrtf) plays its ears
 * (columns 0/1) at its loudest XTLK slot (0-3) and its dry signal, which
 * the caller mixes with dry_out[side], by its other speaker slots (4-7).
 * Stereo voices keep the per-column placement (music was right). */
void mcpx_apu_monitor_place_speakers(const int bin[8], const float gain[8],
                                     unsigned int channels, bool hrtf,
                                     int skip_bin, float out[2][2],
                                     float dry_out[2])
{
    memset(out, 0, sizeof(float) * 4);
    dry_out[0] = dry_out[1] = 0.0f;
    if (channels < 1) channels = 1;
    if (channels > 2) channels = 2;

    if (hrtf) {
        float e = 0.0f;
        for (int b = 0; b < 4; b++)
            if (bin[b] != skip_bin && monitor_side(bin[b]) >= 0 &&
                gain[b] > e)
                e = gain[b];
        out[0][0] = e;                    /* left ear */
        out[1][1] = e;                    /* right ear */
        for (int b = 4; b < 8; b++) {
            int s = bin[b] == skip_bin ? -1 : monitor_side(bin[b]);
            if (s < 0)
                continue;
            float g = s == 2 ? gain[b] * 0.70710678f : gain[b];
            for (int k = 0; k < 2; k++)
                if ((s == 2 || s == k) && g > dry_out[k])
                    dry_out[k] = g;
        }
        return;
    }

    if (channels == 1) {
        float side[2] = { 0.0f, 0.0f };
        for (int b = 0; b < 8; b++) {
            int s = bin[b] == skip_bin ? -1 : monitor_side(bin[b]);
            if (s < 0)
                continue;
            float g = s == 2 ? gain[b] * 0.70710678f : gain[b];
            for (int k = 0; k < 2; k++)
                if ((s == 2 || s == k) && g > side[k])
                    side[k] = g;
        }
        out[0][0] = side[0];              /* mono: both columns the same */
        out[1][1] = side[1];
        return;
    }

    float g[2] = { 0.0f, 0.0f };
    int gb[2] = { -1, -1 };
    for (int b = 0; b < 8; b++) {
        if (bin[b] == skip_bin || monitor_side(bin[b]) < 0)
            continue;
        unsigned int c = (unsigned int)b % 2;
        if (gain[b] > g[c]) {
            g[c] = gain[b];
            gb[c] = bin[b];
        }
    }
    for (int c = 0; c < 2; c++) {
        if (gb[c] < 0)
            continue;
        int s = monitor_side(gb[c]);
        if (s == 2)
            out[c][0] = out[c][1] = g[c] * 0.70710678f;
        else
            out[c][s] = g[c];
    }
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

void mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
    s_vp_frame++;

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        d->regs[current] = d->regs[top];

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            uint16_t v = (uint16_t)d->regs[current];
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);

            if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
                fe_method(d, SE2FE_IDLE_VOICE, v);
            } else {
                if (g_apu_prof_on) {
                    g_apu_prof.voices++;
                    if (voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                       NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
                        g_apu_prof.stream_voices++;
                        if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                           NV_PAVS_VOICE_PAR_STATE_PAUSED))
                            g_apu_prof.stream_paused++;
                    }
                }
                /* Process voice directly (single-threaded) */
                voice_process(d, mixbins, d->vp.sample_buf, v, list);
            }
            d->regs[current] = d->regs[next];
        }
    }

    /* Full DSP's stop tail (apu_declick_on), as the monitor mix's below but
     * per bin, before the effects so the tail goes through them: a voice
     * that played last frame and not in this one leaves its last sample in
     * each of its bins to decay (~1.5 ms) instead of dropping to zero. */
    if (apu_fx_full() && apu_declick_on()) {
        for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
            if (s_dc_frame[v] == s_vp_frame - 1)
                for (int b = 0; b < 8; b++)
                    s_bin_tail[s_dc_bin_to[v][b]] += s_dc_bin_last[v][b];
        }
        for (int k = 0; k < NUM_MIXBINS; k++) {
            float t = s_bin_tail[k];
            if (t == 0.0f)
                continue;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                t *= DECLICK_DECAY;
                mixbins[k][i] += t;
            }
            s_bin_tail[k] = fabsf(t) < 1e-6f ? 0.0f : t;
        }
    } else {
        memset(s_bin_tail, 0, sizeof s_bin_tail);
    }

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        /* Headroom. The monitor mix plays every voice on both channels at
         * its loudest bin gain, so a title's four-channel movie (Conker's
         * opening FMV: four voices at -6 dB) sums to peaks of 0.8-0.98 of
         * full scale, and the user heard it as fuzzy. RECOMP_APU_GAIN_DB
         * sets the output gain (default -6). */
        static float gain = -1.0f;
        if (gain < 0.0f) {
            const char *e = getenv("RECOMP_APU_GAIN_DB");
            gain = powf(10.0f, ((e && *e) ? (float)atof(e) : -6.0f) / 20.0f);
            fprintf(stderr, "[APU] monitor mix output gain %.2f\n", gain);
        }
        /* Voices that played last frame and not in this one: their last
         * sample decays instead of dropping to zero (apu_declick_on). */
        if (apu_declick_on()) {
            /* (Only if the monitor mix ran last frame: else its last
             * samples are old, from before Full DSP.) */
            const bool ran = s_mon_frame == s_vp_frame - 1;
            if (!ran)
                s_dc_tail[0] = s_dc_tail[1] = 0.0f;
            for (int v = 0; ran && v < MCPX_HW_MAX_VOICES; v++) {
                if (s_dc_frame[v] == s_vp_frame - 1) {
                    s_dc_tail[0] += s_dc_last[v][0];
                    s_dc_tail[1] += s_dc_last[v][1];
                }
            }
            if (s_dc_tail[0] != 0.0f || s_dc_tail[1] != 0.0f) {
                for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                    s_dc_tail[0] *= DECLICK_DECAY;
                    s_dc_tail[1] *= DECLICK_DECAY;
                    d->vp.sample_buf[i][0] += s_dc_tail[0];
                    d->vp.sample_buf[i][1] += s_dc_tail[1];
                }
                if (fabsf(s_dc_tail[0]) < 1e-6f) s_dc_tail[0] = 0.0f;
                if (fabsf(s_dc_tail[1]) < 1e-6f) s_dc_tail[1] = 0.0f;
            }
        }
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->vp.sample_buf[i][0] *= gain;
            d->vp.sample_buf[i][1] *= gain;
        }
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        s_mon_frame = s_vp_frame;
        /* The effects image's chain (apu_fx.c) runs on the bins after this:
         * keep them while it is wanted. */
        if (!apu_fx_wanted())
            memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    /* Single-threaded - no worker dispatch needed */
    (void)d;
}

void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset(d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
