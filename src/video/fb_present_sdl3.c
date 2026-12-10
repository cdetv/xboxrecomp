/**
 * Show the guest framebuffer in a window: the SDL3 half of fb_present.c, for
 * native Linux (r5-linux-n3-plan.md 2.4, piece N3.6).
 *
 * The same functions as fb_present.c's Win32 window, with the same rules: a
 * window thread of its own (xbox_FramebufferWindowStart; off unless
 * RECOMP_FB_WINDOW is set), the finished frame copied at each flip and shown
 * until the next, the keys that are held remembered for
 * xbox_FramebufferKeyDown and passed to the keyboard-and-mouse pad, F11 or
 * Alt+Enter for full screen, F9 to trace a frame, and closing the window
 * quits.
 *
 * Threads. SDL wants every video call and the event pump on one thread, and
 * the thread that starts SDL's video becomes that thread (SDL_IsMainThread in
 * SDL 3.4: the video thread, once there is one). That is the window thread
 * here, as on Windows; nothing else calls SDL's video. Another thread leaves
 * a request in an atomic and wakes the window with an SDL user event
 * (SDL_PushEvent may be called from any thread), the way the Win32 window
 * posts itself WM_APP messages.
 *
 * Messages. A host overlay (src/overlay.cpp) reads Win32 window messages
 * through xbox_SetWindowMessageHook. SDL's events are turned into the same
 * messages -- WM_KEYDOWN with Windows virtual-key codes, WM_CHAR, the mouse
 * messages, WM_SIZE, WM_SETFOCUS / WM_KILLFOCUS, WM_CLOSE -- so that code can
 * stay as it is when it comes to Linux. As on Windows, a message the hook
 * handles goes no further.
 *
 * The picture: an SDL renderer and a streaming texture, drawn at the
 * picture's shape on black (xbox_FitAspect). A GPU back end presenting into
 * the window itself (DXVK-native, N3.9) comes later.
 *
 * What differs from Windows, on purpose:
 *  - "fullscreen" (exclusive) is borderless: Wayland has no exclusive mode,
 *    and an X11 mode change is not worth its trouble (r-linux-proton.md R3);
 *  - RECOMP_WINDOW_RECT places the window on X11; Wayland lets a program
 *    choose only its size. Its numbers are the client area in screen
 *    coordinates (Windows: the frame, in workspace coordinates);
 *  - mouse look is SDL's relative mouse mode (hidden, held in the window,
 *    unaccelerated) instead of raw input and ClipCursor;
 *  - the click that brings the window back is told by time (a button within
 *    50 ms of the focus, by the events' own timestamps): X11 and Wayland
 *    have no WM_MOUSEACTIVATE. SDL would drop that click itself (10 ms);
 *    SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH lets it through, so the hook sees it
 *    and a window takes the mouse with it, as on Windows;
 *  - wheel messages carry client coordinates (Wayland has no screen ones);
 *  - letters take the keyboard layout's key code, as Windows' VK_A..VK_Z do;
 *    every other key its position on a US keyboard; a key message's lParam
 *    carries the key's PC scan code as Windows' does (bits 16-23);
 *  - RECOMP_KEY_TRACE also lists the messages made for the hook ([WINMSG]).
 *
 * The host overlay's own window calls (PostMessage, SetCursor, ClipCursor,
 * GetCursorPos, the folder dialog ...) are answered by the game's Linux layer
 * with the xbox_FramebufferWindow* functions under "Win32 calls of a host
 * overlay" below (native Linux N3.10). As on Windows, the mouse moving over
 * the window asks the hook first which pointer to show (WM_SETCURSOR); one
 * it doesn't choose is hidden in full screen and the arrow otherwise.
 */
#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <wchar.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_FitAspect(int cw, int ch, int w, int h, int *x, int *y,
                           int *fw, int *fh);

extern int  xbox_KbmConfigured(void);
extern int  xbox_KbmWantsMouse(void);
extern void xbox_KbmSetWake(void (*wake)(void));
extern void xbox_KbmKey(unsigned input, int down);
extern void xbox_KbmWheel(int notches);
extern void xbox_KbmMouseMove(long dx, long dy);
extern void xbox_KbmReleaseAll(void);
extern void xbox_InputStopRumble(void);
extern volatile long g_pb_ftrace_key;      /* F9: nv2a_pb_exec.c */
extern void xbox_SdlInitLock(void);        /* platform/win32_compat.h */
extern void xbox_SdlInitUnlock(void);
extern void ExitProcess(unsigned code);    /* platform/win32_compat.c: _exit */
extern void xbox_SetKeyStateSource(short (*fn)(int vk));

/* The Win32 messages and key codes the hook and the pad expect. */
enum {
    FB_WM_SIZE        = 0x0005,
    FB_WM_SETFOCUS    = 0x0007,
    FB_WM_KILLFOCUS   = 0x0008,
    FB_WM_CLOSE       = 0x0010,
    FB_WM_SETCURSOR   = 0x0020,
    FB_WM_KEYDOWN     = 0x0100,
    FB_WM_KEYUP       = 0x0101,
    FB_WM_CHAR        = 0x0102,
    FB_WM_SYSKEYDOWN  = 0x0104,
    FB_WM_SYSKEYUP    = 0x0105,
    FB_WM_MOUSEMOVE   = 0x0200,
    FB_WM_LBUTTONDOWN = 0x0201,
    FB_WM_LBUTTONUP   = 0x0202,
    FB_WM_RBUTTONDOWN = 0x0204,
    FB_WM_RBUTTONUP   = 0x0205,
    FB_WM_MBUTTONDOWN = 0x0207,
    FB_WM_MBUTTONUP   = 0x0208,
    FB_WM_MOUSEWHEEL  = 0x020A,
    FB_WM_XBUTTONDOWN = 0x020B,
    FB_WM_XBUTTONUP   = 0x020C
};
enum {
    FB_VK_LBUTTON = 0x01, FB_VK_RBUTTON = 0x02, FB_VK_MBUTTON = 0x04,
    FB_VK_XBUTTON1 = 0x05, FB_VK_XBUTTON2 = 0x06,
    FB_VK_RETURN = 0x0D, FB_VK_MENU = 0x12,
    FB_VK_F9 = 0x78, FB_VK_F10 = 0x79, FB_VK_F11 = 0x7A
};
enum {                                      /* mouse messages' wParam */
    FB_MK_LBUTTON = 0x01, FB_MK_RBUTTON = 0x02, FB_MK_SHIFT = 0x04,
    FB_MK_CONTROL = 0x08, FB_MK_MBUTTON = 0x10, FB_MK_XBUTTON1 = 0x20,
    FB_MK_XBUTTON2 = 0x40
};
#define FB_WHEEL_DELTA 120

#define FB_W 640u
#define FB_H 480u

static atomic_int        s_running;         /* thread started, window up or coming */
static atomic_int        s_failed;          /* SDL's video could not start: no retries */
static SDL_Window *_Atomic s_win;           /* published once it is ready */
static SDL_Renderer     *s_ren;
static SDL_Texture      *s_tex;
static Uint32            s_wake_type;       /* the SDL user event that wakes the window */
static atomic_int        s_wake_pending;
static int               s_headless;        /* dummy / offscreen video: nothing to focus */

static atomic_uint       s_fb_va, s_fb_pitch;
static const uint32_t    s_fb_width = FB_W, s_fb_height = FB_H;
static uint32_t         *s_rgb;             /* what the window shows (and dumps) */

/* A finished frame, taken at the flip and shown until the next one; two
 * buffers and an index, swapped once the copy is whole (fb_present.c says
 * why: the window never reads memory the rasteriser is writing). The count
 * tells the window a new one came. */
static uint32_t         *s_present[2];
static atomic_int        s_present_idx = -1;   /* -1 until the first flip */
static atomic_uint       s_present_seq;

static atomic_int        s_gpu_owned;
static atomic_int        s_on_frame;
/* The picture's shape; set on the window thread, read by others too
 * (xbox_FramebufferWindowGpuViewRect). */
static atomic_int        s_aspect_w = 4, s_aspect_h = 3;

/* Requests from other threads, taken by the window thread. */
static atomic_int        s_req_fullscreen = -1;
static atomic_int        s_req_mode = -1;
static atomic_llong      s_req_shape = -1;     /* w << 32 | h */
static atomic_int        s_req_kbm;

static void fb_wake(void)
{
    SDL_Event e;
    if (!s_wake_type || atomic_exchange(&s_wake_pending, 1))
        return;
    memset(&e, 0, sizeof e);
    e.type = s_wake_type;
    if (!SDL_PushEvent(&e))
        atomic_store(&s_wake_pending, 0);
}

void *xbox_FramebufferWindowHandle(void)
{
    return atomic_load(&s_running) ? (void *)atomic_load(&s_win) : NULL;
}

/* No child view on Linux: a GPU back end will present into the window
 * itself (N3.9). */
void *xbox_FramebufferWindowGpuView(unsigned w, unsigned h)
{
    (void)w; (void)h;
    return NULL;
}

/* xbox_FramebufferWindowGpuViewRect: below the window's size (s_client_w). */

/* A host's word when the GPU renderer did not start and the window falls back
 * to the software renderer's pictures (a game's "graphics driver too old"
 * message): called once, on the window thread (SDL's video thread, so it may
 * show a message box), after the fallback is in place. */
static void (*_Atomic s_gpu_fail_fn)(void);

void xbox_FramebufferWindowOnGpuFail(void (*fn)(void))
{
    atomic_store(&s_gpu_fail_fn, fn);
}

void xbox_FramebufferWindowGpuOwned(int on)
{
    atomic_store(&s_gpu_owned, on ? 1 : 0);
}

void xbox_FramebufferWindowOnFrame(int on)
{
    atomic_store(&s_on_frame, on ? 1 : 0);
}

/* ── Render resolution and display shape (fb_present.c's rules) ────────── */

static atomic_llong s_render_res = -1;    /* -1: environment not read yet */
static atomic_llong s_native_wh;          /* the primary display in pixels; 0 = not known yet */

static int render_res_ok(unsigned a, unsigned b)
{
    return a >= 320 && b >= 240 && a <= 10240 && b <= 7680;
}

/* The primary display's desktop mode in pixels, packed as s_native_wh; 0 when
 * SDL has none. Needs SDL's video up. */
static long long display_pixels(void)
{
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    float px;

    if (!dm || dm->w <= 0 || dm->h <= 0)
        return 0;
    px = dm->pixel_density > 0 ? dm->pixel_density : 1;
    return (long long)(unsigned)(dm->w * px + 0.5f) << 32
           | (unsigned)(dm->h * px + 0.5f);
}

/* The primary display's size in pixels, for a game's own "auto" render size
 * (Windows: its display mode). What the window thread read when it opened;
 * asked before that (a game reads its settings before the window opens),
 * SDL's video starts for the question and stops again, so SDL is left as it
 * was (the next start, the window thread's, makes that thread SDL's video
 * thread again). 0 = no display. */
