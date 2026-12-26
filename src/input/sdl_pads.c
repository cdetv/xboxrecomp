/**
 * PlayStation pads through SDL3 (Windows)
 *
 * XInput only knows Xbox pads, so a DualShock 4 or DualSense reached the
 * title only through DS4Windows or Steam Input, which turn it into a
 * virtual Xbox 360 pad. SDL3's HIDAPI drivers read both directly, over USB
 * and Bluetooth. These pads join XInput's four as host pads 4-7
 * (xinput_device.c), in XInput's own shape, so everything above that layer
 * (port assignment, the host's menus) treats them as one more controller.
 *
 * SDL is driven from one thread of its own: it opens and closes pads as
 * they come and go and copies each one's state into a snapshot under a
 * lock. Everyone else reads the snapshots, so SDL is never called from the
 * USB model's, the executor's or the game's threads.
 *
 * Outside Windows there is no XInput: SDL reads every pad (Xbox-style ones,
 * Steam's virtual pad and the Steam Deck's own as pads 0-3, PlayStation and
 * Switch ones as 4-7; xinput_device.c's host pad n), and the thread does
 * not run SDL's event loop, which is the game window's there (see the
 * POSIX sdl_thread below).
 *
 * Built only when the game project hands the toolkit an SDL3 target
 * (XBOXRECOMP_SDL3_TARGET, src/input/CMakeLists.txt); without one the
 * stubs at the end report no pads.
 */

#if defined(_WIN32)
#include <windows.h>
#include <xinput.h>
#else
#include "platform/xbox_winnt.h"    /* the toolkit's Win32 types, XINPUT_STATE */
#endif
#include <stdio.h>
#include <string.h>
#include "sdl_pads.h"

#if defined(XBOX_INPUT_SDL3)

#include <SDL3/SDL.h>
#include <math.h>
#include <stdlib.h>
#include "gyro_motion.h"

typedef struct {
    SDL_Gamepad  *pad;          /* SDL thread only */
    SDL_JoystickID id;          /* SDL thread only */
    BOOL          connected;
    XINPUT_STATE  state;
    char          name[96];
    int           kind;         /* 0 Xbox, 1 PlayStation, 2 Switch, 3 another kind (xbox_SdlPadKind) */
    LONG          rumble_sent;  /* SDL thread only: last speeds given SDL */
    LONG          light_sent;   /* SDL thread only: the light last given SDL (LIGHT_ON | rgb), 0 = SDL's own */
    unsigned char trig_sent[11];  /* SDL thread only: the right trigger's effect last given SDL (all 0 = none sent) */
    ULONGLONG     rumble_at;    /* SDL thread only: when */
    /* Gyro (SDL thread only): the library's object (calibration, gravity),
     * the last accelerometer sample (g), the last gyro sample's sensor time
     * (ns), the sensor's rate, soft smoothing's average (deg/s), a hand
     * calibration's end (tick) and the automatic calibration as set. */
    GyroMotion   *motion;
    float         accel[3];
    Uint64        gyro_ts;
    float         gyro_hz;
    float         smooth[2];
    ULONGLONG     cal_until;
    int           cal_auto;
    unsigned      samples;      /* for RECOMP_GYRO_LOG */
    /* Gyro, under g_lock: has one; degrees turned since the last take (yaw
     * right positive, pitch front-up positive) and when that was; the last
     * speed (deg/s, same signs) and state flags, for a host's meter. */
    BOOL          gyro;
    double        turn[2];
    ULONGLONG     taken_at;
    float         speed[2];
    int           gyro_flags;
} SdlPad;

static SdlPad  g_pads[SDL_PADS_MAX];
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile LONG g_mask;    /* bit n: pad n connected */

/* Gyro requests from other threads: bit n = calibrate pad n by hand; the
 * automatic calibration on (1, default) or off. */
static volatile LONG g_cal_req;
static volatile LONG g_gyro_auto = 1;
#define GYRO_CAL_MS   2000      /* a hand calibration: the pad lies still */
#define GYRO_STALE_MS 250       /* turns older than this are thrown away */
#define RAD2DEG       57.29577951f

/* The speeds the title wants on pad n, low << 16 | high. XInput's motors
 * run until told otherwise, SDL's only for a given time: the SDL thread
 * hands SDL each change, and repeats a running one before it runs out. If
 * the process dies without stopping them, they stop by themselves. */
static volatile LONG g_rumble[SDL_PADS_MAX];
#define RUMBLE_MS   2000
#define RUMBLE_KEEP 1000

/* The light bar the title wants on pad n (a DualSense's or a DualShock 4's): LIGHT_ON | 0xRRGGBB, or 0 for the pad's
 * own player colour. SDL keeps no colour of its own once one is set (its PS4 / PS5 drivers stop applying the player
 * colour), so "off" sends SDL's player colour back (light_player), and so does the way out (xbox_SdlPadsStopRumble):
 * nothing resets a pad's light when the game closes. Sent by the SDL thread on a change only (each is a report). */
