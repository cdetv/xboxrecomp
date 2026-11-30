/*
 * veh_posix.c -- Win32 vectored exception handling on POSIX signals.
 *
 * The register-trap hooks (APU, OHCI, the AC'97 write page, the debug
 * watches) are written as Windows vectored handlers: they read the faulting
 * address from the EXCEPTION_RECORD, decode the instruction at CONTEXT.Rip,
 * change registers in the CONTEXT and return EXCEPTION_CONTINUE_EXECUTION,
 * or set the trap flag to single-step one instruction. Rather than give each
 * of them a second, POSIX-shaped entry point, this file implements that API
 * on Linux x86-64: one sigaction for SIGSEGV / SIGBUS / SIGILL / SIGFPE /
 * SIGTRAP builds the EXCEPTION_RECORD and a real CONTEXT (xbox_winnt.h) from
 * the signal's ucontext_t, runs the handlers in registration order, and on
 * EXCEPTION_CONTINUE_EXECUTION copies the CONTEXT back so sigreturn resumes
 * where the handler said.
 *
 * Windows semantics kept:
 *   - ExceptionInformation[0] of an access violation = 0 read, 1 write,
 *     8 execute (from the page-fault error code), [1] = the address.
 *   - FirstHandler != 0 puts a handler in front of the others.
 *   - Trap flag set in EFlags -> the next instruction raises
 *     EXCEPTION_SINGLE_STEP (SIGTRAP, TRAP_TRACE).
 *   - int3 -> EXCEPTION_BREAKPOINT with Rip at the int3 (as Windows x64 reports it).
 *   - SetUnhandledExceptionFilter runs after the vectored handlers.
 * Not kept: SEH frames, hardware breakpoints (Dr0-Dr7), and anything that
 * needs the exact Windows CONTEXT layout.
 *
 * Handlers run in signal context. Like Windows VEH handlers they do real work
 * (logging, device models); that is safe for the synchronous faults this is
 * for (the faulting thread is stopped at a known instruction), not for
 * asynchronous signals, which this file does not take.
 */
#if !defined(_WIN32)

#define _GNU_SOURCE
#include "win32_compat.h"

#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>

#if defined(__linux__) && defined(__x86_64__)
#include <ucontext.h>
#include <setjmp.h>

#define VEH_MAX_DEPTH 4      /* nested faults inside handlers before giving up */
#define VEH_ALTSTACK  (64 * 1024)

typedef struct veh_list {
    int count;
    PVECTORED_EXCEPTION_HANDLER h[];
} veh_list;

static veh_list *volatile s_list;          /* published copy, read in the signal path */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int s_installed;
static struct sigaction s_old[NSIG];       /* handlers that were there before ours */
static LPTOP_LEVEL_EXCEPTION_FILTER volatile s_unhandled;
static __thread int t_depth;
static __thread int t_altstack;
static __thread sigjmp_buf *t_try;        /* innermost xbox_seh_try on this thread */

static const int s_signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };

void xbox_veh_thread_init(void)
{
    if (t_altstack) return;
    size_t size = VEH_ALTSTACK;
    if ((size_t)SIGSTKSZ > size) size = (size_t)SIGSTKSZ;
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return;
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp = mem;
    ss.ss_size = size;
    if (sigaltstack(&ss, NULL) == 0) t_altstack = 1;
    else munmap(mem, size);
}

static DWORD code_for(int sig, const siginfo_t *si)
{
    switch (sig) {
    case SIGSEGV: return EXCEPTION_ACCESS_VIOLATION;
    case SIGBUS:  return si->si_code == BUS_ADRERR ? EXCEPTION_IN_PAGE_ERROR : EXCEPTION_ACCESS_VIOLATION;
    case SIGILL:  return EXCEPTION_ILLEGAL_INSTRUCTION;
    case SIGFPE:
        switch (si->si_code) {
        case FPE_INTDIV: return EXCEPTION_INT_DIVIDE_BY_ZERO;
        case FPE_INTOVF: return EXCEPTION_INT_OVERFLOW;
        case FPE_FLTDIV: return EXCEPTION_FLT_DIVIDE_BY_ZERO;
        case FPE_FLTOVF: return EXCEPTION_FLT_OVERFLOW;
        case FPE_FLTUND: return EXCEPTION_FLT_UNDERFLOW;
        case FPE_FLTRES: return EXCEPTION_FLT_INEXACT_RESULT;
        default:         return EXCEPTION_FLT_INVALID_OPERATION;
        }
    case SIGTRAP: return si->si_code == TRAP_TRACE ? EXCEPTION_SINGLE_STEP : EXCEPTION_BREAKPOINT;
    default:      return EXCEPTION_ACCESS_VIOLATION;
    }
}

