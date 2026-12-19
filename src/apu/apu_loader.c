/*
 * apu.h for the .exe: every call goes to xemu_apu.dll (Windows) or
 * libxemu_apu.so (POSIX), loaded from the program's own folder on first use
 * (apu_host.h says why it's a library of its own). Without it, or with one
 * for another version, the game runs silent: init fails and the rest does
 * nothing.
 *
 * POSIX: the program's folder, then its lib/ folder (a package's layout).
 * The library calls the Win32 layer (platform/win32_compat.c) of the program
 * itself, which exports those functions (CMakeLists.txt, xemu_apu.dynlist),
 * as xemu_apu.dll calls Windows' own: one handle table, one SDL start lock.
 *
 * The toolkit's own file (MIT).
 */
#include "apu_host.h"

#include <stdio.h>

#if defined(_WIN32)
#include <windows.h>
#include <wchar.h>

typedef int (*apu_connect_fn)(const ApuHost *host, ApuApi *api);

static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static ApuApi s_api;
static const ApuApi *s_apu;   /* NULL: no usable DLL */

static BOOL CALLBACK apu_load(PINIT_ONCE once, void *param, void **ctx)
{
    wchar_t path[1024];
    DWORD n = GetModuleFileNameW(NULL, path, 1024);
    wchar_t *slash = n && n < 1024 ? wcsrchr(path, L'\\') : NULL;
    HMODULE dll;
    apu_connect_fn connect;

    (void)once; (void)param; (void)ctx;
    if (!slash || (size_t)(slash + 1 - path) + 13 > 1024) {
        fprintf(stderr, "[APU] can't find the .exe's folder: no emulated audio\n");
        return TRUE;
    }
    wcscpy(slash + 1, L"xemu_apu.dll");
    /* The full path, so no other folder's xemu_apu.dll is picked up. */
    dll = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) {
        fprintf(stderr, "[APU] xemu_apu.dll not loaded from the .exe's folder"
                " (error %lu): no emulated audio\n", GetLastError());
        return TRUE;
    }
    connect = (apu_connect_fn)(void (*)(void))GetProcAddress(dll, "xemu_apu_connect");
    s_api.size = sizeof(ApuApi);
    if (!connect || !connect(apu_host_table(), &s_api)) {
        fprintf(stderr, "[APU] xemu_apu.dll is not for this .exe (host table"
                " version %d): no emulated audio\n", APU_HOST_VERSION);
        FreeLibrary(dll);
        return TRUE;
    }
    s_apu = &s_api;
    fprintf(stderr, "[APU] xemu_apu.dll loaded\n");
    return TRUE;
}

static const ApuApi *apu(void)
{
    InitOnceExecuteOnce(&s_once, apu_load, NULL, NULL);
    return s_apu;
}

#else /* POSIX: libxemu_apu.so, the same way */
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

typedef int (*apu_connect_fn)(const ApuHost *host, ApuApi *api);

static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static ApuApi s_api;
static const ApuApi *s_apu;   /* NULL: no usable library */