static volatile LONG g_light[SDL_PADS_MAX];
#define LIGHT_ON 0x01000000

/* A DualSense's adaptive right trigger (the title's to-do 500): the 11 effect bytes the title wants on pad n (Sony's
 * modes: 0x05 off, 0x21 feedback, 0x25 weapon, 0x26 vibration), handed over under g_lock and sent by SDL's thread on
 * a change only, through SDL_SendGamepadEffect as the effects report (enable bit 0x04 = the right trigger, bytes
 * 10-20 its effect; the left trigger left alone). Only to PS5 pads; the way out sends "off" (nothing resets it). */
static unsigned char g_trig[SDL_PADS_MAX][11];

static void trig_send(int n)
{
    unsigned char want[11], e[32];
    AcquireSRWLockShared(&g_lock);
    memcpy(want, g_trig[n], sizeof want);
    ReleaseSRWLockShared(&g_lock);
    if (!memcmp(want, g_pads[n].trig_sent, sizeof want))
        return;
    memcpy(g_pads[n].trig_sent, want, sizeof want);
    if (SDL_GetGamepadType(g_pads[n].pad) != SDL_GAMEPAD_TYPE_PS5)
        return;
    memset(e, 0, sizeof e);
    e[0] = 0x04;                        /* the right trigger's effect */
    memcpy(e + 10, want[0] ? want : (const unsigned char *)"\x05", want[0] ? 11 : 1);
    SDL_SendGamepadEffect(g_pads[n].pad, e, (int)sizeof e);
}

static void light_send(int n)
{
    static const unsigned char player[4][3] = {     /* SDL_hidapi_ps5.c's player colours (dim, as SDL sends them) */
        { 0x00, 0x00, 0x40 }, { 0x40, 0x00, 0x00 }, { 0x00, 0x40, 0x00 }, { 0x20, 0x00, 0x20 },
    };
    const LONG want = InterlockedCompareExchange(&g_light[n], 0, 0);
    SDL_PropertiesID props;
    if (want == g_pads[n].light_sent)
        return;
    props = SDL_GetGamepadProperties(g_pads[n].pad);
    if (!props || !SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false)) {
        g_pads[n].light_sent = want;    /* no light bar: nothing to do */
        return;
    }
    if (want & LIGHT_ON)
        SDL_SetGamepadLED(g_pads[n].pad, (Uint8)(want >> 16), (Uint8)(want >> 8), (Uint8)want);
    else {
        int p = SDL_GetGamepadPlayerIndex(g_pads[n].pad);
        p = p < 0 ? 0 : p & 3;
        SDL_SetGamepadLED(g_pads[n].pad, player[p][0], player[p][1], player[p][2]);
    }
    g_pads[n].light_sent = want;
}

/* Only PlayStation and Nintendo Switch pads (a Switch Pro Controller, or a
 * pair of Joy-Cons, which SDL joins into one by default): an Xbox pad is
 * XInput's already, and SDL's own XInput, Raw Input, WGI and DirectInput
 * back ends are off (sdl_thread), so the same pad never shows up twice.
 * Buttons go by position (read_pad), so a Switch pad's bottom button (its
 * "B") is the Xbox A, as the hands expect. */
#if defined(_WIN32)
static BOOL wanted(SDL_JoystickID id)
{
    SDL_GamepadType t = SDL_GetGamepadTypeForID(id);
    return t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5
        || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO
        || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
}
#else
/* Every pad SDL knows as a gamepad. The PlayStation and Switch ones go to
 * pads 4-7, the rest (Xbox-style, Steam's virtual pad, the Deck) to 0-3, so a
 * saved slot choice ("1"-"4", "ps1"-"ps4") means what it does on Windows. */
static BOOL wanted(SDL_JoystickID id)
{
    (void)id;
    return TRUE;
}

static int first_pad_of(SDL_JoystickID id)
{
    SDL_GamepadType t = SDL_GetGamepadTypeForID(id);
    return t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4
        || t == SDL_GAMEPAD_TYPE_PS5
        || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO
        || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ? 4 : 0;
}
#endif