int xbox_DisplayPixels(unsigned *w, unsigned *h)
{
    long long n = atomic_load(&s_native_wh);

    if (!n) {
        bool ok;
        xbox_SdlInitLock();
        ok = SDL_InitSubSystem(SDL_INIT_VIDEO);
        if (ok) {
            n = display_pixels();
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
        xbox_SdlInitUnlock();
        if (!ok)
            fprintf(stderr, "  [FBWIN] display size: SDL video did not start"
                    " (%s)\n", SDL_GetError());
        if (!n)
            return 0;
    }
    *w = (unsigned)(n >> 32);
    *h = (unsigned)(n & 0xFFFFFFFF);
    return 1;
}

/* RECOMP_RENDER_RES=<W>x<H>, or "native" for the primary display's size.
 * "native" needs SDL's display list, which the window thread reads when it
 * starts: asked earlier, the answer is "none" and the environment is read
 * again at the next call. */
int xbox_RenderRes(unsigned *w, unsigned *h)
{
    long long v = atomic_load(&s_render_res);

    if (v < 0) {
        const char *e = getenv("RECOMP_RENDER_RES");
        unsigned a = 0, b = 0;
        if (e && *e) {
            if (strcasecmp(e, "native") == 0) {
                long long n = atomic_load(&s_native_wh);
                if (!n)
                    return 0;               /* not known yet: ask again later */
                a = (unsigned)(n >> 32);
                b = (unsigned)(n & 0xFFFFFFFF);
            } else if (sscanf(e, "%ux%u", &a, &b) != 2) {
                a = b = 0;
            }
            if (!render_res_ok(a, b)) {
                fprintf(stderr, "  [FBWIN] RECOMP_RENDER_RES=%s ignored: want"
                        " WxH from 320x240 to 10240x7680, or native\n", e);
                a = b = 0;
            }
        }
        v = (long long)a << 32 | b;
        {
            /* A change made before the first read wins over the environment. */
            long long expect = -1;
            atomic_compare_exchange_strong(&s_render_res, &expect, v);
        }
        v = atomic_load(&s_render_res);
    }
    if (v) {
        *w = (unsigned)(v >> 32);
        *h = (unsigned)(v & 0xFFFFFFFF);
    }
    return v != 0;
}

int xbox_SetRenderRes(unsigned w, unsigned h)
{
    if ((w || h) && !render_res_ok(w, h))
        return 0;
    atomic_store(&s_render_res, (long long)w << 32 | h);
    return 1;
}

int xbox_DisplayShape(unsigned *w, unsigned *h)
{
    const char *e;
    if (xbox_RenderRes(w, h))
        return 1;
    e = getenv("RECOMP_WIDESCREEN");
    if (e && atoi(e)) {
        *w = 16;
        *h = 9;
        return 1;
    }
    *w = 4;
    *h = 3;
    return 0;
}

void xbox_FramebufferWindowShapeChanged(unsigned w, unsigned h)
{
    if (atomic_load(&s_running) && atomic_load(&s_win)) {
        atomic_store(&s_req_shape, (long long)w << 32 | h);
        fb_wake();
    }
}

/* ── Frames ─────────────────────────────────────────────────────────────── */

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    /* RECOMP_FB_VA pins the window to one guest address (fb_present.c). */
    const char *pin = getenv("RECOMP_FB_VA");

    atomic_store(&s_fb_va, pin ? (uint32_t)strtoul(pin, NULL, 0) : fb_va);
    if (pitch)
        atomic_store(&s_fb_pitch, pitch);
}

/* One row of an Xbox front buffer as 32-bit X8R8G8B8: the pitch says how
 * wide a row is in bytes, so pitch / width is the pixel size; 16-bit is
 * R5G6B5. */
static void fb_row(uint32_t *dst, const uint8_t *row, uint32_t bpp)
{
    uint32_t x;
    if (bpp == 4) {
        memcpy(dst, row, (size_t)s_fb_width * 4);
    } else if (bpp == 2) {
        const uint16_t *p = (const uint16_t *)row;
        for (x = 0; x < s_fb_width; x++) {
            uint16_t v = p[x];
            uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
            uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
            uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
            dst[x] = (r << 16) | (g << 8) | b;
        }
    } else {
        memset(dst, 0, (size_t)s_fb_width * 4);
    }
}

/* Called by the pushbuffer executor when the title flips. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    int next;
    uint32_t bpp, y;

    if (!atomic_load(&s_running) || !fb_va || !pitch)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;                       /* pinned: leave the old path alone */
    next = (atomic_load(&s_present_idx) == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
        if (!s_present[next])
            return;
    }
    bpp = pitch / s_fb_width;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < s_fb_height; y++)
        fb_row(s_present[next] + (size_t)y * s_fb_width,
               src + (size_t)y * pitch, bpp);
    /* Published only once it is whole. */
    atomic_store(&s_present_idx, next);
    atomic_fetch_add(&s_present_seq, 1);
    fb_wake();
}

/* Before the first flip, or pinned: guest memory as it is. */
static void fb_convert(const uint8_t *src, uint32_t pitch)
{
    uint32_t y, bpp = pitch / s_fb_width;
    for (y = 0; y < s_fb_height; y++)
        fb_row(s_rgb + (size_t)y * s_fb_width, src + (size_t)y * pitch, bpp);
}

