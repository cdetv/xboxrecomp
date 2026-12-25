/**
 * Xbox Input Compatibility Layer - Type Definitions
 *
 * Defines the Xbox XPP (Xbox Peripheral Port) input types and
 * translates them to Windows XInput. The Xbox controller API
 * differs from XInput in structure layout and polling model.
 *
 * The game uses 9 XPP entry points with 12 total calls:
 * - Controller state polling
 * - Vibration/force feedback
 * - Device enumeration
 */

#ifndef BURNOUT3_XINPUT_XBOX_H
#define BURNOUT3_XINPUT_XBOX_H

#include <stdint.h>
#include "platform/xbox_winnt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 * Xbox input types
 * ================================================================ */

/* Xbox controller port count */
#define XBOX_MAX_CONTROLLERS 4
/* Host pads a port can be given: XInput user index 0-3, then PlayStation
 * pads 0-3 (through SDL3, when the build has it) as 4-7. */
#define XBOX_INPUT_HOST_PADS 8

/* Xbox gamepad button flags */
#define XBOX_GAMEPAD_DPAD_UP        0x0001
#define XBOX_GAMEPAD_DPAD_DOWN      0x0002
#define XBOX_GAMEPAD_DPAD_LEFT      0x0004
#define XBOX_GAMEPAD_DPAD_RIGHT     0x0008
#define XBOX_GAMEPAD_START          0x0010
#define XBOX_GAMEPAD_BACK           0x0020
#define XBOX_GAMEPAD_LEFT_THUMB     0x0040
#define XBOX_GAMEPAD_RIGHT_THUMB    0x0080

/* Xbox analog button thresholds */
#define XBOX_ANALOG_BUTTON_THRESHOLD 30

typedef struct XBOX_GAMEPAD {
    WORD  wButtons;             /* Digital button bitmask */
    BYTE  bAnalogButtons[8];    /* A, B, X, Y, Black, White, LTrig, RTrig (0-255) */
    SHORT sThumbLX;             /* Left stick X (-32768 to 32767) */
    SHORT sThumbLY;             /* Left stick Y */
    SHORT sThumbRX;             /* Right stick X */
    SHORT sThumbRY;             /* Right stick Y */
} XBOX_GAMEPAD;

typedef struct XBOX_INPUT_STATE {
    DWORD dwPacketNumber;
    XBOX_GAMEPAD Gamepad;
} XBOX_INPUT_STATE;

typedef struct XBOX_VIBRATION {
    WORD wLeftMotorSpeed;       /* Low-frequency rumble (0-65535) */
    WORD wRightMotorSpeed;      /* High-frequency rumble (0-65535) */
} XBOX_VIBRATION;

typedef struct XBOX_INPUT_CAPABILITIES {
    BYTE Type;
    BYTE SubType;
    WORD Flags;
    XBOX_GAMEPAD Gamepad;
    XBOX_VIBRATION Vibration;
} XBOX_INPUT_CAPABILITIES;

/* Analog button indices */
#define XBOX_BUTTON_A           0
#define XBOX_BUTTON_B           1
#define XBOX_BUTTON_X           2
#define XBOX_BUTTON_Y           3
#define XBOX_BUTTON_BLACK       4
#define XBOX_BUTTON_WHITE       5
#define XBOX_BUTTON_LTRIGGER    6
#define XBOX_BUTTON_RTRIGGER    7

/* ================================================================
 * Public API
 * ================================================================ */

/**
 * Initialize the input system.
 * Maps Xbox controller ports to XInput slots.
 */
void xbox_InputInit(void);

/**
 * Get the state of a controller.
 * Port: 0-3 (Xbox controller ports)
 */
DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState);

/**
 * Take the pads from the title while a host menu is open: 1 = every port
 * reports nothing pressed; 0 = give them back, each once all its buttons
 * are released.
 */
void xbox_InputSetBlocked(int on);

/**
 * Set controller vibration: the host pad behind the port (an XInput pad or a
 * PlayStation pad) runs its motors at these speeds until the next call.
 * RECOMP_RUMBLE_LOG=1 prints each change.
 */
DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration);

/**
 * Stop every host pad's motors, from any thread: called on the way out, as
 * a pad left running keeps running after the process has gone.
 */
void xbox_InputStopRumble(void);

/**
 * Rumble strength of a controller port (0-3; -1 = all), percent of the
 * title's motor speeds (0 = off, 100 = as the title asks (default), up to
 * 200). From any thread; reaches a running rumble at the title's next call.
 */
void xbox_SetRumbleStrength(int port, int percent);

/**
 * Stick dead zone of a controller port (0-3; -1 = all): the title's own per
 * stick (fractions of full tilt it ignores, per axis) and the one wanted
 * instead (a fraction; < 0 = the title's own, nothing changed). Real pads
 * only; from any thread.
 */
void xbox_SetStickDeadZone(int port, float title_left, float title_right,
                           float wanted);

/**
 * Check if a controller is connected.
 */
BOOL xbox_InputIsConnected(DWORD dwPort);

/**
 * Get controller capabilities.
 */
DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps);

/* ---- which host device drives which Xbox port ------------------------------
 *
 * Until the first xbox_InputAssign, ports follow connection order (and
 * RECOMP_PAD_FOLLOW) and the keyboard is port 0's, as they always have. The
 * first call switches to fixed assignment: each port is driven by the host
 * pad it was given, the keyboard and mouse by the port they were given, and
 * nothing else. A pad is given to one port at a time; giving it to another
 * is the caller's to undo (both are settings the caller saves). */
#define XBOX_INPUT_NONE  (-1)   /* nothing: the port reports no device */
#define XBOX_INPUT_ANY   (-2)   /* the pad last used that no port was given */