static void pad_added(SDL_JoystickID id)
{
    SDL_Gamepad *gp;
    int n;

    if (!wanted(id))
        return;
    for (n = 0; n < SDL_PADS_MAX; n++)
        if (g_pads[n].pad && g_pads[n].id == id)
            return;
#if defined(_WIN32)
    for (n = 0; n < SDL_PADS_MAX && g_pads[n].pad; n++)
        ;
    if (n == SDL_PADS_MAX)
        return;
#else
    {
        int lo = first_pad_of(id);
        for (n = lo; n < lo + 4 && g_pads[n].pad; n++)
            ;
        if (n == lo + 4) {
            fprintf(stderr, "[INPUT] SDL: \"%s\" left out: four %s pads in use\n",
                    SDL_GetGamepadNameForID(id),
                    lo ? "PlayStation / Switch" : "Xbox-style");
            return;
        }
    }
#endif
    gp = SDL_OpenGamepad(id);
    if (!gp) {
        fprintf(stderr, "[INPUT] SDL: could not open \"%s\": %s\n",
                SDL_GetGamepadNameForID(id), SDL_GetError());
        return;
    }
    /* The gyro needs the accelerometer too (gravity: player space and the
     * automatic calibration). Over Bluetooth a PlayStation pad sends them
     * only in "enhanced reports", which SDL turns on by default. */
    {
        GyroMotion *m = NULL;
        float hz = 0.0f;
        if (SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO)
            && SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL)
            && SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_GYRO, true)
            && SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_ACCEL, true))
            m = gyro_motion_new();
        if (m)
            hz = SDL_GetGamepadSensorDataRate(gp, SDL_SENSOR_GYRO);
        InterlockedAnd(&g_cal_req, ~(1L << n));
        g_pads[n].motion = m;
        g_pads[n].gyro_hz = hz;
        g_pads[n].gyro_ts = 0;
        g_pads[n].cal_until = 0;
        g_pads[n].cal_auto = 1;
        g_pads[n].samples = 0;
        memset(g_pads[n].accel, 0, sizeof(g_pads[n].accel));
        memset(g_pads[n].smooth, 0, sizeof(g_pads[n].smooth));
    }
    AcquireSRWLockExclusive(&g_lock);
    g_pads[n].pad = gp;
    g_pads[n].id = id;
    g_pads[n].connected = TRUE;
    g_pads[n].rumble_sent = 0;
    g_pads[n].light_sent = 0;
    memset(g_pads[n].trig_sent, 0, sizeof(g_pads[n].trig_sent));
    memset(&g_pads[n].state, 0, sizeof(g_pads[n].state));
    snprintf(g_pads[n].name, sizeof(g_pads[n].name), "%s",
             SDL_GetGamepadName(gp) ? SDL_GetGamepadName(gp) : "");
    {
        SDL_GamepadType t = SDL_GetGamepadType(gp);
        g_pads[n].kind = t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5 ? 1
            : t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR
              || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT
              || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT ? 2
            : t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE ? 0 : 3;
    }
    g_pads[n].gyro = g_pads[n].motion != NULL;
    g_pads[n].turn[0] = g_pads[n].turn[1] = 0.0;
    g_pads[n].speed[0] = g_pads[n].speed[1] = 0.0f;
    g_pads[n].gyro_flags = 0;
    ReleaseSRWLockExclusive(&g_lock);
    InterlockedOr(&g_mask, 1L << n);
    fprintf(stderr, "[INPUT] SDL: controller %d: \"%s\" (%s)\n",
            n + 1, g_pads[n].name,
            SDL_GetGamepadConnectionState(gp) == SDL_JOYSTICK_CONNECTION_WIRELESS
                ? "wireless" : "wired");
    if (g_pads[n].motion)
        fprintf(stderr, "[INPUT] SDL: controller %d gyro on (%.0f samples a "
                "second)\n", n + 1, g_pads[n].gyro_hz);
    else
        fprintf(stderr, "[INPUT] SDL: controller %d has no gyro\n", n + 1);
}

static void pad_removed(SDL_JoystickID id)
{
    int n;
    for (n = 0; n < SDL_PADS_MAX; n++)
        if (g_pads[n].pad && g_pads[n].id == id) {
            InterlockedAnd(&g_mask, ~(1L << n));
            AcquireSRWLockExclusive(&g_lock);
            g_pads[n].connected = FALSE;
            g_pads[n].gyro = FALSE;
            ReleaseSRWLockExclusive(&g_lock);
            SDL_CloseGamepad(g_pads[n].pad);
            g_pads[n].pad = NULL;
            gyro_motion_free(g_pads[n].motion);
            g_pads[n].motion = NULL;
            fprintf(stderr, "[INPUT] SDL: controller %d gone\n", n + 1);
        }
}

/* SDL's -32768..32767 with down positive, to XInput's up positive. */
static SHORT stick_y(Sint16 v)
{
    return v == -32768 ? 32767 : (SHORT)-v;
}

static BYTE trigger(Sint16 v)
{
    return v <= 0 ? 0 : (BYTE)((v * 255 + 16383) / 32767);
}