static void ctx_from_uc(CONTEXT *c, const ucontext_t *uc)
{
    const greg_t *g = uc->uc_mcontext.gregs;
    memset(c, 0, sizeof *c);
    c->Rax = (uint64_t)g[REG_RAX]; c->Rcx = (uint64_t)g[REG_RCX];
    c->Rdx = (uint64_t)g[REG_RDX]; c->Rbx = (uint64_t)g[REG_RBX];
    c->Rsp = (uint64_t)g[REG_RSP]; c->Rbp = (uint64_t)g[REG_RBP];
    c->Rsi = (uint64_t)g[REG_RSI]; c->Rdi = (uint64_t)g[REG_RDI];
    c->R8  = (uint64_t)g[REG_R8];  c->R9  = (uint64_t)g[REG_R9];
    c->R10 = (uint64_t)g[REG_R10]; c->R11 = (uint64_t)g[REG_R11];
    c->R12 = (uint64_t)g[REG_R12]; c->R13 = (uint64_t)g[REG_R13];
    c->R14 = (uint64_t)g[REG_R14]; c->R15 = (uint64_t)g[REG_R15];
    c->Rip = (uint64_t)g[REG_RIP];
    c->EFlags = (uint32_t)g[REG_EFL];
    if (uc->uc_mcontext.fpregs) c->MxCsr = uc->uc_mcontext.fpregs->mxcsr;
}

static void ctx_to_uc(ucontext_t *uc, const CONTEXT *c)
{
    greg_t *g = uc->uc_mcontext.gregs;
    g[REG_RAX] = (greg_t)c->Rax; g[REG_RCX] = (greg_t)c->Rcx;
    g[REG_RDX] = (greg_t)c->Rdx; g[REG_RBX] = (greg_t)c->Rbx;
    g[REG_RSP] = (greg_t)c->Rsp; g[REG_RBP] = (greg_t)c->Rbp;
    g[REG_RSI] = (greg_t)c->Rsi; g[REG_RDI] = (greg_t)c->Rdi;
    g[REG_R8]  = (greg_t)c->R8;  g[REG_R9]  = (greg_t)c->R9;
    g[REG_R10] = (greg_t)c->R10; g[REG_R11] = (greg_t)c->R11;
    g[REG_R12] = (greg_t)c->R12; g[REG_R13] = (greg_t)c->R13;
    g[REG_R14] = (greg_t)c->R14; g[REG_R15] = (greg_t)c->R15;
    g[REG_RIP] = (greg_t)c->Rip;
    g[REG_EFL] = (greg_t)c->EFlags;
    if (uc->uc_mcontext.fpregs) uc->uc_mcontext.fpregs->mxcsr = c->MxCsr;
}

/* Nobody handled it: hand the signal to whoever had it before us, else let
 * the default action (core dump / termination) happen. */
static void pass_on(int sig, siginfo_t *si, void *ucv)
{
    const struct sigaction *o = &s_old[sig];
    if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) {
        o->sa_sigaction(sig, si, ucv);
        return;
    }
    if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN && o->sa_handler) {
        o->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    /* A fault re-raises when the instruction runs again; a trap (the
     * instruction already completed) must be raised. */
    if (sig == SIGTRAP || si->si_code <= 0) raise(sig);
}

static void veh_signal(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    if (t_depth >= VEH_MAX_DEPTH) { pass_on(sig, si, ucv); return; }

    EXCEPTION_RECORD rec;
    CONTEXT ctx;
    EXCEPTION_POINTERS ep;
    memset(&rec, 0, sizeof rec);
    ctx_from_uc(&ctx, uc);
    rec.ExceptionCode = code_for(sig, si);
    if (rec.ExceptionCode == EXCEPTION_SINGLE_STEP) {
        /* Windows hands a single-step exception over with the trap flag already
         * cleared (a tracer sets it again per step); the saved Linux flags
         * still have it. */
        ctx.EFlags &= ~0x100u;
    }
    if (rec.ExceptionCode == EXCEPTION_BREAKPOINT && si->si_code != TRAP_TRACE) {
        /* int3 traps after the byte; Windows x64 reports the int3 itself. */
        ctx.Rip -= 1;
    }
    rec.ExceptionAddress = (PVOID)(uintptr_t)ctx.Rip;
    if (sig == SIGSEGV || sig == SIGBUS) {
        uint64_t err = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
        rec.NumberParameters = 2;
        rec.ExceptionInformation[0] = (err & 0x10) ? 8 : (err & 0x2) ? 1 : 0;
        rec.ExceptionInformation[1] = (ULONG_PTR)si->si_addr;
    }
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;

    t_depth++;
    LONG r = EXCEPTION_CONTINUE_SEARCH;
    veh_list *l = __atomic_load_n(&s_list, __ATOMIC_ACQUIRE);
    if (l) {
        for (int i = 0; i < l->count && r != EXCEPTION_CONTINUE_EXECUTION; i++)
            r = l->h[i](&ep);
    }
    if (r != EXCEPTION_CONTINUE_EXECUTION && t_try && sig != SIGTRAP) {
        /* An __try frame (xbox_seh_try) catches it: after the vectored
         * handlers, before the unhandled filter, as on Windows. */
        sigjmp_buf *jb = t_try;
        siglongjmp(*jb, 1);
    }
    if (r != EXCEPTION_CONTINUE_EXECUTION) {
        LPTOP_LEVEL_EXCEPTION_FILTER f = __atomic_load_n(&s_unhandled, __ATOMIC_ACQUIRE);
        if (f) r = f(&ep);
    }
    t_depth--;

    if (r == EXCEPTION_CONTINUE_EXECUTION) {
        ctx_to_uc(uc, &ctx);
        return;
    }
    pass_on(sig, si, ucv);
}

