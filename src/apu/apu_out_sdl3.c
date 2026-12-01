/**
 * The sound output outside Windows: apu_xaudio2.h's xa2_* functions on an
 * SDL3 audio stream (native Linux, N3.8). apu_core.c calls them as it calls
 * XAudio2 on Windows, so the monitor, the WAV dump and the output pacing are
 * one code on both systems. The toolkit's own file (MIT).
 *
 * What maps to what:
 *  - the source voice is an SDL audio stream on the default playback device
 *    (SDL_OpenAudioDeviceStream), 16-bit 48 kHz, stereo; 5.1 when it was
 *    asked for (xa2_set_channels(6)) and the device has six channels or more,
 *    which SDL then places on the device's own speakers (SDL's 5.1 order is
 *    ours: FL FR C LFE, then the surround pair); else our stereo fold
 *    (xa2_fold6), never SDL's;
 *  - "buffers queued" is what the stream still holds plus the piece SDL's
 *    device took last (its sample frames, logged at the start), in
 *    XA2_BUF_SAMPLES units, a part buffer counting whole: XAudio2 counts the
 *    buffer it is playing too, and SDL moves a piece out of the stream the
 *    moment the device asks for it. So the pacing in apu_core.c holds the
 *    same cushion as on Windows. A device that asked for more than the
 *    stream had (the stream's get callback) played silence for the rest: an
 *    underrun, a gap one hears; its piece is not counted, so the pacing sees
 *    the queue run dry as with XAudio2. Underruns are logged every 10 s
 *    while they happen, and their total at the end;
 *  - samples played = samples handed to the stream - those still queued;
 *  - pause / resume = the stream's own device paused, the queue kept;
 *  - a lost device: a stream on the default device moves to the new default
 *    by itself, and while there is none SDL keeps taking samples at the
 *    device's pace, so nothing here restarts anything (XAudio2 needs it:
 *    apu_xaudio2.c). A queue full for XA2_STALL_MS is only reported.
 * SDL_AUDIODRIVER picks the back end (pipewire, pulseaudio, alsa; "disk"
 * writes what the device would get to SDL_DISKAUDIOFILE, for tests that make
 * no sound; "dummy" takes it at the device's pace and drops it).
 */
#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"

extern void xbox_SdlInitLock(void);     /* platform/win32_compat.h */
extern void xbox_SdlInitUnlock(void);

#define XA2_SAMPLE_RATE  48000
#define XA2_BUF_SAMPLES  1024   /* one "buffer", as apu_xaudio2.c's */
#define XA2_NUM_BUFS     3      /* queued at most, by default */
#define XA2_MAX_BUFS     6      /* output pacing (apu_core.c) */
#define XA2_STALL_MS     500

static pthread_mutex_t   s_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioStream  *s_stream;
static int               s_want_ch = 2;      /* xa2_set_channels */
static int               s_src_ch = 2;       /* the stream's */
static int               s_dev_ch;           /* the device's; 0 = not asked */
static float             s_fold_lfe;
static int               s_num_bufs = XA2_NUM_BUFS;
static int               s_paused;
static unsigned long long s_put;             /* samples handed to the stream */
static int               s_frames_written;
static Uint64            s_full_since;       /* 0: not seen full */
static int               s_stalls;
static int16_t           s_conv[XA2_BUF_SAMPLES * 6];
static int               s_dev_frames;       /* what the device takes at a time */
static SDL_AtomicInt     s_dev_fed;          /* its last piece was all sound */
static SDL_AtomicInt     s_underruns;        /* pieces it got short, after our first */
static int               s_underruns_said;
static Uint64            s_underruns_at;     /* when they were last reported */

/* SDL's device thread wants its next piece (the stream is locked). */
static void SDLCALL on_device_get(void *userdata, SDL_AudioStream *stream, int additional,
                                  int total)
{
    (void)userdata;
    (void)stream;
    (void)total;
    if (additional > 0) {
        if (SDL_GetAtomicInt(&s_dev_fed) >= 0)          /* -1: nothing sent yet */
            SDL_AddAtomicInt(&s_underruns, 1);
        if (SDL_GetAtomicInt(&s_dev_fed) > 0)
            SDL_SetAtomicInt(&s_dev_fed, 0);
    } else {
        SDL_SetAtomicInt(&s_dev_fed, 1);
    }
}