/* XInput's layout for an Xbox pad, by position: Cross is A, Circle B,
 * Square X, Triangle Y, L1/R1 the shoulders (the title's White/Black),
 * Share/Create is Back and Options Start. The touchpad click is Back too:
 * Share sits where it is hard to reach in a hurry. The PS button is left
 * alone (Windows and Steam use it). On a Switch pad the same positions: its
 * B (bottom) is A, A (right) B, Y (left) X, X (top) Y, L/R the shoulders,
 * ZL/ZR the triggers (all or nothing), - Back, + Start; Home and Capture
 * are left alone. */
static void read_pad(SDL_Gamepad *gp, XINPUT_GAMEPAD *g)
{
    static const struct { SDL_GamepadButton b; WORD bit; } map[] = {
        { SDL_GAMEPAD_BUTTON_DPAD_UP,        XINPUT_GAMEPAD_DPAD_UP },
        { SDL_GAMEPAD_BUTTON_DPAD_DOWN,      XINPUT_GAMEPAD_DPAD_DOWN },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT,      XINPUT_GAMEPAD_DPAD_LEFT },
        { SDL_GAMEPAD_BUTTON_DPAD_RIGHT,     XINPUT_GAMEPAD_DPAD_RIGHT },
        { SDL_GAMEPAD_BUTTON_START,          XINPUT_GAMEPAD_START },
        { SDL_GAMEPAD_BUTTON_BACK,           XINPUT_GAMEPAD_BACK },
        { SDL_GAMEPAD_BUTTON_TOUCHPAD,       XINPUT_GAMEPAD_BACK },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK,     XINPUT_GAMEPAD_LEFT_THUMB },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK,    XINPUT_GAMEPAD_RIGHT_THUMB },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,  XINPUT_GAMEPAD_LEFT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_SOUTH,          XINPUT_GAMEPAD_A },
        { SDL_GAMEPAD_BUTTON_EAST,           XINPUT_GAMEPAD_B },
        { SDL_GAMEPAD_BUTTON_WEST,           XINPUT_GAMEPAD_X },
        { SDL_GAMEPAD_BUTTON_NORTH,          XINPUT_GAMEPAD_Y },
    };
    size_t i;

    memset(g, 0, sizeof(*g));
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (SDL_GetGamepadButton(gp, map[i].b))
            g->wButtons |= map[i].bit;
    g->bLeftTrigger  = trigger(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    g->bRightTrigger = trigger(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
    g->sThumbLX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
    g->sThumbLY = stick_y(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));
    g->sThumbRX = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX);
    g->sThumbRY = stick_y(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY));
}

/* Soft smoothing (GyroWiki, "soft tiered smoothing"): turns slower than
 * RECOMP_GYRO_SMOOTH degrees a second (default 3; 0 = off) are averaged
 * over about 1/8 s, which takes the hand's shake out of a held aim; from
 * half of it up the share averaged fades out, so real turns keep no lag. */
static float gyro_smooth_dps(void)
{
    static float v = -1.0f;
    if (v < 0.0f) {
        const char *e = getenv("RECOMP_GYRO_SMOOTH");
        v = e && *e ? (float)atof(e) : 3.0f;
        if (v < 0.0f)
            v = 0.0f;
    }
    return v;
}

static int gyro_log(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RECOMP_GYRO_LOG");
        v = e && *e ? atoi(e) : 0;
    }
    return v;
}

static void soft_smooth(SdlPad *p, float v[2], float dt)
{
    float top = gyro_smooth_dps(), low = top * 0.5f, w, k;
    float mag = sqrtf(v[0] * v[0] + v[1] * v[1]);
    int i;
    if (top <= 0.0f)
        return;
    w = (mag - low) / (top - low);
    w = w < 0.0f ? 0.0f : w > 1.0f ? 1.0f : w;
    k = 1.0f - expf(-dt / 0.06f);
    for (i = 0; i < 2; i++) {
        p->smooth[i] += (v[i] * (1.0f - w) - p->smooth[i]) * k;
        v[i] = v[i] * w + p->smooth[i];
    }
}

/* One sensor sample (SDL thread). SDL sends the gyro (rad/s) and the
 * accelerometer (m/s^2) of a report as two events; each gyro sample goes to
 * the library with the latest accelerometer sample, over the time since
 * the previous gyro sample by the pad's own clock, so the turn adds up to
 * what the hand did whatever the frame rate. */