static void install_locked(void)
{
    if (s_installed) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = veh_signal;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < sizeof s_signals / sizeof s_signals[0]; i++)
        sigaction(s_signals[i], &sa, &s_old[s_signals[i]]);
    s_installed = 1;
}

PVOID AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    if (!Handler) return NULL;
    xbox_veh_thread_init();
    pthread_mutex_lock(&s_lock);
    veh_list *old = s_list;
    int n = old ? old->count : 0;
    veh_list *nl = (veh_list *)malloc(sizeof *nl + (size_t)(n + 1) * sizeof nl->h[0]);
    if (!nl) { pthread_mutex_unlock(&s_lock); return NULL; }
    nl->count = n + 1;
    if (First) {
        nl->h[0] = Handler;
        for (int i = 0; i < n; i++) nl->h[i + 1] = old->h[i];
    } else {
        for (int i = 0; i < n; i++) nl->h[i] = old->h[i];
        nl->h[n] = Handler;
    }
    __atomic_store_n(&s_list, nl, __ATOMIC_RELEASE);
    install_locked();
    pthread_mutex_unlock(&s_lock);
    /* The old list stays allocated: a signal on another thread may still be
     * walking it. Registrations are a handful per run. */
    return (PVOID)Handler;
}

ULONG RemoveVectoredExceptionHandler(PVOID h)
{
    pthread_mutex_lock(&s_lock);
    veh_list *old = s_list;
    int n = old ? old->count : 0, at = -1;
    for (int i = 0; i < n; i++) if ((PVOID)old->h[i] == h) { at = i; break; }
    if (at < 0) { pthread_mutex_unlock(&s_lock); return 0; }
    veh_list *nl = (veh_list *)malloc(sizeof *nl + (size_t)n * sizeof nl->h[0]);
    if (!nl) { pthread_mutex_unlock(&s_lock); return 0; }
    nl->count = 0;
    for (int i = 0; i < n; i++) if (i != at) nl->h[nl->count++] = old->h[i];
    __atomic_store_n(&s_list, nl, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);
    return 1;
}

int xbox_seh_try(int (*fn)(void *), void *arg, int *result)
{
    sigjmp_buf jb, *volatile prev = t_try;
    volatile int depth = t_depth;
    pthread_mutex_lock(&s_lock);
    install_locked();
    pthread_mutex_unlock(&s_lock);
    if (sigsetjmp(jb, 1)) {
        t_try = prev;
        t_depth = depth;
        return 1;
    }
    t_try = &jb;
    int r = fn(arg);
    t_try = prev;
    if (result) *result = r;
    return 0;
}

LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    pthread_mutex_lock(&s_lock);
    LPTOP_LEVEL_EXCEPTION_FILTER prev = s_unhandled;
    __atomic_store_n(&s_unhandled, filter, __ATOMIC_RELEASE);
    install_locked();
    pthread_mutex_unlock(&s_lock);
    xbox_veh_thread_init();
    return prev;
}

#else /* other POSIX hosts: accepted, never fires */

void xbox_veh_thread_init(void) {}
PVOID AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{ (void)First; (void)Handler; return NULL; }
ULONG RemoveVectoredExceptionHandler(PVOID h) { (void)h; return 1; }
LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{ (void)filter; return NULL; }
int xbox_seh_try(int (*fn)(void *), void *arg, int *result)
{ int r = fn(arg); if (result) *result = r; return 0; }

#endif
#endif /* !_WIN32 */