/* Samples (per channel) queued: in the stream, and the device's piece. */
static int queued_samples(void)
{
    int bytes = SDL_GetAudioStreamQueued(s_stream);
    int q = bytes > 0 ? bytes / (2 * s_src_ch) : 0;
    if (!s_paused && SDL_GetAtomicInt(&s_dev_fed) > 0)
        q += s_dev_frames;
    return q;
}

static int queued_buffers(void)
{
    return (queued_samples() + XA2_BUF_SAMPLES - 1) / XA2_BUF_SAMPLES;
}

int xa2_init(void)
{
    SDL_AudioSpec spec, dev;
    SDL_AudioDeviceID id;
    const char *name, *drv;
    int dev_frames = 0, ok;

    pthread_mutex_lock(&s_lock);
    if (s_stream) {
        pthread_mutex_unlock(&s_lock);
        return 1;
    }
    xbox_SdlInitLock();
    ok = SDL_InitSubSystem(SDL_INIT_AUDIO);
    xbox_SdlInitUnlock();
    if (!ok) {
        fprintf(stderr, "[SDLAUD] SDL audio did not start (%s): no sound\n", SDL_GetError());
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    s_src_ch = 2;
    s_dev_ch = 0;
    if (s_want_ch == 6) {
        /* 5.1 asked: the default device's own channels decide. */
        if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL))
            s_dev_ch = dev.channels;
        if (s_dev_ch >= 6)
            s_src_ch = 6;
        fprintf(stderr, "[SDLAUD] device: %d channels: %s\n", s_dev_ch,
                s_src_ch == 6 ? "5.1 on its speakers (SDL places them)"
                              : "fewer than six speakers: our stereo fold");
    }

    memset(&spec, 0, sizeof spec);
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = s_src_ch;
    spec.freq = XA2_SAMPLE_RATE;
    s_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!s_stream) {
        fprintf(stderr, "[SDLAUD] no sound device opened (%s): no sound\n", SDL_GetError());
        xbox_SdlInitLock();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        xbox_SdlInitUnlock();
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    id = SDL_GetAudioStreamDevice(s_stream);
    memset(&dev, 0, sizeof dev);
    SDL_GetAudioDeviceFormat(id, &dev, &dev_frames);
    name = SDL_GetAudioDeviceName(id);
    drv = SDL_GetCurrentAudioDriver();
    s_dev_frames = dev_frames > 0 ? dev_frames : XA2_BUF_SAMPLES;
    SDL_SetAtomicInt(&s_dev_fed, -1);
    SDL_SetAtomicInt(&s_underruns, 0);
    s_underruns_said = 0;
    s_underruns_at = SDL_GetTicks();
    SDL_SetAudioStreamGetCallback(s_stream, on_device_get, NULL);
    /* A device stream starts paused. */
    SDL_ResumeAudioStreamDevice(s_stream);
    s_put = 0;
    s_frames_written = 0;
    s_full_since = 0;
    s_paused = 0;
    fprintf(stderr, "[SDLAUD] SDL %d.%d.%d sound output: driver %s, device \"%s\" (%s %d Hz, %d"
            " channels, takes %d samples at a time); we send %d Hz %s 16-bit, at most %d x"
            " %d samples queued\n",
            SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MICRO(SDL_GetVersion()), drv ? drv : "?", name ? name : "?",
            SDL_GetAudioFormatName(dev.format), dev.freq, dev.channels, dev_frames, XA2_SAMPLE_RATE,
            s_src_ch == 6 ? "5.1" : "stereo", s_num_bufs, XA2_BUF_SAMPLES);
    fflush(stderr);
    pthread_mutex_unlock(&s_lock);
    return 1;
}

void xa2_shutdown(void)
{
    pthread_mutex_lock(&s_lock);
    if (s_stream) {
        SDL_DestroyAudioStream(s_stream);
        s_stream = NULL;
        fprintf(stderr, "[SDLAUD] shut down (%d buffers sent, %d underruns)\n", s_frames_written,
                SDL_GetAtomicInt(&s_underruns));
        xbox_SdlInitLock();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        xbox_SdlInitUnlock();
    }
    pthread_mutex_unlock(&s_lock);
}

int xa2_is_active(void)
{
    return s_stream != NULL;
}

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    return xa2_submit_samples_ch(samples, num_samples, 2);
}