static void gyro_sample(const SDL_GamepadSensorEvent *e)
{
    SdlPad *p = NULL;
    float g[3], v[2], dt, pitch, yaw;
    int n, i;

    for (n = 0; n < SDL_PADS_MAX; n++)
        if (g_pads[n].pad && g_pads[n].id == e->which && g_pads[n].motion) {
            p = &g_pads[n];
            break;
        }
    if (!p)
        return;
    if (e->sensor == SDL_SENSOR_ACCEL) {
        for (i = 0; i < 3; i++)
            p->accel[i] = e->data[i] / SDL_STANDARD_GRAVITY;
        return;
    }
    if (e->sensor != SDL_SENSOR_GYRO)
        return;
    dt = p->gyro_ts && e->sensor_timestamp > p->gyro_ts
       ? (float)((double)(e->sensor_timestamp - p->gyro_ts) * 1e-9) : 0.0f;
    p->gyro_ts = e->sensor_timestamp;
    /* The first sample, a clock jump or a long gap (a Bluetooth hiccup):
     * one sample's time, never a big step. */
    if (dt <= 0.0f || dt > 0.05f)
        dt = p->gyro_hz > 0.0f ? 1.0f / p->gyro_hz : 0.004f;
    for (i = 0; i < 3; i++)
        g[i] = e->data[i] * RAD2DEG;
    gyro_motion_add(p->motion, g, p->accel, dt);
    gyro_motion_player(p->motion, &pitch, &yaw);
    v[0] = -yaw;                /* the library's yaw is left positive */
    v[1] = pitch;
    if (p->cal_until)
        v[0] = v[1] = 0.0f;     /* calibrating: the pad should not turn */
    soft_smooth(p, v, dt);
    p->samples++;
    AcquireSRWLockExclusive(&g_lock);
    p->turn[0] += v[0] * dt;
    p->turn[1] += v[1] * dt;
    p->speed[0] = v[0];
    p->speed[1] = v[1];
    ReleaseSRWLockExclusive(&g_lock);
}

/* Once a poll (SDL thread): hand calibrations asked for and ended, the
 * automatic calibration switched, the state for a meter, the log. */
static void gyro_tick(int n)
{
    SdlPad *p = &g_pads[n];
    ULONGLONG now = GetTickCount64();
    float off[3], conf;
    int steady, flags, want;
    static ULONGLONG logged[SDL_PADS_MAX];

    if (!p->motion)
        return;
    if (InterlockedAnd(&g_cal_req, ~(1L << n)) & (1L << n)) {
        gyro_motion_calibrate(p->motion, 1);
        p->cal_until = now + GYRO_CAL_MS;
        fprintf(stderr, "[GYRO] controller %d: calibrating (lay it still)\n",
                n + 1);
    } else if (p->cal_until && now >= p->cal_until) {
        gyro_motion_calibrate(p->motion, 0);
        p->cal_until = 0;
        gyro_motion_state(p->motion, off, &conf, &steady);
        fprintf(stderr, "[GYRO] controller %d: calibrated, bias %.2f %.2f "
                "%.2f deg/s\n", n + 1, off[0], off[1], off[2]);
    }
    want = InterlockedCompareExchange(&g_gyro_auto, 0, 0) != 0;
    if (want != p->cal_auto) {
        gyro_motion_auto(p->motion, want);
        p->cal_auto = want;
    }
    gyro_motion_state(p->motion, off, &conf, &steady);
    flags = (p->cal_until ? 1 : 0) | (steady ? 2 : 0);
    AcquireSRWLockExclusive(&g_lock);
    p->gyro_flags = flags;
    ReleaseSRWLockExclusive(&g_lock);
    if (gyro_log() && now - logged[n] >= 2000) {
        fprintf(stderr, "[GYRO] controller %d: %u samples in %.1f s, speed "
                "yaw %.1f pitch %.1f deg/s, bias %.2f %.2f %.2f, confidence "
                "%.2f%s%s\n", n + 1, p->samples,
                logged[n] ? (double)(now - logged[n]) / 1000.0 : 0.0,
                p->speed[0], p->speed[1], off[0], off[1], off[2], conf,
                steady ? ", still" : "", p->cal_until ? ", calibrating" : "");
        logged[n] = now;
        p->samples = 0;
    }
}

