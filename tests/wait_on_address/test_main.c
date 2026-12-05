/* WaitOnAddress / WakeByAddress* on Linux: a woken waiter returns long before
 * its timeout, an unwoken one times out, a changed value returns at once. */
#define _GNU_SOURCE
#include "win32_compat.h"

#include <stdio.h>
#include <stdint.h>
#include <time.h>

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static volatile LONG g_word;

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static DWORD WINAPI waker(LPVOID arg)
{
    (void)arg;
    Sleep(50);
    InterlockedIncrement(&g_word);
    WakeByAddressAll((PVOID)&g_word);
    return 0;
}

int main(void)
{
    LONG seen;
    double t0, dt;
    BOOL r;

    /* woken: ~50 ms, not the 2 s timeout */
    g_word = 7;
    seen = 7;
    HANDLE t = CreateThread(NULL, 0, waker, NULL, 0, NULL);
    t0 = now_ms();
    while (g_word == seen)
        WaitOnAddress((volatile VOID *)&g_word, &seen, sizeof seen, 2000);
    dt = now_ms() - t0;
    WaitForSingleObject(t, INFINITE);
    CHECK(dt >= 30 && dt < 500, "woken wait took %.1f ms", dt);

    /* timeout: ~30 ms, returns FALSE */
    seen = g_word;
    t0 = now_ms();
    r = WaitOnAddress((volatile VOID *)&g_word, &seen, sizeof seen, 30);
    dt = now_ms() - t0;
    CHECK(!r, "timed-out wait returned TRUE");
    CHECK(dt >= 25 && dt < 300, "timed-out wait took %.1f ms", dt);

    /* value already differs: at once */
    seen = g_word + 1;
    t0 = now_ms();
    WaitOnAddress((volatile VOID *)&g_word, &seen, sizeof seen, 1000);
    dt = now_ms() - t0;
    CHECK(dt < 20, "differing value waited %.1f ms", dt);

    printf("%s (%d failures)\n", s_fail ? "wait_on_address FAILED" : "wait_on_address ok", s_fail);
    return s_fail ? 1 : 0;
}