int xa2_submit_samples_ch(const int16_t *samples, int num_samples, int channels)
{
    const int16_t *p = samples;
    int n;

    if ((channels != 2 && channels != 6) || num_samples <= 0)
        return 0;
    pthread_mutex_lock(&s_lock);
    if (!s_stream) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (queued_buffers() >= s_num_bufs) {
        /* Full: this buffer is dropped, as XAudio2's would be. */
        Uint64 now = SDL_GetTicks();
        if (s_paused)
            s_full_since = 0;
        else if (!s_full_since)
            s_full_since = now ? now : 1;
        else if (now - s_full_since >= XA2_STALL_MS) {
            if (++s_stalls <= 10)
                fprintf(stderr, "[SDLAUD] output stalled %llu ms (the device takes no"
                        " sound): dropping until it does\n",
                        (unsigned long long)(now - s_full_since));
            s_full_since = 0;
        }
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    s_full_since = 0;

    n = num_samples > XA2_BUF_SAMPLES ? XA2_BUF_SAMPLES : num_samples;
    if (channels != s_src_ch) {
        if (channels == 6) {
            /* 5.1 made, a stereo stream (fewer speakers): our own fold. */
            xa2_fold6(samples, s_conv, n, s_fold_lfe);
        } else {
            /* Stereo into a 5.1 stream: the front pair. */
            memset(s_conv, 0, (size_t)n * 6 * sizeof(int16_t));
            for (int i = 0; i < n; i++) {
                s_conv[i * 6] = samples[i * 2];
                s_conv[i * 6 + 1] = samples[i * 2 + 1];
            }
        }
        p = s_conv;
    }
    if (!SDL_PutAudioStreamData(s_stream, p, n * s_src_ch * (int)sizeof(int16_t))) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    s_put += (unsigned long long)n;
    s_frames_written++;
    if (SDL_GetAtomicInt(&s_dev_fed) < 0)
        SDL_SetAtomicInt(&s_dev_fed, 0);                /* from now on a short piece counts */
    {
        Uint64 now = SDL_GetTicks();
        int u = SDL_GetAtomicInt(&s_underruns);
        if (now - s_underruns_at >= 10000) {
            if (u != s_underruns_said)
                fprintf(stderr, "[SDLAUD] underruns: %d in the last %.0f s (%d in all): the"
                        " device got less sound than it asked for\n", u - s_underruns_said,
                        (double)(now - s_underruns_at) / 1000.0, u);
            s_underruns_said = u;
            s_underruns_at = now;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return 1;
}

void xa2_set_channels(int channels)
{
    if (!s_stream)
        s_want_ch = channels == 6 ? 6 : 2;
}

int xa2_source_channels(void)
{
    return s_src_ch;
}

int xa2_device_channels(void)
{
    return s_dev_ch;
}

void xa2_set_fold_lfe(float lfe)
{
    s_fold_lfe = lfe;
}

int xa2_get_buffer_size(void)
{
    return XA2_BUF_SAMPLES;
}

void xa2_set_max_buffers(int n)
{
    if (!s_stream)
        s_num_bufs = n < 2 ? 2 : n > XA2_MAX_BUFS ? XA2_MAX_BUFS : n;
}

int xa2_max_buffers(void)
{
    return s_num_bufs;
}

int xa2_queued_buffers(void)
{
    int n = -1;
    pthread_mutex_lock(&s_lock);
    if (s_stream)
        n = queued_buffers();
    pthread_mutex_unlock(&s_lock);
    return n;
}

int xa2_queue_probe(unsigned long long *played)
{
    int n = -1, q;
    *played = 0;
    pthread_mutex_lock(&s_lock);
    if (s_stream) {
        q = queued_samples();
        n = (q + XA2_BUF_SAMPLES - 1) / XA2_BUF_SAMPLES;
        *played = s_put > (unsigned long long)q ? s_put - (unsigned long long)q : 0;
    }
    pthread_mutex_unlock(&s_lock);
    return n;
}

void xa2_set_paused(int on)
{
    pthread_mutex_lock(&s_lock);
    s_paused = on;
    s_full_since = 0;
    if (s_stream) {
        if (on)
            SDL_PauseAudioStreamDevice(s_stream);
        else
            SDL_ResumeAudioStreamDevice(s_stream);
    }
    pthread_mutex_unlock(&s_lock);
}

#endif /* !_WIN32 */