#if defined(_WIN32)
static DWORD WINAPI sdl_thread(LPVOID arg)
{
    HANDLE timer;
    LARGE_INTEGER due;
    (void)arg;

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    /* Read while the window is in the background, as XInput is. */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* HIDAPI only: the other back ends would bring Xbox pads (XInput's
     * already) or a second copy of a PlayStation pad. */
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_GAMEINPUT, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[INPUT] SDL: no PlayStation / Switch controllers "
                "(%s)\n", SDL_GetError());
        return 0;
    }
    fprintf(stderr, "[INPUT] SDL %d.%d.%d: PlayStation / Switch controllers "
            "on\n",
            SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MICRO(SDL_GetVersion()));

    /* Every 2 ms: a DualShock 4 reports every 4 ms on USB (faster on
     * Bluetooth). A high-resolution timer, so the wait does not depend on
     * the process's timer resolution (Sleep(2) can be 15.6 ms). */
    timer = CreateWaitableTimerExW(NULL, NULL,
                                   CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   TIMER_ALL_ACCESS);
    if (!timer)
        timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    due.QuadPart = -20000;          /* 100 ns units */

    for (;;) {
        SDL_Event e;
        int n;

        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED)
                pad_added(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_REMOVED)
                pad_removed(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE)
                gyro_sample(&e.gsensor);
        }
        for (n = 0; n < SDL_PADS_MAX; n++) {
            XINPUT_GAMEPAD g;
            LONG want;
            if (!g_pads[n].pad)
                continue;
            gyro_tick(n);
            want = InterlockedCompareExchange(&g_rumble[n], 0, 0);
            if (want != g_pads[n].rumble_sent
                || (want && GetTickCount64() - g_pads[n].rumble_at >= RUMBLE_KEEP)) {
                SDL_RumbleGamepad(g_pads[n].pad, (Uint16)((ULONG)want >> 16),
                                  (Uint16)(want & 0xFFFF), want ? RUMBLE_MS : 0);
                g_pads[n].rumble_sent = want;
                g_pads[n].rumble_at = GetTickCount64();
            }
            light_send(n);
            trig_send(n);
            read_pad(g_pads[n].pad, &g);
            if (memcmp(&g, &g_pads[n].state.Gamepad, sizeof(g))) {
                AcquireSRWLockExclusive(&g_lock);
                g_pads[n].state.Gamepad = g;
                g_pads[n].state.dwPacketNumber++;
                ReleaseSRWLockExclusive(&g_lock);
            }
        }
        if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
            WaitForSingleObject(timer, INFINITE);
        else
            Sleep(2);
    }
}
#else /* POSIX */

/* Outside Windows SDL has one event loop, and it is the game window's:
 * SDL's main thread is the one that started its video (fb_present_sdl3.c),
 * and only that thread may pump events (SDL_PumpEvents). Polling events
 * here would also take the window's keys and mouse. So this thread pumps
 * nothing: SDL's automatic joystick update is off (the window's pump leaves
 * the pads alone), the pads are updated here (SDL_UpdateGamepads, which
 * also finds pads plugged in or pulled out), and the controller events that
 * makes (types 0x600-0x6FF: joystick and gamepad) are caught by an event
 * filter as SDL makes them, on this thread: pads coming and going and the
 * gyro's samples are kept for the loop below, the rest are dropped, so they
 * never reach the window's queue (the state is read, not taken from
 * events: SDL_GetGamepadButton reads the joystick itself). SDL's signal
 * handlers are left on: Ctrl+C or a kill ends the game through the window's
 * quit event. The one event filter SDL has is this one. */
#define PAD_EVQ 1024
static SRWLOCK   g_evq_lock = SRWLOCK_INIT;
static SDL_Event g_evq[PAD_EVQ];
static int       g_evq_n;
static unsigned  g_evq_lost;

static bool SDLCALL pad_event_filter(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type < SDL_EVENT_JOYSTICK_AXIS_MOTION || e->type >= SDL_EVENT_FINGER_DOWN)
        return true;
    if (e->type == SDL_EVENT_GAMEPAD_ADDED || e->type == SDL_EVENT_GAMEPAD_REMOVED
        || e->type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) {
        AcquireSRWLockExclusive(&g_evq_lock);
        if (g_evq_n < PAD_EVQ)
            g_evq[g_evq_n++] = *e;
        else
            g_evq_lost++;
        ReleaseSRWLockExclusive(&g_evq_lock);
    }
    return false;
}

/* Once a poll: each pad's gyro state, rumble and snapshot (the loop body of
 * Windows' sdl_thread above, which stays as it is). */
static void pads_tick(void)
{
    int n;

    for (n = 0; n < SDL_PADS_MAX; n++) {
        XINPUT_GAMEPAD g;
        LONG want;
        if (!g_pads[n].pad)
            continue;
        gyro_tick(n);
        want = InterlockedCompareExchange(&g_rumble[n], 0, 0);
        if (want != g_pads[n].rumble_sent
            || (want && GetTickCount64() - g_pads[n].rumble_at >= RUMBLE_KEEP)) {
            SDL_RumbleGamepad(g_pads[n].pad, (Uint16)((ULONG)want >> 16),
                              (Uint16)(want & 0xFFFF), want ? RUMBLE_MS : 0);
            g_pads[n].rumble_sent = want;
            g_pads[n].rumble_at = GetTickCount64();
        }
        light_send(n);
        trig_send(n);
        read_pad(g_pads[n].pad, &g);
        if (memcmp(&g, &g_pads[n].state.Gamepad, sizeof(g))) {
            AcquireSRWLockExclusive(&g_lock);
            g_pads[n].state.Gamepad = g;
            g_pads[n].state.dwPacketNumber++;
            ReleaseSRWLockExclusive(&g_lock);
        }
    }
}