/* What the window is showing, as a 24-bit BMP (fb_present.c says why). */
int xbox_FramebufferDumpBmp(const char *path)
{
    FILE *f;
    uint32_t row = ((s_fb_width * 3u) + 3u) & ~3u;
    uint32_t img = row * s_fb_height, total = 54u + img, y, x;
    uint32_t width = s_fb_width, height = s_fb_height;
    uint8_t hdr[54], *line;

    if (!s_rgb || !atomic_load(&s_fb_va))
        return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &total, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &width, 4);
    memcpy(hdr + 22, &height, 4);
    hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, sizeof(hdr), f);

    line = (uint8_t *)calloc(1, row);
    for (y = 0; line && y < s_fb_height; y++) {
        const uint32_t *src = s_rgb + (size_t)(s_fb_height - 1 - y) * s_fb_width;
        for (x = 0; x < s_fb_width; x++) {
            line[x * 3 + 0] = (uint8_t)(src[x] & 0xFF);
            line[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)((src[x] >> 16) & 0xFF);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    fprintf(stderr, "  [FBWIN] wrote %s (%ux%u from 0x%08X)\n",
            path, s_fb_width, s_fb_height, atomic_load(&s_fb_va));
    return 0;
}

/* ── Keys held, title bar ───────────────────────────────────────────────── */

/* Written by the window thread only, read by the input threads a byte at a
 * time (fb_present.c). */
static volatile unsigned char s_key_down[256];

int xbox_FramebufferKeyDown(int vk)
{
    if ((unsigned)vk > 255)
        return 0;
    return s_key_down[vk] != 0;
}

static pthread_mutex_t s_title_lock = PTHREAD_MUTEX_INITIALIZER;
static char            s_title[200] = "Xbox Recomp";  /* UTF-8, at most 47 characters */
static atomic_int      s_title_dirty = 1;
static atomic_long     s_flips;
static atomic_long     s_frame_draws;
static int             s_app_title;          /* the game set its own title */
static atomic_int      s_title_stats = 1;

/* One code point as UTF-8; the bytes written, 0 when it does not fit. */
static size_t utf8_put(char *d, size_t room, uint32_t c)
{
    if (c >= 0xD800 && c <= 0xDFFF)
        c = 0xFFFD;
    if (c < 0x80 && room >= 1) {
        d[0] = (char)c;
        return 1;
    }
    if (c < 0x800 && room >= 2) {
        d[0] = (char)(0xC0 | (c >> 6));
        d[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000 && room >= 3) {
        d[0] = (char)(0xE0 | (c >> 12));
        d[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        d[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    if (c < 0x110000 && room >= 4) {
        d[0] = (char)(0xF0 | (c >> 18));
        d[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        d[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        d[3] = (char)(0x80 | (c & 0x3F));
        return 4;
    }
    return 0;
}

/* The XBE certificate's UTF-16 title (40 characters at most). */
void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    char t[sizeof s_title];
    size_t n = 0;
    int i, chars = 0;

    if (s_app_title)
        return;
    for (i = 0; i < max_chars && chars < 47 && name[i]; i++, chars++) {
        uint32_t c = name[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < max_chars
                && name[i + 1] >= 0xDC00 && name[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (name[i + 1] - 0xDC00u);
            i++;
        }
        n += utf8_put(t + n, sizeof t - 1 - n, c);
    }
    if (!chars)
        return;
    t[n] = 0;
    pthread_mutex_lock(&s_title_lock);
    memcpy(s_title, t, n + 1);
    pthread_mutex_unlock(&s_title_lock);
    atomic_store(&s_title_dirty, 1);
    fb_wake();
}

/* The game's own title (wchar_t is UTF-32 here). */
void xbox_FramebufferWindowSetAppTitle(const wchar_t *title, int stats)
{
    char t[sizeof s_title];
    size_t n = 0;
    int i;

    for (i = 0; i < 47 && title[i]; i++)
        n += utf8_put(t + n, sizeof t - 1 - n, (uint32_t)title[i]);
    t[n] = 0;
    pthread_mutex_lock(&s_title_lock);
    memcpy(s_title, t, n + 1);
    pthread_mutex_unlock(&s_title_lock);
    atomic_store(&s_title_stats, stats);
    s_app_title = 1;
    atomic_store(&s_title_dirty, 1);
    fb_wake();
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    atomic_fetch_add(&s_flips, 1);
    atomic_store(&s_frame_draws, (long)draws);
}

/* ── Focus, full screen, placement ──────────────────────────────────────── */

static atomic_int s_focused;

/* The game window is the one in front (pads are heard only then). No
 * window yet, or one nobody can see (SDL's dummy driver): yes. */
int xbox_FramebufferInFront(void)
{
    return !atomic_load(&s_win) || s_headless || atomic_load(&s_focused);
}

/* ── The window facade for the GPU renderer (fb_present.c says what each
 * answers on Windows). SDL wants its window calls on the window thread, so
 * that thread keeps the answers here (fb_note_window) and other threads read
 * them. hwnd is the SDL_Window * (xbox_FramebufferWindowHandle). ───────── */

static atomic_int  s_client_w, s_client_h;  /* in pixels */
static atomic_int  s_minimized;
static atomic_uint s_display;               /* the window's SDL_DisplayID; 0 = not known */
static atomic_int  s_display_hz;            /* its refresh rate, whole Hz; 0 = not known */
/* The client area's top left on the desktop, in pixels (SDL's position times
 * the pixel density; Wayland does not say where a window is: 0, 0 there), so
 * the overlay's screen coordinates turn back into client ones. */
static atomic_int  s_origin_x, s_origin_y;
static atomic_int  s_density_x1000 = 1000;  /* pixels per SDL coordinate, x 1000 */

/* Window thread: read again at open and on the events that change them. */
static void fb_note_window(SDL_Window *w)
{
    int pw = 0, ph = 0, x = 0, y = 0;
    float d = SDL_GetWindowPixelDensity(w);
    SDL_DisplayID id;
    const SDL_DisplayMode *dm;

    if (d <= 0)
        d = 1;
    atomic_store(&s_density_x1000, (int)(d * 1000.0f + 0.5f));
    if (SDL_GetWindowPosition(w, &x, &y)) {
        atomic_store(&s_origin_x, (int)(x * d));
        atomic_store(&s_origin_y, (int)(y * d));
    }
    if (SDL_GetWindowSizeInPixels(w, &pw, &ph)) {
        atomic_store(&s_client_w, pw);
        atomic_store(&s_client_h, ph);
    }
    atomic_store(&s_minimized, (SDL_GetWindowFlags(w) & SDL_WINDOW_MINIMIZED) != 0);
    id = SDL_GetDisplayForWindow(w);
    dm = id ? SDL_GetCurrentDisplayMode(id) : NULL;
    /* Whole Hz, cut as Windows' display mode does (59 for 59.94). */
    atomic_store(&s_display_hz, dm && dm->refresh_rate >= 1.0f ? (int)dm->refresh_rate : 0);
    atomic_store(&s_display, (unsigned)id);
}

static int fb_is_window(void *hwnd)
{
    return hwnd && hwnd == (void *)atomic_load(&s_win);
}

int xbox_FramebufferWindowClientSize(void *hwnd, int *w, int *h)
{
    if (!fb_is_window(hwnd))
        return 0;
    *w = atomic_load(&s_client_w);
    *h = atomic_load(&s_client_h);
    return 1;
}

/* Where the picture sits in the window, in client pixels: its shape fitted
 * on black, as Windows lays out its hidden view when the swap chain is on the
 * frame window (fb_present.c, RECOMP_PRESENT_ON_WINDOW). The menus turn mouse
 * positions into back-buffer pixels with it (overlay.cpp to_back_buffer,
 * menu_mouse.cpp) and the GPU back end fits its canvas by it (canvas_to_out).
 * Before session 13 this said "none", so a click was taken as back-buffer
 * pixels: wrong whenever window and picture differ in size. On the Steam
 * Deck in Game Mode (a 1280x800 window, a 640x480 picture) every trackpad or
 * touch click on F2 landed beside the menu, which then lost its focus. */
int xbox_FramebufferWindowGpuViewRect(int *x, int *y, int *w, int *h)
{
    int cw = atomic_load(&s_client_w), ch = atomic_load(&s_client_h);

    if (!atomic_load(&s_win) || cw <= 0 || ch <= 0)
        return 0;
    xbox_FitAspect(cw, ch, atomic_load(&s_aspect_w), atomic_load(&s_aspect_h),
                   x, y, w, h);
    return *w > 0 && *h > 0;
}

/* 1 = in front, 0 = not (X11 / Wayland do not say which window is instead,
 * so never -1). A window nobody can see (SDL's dummy driver) is in front. */
int xbox_FramebufferWindowFocus(void *hwnd)
{
    if (!fb_is_window(hwnd))
        return 0;
    return s_headless || atomic_load(&s_focused);
}

int xbox_FramebufferWindowMinimized(void *hwnd)
{
    return fb_is_window(hwnd) && atomic_load(&s_minimized);
}

/* The display as an SDL_DisplayID in a pointer: the value DXVK-native's SDL3
 * window back end uses for an HMONITOR (DXGI_OUTPUT_DESC.Monitor). */
void *xbox_FramebufferWindowMonitor(void *hwnd)
{
    if (!fb_is_window(hwnd))
        return NULL;
    return (void *)(uintptr_t)atomic_load(&s_display);
}

/* Known for the window's own display only (another one would need SDL's
 * video calls off the window thread). */
int xbox_FramebufferMonitorHz(void *monitor)
{
    unsigned id = atomic_load(&s_display);
    if (!monitor || !id || (uintptr_t)monitor != (uintptr_t)id)
        return 0;
    return atomic_load(&s_display_hz);
}

enum { DM_WINDOWED, DM_BORDERLESS, DM_EXCLUSIVE };
static const char *const s_dm_names[] = { "windowed", "borderless",
                                          "fullscreen" };
static atomic_int s_fullscreen;
static int        s_full_kind = DM_BORDERLESS;   /* what the keys enter */
static int        s_mouse_held;                  /* relative mouse mode on */

void xbox_FramebufferWindowSetFullscreen(int on)
{
    if (atomic_load(&s_running) && atomic_load(&s_win)) {
        atomic_store(&s_req_fullscreen, on ? 1 : 0);
        fb_wake();
    }
}

void xbox_FramebufferWindowSetDisplayMode(int mode)
{
    if (mode >= DM_WINDOWED && mode <= DM_EXCLUSIVE && atomic_load(&s_running)
            && atomic_load(&s_win)) {
        atomic_store(&s_req_mode, mode);
        fb_wake();
    }
}

/* Never: exclusive full screen is borderless on Linux. */
int xbox_FramebufferWindowExclusive(void)
{
    return 0;
}

void xbox_FramebufferWindowReplace(void)
{
}

int xbox_FramebufferWindowIsFullscreen(void)
{
    return atomic_load(&s_fullscreen);
}

/* The window's place while it is a window, kept by the window thread (a
 * maximized or full-screen window keeps the one it had before). */
static pthread_mutex_t s_place_lock = PTHREAD_MUTEX_INITIALIZER;
static int s_place_ok, s_place_x, s_place_y, s_place_w, s_place_h, s_place_max;

static void fb_note_place(SDL_Window *w)
{
    SDL_WindowFlags f = SDL_GetWindowFlags(w);
    int x = 0, y = 0, cw = 0, ch = 0;

    if (atomic_load(&s_fullscreen) || (f & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)))
        return;
    pthread_mutex_lock(&s_place_lock);
    s_place_max = (f & SDL_WINDOW_MAXIMIZED) != 0;
    if (!s_place_max && SDL_GetWindowPosition(w, &x, &y)
            && SDL_GetWindowSize(w, &cw, &ch) && cw > 0 && ch > 0) {
        s_place_x = x;
        s_place_y = y;
        s_place_w = cw;
        s_place_h = ch;
        s_place_ok = 1;
    }
    pthread_mutex_unlock(&s_place_lock);
}

int xbox_FramebufferWindowPlacement(int *x, int *y, int *w, int *h,
                                    int *maximized)
{
    int ok;
    if (!atomic_load(&s_win) || !atomic_load(&s_running))
        return 0;
    pthread_mutex_lock(&s_place_lock);
    ok = s_place_ok;
    *x = s_place_x;
    *y = s_place_y;
    *w = s_place_w;
    *h = s_place_h;
    *maximized = s_place_max;
    pthread_mutex_unlock(&s_place_lock);
    return ok && *w > 0 && *h > 0;
}

/* RECOMP_WINDOW_RECT="x,y,w,h[,max]" (the last run's placement): taken only
 * when at least 200 x 100 of it are on a display's usable area. */
static void fb_remembered_place(SDL_Window *win)
{
    const char *e = getenv("RECOMP_WINDOW_RECT");
    int x, y, w, h, n, i, count = 0, on = 0;
    char mx[8] = "";
    SDL_DisplayID *ids;
    SDL_Rect r, b, in;

    if (!e || !*e)
        return;
    n = sscanf(e, "%d , %d , %d , %d , %7s", &x, &y, &w, &h, mx);
    if (n < 4 || w < 100 || h < 100)
        return;
    r.x = x; r.y = y; r.w = w; r.h = h;
    ids = SDL_GetDisplays(&count);
    for (i = 0; ids && i < count && !on; i++)
        on = SDL_GetDisplayUsableBounds(ids[i], &b)
             && SDL_GetRectIntersection(&r, &b, &in) && in.w >= 200 && in.h >= 100;
    SDL_free(ids);
    if (!on) {
        fprintf(stderr, "  [FBWIN] RECOMP_WINDOW_RECT=%s: not on a display"
                " now, the default place instead\n", e);
        return;
    }
    SDL_SetWindowSize(win, w, h);
    SDL_SetWindowPosition(win, x, y);      /* Wayland: ignored */
    if (n == 5 && !strcasecmp(mx, "max"))
        SDL_MaximizeWindow(win);
}

/* ── Keyboard and mouse as player 1's pad (src/input/kbm_pad.c) ─────────── */

static int    s_mouse_clicked;      /* windowed: a click asked for it */
static int    s_click_activates;    /* this button-down brought the window back */
static Uint64 s_focus_ns;           /* when the focus came (event timestamp) */
static int    s_focus_click_open;   /* no button since */
static int    s_wheel_rest;         /* part of a notch (high-resolution wheels) */
static float  s_rel_x, s_rel_y;     /* parts of a pixel of mouse movement */

static void kbm_wake(void)
{
    atomic_store(&s_req_kbm, 1);
    fb_wake();
}

/* A host's own window is up over the game (a game's "graphics driver"
 * message box, a process of its own): the mouse is let go and not held
 * again until it is answered, or that window could get no click or key (the
 * held mouse is grabbed, and with no window manager the keys follow it). */
static atomic_int s_modal;

void xbox_FramebufferWindowModal(int on)
{
    atomic_store(&s_modal, on ? 1 : 0);
    kbm_wake();
}

static void fb_cursor(void)
{
    if (atomic_load(&s_fullscreen))
        SDL_HideCursor();
    else
        SDL_ShowCursor();
}

/* The mouse is held (hidden, kept in the window, its movement to the pad)
 * while the pad wants it, the window has the focus, and either full screen
 * or a click in the picture asked for it (fb_present.c's rules). */
static void kbm_follow(SDL_Window *w)
{
    int want = xbox_KbmWantsMouse() && atomic_load(&s_focused) && !atomic_load(&s_modal)
               && (atomic_load(&s_fullscreen) || s_mouse_clicked);
    if (want == s_mouse_held)
        return;
    s_mouse_held = want;
    s_rel_x = s_rel_y = 0;
    SDL_SetWindowRelativeMouseMode(w, want ? true : false);
    if (!want) {
        /* Keys stay as they are; only the mouse is let go. */
        xbox_KbmKey(FB_VK_LBUTTON, 0);
        xbox_KbmKey(FB_VK_RBUTTON, 0);
        xbox_KbmKey(FB_VK_MBUTTON, 0);
        xbox_KbmKey(FB_VK_XBUTTON1, 0);
        xbox_KbmKey(FB_VK_XBUTTON2, 0);
        fb_cursor();
    }
    fprintf(stderr, "  [FBWIN] mouse %s\n", want ? "held in the window"
                                                 : "let go");
    fflush(stderr);
}

/* A mouse button: to the pad while the mouse is held; a click that asks to
 * hold it is used up, and so is the one that brought the window back. */
static void kbm_button(SDL_Window *w, unsigned m, unsigned vk, int down)
{
    if (!xbox_KbmConfigured())
        return;
    if (down && s_click_activates) {
        s_click_activates = 0;
        if (!s_mouse_held && m == FB_WM_LBUTTONDOWN && xbox_KbmWantsMouse()) {
            s_mouse_clicked = 1;
            kbm_follow(w);
        }
        return;
    }
    if (down && !s_mouse_held) {
        if (m == FB_WM_LBUTTONDOWN && xbox_KbmWantsMouse()) {
            s_mouse_clicked = 1;
            kbm_follow(w);
        }
        return;
    }
    xbox_KbmKey(vk, down);
}

static void fb_set_fullscreen(SDL_Window *w, int on)
{
    if (on != atomic_load(&s_fullscreen)) {
        if (on)
            fb_note_place(w);
        atomic_store(&s_fullscreen, on);
        SDL_SetWindowFullscreenMode(w, NULL);  /* the desktop's mode: borderless */
        SDL_SetWindowFullscreen(w, on ? true : false);
        fb_cursor();
    }
    fprintf(stderr, "  [FBWIN] %s\n", !on ? "windowed"
            : s_full_kind == DM_EXCLUSIVE
              ? "full screen (borderless: exclusive is borderless on Linux)"
              : "full screen (borderless)");
    fflush(stderr);
    kbm_follow(w);
}

/* RECOMP_DISPLAY_MODE=windowed|borderless|fullscreen at start; without it
 * RECOMP_FULLSCREEN=1 is borderless. */
static void fb_start_mode(SDL_Window *w)
{
    const char *e = getenv("RECOMP_DISPLAY_MODE");
    int mode = -1, i;

    if (e && *e) {
        for (i = 0; i <= DM_EXCLUSIVE; i++)
            if (!strcasecmp(e, s_dm_names[i]))
                mode = i;
        if (mode < 0)
            fprintf(stderr, "  [FBWIN] RECOMP_DISPLAY_MODE=%s ignored: want"
                    " windowed, borderless or fullscreen\n", e);
    }
    if (mode < 0)
        mode = getenv("RECOMP_FULLSCREEN") && atoi(getenv("RECOMP_FULLSCREEN"))
             ? DM_BORDERLESS : DM_WINDOWED;
    if (mode != DM_WINDOWED) {
        s_full_kind = mode;
        fb_set_fullscreen(w, 1);
    }
}

/* ── Win32 messages for the hook ────────────────────────────────────────── */

typedef int (*xbox_WindowMessageHook)(void *hwnd, unsigned msg, uintptr_t w,
                                      intptr_t l, intptr_t *result);
static _Atomic(xbox_WindowMessageHook) s_msg_hook;

void xbox_SetWindowMessageHook(xbox_WindowMessageHook hook)
{
    atomic_store(&s_msg_hook, hook);
    fb_wake();                       /* text input follows the hook */
}

static int fb_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_KEY_TRACE") != NULL;
    return on;
}

/* To the hook; nonzero when it handled the message. */
static int fb_hook(SDL_Window *w, unsigned m, uintptr_t wp, intptr_t lp)
{
    xbox_WindowMessageHook hook = atomic_load(&s_msg_hook);
    intptr_t result = 0;
    int done = hook && hook((void *)w, m, wp, lp, &result);

    if (m != FB_WM_MOUSEMOVE && fb_trace()) {
        static unsigned n;
        if (n++ < 80) {
            fprintf(stderr, "  [WINMSG] 0x%04X w=0x%llX l=0x%llX%s\n", m,
                    (unsigned long long)wp, (unsigned long long)(uintptr_t)lp,
                    done ? " (hook took it)" : "");
            fflush(stderr);
        }
    }
    return done;
}

static intptr_t fb_lparam_xy(int x, int y)
{
    return (intptr_t)(((uint32_t)(uint16_t)(int16_t)y << 16)
                      | (uint16_t)(int16_t)x);
}

/* A point in the window (SDL's coordinates) as client pixels. */
static intptr_t fb_client_xy(SDL_Window *w, float x, float y)
{
    float d = SDL_GetWindowPixelDensity(w);
    if (d <= 0)
        d = 1;
    return fb_lparam_xy((int)(x * d), (int)(y * d));
}

/* The mouse buttons held, as the events so far say (FB_MK_*): SDL's own
 * state is already past a click whose events are still being handled. */
static unsigned s_mk_buttons;

static uintptr_t fb_mk_state(void)
{
    SDL_Keymod k = SDL_GetModState();
    uintptr_t s = s_mk_buttons;
    if (k & SDL_KMOD_SHIFT)    s |= FB_MK_SHIFT;
    if (k & SDL_KMOD_CTRL)     s |= FB_MK_CONTROL;
    return s;
}

/* A key as Windows names it: its virtual-key code, and whether Windows
 * calls it extended (lParam bit 24). Letters follow the keyboard layout
 * (SDL's key code, as Windows' VK_A..VK_Z do); everything else is the key's
 * place on a US keyboard. 0 = a key Windows has no code for. */
static unsigned fb_vk(const SDL_KeyboardEvent *k, int *ext)
{
    SDL_Scancode sc = k->scancode;
    int num = (k->mod & SDL_KMOD_NUM) != 0;

    *ext = 0;
    if (k->key >= 'a' && k->key <= 'z')
        return 'A' + (unsigned)(k->key - 'a');
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return 'A' + (unsigned)(sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
        return '1' + (unsigned)(sc - SDL_SCANCODE_1);
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12)
        return 0x70 + (unsigned)(sc - SDL_SCANCODE_F1);
    if (sc >= SDL_SCANCODE_F13 && sc <= SDL_SCANCODE_F24)
        return 0x7C + (unsigned)(sc - SDL_SCANCODE_F13);
    if (num) {
        if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9)
            return 0x61 + (unsigned)(sc - SDL_SCANCODE_KP_1);
        if (sc == SDL_SCANCODE_KP_0)      return 0x60;
        if (sc == SDL_SCANCODE_KP_PERIOD) return 0x6E;
    }
    switch (sc) {
    case SDL_SCANCODE_0:              return '0';
    /* Num Lock off: the keypad's other labels, as Windows gives them. */
    case SDL_SCANCODE_KP_7:           return 0x24;   /* VK_HOME */
    case SDL_SCANCODE_KP_8:           return 0x26;   /* VK_UP */
    case SDL_SCANCODE_KP_9:           return 0x21;   /* VK_PRIOR */
    case SDL_SCANCODE_KP_4:           return 0x25;   /* VK_LEFT */
    case SDL_SCANCODE_KP_5:           return 0x0C;   /* VK_CLEAR */
    case SDL_SCANCODE_KP_6:           return 0x27;   /* VK_RIGHT */
    case SDL_SCANCODE_KP_1:           return 0x23;   /* VK_END */
    case SDL_SCANCODE_KP_2:           return 0x28;   /* VK_DOWN */
    case SDL_SCANCODE_KP_3:           return 0x22;   /* VK_NEXT */
    case SDL_SCANCODE_KP_0:           return 0x2D;   /* VK_INSERT */
    case SDL_SCANCODE_KP_PERIOD:      return 0x2E;   /* VK_DELETE */

    case SDL_SCANCODE_RETURN:         return 0x0D;
    case SDL_SCANCODE_KP_ENTER:       *ext = 1; return 0x0D;
    case SDL_SCANCODE_ESCAPE:         return 0x1B;
    case SDL_SCANCODE_BACKSPACE:      return 0x08;
    case SDL_SCANCODE_TAB:            return 0x09;
    case SDL_SCANCODE_SPACE:          return 0x20;
    case SDL_SCANCODE_MINUS:          return 0xBD;   /* VK_OEM_MINUS */
    case SDL_SCANCODE_EQUALS:         return 0xBB;   /* VK_OEM_PLUS */
    case SDL_SCANCODE_LEFTBRACKET:    return 0xDB;   /* VK_OEM_4 */
    case SDL_SCANCODE_RIGHTBRACKET:   return 0xDD;   /* VK_OEM_6 */
    case SDL_SCANCODE_BACKSLASH:      return 0xDC;   /* VK_OEM_5 */
    case SDL_SCANCODE_NONUSHASH:      return 0xDC;   /* same key position */
    case SDL_SCANCODE_SEMICOLON:      return 0xBA;   /* VK_OEM_1 */
    case SDL_SCANCODE_APOSTROPHE:     return 0xDE;   /* VK_OEM_7 */
    case SDL_SCANCODE_GRAVE:          return 0xC0;   /* VK_OEM_3 */
    case SDL_SCANCODE_COMMA:          return 0xBC;   /* VK_OEM_COMMA */
    case SDL_SCANCODE_PERIOD:         return 0xBE;   /* VK_OEM_PERIOD */
    case SDL_SCANCODE_SLASH:          return 0xBF;   /* VK_OEM_2 */
    case SDL_SCANCODE_NONUSBACKSLASH: return 0xE2;   /* VK_OEM_102 */
    case SDL_SCANCODE_CAPSLOCK:       return 0x14;
    case SDL_SCANCODE_PRINTSCREEN:    *ext = 1; return 0x2C;
    case SDL_SCANCODE_SCROLLLOCK:     return 0x91;
    case SDL_SCANCODE_PAUSE:          return 0x13;
    case SDL_SCANCODE_INSERT:         *ext = 1; return 0x2D;
    case SDL_SCANCODE_HOME:           *ext = 1; return 0x24;
    case SDL_SCANCODE_PAGEUP:         *ext = 1; return 0x21;
    case SDL_SCANCODE_DELETE:         *ext = 1; return 0x2E;
    case SDL_SCANCODE_END:            *ext = 1; return 0x23;
    case SDL_SCANCODE_PAGEDOWN:       *ext = 1; return 0x22;
    case SDL_SCANCODE_RIGHT:          *ext = 1; return 0x27;
    case SDL_SCANCODE_LEFT:           *ext = 1; return 0x25;
    case SDL_SCANCODE_DOWN:           *ext = 1; return 0x28;
    case SDL_SCANCODE_UP:             *ext = 1; return 0x26;
    case SDL_SCANCODE_NUMLOCKCLEAR:   *ext = 1; return 0x90;
    case SDL_SCANCODE_KP_DIVIDE:      *ext = 1; return 0x6F;
    case SDL_SCANCODE_KP_MULTIPLY:    return 0x6A;
    case SDL_SCANCODE_KP_MINUS:       return 0x6D;
    case SDL_SCANCODE_KP_PLUS:        return 0x6B;
    case SDL_SCANCODE_APPLICATION:    *ext = 1; return 0x5D;   /* VK_APPS */
    /* Windows' key messages name the modifier, not its side. */
    case SDL_SCANCODE_LSHIFT:
    case SDL_SCANCODE_RSHIFT:         return 0x10;
    case SDL_SCANCODE_LCTRL:          return 0x11;
    case SDL_SCANCODE_RCTRL:          *ext = 1; return 0x11;
    case SDL_SCANCODE_LALT:           return 0x12;
    case SDL_SCANCODE_RALT:           *ext = 1; return 0x12;
    case SDL_SCANCODE_LGUI:           *ext = 1; return 0x5B;
    case SDL_SCANCODE_RGUI:           *ext = 1; return 0x5C;
    default:                          return 0;
    }
}

/* The key's PC scan code (set 1), as Windows puts it in a key message's
 * lParam: by the key's place, whatever the layout (the overlay finds its
 * console key, the one left of 1, by it: 0x29). SDL's scan codes are USB HID
 * usages, which name places too. 0 = none. Extended keys share their code
 * with another key and differ by bit 24 (fb_vk's ext). */
static unsigned fb_scan(SDL_Scancode sc)
{
    static const unsigned char letters[26] = {      /* A..Z */
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
    };
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return letters[sc - SDL_SCANCODE_A];
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0)          /* 1..9, 0 */
        return 0x02 + (unsigned)(sc - SDL_SCANCODE_1);
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F10)
        return 0x3B + (unsigned)(sc - SDL_SCANCODE_F1);
    switch (sc) {
    case SDL_SCANCODE_RETURN:         return 0x1C;
    case SDL_SCANCODE_ESCAPE:         return 0x01;
    case SDL_SCANCODE_BACKSPACE:      return 0x0E;
    case SDL_SCANCODE_TAB:            return 0x0F;
    case SDL_SCANCODE_SPACE:          return 0x39;
    case SDL_SCANCODE_MINUS:          return 0x0C;
    case SDL_SCANCODE_EQUALS:         return 0x0D;
    case SDL_SCANCODE_LEFTBRACKET:    return 0x1A;
    case SDL_SCANCODE_RIGHTBRACKET:   return 0x1B;
    case SDL_SCANCODE_BACKSLASH:
    case SDL_SCANCODE_NONUSHASH:      return 0x2B;
    case SDL_SCANCODE_SEMICOLON:      return 0x27;
    case SDL_SCANCODE_APOSTROPHE:     return 0x28;
    case SDL_SCANCODE_GRAVE:          return 0x29;
    case SDL_SCANCODE_COMMA:          return 0x33;
    case SDL_SCANCODE_PERIOD:         return 0x34;
    case SDL_SCANCODE_SLASH:          return 0x35;
    case SDL_SCANCODE_CAPSLOCK:       return 0x3A;
    case SDL_SCANCODE_F11:            return 0x57;
    case SDL_SCANCODE_F12:            return 0x58;
    case SDL_SCANCODE_PRINTSCREEN:    return 0x37;
    case SDL_SCANCODE_SCROLLLOCK:     return 0x46;
    case SDL_SCANCODE_PAUSE:          return 0x45;
    case SDL_SCANCODE_INSERT:         return 0x52;
    case SDL_SCANCODE_HOME:           return 0x47;
    case SDL_SCANCODE_PAGEUP:         return 0x49;
    case SDL_SCANCODE_DELETE:         return 0x53;
    case SDL_SCANCODE_END:            return 0x4F;
    case SDL_SCANCODE_PAGEDOWN:       return 0x51;
    case SDL_SCANCODE_RIGHT:          return 0x4D;
    case SDL_SCANCODE_LEFT:           return 0x4B;
    case SDL_SCANCODE_DOWN:           return 0x50;
    case SDL_SCANCODE_UP:             return 0x48;
    case SDL_SCANCODE_NUMLOCKCLEAR:   return 0x45;
    case SDL_SCANCODE_KP_DIVIDE:      return 0x35;
    case SDL_SCANCODE_KP_MULTIPLY:    return 0x37;
    case SDL_SCANCODE_KP_MINUS:       return 0x4A;
    case SDL_SCANCODE_KP_PLUS:        return 0x4E;
    case SDL_SCANCODE_KP_ENTER:       return 0x1C;
    case SDL_SCANCODE_KP_1:           return 0x4F;
    case SDL_SCANCODE_KP_2:           return 0x50;
    case SDL_SCANCODE_KP_3:           return 0x51;
    case SDL_SCANCODE_KP_4:           return 0x4B;
    case SDL_SCANCODE_KP_5:           return 0x4C;
    case SDL_SCANCODE_KP_6:           return 0x4D;
    case SDL_SCANCODE_KP_7:           return 0x47;
    case SDL_SCANCODE_KP_8:           return 0x48;
    case SDL_SCANCODE_KP_9:           return 0x49;
    case SDL_SCANCODE_KP_0:           return 0x52;
    case SDL_SCANCODE_KP_PERIOD:      return 0x53;
    case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
    case SDL_SCANCODE_APPLICATION:    return 0x5D;
    case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_RCTRL:          return 0x1D;
    case SDL_SCANCODE_LSHIFT:         return 0x2A;
    case SDL_SCANCODE_RSHIFT:         return 0x36;
    case SDL_SCANCODE_LALT:
    case SDL_SCANCODE_RALT:           return 0x38;
    case SDL_SCANCODE_LGUI:           return 0x5B;
    case SDL_SCANCODE_RGUI:           return 0x5C;
    default:                          return 0;
    }
}

static void fb_key(SDL_Window *w, const SDL_KeyboardEvent *k)
{
    int ext, down = k->down, alt = (k->mod & SDL_KMOD_ALT) != 0;
    int ctrl = (k->mod & SDL_KMOD_CTRL) != 0;
    unsigned vk = fb_vk(k, &ext), m;
    uint32_t lp;
    int sys;

    if (!vk || vk > 255)
        return;
    /* Windows: keys with Alt held (not AltGr's Ctrl+Alt), Alt itself and
     * F10 are "system" keys. */
    sys = (alt && !ctrl) || vk == FB_VK_MENU || vk == FB_VK_F10;
    m = down ? (sys ? FB_WM_SYSKEYDOWN : FB_WM_KEYDOWN)
             : (sys ? FB_WM_SYSKEYUP : FB_WM_KEYUP);
    lp = 1u | (fb_scan(k->scancode) << 16) | (ext ? 1u << 24 : 0) | (alt ? 1u << 29 : 0)
       | ((!down || k->repeat) ? 1u << 30 : 0) | (!down ? 1u << 31 : 0);
    /* Zero-extended, as Windows' 32-bit value in a 64-bit LPARAM. */
    if (fb_hook(w, m, vk, (intptr_t)(uintptr_t)lp))
        return;

    if (down) {
        /* The full-screen keys are the window's, not the game's: Enter is
         * the pad's Start, so Alt+Enter must not also pause. A key held
         * down repeats, which would toggle back and forth. */
        if (vk == FB_VK_F11 || (vk == FB_VK_RETURN && m == FB_WM_SYSKEYDOWN)) {
            if (!k->repeat)
                fb_set_fullscreen(w, !atomic_load(&s_fullscreen));
            return;
        }
        if (vk == FB_VK_F9) {             /* trace this frame (nv2a_pb_exec.c) */
            if (!k->repeat)
                g_pb_ftrace_key = 1;
            return;
        }
        s_key_down[vk] = 1;
        xbox_KbmKey(vk, 1);
        if (fb_trace()) {
            static unsigned n;
            if (n++ < 40) {
                fprintf(stderr, "  [KEY] down vk=0x%02X\n", vk);
                fflush(stderr);
            }
        }
    } else {
        s_key_down[vk] = 0;
        xbox_KbmKey(vk, 0);
    }
}

/* Typed text, one UTF-16 unit per WM_CHAR, as Windows sends it. */
static void fb_text(SDL_Window *w, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (p && *p) {
        uint32_t c;
        int more;
        if (*p < 0x80)                { c = *p++; more = 0; }
        else if ((*p & 0xE0) == 0xC0) { c = *p++ & 0x1F; more = 1; }
        else if ((*p & 0xF0) == 0xE0) { c = *p++ & 0x0F; more = 2; }
        else if ((*p & 0xF8) == 0xF0) { c = *p++ & 0x07; more = 3; }
        else                          { p++; continue; }
        while (more-- > 0 && (*p & 0xC0) == 0x80)
            c = (c << 6) | (*p++ & 0x3F);
        if (c >= 0x10000) {
            c -= 0x10000;
            fb_hook(w, FB_WM_CHAR, 0xD800 + (c >> 10), 1);
            fb_hook(w, FB_WM_CHAR, 0xDC00 + (c & 0x3FF), 1);
        } else {
            fb_hook(w, FB_WM_CHAR, c, 1);
        }
    }
}

static void fb_button(SDL_Window *w, const SDL_MouseButtonEvent *b)
{
    unsigned m, vk, mk;
    uintptr_t xb = 0;
    int down = b->down;

    switch (b->button) {
    case SDL_BUTTON_LEFT:
        vk = FB_VK_LBUTTON; mk = FB_MK_LBUTTON;
        m = down ? FB_WM_LBUTTONDOWN : FB_WM_LBUTTONUP; break;
    case SDL_BUTTON_RIGHT:
        vk = FB_VK_RBUTTON; mk = FB_MK_RBUTTON;
        m = down ? FB_WM_RBUTTONDOWN : FB_WM_RBUTTONUP; break;
    case SDL_BUTTON_MIDDLE:
        vk = FB_VK_MBUTTON; mk = FB_MK_MBUTTON;
        m = down ? FB_WM_MBUTTONDOWN : FB_WM_MBUTTONUP; break;
    case SDL_BUTTON_X1:
        vk = FB_VK_XBUTTON1; mk = FB_MK_XBUTTON1; xb = 1;
        m = down ? FB_WM_XBUTTONDOWN : FB_WM_XBUTTONUP; break;
    case SDL_BUTTON_X2:
        vk = FB_VK_XBUTTON2; mk = FB_MK_XBUTTON2; xb = 2;
        m = down ? FB_WM_XBUTTONDOWN : FB_WM_XBUTTONUP; break;
    default:
        return;
    }
    /* Windows' wParam is the state after the change: a button-down
     * includes its own button, a button-up no longer does. */
    if (down)
        s_mk_buttons |= mk;
    else
        s_mk_buttons &= ~mk;
    /* Before the hook: a menu that takes the click must not leave the mark
     * on a later one (fb_present.c). */
    if (down) {
        s_click_activates = s_focus_click_open && b->timestamp >= s_focus_ns
                            && b->timestamp - s_focus_ns < SDL_MS_TO_NS(50);
        s_focus_click_open = 0;
        if (s_click_activates && fb_trace())
            fprintf(stderr, "  [FBWIN] this click brought the window back\n");
    }
    if (fb_hook(w, m, fb_mk_state() | (xb << 16), fb_client_xy(w, b->x, b->y)))
        return;
    kbm_button(w, m, vk, down);
}

static void fb_wheel(SDL_Window *w, const SDL_MouseWheelEvent *e)
{
    float f = e->y * FB_WHEEL_DELTA;
    int delta = (int)(f + (f >= 0 ? 0.5f : -0.5f));

    if (!delta)
        return;
    if (delta > 32767)  delta = 32767;
    if (delta < -32768) delta = -32768;
    if (fb_hook(w, FB_WM_MOUSEWHEEL,
                (fb_mk_state() & 0xFFFF) | ((uintptr_t)(uint16_t)(int16_t)delta << 16),
                fb_client_xy(w, e->mouse_x, e->mouse_y)))
        return;
    if (s_mouse_held) {
        s_wheel_rest += delta;
        if (s_wheel_rest >= FB_WHEEL_DELTA || s_wheel_rest <= -FB_WHEEL_DELTA) {
            xbox_KbmWheel(s_wheel_rest / FB_WHEEL_DELTA);
            s_wheel_rest %= FB_WHEEL_DELTA;
        }
    }
}

/* The X button, Alt+F4 or the desktop: quit, as the title's own quit does
 * (fb_present.c). ExitProcess, as there, not exit(): exit() ran C++
 * destructors while the render thread still drew a menu (a crash on the
 * Steam Deck's "Exit game" with F2 open; win32_compat.c says more). */
static void fb_quit(const char *why)
{
    fprintf(stderr, "[EXIT] %s\n", why);
    fflush(stderr);
    xbox_InputStopRumble();         /* motors outlive the process */
    ExitProcess(0);
}

/* ── Win32 calls of a host overlay (native Linux N3.10) ────────────────────
 * The game's Linux layer (src/compat/winui_posix.cpp) answers the overlay's
 * PostMessageA, SetCursor, ClipCursor, GetCursorPos, SetCursorPos,
 * GetKeyState and folder dialog with these. Positions are in pixels: client
 * ones, or "screen" ones = the client's plus s_origin. SDL wants its video
 * calls on this window's thread, so other threads leave requests. */

static pthread_t  s_win_thread;
static atomic_int s_win_thread_known;

static int fb_on_window_thread(void)
{
    return atomic_load(&s_win_thread_known)
           && pthread_equal(pthread_self(), s_win_thread);
}

/* Posted messages: delivered to the hook from the window thread, as Windows'
 * window procedure gets them; a WM_CLOSE the hook leaves closes the game, as
 * the X button does ("Close game" in the menu). */
#define FB_POST_MAX 32
static pthread_mutex_t s_post_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { unsigned m; uintptr_t w; intptr_t l; } s_post[FB_POST_MAX];
static int s_post_n;

int xbox_FramebufferWindowPost(void *hwnd, unsigned msg, uintptr_t wp, intptr_t lp)
{
    int ok = 0;
    if (!fb_is_window(hwnd))
        return 0;
    pthread_mutex_lock(&s_post_lock);
    if (s_post_n < FB_POST_MAX) {
        s_post[s_post_n].m = msg;
        s_post[s_post_n].w = wp;
        s_post[s_post_n].l = lp;
        s_post_n++;
        ok = 1;
    }
    pthread_mutex_unlock(&s_post_lock);
    if (ok)
        fb_wake();
    return ok;
}

static void fb_posted(SDL_Window *w)
{
    struct { unsigned m; uintptr_t w; intptr_t l; } q[FB_POST_MAX];
    int n, i;

    pthread_mutex_lock(&s_post_lock);
    n = s_post_n;
    memcpy(q, s_post, (size_t)n * sizeof q[0]);
    s_post_n = 0;
    pthread_mutex_unlock(&s_post_lock);
    for (i = 0; i < n; i++)
        if (!fb_hook(w, q[i].m, q[i].w, q[i].l) && q[i].m == FB_WM_CLOSE)
            fb_quit("window closed (the game's own close)");
}

/* The mouse pointer. Windows' cursor ids (IDC_ARROW 32512 ...) as SDL's
 * system cursors; 0 hides it. */
static SDL_Cursor *s_sys_cursor[SDL_SYSTEM_CURSOR_COUNT];
static atomic_int  s_cursor_req = -1;       /* an id another thread asked for */

static SDL_SystemCursor fb_sys_cursor(int idc)
{
    switch (idc) {
    case 32513: return SDL_SYSTEM_CURSOR_TEXT;          /* IDC_IBEAM */
    case 32514: return SDL_SYSTEM_CURSOR_WAIT;          /* IDC_WAIT */
    case 32515: return SDL_SYSTEM_CURSOR_CROSSHAIR;     /* IDC_CROSS */
    case 32642: return SDL_SYSTEM_CURSOR_NWSE_RESIZE;   /* IDC_SIZENWSE */
    case 32643: return SDL_SYSTEM_CURSOR_NESW_RESIZE;   /* IDC_SIZENESW */
    case 32644: return SDL_SYSTEM_CURSOR_EW_RESIZE;     /* IDC_SIZEWE */
    case 32645: return SDL_SYSTEM_CURSOR_NS_RESIZE;     /* IDC_SIZENS */
    case 32646: return SDL_SYSTEM_CURSOR_MOVE;          /* IDC_SIZEALL */
    case 32648: return SDL_SYSTEM_CURSOR_NOT_ALLOWED;   /* IDC_NO */
    case 32649: return SDL_SYSTEM_CURSOR_POINTER;       /* IDC_HAND */
    case 32650: return SDL_SYSTEM_CURSOR_PROGRESS;      /* IDC_APPSTARTING */
    default:    return SDL_SYSTEM_CURSOR_DEFAULT;       /* IDC_ARROW and others */
    }
}

/* Window thread. Each move asks again, so only a change goes to SDL. */
static void fb_apply_cursor(int idc)
{
    static int shape = -1;
    SDL_SystemCursor sc;
    if (!idc) {
        if (SDL_CursorVisible())
            SDL_HideCursor();
        return;
    }
    sc = fb_sys_cursor(idc);
    if ((int)sc != shape) {
        if (!s_sys_cursor[sc])
            s_sys_cursor[sc] = SDL_CreateSystemCursor(sc);
        if (s_sys_cursor[sc] && SDL_SetCursor(s_sys_cursor[sc]))
            shape = (int)sc;
    }
    if (!s_mouse_held && !SDL_CursorVisible())
        SDL_ShowCursor();
}

void xbox_FramebufferWindowSetCursor(int idc)
{
    if (fb_on_window_thread()) {
        fb_apply_cursor(idc);
        return;
    }
    atomic_store(&s_cursor_req, idc < 0 ? 0 : idc);
    fb_wake();
}

/* The mouse moved over the window: the hook may choose the pointer
 * (WM_SETCURSOR, HTCLIENT); else fb_present.c's rule: none in full screen,
 * the arrow otherwise. */
static void fb_setcursor(SDL_Window *w)
{
    if (fb_hook(w, FB_WM_SETCURSOR, (uintptr_t)w,
                (intptr_t)(1u | (uint32_t)FB_WM_MOUSEMOVE << 16)))
        return;
    fb_apply_cursor(atomic_load(&s_fullscreen) ? 0 : 32512);
}

/* The mouse's last place, client pixels (the window thread's events). */
static atomic_int s_mouse_x = -1, s_mouse_y = -1;

static void fb_note_mouse(SDL_Window *w, float x, float y)
{
    float d = SDL_GetWindowPixelDensity(w);
    if (d <= 0)
        d = 1;
    atomic_store(&s_mouse_x, (int)(x * d));
    atomic_store(&s_mouse_y, (int)(y * d));
}

int xbox_FramebufferWindowOrigin(void *hwnd, int *x, int *y)
{
    if (!fb_is_window(hwnd))
        return 0;
    *x = atomic_load(&s_origin_x);
    *y = atomic_load(&s_origin_y);
    return 1;
}

/* The pointer in screen pixels, as last seen over the window; 0 = never. */
int xbox_FramebufferWindowCursorPos(int *x, int *y)
{
    int mx = atomic_load(&s_mouse_x), my = atomic_load(&s_mouse_y);
    if (mx < 0 && my < 0)
        return 0;
    *x = mx + atomic_load(&s_origin_x);
    *y = my + atomic_load(&s_origin_y);
    return 1;
}

/* Keeping the pointer inside a client rectangle (ClipCursor), and putting it
 * somewhere (SetCursorPos): requests for the window thread. SDL takes window
 * coordinates, pixels divided by the density. */
static pthread_mutex_t s_ptr_lock = PTHREAD_MUTEX_INITIALIZER;
static int s_clip_req, s_clip_on, s_clip_r[4];
static int s_warp_req, s_warp_x, s_warp_y;

void xbox_FramebufferWindowClip(int on, int x, int y, int w, int h)
{
    pthread_mutex_lock(&s_ptr_lock);
    s_clip_req = 1;
    s_clip_on = on && w > 0 && h > 0;
    s_clip_r[0] = x; s_clip_r[1] = y; s_clip_r[2] = w; s_clip_r[3] = h;
    pthread_mutex_unlock(&s_ptr_lock);
    fb_wake();
}

void xbox_FramebufferWindowWarp(int x, int y)
{
    pthread_mutex_lock(&s_ptr_lock);
    s_warp_req = 1;
    s_warp_x = x;
    s_warp_y = y;
    pthread_mutex_unlock(&s_ptr_lock);
    atomic_store(&s_mouse_x, x);
    atomic_store(&s_mouse_y, y);
    fb_wake();
}

/* Keys and mouse buttons held, for GetKeyState / GetAsyncKeyState (the
 * platform layer asks through xbox_SetKeyStateSource): 0x8000 when down.
 * s_mk_buttons: fb_button's (the window thread writes it). */
static short fb_key_state(int vk)
{
    unsigned b = s_mk_buttons;
    int down;
    switch (vk) {
    case 0x01: down = (b & FB_MK_LBUTTON) != 0; break;
    case 0x02: down = (b & FB_MK_RBUTTON) != 0; break;
    case 0x04: down = (b & FB_MK_MBUTTON) != 0; break;
    case 0x05: down = (b & FB_MK_XBUTTON1) != 0; break;
    case 0x06: down = (b & FB_MK_XBUTTON2) != 0; break;
    case 0xA0: case 0xA1: down = xbox_FramebufferKeyDown(0x10); break;  /* L / R Shift */
    case 0xA2: case 0xA3: down = xbox_FramebufferKeyDown(0x11); break;  /* L / R Ctrl */
    case 0xA4: case 0xA5: down = xbox_FramebufferKeyDown(0x12); break;  /* L / R Alt */
    default:   down = xbox_FramebufferKeyDown(vk); break;
    }
    return (short)(down ? 0x8000 : 0);
}

/* The folder dialog (SDL's: the desktop portal, else zenity / kdialog),
 * asked from any thread but the window's, which it blocks until the player
 * chooses: 1 = chosen (out), 0 = cancelled, -1 = no dialog here (why in
 * the log). One at a time. */
static pthread_mutex_t s_pick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pick_cond = PTHREAD_COND_INITIALIZER;
static int  s_pick_state;           /* 0 idle, 1 asked, 2 showing, 3 answered */
static int  s_pick_rc;
static char s_pick_start[4096], s_pick_title[256], s_pick_path[4096];

static void SDLCALL fb_pick_done(void *ud, const char *const *list, int filter)
{
    (void)ud; (void)filter;
    pthread_mutex_lock(&s_pick_lock);
    if (!list) {
        fprintf(stderr, "  [FBWIN] no folder dialog: %s\n", SDL_GetError());
        s_pick_rc = -1;
    } else if (!list[0]) {
        s_pick_rc = 0;
    } else {
        snprintf(s_pick_path, sizeof s_pick_path, "%s", list[0]);
        s_pick_rc = 1;
    }
    s_pick_state = 3;
    pthread_cond_broadcast(&s_pick_cond);
    pthread_mutex_unlock(&s_pick_lock);
}

/* Window thread: show the asked dialog. */
static void fb_pick_show(SDL_Window *w)
{
    SDL_PropertiesID p;
    int show;

    pthread_mutex_lock(&s_pick_lock);
    show = s_pick_state == 1;
    if (show)
        s_pick_state = 2;
    pthread_mutex_unlock(&s_pick_lock);
    if (!show)
        return;
    p = SDL_CreateProperties();
    if (!p) {
        fb_pick_done(NULL, NULL, 0);
        return;
    }
    SDL_SetPointerProperty(p, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, w);
    if (s_pick_start[0])
        SDL_SetStringProperty(p, SDL_PROP_FILE_DIALOG_LOCATION_STRING, s_pick_start);
    if (s_pick_title[0])
        SDL_SetStringProperty(p, SDL_PROP_FILE_DIALOG_TITLE_STRING, s_pick_title);
    SDL_SetBooleanProperty(p, SDL_PROP_FILE_DIALOG_MANY_BOOLEAN, false);
    SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFOLDER, fb_pick_done, NULL, p);
    SDL_DestroyProperties(p);
}

int xbox_FramebufferWindowPickFolder(const char *start, const char *title,
                                     char *out, size_t size)
{
    int rc;
    if (!atomic_load(&s_win) || fb_on_window_thread() || !out || !size)
        return -1;
    pthread_mutex_lock(&s_pick_lock);
    if (s_pick_state != 0) {
        pthread_mutex_unlock(&s_pick_lock);
        return -1;
    }
    snprintf(s_pick_start, sizeof s_pick_start, "%s", start ? start : "");
    snprintf(s_pick_title, sizeof s_pick_title, "%s", title ? title : "");
    s_pick_state = 1;
    pthread_mutex_unlock(&s_pick_lock);
    fb_wake();
    pthread_mutex_lock(&s_pick_lock);
    while (s_pick_state != 3)
        pthread_cond_wait(&s_pick_cond, &s_pick_lock);
    rc = s_pick_rc;
    if (rc == 1)
        snprintf(out, size, "%s", s_pick_path);
    s_pick_state = 0;
    pthread_mutex_unlock(&s_pick_lock);
    return rc;
}

/* The clipboard (Report Bug's Open GitHub Issue copies the issue's text):
 * SDL's, set on the window thread; the window owns it on X11, so it lasts
 * while the game runs. 1 = set or asked, 0 = no window. */
static pthread_mutex_t s_cliptext_lock = PTHREAD_MUTEX_INITIALIZER;
static char *s_cliptext;            /* waiting for the window thread */

int xbox_FramebufferWindowSetClipboard(const char *utf8)
{
    char *c;
    if (!utf8 || !atomic_load(&s_win))
        return 0;
    if (fb_on_window_thread())
        return SDL_SetClipboardText(utf8) ? 1 : 0;
    c = strdup(utf8);
    if (!c)
        return 0;
    pthread_mutex_lock(&s_cliptext_lock);
    free(s_cliptext);
    s_cliptext = c;
    pthread_mutex_unlock(&s_cliptext_lock);
    fb_wake();
    return 1;
}

/* Reading it (a game's menus paste a code): SDL's clipboard is the window
 * thread's too, so another thread asks and waits for the loop's next pass
 * (16 ms at most), giving up after 500 ms. The text as UTF-8, cut to n - 1
 * bytes; 1 = text got, 0 = no window, an empty clipboard or no answer. */
static pthread_cond_t s_clipget_cond = PTHREAD_COND_INITIALIZER;
static int s_clipget_want;          /* a reader waits (under s_cliptext_lock) */
static unsigned s_clipget_done;     /* answers given */
static char *s_clipget_text;        /* the last answer; NULL = empty */

static void fb_clip_copy_out(char *buf, size_t n, const char *t)
{
    size_t k = t ? strlen(t) : 0;
    if (k >= n)
        k = n - 1;
    if (k)
        memcpy(buf, t, k);
    buf[k] = 0;
}

int xbox_FramebufferWindowGetClipboard(char *buf, size_t n)
{
    struct timespec until;
    unsigned want;
    int got = 0;

    if (!buf || !n)
        return 0;
    buf[0] = 0;
    if (!atomic_load(&s_win))
        return 0;
    if (fb_on_window_thread()) {
        char *t = SDL_GetClipboardText();
        fb_clip_copy_out(buf, n, t);
        SDL_free(t);
        return buf[0] != 0;
    }
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 500L * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s_cliptext_lock);
    want = s_clipget_done + 1;
    s_clipget_want = 1;
    pthread_mutex_unlock(&s_cliptext_lock);
    fb_wake();
    pthread_mutex_lock(&s_cliptext_lock);
    while ((int)(s_clipget_done - want) < 0)
        if (pthread_cond_timedwait(&s_clipget_cond, &s_cliptext_lock, &until))
            break;
    if ((int)(s_clipget_done - want) >= 0) {
        fb_clip_copy_out(buf, n, s_clipget_text);
        got = buf[0] != 0;
    }
    pthread_mutex_unlock(&s_cliptext_lock);
    return got;
}