/** source: a host pad 0-7 (XBOX_INPUT_HOST_PADS), XBOX_INPUT_ANY or
 *  XBOX_INPUT_NONE. */
void xbox_InputAssign(DWORD dwPort, int source);
int  xbox_InputAssigned(DWORD dwPort);
/** The port the keyboard and mouse drive, or -1 for none. */
void xbox_InputSetKeyboardPort(int port);
int  xbox_InputKeyboardPort(void);
/** 1 once xbox_InputAssign has been called. */
int  xbox_InputAssignActive(void);
/** Ports something drives, bit n = port n: the USB model plugs a pad into
 *  each of them and pulls the rest. */
unsigned xbox_InputPortsInUse(void);
/** Host pad 0-7 connected (as of the last scan, under a second old), and
 *  the host pad driving a port now (-1: none). */
BOOL xbox_InputHostPadConnected(DWORD slot);
int  xbox_InputHostPadOfPort(DWORD dwPort);
/** A connected host pad's name as Windows' game controller list shows it
 *  (UTF-8), for a host menu: 1 if found, else 0 and out = "". Looked up
 *  again whenever the set of connected pads changes. */
int  xbox_InputHostPadName(DWORD slot, char *out, int size);
/** A connected host pad's kind, by what its buttons are called: 0 Xbox-style
 *  (XInput's pads, SDL's Xbox ones, none), 1 PlayStation, 2 Nintendo Switch, 3 a
 *  pad SDL knows as none of these (a title's generic button names). */
int  xbox_InputHostPadKind(DWORD slot);
/* ---- gyro (motion sensors) ------------------------------------------------
 *
 * The pad driving a port, if it has a gyro (PlayStation pads read through
 * SDL3): calibrated (by hand, and automatically while held still) and in
 * "player space" (turning about the vertical however the pad is held,
 * GamepadMotionHelpers), in degrees of the hand's turn. Yaw = turning
 * right positive, pitch = tilting the front up positive. */
#ifndef XBOX_GYRO_HAS
#define XBOX_GYRO_HAS         1
#define XBOX_GYRO_CALIBRATING 2   /* a hand calibration is running */
#define XBOX_GYRO_STILL       4   /* the automatic calibration sees it still */
#endif
/** Degrees the pad turned since the last call: 1 if it has a gyro, else 0
 *  and zeros. Call once a frame whether used or not: a turn left for more
 *  than 1/4 s is thrown away, never applied late. */
int  xbox_InputGyroTake(DWORD dwPort, float *yaw, float *pitch);
/* The light bar of the pad that plays dwPort (to-do 499; a DualSense / DualShock 4 through SDL): on with 0xRRGGBB, or
 * off = the pad's own player colour back. Any thread; sent by SDL's thread on a change. */
void xbox_InputSetLight(DWORD dwPort, int on, unsigned rgb);
/* The adaptive right trigger of the pad that plays dwPort (to-do 500; a DualSense): Sony's 11 effect bytes, 0x05 =
 * off; sent by SDL's thread on a change. */
void xbox_InputSetTrigger(DWORD dwPort, const unsigned char effect[11]);
/** Its turn speed now (degrees a second) and XBOX_GYRO_* flags (0: none),
 *  for a host menu's meter. */
int  xbox_InputGyroRate(DWORD dwPort, float *yaw, float *pitch);
/** A hand calibration (~2 s; the pad lies still meanwhile). */
void xbox_InputGyroCalibrate(DWORD dwPort);
/** The automatic calibration on (1, the default) or off, every pad. */
void xbox_InputGyroSetAuto(int on);

/** 1: host pads drive the title while another window is in front; 0 (the
 *  default, RECOMP_PAD_BACKGROUND unset): they read at rest until the game
 *  window is in front again. Takes effect on the next read. */
void xbox_InputSetBackgroundPads(int on);
/* ---- hooks on a port's controller state -----------------------------------
 *
 * Both run on the reading (USB) thread for every report, on the controller's
 * own state, before the keyboard and mouse are merged in. The overlay is the
 * pad script's (src/usb/usb_gamepad.c): it adds scripted presses as a
 * controller would and returns 1 if it pressed anything, which stands in for
 * a controller when none is connected. The filter is a game's own controller
 * layout: it may change anything in the state (return value unused); with
 * no controller and nothing scripted it gets an empty state, whose changes
 * are thrown away, so what it keeps never goes stale. */
typedef int (*xbox_InputPadHook)(DWORD dwPort, XBOX_INPUT_STATE *pad);
void xbox_InputSetPadOverlay(xbox_InputPadHook fn);
void xbox_InputSetPadFilter(xbox_InputPadHook fn);
/* The final hook sees what the title will get: the controller after the
 * filter with the keyboard and mouse merged in (or the keyboard alone when
 * no controller is there), on the same reading thread, just before the
 * state is returned. A game's rule that must cover keys and pad alike (a
 * button kept up for a moment, a stick turned) belongs here, since the
 * filter runs before the keyboard's buttons and sticks are added. It may
 * change anything; not called when the read fails (no controller, no keys). */
void xbox_InputSetPadFinal(xbox_InputPadHook fn);

/** The lowest-numbered connected host pad, or -1. */
int  xbox_InputFirstHostPad(void);
/** A connected host pad's state in XInput's shape (a PlayStation pad laid
 *  out as an Xbox pad), for a host's own menus; never slow on an empty
 *  slot. */
struct _XINPUT_STATE;
DWORD xbox_InputHostPadRead(DWORD slot, struct _XINPUT_STATE *st);

#ifdef __cplusplus
}
#endif

#endif /* BURNOUT3_XINPUT_XBOX_H */