static DWORD WINAPI sdl_thread(LPVOID arg)
{
    static SDL_Event got[PAD_EVQ];
    SDL_JoystickID *ids;
    int i, count;
    bool ok;
    (void)arg;

    /* Read while the window is in the background (the host pad layer
     * decides whether the game hears them). */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
    /* The window and the sound output start their SDL parts on their own
     * threads too: one at a time (win32_compat.h). */
    xbox_SdlInitLock();
    ok = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    xbox_SdlInitUnlock();
    if (!ok) {
        fprintf(stderr, "[INPUT] SDL: no controllers (%s)\n", SDL_GetError());
        return 0;
    }
    SDL_SetEventFilter(pad_event_filter, NULL);
    fprintf(stderr, "[INPUT] SDL %d.%d.%d: controllers on (updated on their own "
            "thread, outside the window's event loop)\n",
            SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MICRO(SDL_GetVersion()));
    /* The pads plugged in at the start: their "added" events may have gone
     * by before the filter was in (to the window, which drops them). */
    ids = SDL_GetGamepads(&count);
    for (i = 0; ids && i < count; i++)
        pad_added(ids[i]);
    SDL_free(ids);

    for (;;) {
        int k, n;
        unsigned lost;

        SDL_UpdateGamepads();
        /* Copied out first: handling an event calls SDL, which may make
         * events, whose filter takes this lock. */
        AcquireSRWLockExclusive(&g_evq_lock);
        n = g_evq_n;
        memcpy(got, g_evq, (size_t)n * sizeof(got[0]));
        g_evq_n = 0;
        lost = g_evq_lost;
        g_evq_lost = 0;
        ReleaseSRWLockExclusive(&g_evq_lock);
        for (k = 0; k < n; k++) {
            if (got[k].type == SDL_EVENT_GAMEPAD_ADDED)
                pad_added(got[k].gdevice.which);
            else if (got[k].type == SDL_EVENT_GAMEPAD_REMOVED)
                pad_removed(got[k].gdevice.which);
            else if (got[k].type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE)
                gyro_sample(&got[k].gsensor);
        }
        if (lost)
            fprintf(stderr, "[INPUT] SDL: %u controller events lost (queue full)\n",
                    lost);
        pads_tick();
        /* Every 2 ms, as on Windows (a DualShock 4 reports every 4 ms on
         * USB, faster on Bluetooth). */
        SDL_DelayNS(2000000);
    }
}
#endif

void xbox_SdlPadsInit(void)
{
    static LONG started;
    HANDLE t;
    if (InterlockedExchange(&started, 1))
        return;
    t = CreateThread(NULL, 0, sdl_thread, NULL, 0, NULL);
    if (t)
        CloseHandle(t);
}

unsigned xbox_SdlPadsConnected(void)
{
    return (unsigned)g_mask;
}

DWORD xbox_SdlPadGetState(int n, XINPUT_STATE *st)
{
    DWORD rc = ERROR_DEVICE_NOT_CONNECTED;
    if (n < 0 || n >= SDL_PADS_MAX)
        return rc;
    AcquireSRWLockShared(&g_lock);
    if (g_pads[n].connected) {
        *st = g_pads[n].state;
        rc = ERROR_SUCCESS;
    }
    ReleaseSRWLockShared(&g_lock);
    return rc;
}

int xbox_SdlPadName(int n, char *out, int size)
{
    if (size <= 0)
        return 0;
    out[0] = '\0';
    if (n < 0 || n >= SDL_PADS_MAX)
        return 0;
    AcquireSRWLockShared(&g_lock);
    if (g_pads[n].connected)
        snprintf(out, (size_t)size, "%s", g_pads[n].name);
    ReleaseSRWLockShared(&g_lock);
    return out[0] != '\0';
}

int xbox_SdlPadKind(int n)
{
    int k = 0;

    if (n < 0 || n >= SDL_PADS_MAX)
        return 0;
    AcquireSRWLockShared(&g_lock);
    if (g_pads[n].connected)
        k = g_pads[n].kind;
    ReleaseSRWLockShared(&g_lock);
    return k;
}

void xbox_SdlPadRumble(int n, WORD low, WORD high)
{
    if (n < 0 || n >= SDL_PADS_MAX)
        return;
    InterlockedExchange(&g_rumble[n], (LONG)(((ULONG)low << 16) | high));
}

void xbox_SdlPadLight(int n, int on, unsigned rgb)
{
    if (n < 0 || n >= SDL_PADS_MAX)
        return;
    InterlockedExchange(&g_light[n], on ? (LONG)(LIGHT_ON | (rgb & 0xFFFFFFu)) : 0);
}