/* Window thread: the pointer requests (fb_requests), the folder dialog and
 * the clipboard. */
static void fb_pointer_requests(SDL_Window *w)
{
    char *ctext;
    int clipget;
    int idc = atomic_exchange(&s_cursor_req, -1);
    int clip = 0, on = 0, r[4] = { 0, 0, 0, 0 }, warp = 0, wx = 0, wy = 0;
    float d = (float)atomic_load(&s_density_x1000) / 1000.0f;

    if (idc >= 0)
        fb_apply_cursor(idc);
    pthread_mutex_lock(&s_ptr_lock);
    if (s_clip_req) {
        clip = 1;
        on = s_clip_on;
        memcpy(r, s_clip_r, sizeof r);
        s_clip_req = 0;
    }
    if (s_warp_req) {
        warp = 1;
        wx = s_warp_x;
        wy = s_warp_y;
        s_warp_req = 0;
    }
    pthread_mutex_unlock(&s_ptr_lock);
    if (d <= 0)
        d = 1;
    if (clip) {
        SDL_Rect sr;
        sr.x = (int)(r[0] / d); sr.y = (int)(r[1] / d);
        sr.w = (int)(r[2] / d); sr.h = (int)(r[3] / d);
        SDL_SetWindowMouseRect(w, on ? &sr : NULL);
    }
    if (warp)
        SDL_WarpMouseInWindow(w, (float)wx / d, (float)wy / d);
    fb_pick_show(w);
    pthread_mutex_lock(&s_cliptext_lock);
    ctext = s_cliptext;
    s_cliptext = NULL;
    pthread_mutex_unlock(&s_cliptext_lock);
    if (ctext) {
        if (!SDL_SetClipboardText(ctext))
            fprintf(stderr, "  [FBWIN] clipboard not set: %s\n", SDL_GetError());
        free(ctext);
    }
    /* A reader waits (xbox_FramebufferWindowGetClipboard): after the set
     * above, so a copy and a paste in one pass read the new text. */
    pthread_mutex_lock(&s_cliptext_lock);
    clipget = s_clipget_want;
    s_clipget_want = 0;
    pthread_mutex_unlock(&s_cliptext_lock);
    if (clipget) {
        char *t = SDL_GetClipboardText();       /* "" when empty */
        pthread_mutex_lock(&s_cliptext_lock);
        free(s_clipget_text);
        s_clipget_text = t && *t ? strdup(t) : NULL;
        s_clipget_done++;
        pthread_cond_broadcast(&s_clipget_cond);
        pthread_mutex_unlock(&s_cliptext_lock);
        SDL_free(t);
    }
}

