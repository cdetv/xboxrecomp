/*
 * veh_posix: AddVectoredExceptionHandler & co. on Linux signals behave the way
 * the register-trap hooks expect from Windows VEH.
 */
#define _GNU_SOURCE
#include "win32_compat.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t *g_page;
static size_t g_pagesz;
/* Changed inside the handlers, i.e. "between" two ordinary statements as far as
 * the compiler can tell: volatile, or -O2 folds the checks (gcc does). */
static volatile int g_av, g_steps, g_order[4], g_norder, g_div;
static volatile ULONG_PTR g_info0, g_info1;

static void protect(int prot) { mprotect(g_page, g_pagesz, prot); }

/* 1, 2: access violation, read / write flag and address; unprotect and retry. */
static LONG h_unprotect(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    g_av++;
    g_info0 = ep->ExceptionRecord->ExceptionInformation[0];
    g_info1 = ep->ExceptionRecord->ExceptionInformation[1];
    protect(PROT_READ | PROT_WRITE);
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* 3: answer a load ourselves: set Rax, step over the 2-byte "mov eax,[rdi]". */
static LONG h_emulate(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if ((uint8_t *)ep->ExceptionRecord->ExceptionInformation[1] != g_page + 0x40) return EXCEPTION_CONTINUE_SEARCH;
    const uint8_t *ip = (const uint8_t *)ep->ContextRecord->Rip;
    if (ip[0] != 0x8B || ip[1] != 0x07) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Rax = 0x12345678u;
    ep->ContextRecord->Rip += 2;
    g_av++;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* 4: the AC'97 pattern: unprotect, single-step the access with TF, protect again. */
static LONG h_step(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION) {
        g_av++;
        protect(PROT_READ | PROT_WRITE);
        ep->ContextRecord->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP) {
        g_steps++;
        if (ep->ContextRecord->EFlags & 0x100) { s_fail++; printf("FAIL: TF still set in a single-step CONTEXT\n"); }
        protect(PROT_NONE);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* 5: order. */
static LONG h_a(PEXCEPTION_POINTERS ep) { (void)ep; if (g_norder < 4) g_order[g_norder++] = 'a'; return EXCEPTION_CONTINUE_SEARCH; }
static LONG h_b(PEXCEPTION_POINTERS ep) { (void)ep; if (g_norder < 4) g_order[g_norder++] = 'b'; return EXCEPTION_CONTINUE_SEARCH; }

/* 7: integer divide by zero: skip the 2-byte "idiv ecx", give a result. */
static LONG h_div(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_INT_DIVIDE_BY_ZERO) return EXCEPTION_CONTINUE_SEARCH;
    g_div++;
    ep->ContextRecord->Rax = 77;
    ep->ContextRecord->Rip += 2;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* 9: xbox_seh_try */
static int try_read(void *arg) { return ((volatile uint8_t *)arg)[0] + 1000; }
static int try_ok(void *arg) { (void)arg; return 42; }

static uint32_t load32(const void *p)
{
    uint32_t v;
    __asm__ volatile("movl (%%rdi), %%eax" : "=a"(v) : "D"(p) : "memory");  /* 8B 07 */
    return v;
}

static DWORD WINAPI thread_fn(LPVOID arg)
{
    (void)arg;
    g_page[0x80] = 0x5A;   /* faults on this thread; h_unprotect handles it */
    return 0;
}

int main(void)
{
    g_pagesz = (size_t)sysconf(_SC_PAGESIZE);
    g_page = mmap(NULL, g_pagesz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(g_page != MAP_FAILED, "mmap");

    /* 1 read */
    PVOID h = AddVectoredExceptionHandler(0, h_unprotect);
    CHECK(h != NULL, "AddVectoredExceptionHandler returned NULL");
    volatile uint8_t r = ((volatile uint8_t *)g_page)[0x10];
    (void)r;
    CHECK(g_av == 1, "read fault: %d handler calls", g_av);
    CHECK(g_info0 == 0, "read fault: Information[0] = %lu, want 0", (unsigned long)g_info0);
    CHECK(g_info1 == (ULONG_PTR)(g_page + 0x10), "read fault: Information[1] = %p, want %p", (void *)g_info1, (void *)(g_page + 0x10));

    /* 2 write */
    protect(PROT_READ);
    ((volatile uint8_t *)g_page)[0x20] = 0xA5;
    CHECK(g_av == 2, "write fault: %d handler calls", g_av);
    CHECK(g_info0 == 1, "write fault: Information[0] = %lu, want 1", (unsigned long)g_info0);
    CHECK(g_page[0x20] == 0xA5, "write fault: value not stored");
    RemoveVectoredExceptionHandler(h);

    /* 3 emulated load through the CONTEXT */
    protect(PROT_NONE);
    g_av = 0;
    h = AddVectoredExceptionHandler(1, h_emulate);
    uint32_t v = load32(g_page + 0x40);
    CHECK(g_av == 1 && v == 0x12345678u, "emulated load: calls %d, value 0x%08X", g_av, v);
    RemoveVectoredExceptionHandler(h);

    /* 4 single-step with TF (twice) */
    g_av = 0;
    h = AddVectoredExceptionHandler(1, h_step);
    ((volatile uint8_t *)g_page)[0x30] = 1;
    ((volatile uint8_t *)g_page)[0x31] = 2;
    CHECK(g_av == 2 && g_steps == 2, "single-step: %d faults, %d steps (want 2, 2)", g_av, g_steps);
    protect(PROT_READ);
    CHECK(g_page[0x30] == 1 && g_page[0x31] == 2, "single-step: values %d %d", g_page[0x30], g_page[0x31]);
    RemoveVectoredExceptionHandler(h);

    /* 5 order: b registered first-in-line goes before a; then a removed handler is not called */
    PVOID ha = AddVectoredExceptionHandler(0, h_a);
    PVOID hb = AddVectoredExceptionHandler(1, h_b);
    h = AddVectoredExceptionHandler(0, h_unprotect);
    protect(PROT_NONE);
    g_norder = 0;
    r = ((volatile uint8_t *)g_page)[0];
    CHECK(g_norder == 2 && g_order[0] == 'b' && g_order[1] == 'a', "order: %d calls, %c %c", g_norder,
          g_norder > 0 ? g_order[0] : '-', g_norder > 1 ? g_order[1] : '-');
    RemoveVectoredExceptionHandler(hb);
    protect(PROT_NONE);
    g_norder = 0;
    r = ((volatile uint8_t *)g_page)[0];
    CHECK(g_norder == 1 && g_order[0] == 'a', "after remove: %d calls", g_norder);
    RemoveVectoredExceptionHandler(ha);

    /* 6 a fault on a CreateThread thread */
    protect(PROT_NONE);
    g_av = 0;
    HANDLE t = CreateThread(NULL, 0, thread_fn, NULL, 0, NULL);
    CHECK(t != NULL, "CreateThread");
    WaitForSingleObject(t, INFINITE);
    CHECK(g_av == 1 && g_page[0x80] == 0x5A, "thread fault: %d calls", g_av);
    RemoveVectoredExceptionHandler(h);

    /* 7 integer divide by zero */
    h = AddVectoredExceptionHandler(0, h_div);
    uint32_t q;
    __asm__ volatile("xorl %%edx, %%edx\n\tidivl %%ecx" : "=a"(q) : "a"(10), "c"(0) : "rdx");  /* F7 F9 */
    CHECK(g_div == 1 && q == 77, "divide: %d calls, result %u", g_div, q);
    RemoveVectoredExceptionHandler(h);

    /* 8 the unhandled filter runs after (no) vectored handlers */
    protect(PROT_NONE);
    g_av = 0;
    SetUnhandledExceptionFilter(h_unprotect);
    r = ((volatile uint8_t *)g_page)[1];
    CHECK(g_av == 1, "unhandled filter: %d calls", g_av);
    SetUnhandledExceptionFilter(NULL);

    /* 9 __try emulation: a fault nobody handles is caught; one a vectored
     * handler takes never reaches it (Windows order); several in a row work */
    {
        int res = 0, i, caught = 0;
        protect(PROT_NONE);
        for (i = 0; i < 6; i++)
            caught += xbox_seh_try(try_read, g_page, &res);
        CHECK(caught == 6, "seh_try: %d of 6 faults caught", caught);
        CHECK(xbox_seh_try(try_ok, NULL, &res) == 0 && res == 42, "seh_try: plain call gave %d", res);
        g_av = 0;
        h = AddVectoredExceptionHandler(0, h_unprotect);
        CHECK(xbox_seh_try(try_read, g_page, &res) == 0 && g_av == 1, "seh_try behind a handler: av %d", g_av);
        RemoveVectoredExceptionHandler(h);
    }

    printf("%s (%d failures)\n", s_fail ? "veh_posix FAILED" : "veh_posix ok", s_fail);
    return s_fail ? 1 : 0;
}