static void apu_load(void)
{
    static const char *const where[] = { "libxemu_apu.so", "lib/libxemu_apu.so" };
    char path[PATH_MAX], err[512] = "";
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    char *slash;
    size_t dir;
    void *so = NULL;
    const char *name = where[0];  /* the log names it as Windows does: no folder */
    apu_connect_fn connect;
    unsigned i;

    if (n <= 0 || (path[n] = '\0', (slash = strrchr(path, '/')) == NULL)) {
        fprintf(stderr, "[APU] can't find the program's folder: no emulated audio\n");
        return;
    }
    dir = (size_t)(slash + 1 - path);
    for (i = 0; !so && i < sizeof where / sizeof where[0]; i++) {
        if (dir + strlen(where[i]) + 1 > sizeof path)
            break;
        strcpy(path + dir, where[i]);
        name = where[i];
        /* The full path, so no other folder's copy is picked up; every
         * symbol now, so a missing one is this line, not a crash later. */
        so = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!so) {
            /* The first error, unless a later copy exists and fails: its
             * reason (a missing symbol, ...) says more than "no such file". */
            const char *e = dlerror();
            if (!e)
                e = "?";
            if (!err[0] || !strstr(e, "No such file"))
                snprintf(err, sizeof err, "%s", e);
        }
    }
    if (!so) {
        fprintf(stderr, "[APU] libxemu_apu.so not loaded from the program's folder"
                " (%s): no emulated audio\n", err);
        return;
    }
    connect = (apu_connect_fn)dlsym(so, "xemu_apu_connect");
    s_api.size = sizeof(ApuApi);
    if (!connect || !connect(apu_host_table(), &s_api)) {
        fprintf(stderr, "[APU] %s is not for this program (host table"
                " version %d): no emulated audio\n", name, APU_HOST_VERSION);
        dlclose(so);
        return;
    }
    s_apu = &s_api;
    fprintf(stderr, "[APU] %s loaded\n", name);
}

static const ApuApi *apu(void)
{
    pthread_once(&s_once, apu_load);
    return s_apu;
}

#endif

MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr)
{
    return apu() ? s_apu->init(ram_ptr) : NULL;
}

void mcpx_apu_shutdown(MCPXAPUState *d)
{
    if (apu()) s_apu->shutdown(d);
}

uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size)
{
    return apu() ? s_apu->mmio_read(d, addr, size) : 0;
}

void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size)
{
    if (apu()) s_apu->mmio_write(d, addr, val, size);
}

void mcpx_apu_play_test_tone(MCPXAPUState *d)
{
    if (apu()) s_apu->play_test_tone(d);
}

void xbox_ApuSetPaused(int on)
{
    if (apu()) s_apu->set_paused(on);
}

int apu_mixer_alloc_voice(void)
{
    return apu() ? s_apu->mixer_alloc_voice() : -1;
}

void apu_mixer_free_voice(int slot)
{
    if (apu()) s_apu->mixer_free_voice(slot);
}

APUMixerVoice *apu_mixer_get_voice(int slot)
{
    return apu() ? s_apu->mixer_get_voice(slot) : NULL;
}

int apu_mixer_set_position(int slot, uint32_t byte_offset)
{
    return apu() ? s_apu->mixer_set_position(slot, byte_offset) : 0;
}

void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping)
{
    if (apu()) {
        s_apu->mixer_get_state(slot, byte_offset, active, looping);
        return;
    }
    if (byte_offset) *byte_offset = 0;
    if (active) *active = 0;
    if (looping) *looping = 0;
}

void apu_mixer_play(int slot, int looping)
{
    if (apu()) s_apu->mixer_play(slot, looping);
}

void apu_mixer_stop(int slot)
{
    if (apu()) s_apu->mixer_stop(slot);
}

void xbox_ApuSetOutputGain(float gain)
{
    if (apu()) s_apu->set_output_gain(gain);
}

void xbox_ApuSetI3dl2Listener(const void *listener48)
{
    if (apu()) s_apu->set_i3dl2_listener(listener48);
}

void xbox_ApuSetAudioMode(int processing, int output)
{
    if (apu()) s_apu->set_audio_mode(processing, output);
}

void xbox_ApuSpeakerTestSound(const int16_t *pcm, int frames, int rate)
{
    if (apu()) s_apu->speaker_test_sound(pcm, frames, rate);
}

int xbox_ApuSpeakerTest(int speaker)
{
    return apu() ? s_apu->speaker_test(speaker) : -1;
}

int xbox_ApuOutputChannels(void)
{
    return apu() ? s_apu->output_channels() : 2;
}

void xbox_ApuSetRoomReverb(const void *listener48, float strength)
{
    if (apu()) s_apu->set_room_reverb(listener48, strength);
}

void xbox_ApuSetSubwoofer(float gain)
{
    if (apu()) s_apu->set_subwoofer(gain);
}