static int s_redraw;                /* show the last picture again */

static void fb_event(SDL_Window *w, const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_EVENT_QUIT:
        /* SIGINT / SIGTERM (SDL's handlers) or the desktop session ending;
         * the window's own X is SDL_EVENT_WINDOW_CLOSE_REQUESTED. */
        fb_quit("quit requested (a signal or the desktop)");
        break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (!fb_hook(w, FB_WM_CLOSE, 0, 0))
            fb_quit("window closed");
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        atomic_store(&s_focused, 1);
        s_focus_ns = ev->common.timestamp;
        s_focus_click_open = 1;
        if (!fb_hook(w, FB_WM_SETFOCUS, 0, 0))
            kbm_follow(w);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        atomic_store(&s_focused, 0);
        if (fb_hook(w, FB_WM_KILLFOCUS, 0, 0))
            break;
        /* Alt-tabbing away with a key held would leave it held for ever. */
        memset((void *)s_key_down, 0, sizeof s_key_down);
        xbox_KbmReleaseAll();
        s_mk_buttons = 0;             /* a release elsewhere is not seen */
        s_mouse_clicked = 0;
        kbm_follow(w);
        break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        s_redraw = 1;
        fb_note_window(w);
        if (!fb_hook(w, FB_WM_SIZE, 0,
                     fb_lparam_xy(ev->window.data1, ev->window.data2)))
            kbm_follow(w);
        break;
    case SDL_EVENT_WINDOW_MOVED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
        fb_note_place(w);
        fb_note_window(w);
        s_redraw = 1;
        break;
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        fb_note_window(w);
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
        s_redraw = 1;
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        fb_key(w, &ev->key);
        break;
    case SDL_EVENT_TEXT_INPUT:
        fb_text(w, ev->text.text);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        fb_note_mouse(w, ev->motion.x, ev->motion.y);
        if (!s_mouse_held)
            fb_setcursor(w);
        fb_hook(w, FB_WM_MOUSEMOVE, fb_mk_state(),
                fb_client_xy(w, ev->motion.x, ev->motion.y));
        if (s_mouse_held) {
            long dx, dy;
            s_rel_x += ev->motion.xrel;
            s_rel_y += ev->motion.yrel;
            dx = (long)s_rel_x;
            dy = (long)s_rel_y;
            s_rel_x -= (float)dx;
            s_rel_y -= (float)dy;
            if (dx || dy)
                xbox_KbmMouseMove(dx, dy);
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        fb_note_mouse(w, ev->button.x, ev->button.y);
        fb_button(w, &ev->button);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        fb_wheel(w, &ev->wheel);
        break;
    default:
        if (s_wake_type && ev->type == s_wake_type)
            atomic_store(&s_wake_pending, 0);
        break;
    }
}