void xbox_SdlPadTrigger(int n, const unsigned char effect[11])
{
    if (n < 0 || n >= SDL_PADS_MAX)
        return;
    AcquireSRWLockExclusive(&g_lock);
    if (effect)
        memcpy(g_trig[n], effect, 11);
    else
        memset(g_trig[n], 0, 11);
    if (effect && !g_trig[n][0])
        g_trig[n][0] = 0x05;            /* "off" is 0x05, never 0 (0 = nothing sent yet) */
    ReleaseSRWLockExclusive(&g_lock);
}

/* Called on the way out, from whichever thread ends the process; SDL's
 * gamepad calls take SDL's joystick lock, so this is safe beside its
 * thread. ExitProcess does not wait for that thread to get there. */
void xbox_SdlPadsStopRumble(void)
{
    int n;
    for (n = 0; n < SDL_PADS_MAX; n++) {
        InterlockedExchange(&g_rumble[n], 0);
        if (g_pads[n].pad && g_pads[n].rumble_sent)
            SDL_RumbleGamepad(g_pads[n].pad, 0, 0, 0);
        InterlockedExchange(&g_light[n], 0);    /* the pad's own player colour back (to-do 499) */
        if (g_pads[n].pad && g_pads[n].light_sent)
            light_send(n);
        if (g_pads[n].pad && g_pads[n].trig_sent[0] && g_pads[n].trig_sent[0] != 0x05) {   /* to-do 500 */
            static const unsigned char off[11] = { 0x05 };
            xbox_SdlPadTrigger(n, off);
            trig_send(n);
        }
    }
}

int xbox_SdlPadGyroTake(int n, float *yaw, float *pitch)
{
    int has = 0;
    *yaw = *pitch = 0.0f;
    if (n < 0 || n >= SDL_PADS_MAX)
        return 0;
    AcquireSRWLockExclusive(&g_lock);
    if (g_pads[n].connected && g_pads[n].gyro) {
        ULONGLONG now = GetTickCount64();
        has = 1;
        if (now - g_pads[n].taken_at <= GYRO_STALE_MS) {
            *yaw = (float)g_pads[n].turn[0];
            *pitch = (float)g_pads[n].turn[1];
        }
        g_pads[n].turn[0] = g_pads[n].turn[1] = 0.0;
        g_pads[n].taken_at = now;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return has;
}

int xbox_SdlPadGyroRate(int n, float *yaw, float *pitch)
{
    int flags = 0;
    *yaw = *pitch = 0.0f;
    if (n < 0 || n >= SDL_PADS_MAX)
        return 0;
    AcquireSRWLockShared(&g_lock);
    if (g_pads[n].connected && g_pads[n].gyro) {
        *yaw = g_pads[n].speed[0];
        *pitch = g_pads[n].speed[1];
        flags = XBOX_GYRO_HAS | (g_pads[n].gyro_flags & 1 ? XBOX_GYRO_CALIBRATING : 0)
              | (g_pads[n].gyro_flags & 2 ? XBOX_GYRO_STILL : 0);
    }
    ReleaseSRWLockShared(&g_lock);
    return flags;
}

void xbox_SdlPadGyroCalibrate(int n)
{
    if (n >= 0 && n < SDL_PADS_MAX)
        InterlockedOr(&g_cal_req, 1L << n);
}

void xbox_SdlPadGyroAuto(int on)
{
    InterlockedExchange(&g_gyro_auto, on ? 1 : 0);
}

#else /* !XBOX_INPUT_SDL3 */

void xbox_SdlPadsInit(void) {}
unsigned xbox_SdlPadsConnected(void) { return 0; }
DWORD xbox_SdlPadGetState(int n, XINPUT_STATE *st)
{
    (void)n; (void)st;
    return ERROR_DEVICE_NOT_CONNECTED;
}
int xbox_SdlPadName(int n, char *out, int size)
{
    (void)n;
    if (size > 0)
        out[0] = '\0';
    return 0;
}
int xbox_SdlPadKind(int n) { (void)n; return 0; }
void xbox_SdlPadRumble(int n, WORD low, WORD high)
{
    (void)n; (void)low; (void)high;
}
void xbox_SdlPadLight(int n, int on, unsigned rgb)
{
    (void)n; (void)on; (void)rgb;
}
void xbox_SdlPadTrigger(int n, const unsigned char effect[11])
{
    (void)n; (void)effect;
}
void xbox_SdlPadsStopRumble(void) {}
int xbox_SdlPadGyroTake(int n, float *yaw, float *pitch)
{
    (void)n;
    *yaw = *pitch = 0.0f;
    return 0;
}
int xbox_SdlPadGyroRate(int n, float *yaw, float *pitch)
{
    (void)n;
    *yaw = *pitch = 0.0f;
    return 0;
}
void xbox_SdlPadGyroCalibrate(int n) { (void)n; }
void xbox_SdlPadGyroAuto(int on) { (void)on; }

#endif