/* ── The window thread ──────────────────────────────────────────────────── */

static void fb_draw(void)
{
    int ow = 0, oh = 0, x, y, fw, fh;

    if (!s_ren)
        return;
    if (s_tex)
        SDL_UpdateTexture(s_tex, NULL, s_rgb, (int)(s_fb_width * 4));
    SDL_SetRenderDrawColor(s_ren, 0, 0, 0, 255);
    SDL_RenderClear(s_ren);
    if (s_tex && SDL_GetCurrentRenderOutputSize(s_ren, &ow, &oh) && ow > 0 && oh > 0) {
        SDL_FRect r;
        xbox_FitAspect(ow, oh, s_aspect_w, s_aspect_h, &x, &y, &fw, &fh);
        r.x = (float)x; r.y = (float)y; r.w = (float)fw; r.h = (float)fh;
        SDL_RenderTexture(s_ren, s_tex, NULL, &r);
    }
    SDL_RenderPresent(s_ren);
}

/* The first size: the frame's 640 x 480; with RECOMP_RENDER_RES the
 * picture's shape, as big as fits in 80 % of the display's usable area and
 * no bigger than the picture itself (fb_present.c). In SDL's coordinates,
 * which a scaled display (200 %...) makes smaller than pixels. */
static void fb_first_size(int *cw, int *ch)
{
    unsigned pw, ph;
    SDL_DisplayID d = SDL_GetPrimaryDisplay();
    SDL_Rect wa;

    *cw = (int)s_fb_width;
    *ch = (int)s_fb_height;
    if (xbox_RenderRes(&pw, &ph) && d && SDL_GetDisplayUsableBounds(d, &wa)) {
        float scale = SDL_GetDisplayContentScale(d);
        int x, y, fw, fh, aw = wa.w * 4 / 5, ah = wa.h * 4 / 5;
        int pwp, php;
        if (scale <= 0)
            scale = 1;
        pwp = (int)(pw / scale);
        php = (int)(ph / scale);
        if (aw > pwp) aw = pwp;
        if (ah > php) ah = php;
        xbox_FitAspect(aw, ah, (int)pw, (int)ph, &x, &y, &fw, &fh);
        if (fw > 0 && fh > 0) {
            *cw = fw;
            *ch = fh;
        }
    }
}

static void fb_set_title(SDL_Window *w, const char *suffix)
{
    char tb[sizeof s_title + 64];
    pthread_mutex_lock(&s_title_lock);
    snprintf(tb, sizeof tb, "%s%s", s_title, suffix ? suffix : "");
    pthread_mutex_unlock(&s_title_lock);
    SDL_SetWindowTitle(w, tb);
}

/* RECOMP_GPU=d3d11 (nv2a_pb_exec.c's choice) in a build with the GPU
 * renderer: it presents into this window through DXVK-native's Vulkan swap
 * chain, so the window is made for Vulkan and gets no SDL renderer: two
 * presenters on one window fight (fb_present.c says the same of GDI). Until
 * the swap chain is there the window stays black. */
static int fb_gpu_window(void)
{
#if defined(XBOX_D3D11)
    const char *g = getenv("RECOMP_GPU");
    return g && strcmp(g, "d3d11") == 0;
#else
    return 0;
#endif
}

/* The software renderer's picture: an SDL renderer and a streaming texture
 * (window thread). */
static void fb_make_renderer(SDL_Window *w)
{
    s_ren = SDL_CreateRenderer(w, NULL);
    if (s_ren) {
        SDL_SetRenderVSync(s_ren, 1);
        s_tex = SDL_CreateTexture(s_ren, SDL_PIXELFORMAT_XRGB8888,
                                  SDL_TEXTUREACCESS_STREAMING,
                                  (int)s_fb_width, (int)s_fb_height);
        if (s_tex)
            SDL_SetTextureScaleMode(s_tex, SDL_SCALEMODE_LINEAR);
    }
    if (!s_ren || !s_tex)
        fprintf(stderr, "  [FBWIN] no picture: %s (the window still takes"
                " keys)\n", SDL_GetError());
}

/* Requests other threads left for the window. */
static void fb_requests(SDL_Window *w)
{
    int r;
    long long sh;

    r = atomic_exchange(&s_req_mode, -1);
    if (r >= 0) {
        if (r != DM_WINDOWED)
            s_full_kind = r;
        fb_set_fullscreen(w, r != DM_WINDOWED);
    }
    r = atomic_exchange(&s_req_fullscreen, -1);
    if (r >= 0)
        fb_set_fullscreen(w, r);
    sh = atomic_exchange(&s_req_shape, -1);
    if (sh >= 0) {
        unsigned sw, shh;
        if (xbox_DisplayShape(&sw, &shh)) {
            s_aspect_w = (int)sw;
            s_aspect_h = (int)shh;
        } else if ((sh >> 32) && (sh & 0xFFFFFFFF)) {
            s_aspect_w = (int)(sh >> 32);
            s_aspect_h = (int)(sh & 0xFFFFFFFF);
        }
        s_redraw = 1;
    }
    if (atomic_exchange(&s_req_kbm, 0))
        kbm_follow(w);
    if (atomic_exchange(&s_title_dirty, 0) && !atomic_load(&s_title_stats))
        fb_set_title(w, NULL);
    fb_pointer_requests(w);
    fb_posted(w);
}

static void *fb_thread(void *unused)
{
    SDL_Window *w;
    const char *drv;
    int cw, ch, text_on = 0, frames = 0, gpu = fb_gpu_window();
    unsigned shown = 0;
    Uint64 t0 = 0;
    long f0 = 0;
    bool ok;
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN
                            | SDL_WINDOW_HIGH_PIXEL_DENSITY;

    (void)unused;
    s_win_thread = pthread_self();
    atomic_store(&s_win_thread_known, 1);
    /* The game decides when it quits: closing the window is a message the
     * hook may take (WM_CLOSE), not SDL's quit. */
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    /* The click that brings the window back reaches us (kbm_button decides,
     * as on Windows), instead of SDL dropping it. */
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    /* Text input is on whenever a message hook reads WM_CHAR (below), and
     * SDL3 then opens Steam's on-screen keyboard where it sees no keyboard:
     * on a Steam Deck in Game Mode at every start, taking the focus and the
     * controls (session 12). Never by itself; above any environment value. */
    SDL_SetHintWithPriority(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0",
                            SDL_HINT_OVERRIDE);
    xbox_SdlInitLock();
    ok = SDL_InitSubSystem(SDL_INIT_VIDEO);
    xbox_SdlInitUnlock();
    if (!ok) {
        fprintf(stderr, "  [FBWIN] no window: SDL video did not start (%s);"
                " the game runs on without one\n", SDL_GetError());
        fflush(stderr);
        atomic_store(&s_failed, 1);
        atomic_store(&s_running, 0);
        return NULL;
    }
    drv = SDL_GetCurrentVideoDriver();
    s_headless = drv && (!strcmp(drv, "dummy") || !strcmp(drv, "offscreen"));
    s_wake_type = SDL_RegisterEvents(1);
    {
        /* "native" for RECOMP_RENDER_RES: the primary display, in pixels. */
        long long n = display_pixels();
        if (n)
            atomic_store(&s_native_wh, n);
    }
    fb_first_size(&cw, &ch);
    {
        char t[sizeof s_title];
        pthread_mutex_lock(&s_title_lock);
        memcpy(t, s_title, sizeof t);
        pthread_mutex_unlock(&s_title_lock);
        w = SDL_CreateWindow(t, cw, ch, flags | (gpu ? SDL_WINDOW_VULKAN : 0));
        if (!w && gpu) {
            /* No Vulkan here: the GPU renderer will not get a swap chain. */
            fprintf(stderr, "  [FBWIN] no Vulkan window (%s): a plain one\n",
                    SDL_GetError());
            gpu = 0;
            w = SDL_CreateWindow(t, cw, ch, flags);
        }
    }
    if (!w) {
        fprintf(stderr, "  [FBWIN] no window: %s; the game runs on without"
                " one\n", SDL_GetError());
        fflush(stderr);
        xbox_SdlInitLock();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        xbox_SdlInitUnlock();
        atomic_store(&s_failed, 1);
        atomic_store(&s_running, 0);
        return NULL;
    }
    if (!gpu)
        fb_make_renderer(w);
    s_rgb = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
    {
        unsigned sw, sh;
        if (xbox_DisplayShape(&sw, &sh)) {
            s_aspect_w = (int)sw;
            s_aspect_h = (int)sh;
        }
    }
    fb_remembered_place(w);
    SDL_ShowWindow(w);
    atomic_store(&s_focused, (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS) != 0);
    fb_note_window(w);
    atomic_store(&s_win, w);
    xbox_KbmSetWake(kbm_wake);
    xbox_SetKeyStateSource(fb_key_state);
    fb_note_place(w);
    fb_start_mode(w);

    fprintf(stderr, "  [FBWIN] framebuffer window open (%ux%u; SDL %s video,"
            " %s renderer)\n", s_fb_width, s_fb_height, drv ? drv : "?",
            gpu ? "the GPU renderer's (Vulkan window)"
                : s_ren ? SDL_GetRendererName(s_ren) : "no");
    fflush(stderr);

    while (atomic_load(&s_running)) {
        SDL_Event ev;
        int drawn = 0;

        if (SDL_WaitEventTimeout(&ev, 16)) {
            fb_event(w, &ev);
            while (SDL_PollEvent(&ev))
                fb_event(w, &ev);
        }
        fb_requests(w);
        {
            /* Text input (WM_CHAR) only while there is a hook to read it:
             * on a Steam Deck it may bring up the on-screen keyboard. */
            int want = atomic_load(&s_msg_hook) != NULL;
            if (want != text_on) {
                if (want)
                    SDL_StartTextInput(w);
                else
                    SDL_StopTextInput(w);
                text_on = want;
            }
        }

        if (gpu && !s_ren && !atomic_load(&s_gpu_owned)
                && atomic_load(&s_present_idx) >= 0) {
            /* The window was made for the GPU renderer, which did not start
             * (nv2a_pb_exec.c went on with the software one: only that one
             * presents here): show its pictures instead of black. SDL makes
             * its renderer on the Vulkan window (or makes the window again
             * for the renderer it picks). */
            fprintf(stderr, "  [FBWIN] the GPU renderer did not start: the"
                    " window shows the software renderer's pictures\n");
            fb_make_renderer(w);
            gpu = 0;
            s_redraw = 1;
            if (s_ren)
                fprintf(stderr, "  [FBWIN] %s renderer\n", SDL_GetRendererName(s_ren));
            fflush(stderr);
            if (!s_headless) {
                void (*fail)(void) = atomic_exchange(&s_gpu_fail_fn, NULL);
                if (fail)
                    fail();
            }
        }
        if (atomic_load(&s_gpu_owned)) {
            /* A GPU back end presents; this thread pumps and keeps the title. */
        } else if (atomic_load(&s_present_idx) >= 0 && s_rgb) {
            /* A finished frame, published by the flip. */
            unsigned seq = atomic_load(&s_present_seq);
            int idx = atomic_load(&s_present_idx);
            if ((seq != shown || s_redraw) && s_present[idx]) {
                memcpy(s_rgb, s_present[idx], (size_t)s_fb_width * s_fb_height * 4);
                fb_draw();
                shown = seq;
                drawn = 1;
            }
        } else if (atomic_load(&s_fb_va) && atomic_load(&s_fb_pitch) && s_rgb) {
            /* No flip yet, or pinned with RECOMP_FB_VA: guest memory as it is
             * (a title that never flips). */
            const uint8_t *src = (const uint8_t *)((uintptr_t)atomic_load(&s_fb_va)
                                                   + xbox_GetMemoryOffset());
            fb_convert(src, atomic_load(&s_fb_pitch));
            fb_draw();
            drawn = 1;
        } else if (s_redraw) {
            fb_draw();
        }
        s_redraw = 0;

        if (drawn) {
            /* RECOMP_FB_DUMP: one dump a few seconds in, or every
             * RECOMP_FB_WINDOW_DUMP_EVERY pictures (fb_present.c). Counted in
             * pictures shown, about 60 a second as on Windows. */
            const char *dump = getenv("RECOMP_FB_DUMP");
            const char *every = getenv("RECOMP_FB_WINDOW_DUMP_EVERY");
            int period = every ? atoi(every) : 0;
            frames++;
            if (dump && period > 0) {
                if (frames % period == 0)
                    xbox_FramebufferDumpBmp(dump);
            } else if (dump && frames == 600) {
                xbox_FramebufferDumpBmp(dump);
            }
        }
        {
            Uint64 now = SDL_GetTicks();
            if (now - t0 >= 1000 && atomic_load(&s_title_stats)) {
                long f = atomic_load(&s_flips);
                char tb[64];
                snprintf(tb, sizeof tb, " | FPS: %.1f | draws: %ld",
                         t0 ? (f - f0) * 1000.0 / (double)(now - t0) : 0.0,
                         atomic_load(&s_frame_draws));
                fb_set_title(w, tb);
                t0 = now;
                f0 = f;
            }
        }
    }

    atomic_store(&s_win, NULL);
    if (s_tex) SDL_DestroyTexture(s_tex);
    if (s_ren) SDL_DestroyRenderer(s_ren);
    s_tex = NULL;
    s_ren = NULL;
    SDL_DestroyWindow(w);
    free(s_rgb);
    s_rgb = NULL;
    return NULL;
}

void xbox_FramebufferWindowStart(void)
{
    static int on = -1;     /* read once: every clear calls this */
    int expect = 0;
    pthread_t th;
    pthread_attr_t a;

    if (on < 0)
        on = getenv("RECOMP_FB_WINDOW") != NULL;
    if (!on || atomic_load(&s_failed))
        return;
    if (!atomic_compare_exchange_strong(&s_running, &expect, 1))
        return;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &a, fb_thread, NULL) != 0)
        atomic_store(&s_running, 0);
    pthread_attr_destroy(&a);
}

#endif /* !_WIN32 */
