/*
 * win32_compat.h - POSIX implementation of generic Win32 host primitives
 *
 * The Xbox kernel HLE (src/kernel) is built on top of a handful of *generic*
 * OS primitives -- threads, events, mutexes, semaphores, interlocked atomics,
 * a heap, timers, time queries. These are NOT Xbox semantics; they are host
 * services that any emulator needs. This layer implements that exact subset
 * honestly on POSIX so the Xbox-specific HLE code above it is unchanged and
 * stays verifiable.
 *
 * Linux/MacOS only: on Windows these come from the real <windows.h>.
 */

#ifndef WIN32_COMPAT_H
#define WIN32_COMPAT_H

#if !defined(_WIN32)

#include "xbox_winnt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Constants --------------------------------------------------------- */
/* Guarded where DXVK-native's <windows.h> (XBOX_WINNT_DXVK, xbox_winnt.h)
 * has them too, with the same values. */
#ifndef WAIT_OBJECT_0
#define WAIT_OBJECT_0        0x00000000u
#endif
#define WAIT_ABANDONED_0     0x00000080u
#ifndef WAIT_ABANDONED
#define WAIT_ABANDONED       0x00000080u
#endif
#define WAIT_IO_COMPLETION   0x000000C0u
#ifndef WAIT_TIMEOUT
#define WAIT_TIMEOUT         0x00000102u
#endif
#ifndef WAIT_FAILED
#define WAIT_FAILED          0xFFFFFFFFu
#endif
#define MAXIMUM_WAIT_OBJECTS 64
#ifndef INFINITE
#define INFINITE             0xFFFFFFFFu
#endif

#define CREATE_SUSPENDED         0x00000004u
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000u

#define THREAD_PRIORITY_IDLE          (-15)
#define THREAD_PRIORITY_LOWEST        (-2)
#define THREAD_PRIORITY_BELOW_NORMAL  (-1)
#define THREAD_PRIORITY_NORMAL        0
#define THREAD_PRIORITY_ABOVE_NORMAL  1
#define THREAD_PRIORITY_HIGHEST       2
#define THREAD_PRIORITY_TIME_CRITICAL 15

#ifndef DUPLICATE_CLOSE_SOURCE
#define DUPLICATE_CLOSE_SOURCE   0x00000001u
#endif
#ifndef DUPLICATE_SAME_ACCESS
#define DUPLICATE_SAME_ACCESS    0x00000002u
#endif

#define WT_EXECUTEONLYONCE       0x00000008u
#define WT_EXECUTEDEFAULT        0x00000000u

/* VirtualAlloc / VirtualProtect */
#define MEM_COMMIT     0x00001000u
#define MEM_RESERVE    0x00002000u
#define MEM_DECOMMIT   0x00004000u
#define MEM_RELEASE    0x00008000u
#define MEM_FREE       0x00010000u
#define MEM_PRIVATE    0x00020000u
#define MEM_TOP_DOWN   0x00100000u
#define PAGE_NOACCESS          0x01u
#define PAGE_READONLY          0x02u
#define PAGE_READWRITE         0x04u
#define PAGE_WRITECOPY         0x08u
#define PAGE_EXECUTE           0x10u
#define PAGE_EXECUTE_READ      0x20u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_GUARD             0x100u
#define PAGE_EXECUTE_WRITECOPY 0x80u
#ifndef MB_ERR_INVALID_CHARS
#define MB_ERR_INVALID_CHARS   0x00000008u
#endif
#define MEM_MAPPED             0x00040000u
#define MEM_IMAGE              0x01000000u

/* Code-page ids accepted by MultiByteToWideChar (only UTF8/ACP are honoured) */
#define CP_ACP    0u
#define CP_UTF8   65001u

/* ---- Callback typedefs ------------------------------------------------- */
typedef DWORD (WINAPI *LPTHREAD_START_ROUTINE)(LPVOID lpParameter);
typedef VOID  (WINAPI *PAPCFUNC)(ULONG_PTR Parameter);
typedef VOID  (WINAPI *WAITORTIMERCALLBACK)(PVOID lpParameter, BOOLEAN TimerOrWaitFired);
typedef void  *LPSECURITY_ATTRIBUTES;
typedef void  *PTP_CALLBACK_INSTANCE;
typedef VOID  (WINAPI *PTP_SIMPLE_CALLBACK)(PTP_CALLBACK_INSTANCE Instance, PVOID Context);
typedef BOOL  (WINAPI *PINIT_ONCE_FN)(PINIT_ONCE InitOnce, PVOID Parameter, PVOID *Context);

/* ---- Last-error -------------------------------------------------------- */
DWORD GetLastError(void);
VOID  SetLastError(DWORD dwErrCode);

/* ---- Interlocked atomics ---------------------------------------------- */
LONG InterlockedIncrement(volatile LONG *Addend);
LONG InterlockedDecrement(volatile LONG *Addend);
LONG InterlockedExchange(volatile LONG *Target, LONG Value);
LONG InterlockedExchangeAdd(volatile LONG *Addend, LONG Value);
LONG InterlockedCompareExchange(volatile LONG *Dest, LONG Exchange, LONG Comparand);
LONGLONG InterlockedCompareExchange64(volatile LONGLONG *Dest, LONGLONG Exchange, LONGLONG Comparand);
PVOID InterlockedCompareExchangePointer(PVOID volatile *Dest, PVOID Exchange, PVOID Comparand);
LONG InterlockedOr(volatile LONG *Dest, LONG Value);
LONG InterlockedAnd(volatile LONG *Dest, LONG Value);
LONG InterlockedXor(volatile LONG *Dest, LONG Value);
LONGLONG InterlockedExchange64(volatile LONGLONG *Target, LONGLONG Value);
LONGLONG InterlockedAdd64(volatile LONGLONG *Addend, LONGLONG Value);   /* the new value */
/* Full fence (Windows' MemoryBarrier). */
#ifndef MemoryBarrier
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
/* Spin-wait hint (x86 PAUSE); nothing on other CPUs. */
#if defined(__x86_64__) || defined(__i386__)
#define YieldProcessor() __builtin_ia32_pause()
#else
#define YieldProcessor() ((void)0)
#endif

/* ---- Critical sections ------------------------------------------------- */
VOID InitializeCriticalSection(LPCRITICAL_SECTION cs);
VOID InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin);
VOID EnterCriticalSection(LPCRITICAL_SECTION cs);
VOID LeaveCriticalSection(LPCRITICAL_SECTION cs);
BOOL TryEnterCriticalSection(LPCRITICAL_SECTION cs);
VOID DeleteCriticalSection(LPCRITICAL_SECTION cs);

/* ---- Slim reader/writer locks ------------------------------------------ */
VOID InitializeSRWLock(PSRWLOCK lock);
VOID AcquireSRWLockShared(PSRWLOCK lock);
VOID ReleaseSRWLockShared(PSRWLOCK lock);
VOID AcquireSRWLockExclusive(PSRWLOCK lock);
VOID ReleaseSRWLockExclusive(PSRWLOCK lock);

/* ---- One-time initialisation ------------------------------------------- */
BOOL InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN fn, PVOID param, PVOID *context);

/* ---- Condition variables (paired with a CRITICAL_SECTION) ----------- */
VOID InitializeConditionVariable(PCONDITION_VARIABLE cv);
BOOL SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs, DWORD ms);
VOID WakeConditionVariable(PCONDITION_VARIABLE cv);
VOID WakeAllConditionVariable(PCONDITION_VARIABLE cv);

/* ---- Generic handle lifetime ------------------------------------------ */
BOOL  CloseHandle(HANDLE h);
BOOL  DuplicateHandle(HANDLE srcProc, HANDLE src, HANDLE dstProc,
                      PHANDLE dst, DWORD access, BOOL inherit, DWORD options);

/* fd-backed handle, used by the file-I/O HLE (kernel_file.c). Lets file
 * handles flow through the same CloseHandle path as every other object. */
HANDLE      w32_open_handle(int fd, const char *host_path);
/* Tell the shim that [base, base+len) is one PROT_NONE reservation the caller
 * holds (the whole guest window): fixed-address VirtualAlloc / MapViewOfFileEx
 * inside it take their slice out of it. len 0 forgets it. */
void        w32_hold_span(void *base, size_t len);
int         w32_handle_fd(HANDLE h);
const char *w32_handle_path(HANDLE h);

/* ---- Events ----------------------------------------------------------- */
/* XBOX_WINNT_DXVK (a GPU renderer file, xbox_winnt.h): WCHAR is DXVK's
 * 32-bit wchar_t there, so the ...W calls below, which take the 16-bit one,
 * are left out of such files. */
HANDLE CreateEventA(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCSTR name);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCWSTR name);
#endif
BOOL   SetEvent(HANDLE h);
BOOL   ResetEvent(HANDLE h);
BOOL   PulseEvent(HANDLE h);

/* ---- Semaphores ------------------------------------------------------- */
HANDLE CreateSemaphoreA(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCSTR name);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateSemaphoreW(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name);
#endif
BOOL   ReleaseSemaphore(HANDLE h, LONG releaseCount, PLONG previousCount);

/* ---- Mutexes ---------------------------------------------------------- */
HANDLE CreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCSTR name);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCWSTR name);
#endif
BOOL   ReleaseMutex(HANDLE h);

/* ---- Waiting ---------------------------------------------------------- */
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable);
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL waitAll, DWORD ms);
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE *handles, BOOL waitAll,
                               DWORD ms, BOOL alertable);

/* ---- Threads ---------------------------------------------------------- */
HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stackSize,
                    LPTHREAD_START_ROUTINE start, LPVOID param,
                    DWORD flags, LPDWORD threadId);
VOID   ExitThread(DWORD exitCode);
BOOL   GetExitCodeThread(HANDLE h, LPDWORD exitCode);
DWORD  ResumeThread(HANDLE h);
DWORD  SuspendThread(HANDLE h);
BOOL   TerminateThread(HANDLE h, DWORD exitCode);
DWORD  GetCurrentThreadId(void);
HANDLE GetCurrentThread(void);
HANDLE GetCurrentProcess(void);
DWORD  GetCurrentProcessId(void);
BOOL   SetThreadPriority(HANDLE h, int priority);
int    GetThreadPriority(HANDLE h);
/* Linux: pthread_setaffinity_np on the thread; a new thread gets the
 * process's mask. Elsewhere SetThreadAffinityMask does nothing and returns 0.
 * GetProcessAffinityMask is the mask the process started with. */
DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask);
BOOL   GetProcessAffinityMask(HANDLE process, DWORD_PTR *process_mask,
                              DWORD_PTR *system_mask);
/* Win32's layout. GetSystemInfo fills the fields code here reads: the
 * logical processors online (sysconf, as Windows counts them, not the
 * affinity), the page size, Windows' 64 KB allocation granularity, the
 * architecture (AMD64 9, ARM64 12) and the process's affinity mask. */
typedef struct _SYSTEM_INFO {
    union {
        DWORD dwOemId;
        struct { WORD wProcessorArchitecture; WORD wReserved; };
    };
    DWORD     dwPageSize;
    LPVOID    lpMinimumApplicationAddress;
    LPVOID    lpMaximumApplicationAddress;
    DWORD_PTR dwActiveProcessorMask;
    DWORD     dwNumberOfProcessors;
    DWORD     dwProcessorType;
    DWORD     dwAllocationGranularity;
    WORD      wProcessorLevel;
    WORD      wProcessorRevision;
} SYSTEM_INFO, *LPSYSTEM_INFO;
VOID   GetSystemInfo(LPSYSTEM_INFO info);
/* The logical processors online, as GetSystemInfo counts them; one group
 * here, so every group number gives the same count. */
#ifndef ALL_PROCESSOR_GROUPS
#define ALL_PROCESSOR_GROUPS 0xFFFFu
#endif
DWORD  GetActiveProcessorCount(WORD group);
/* Not Win32: SDL's subsystem start and stop (SDL_InitSubSystem /
 * SDL_QuitSubSystem) count with plain variables, no lock, and SDL wants them
 * on one thread; the toolkit starts its SDL parts on several (the window, the
 * pads, the sound output), so each holds this lock around its init and quit.
 * Here because every toolkit library links the platform layer. */
void   xbox_SdlInitLock(void);
void   xbox_SdlInitUnlock(void);
VOID   SwitchToThread(void);
DWORD  QueueUserAPC(PAPCFUNC func, HANDLE thread, ULONG_PTR data);

/* ---- Sleep ------------------------------------------------------------ */
VOID  Sleep(DWORD ms);
DWORD SleepEx(DWORD ms, BOOL alertable);
#if defined(__linux__)
/* futex-backed (win32_compat.c); 4-byte values wait properly, others sleep once */
BOOL  WaitOnAddress(volatile VOID *addr, PVOID cmp, SIZE_T size, DWORD ms);
VOID  WakeByAddressSingle(PVOID addr);
VOID  WakeByAddressAll(PVOID addr);
#endif

/* ---- Timer queues ----------------------------------------------------- */
HANDLE CreateTimerQueue(void);
BOOL   DeleteTimerQueue(HANDLE timerQueue);
BOOL   CreateTimerQueueTimer(PHANDLE newTimer, HANDLE timerQueue,
                             WAITORTIMERCALLBACK callback, PVOID param,
                             DWORD dueTime, DWORD period, ULONG flags);
BOOL   DeleteTimerQueueTimer(HANDLE timerQueue, HANDLE timer, HANDLE completionEvent);
BOOL   ChangeTimerQueueTimer(HANDLE timerQueue, HANDLE timer, ULONG dueTime, ULONG period);
BOOL   TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK callback,
                                   PVOID context, PVOID env);

/* ---- Waitable timers --------------------------------------------------- */
typedef VOID (*PTIMERAPCROUTINE)(PVOID arg, DWORD lowValue, DWORD highValue);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, LPCWSTR name);
#endif
BOOL   SetWaitableTimer(HANDLE h, const LARGE_INTEGER *dueTime, LONG period,
                        PTIMERAPCROUTINE completion, PVOID arg, BOOL resume);
BOOL   CancelWaitableTimer(HANDLE h);
#define TIMER_ALL_ACCESS 0x1F0003u
#if !defined(XBOX_WINNT_DXVK)
/* POSIX: no high-resolution timer object; NULL makes callers use CreateWaitableTimerW. */
static inline HANDLE CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name,
                                            DWORD flags, DWORD access)
{ (void)sa; (void)name; (void)flags; (void)access; return NULL; }
#endif

/* ---- Heap ------------------------------------------------------------- */
HANDLE GetProcessHeap(void);
HANDLE HeapCreate(DWORD options, SIZE_T initial, SIZE_T maximum);
BOOL   HeapDestroy(HANDLE heap);
LPVOID HeapAlloc(HANDLE heap, DWORD flags, SIZE_T bytes);
LPVOID HeapReAlloc(HANDLE heap, DWORD flags, LPVOID mem, SIZE_T bytes);
BOOL   HeapFree(HANDLE heap, DWORD flags, LPVOID mem);
SIZE_T HeapSize(HANDLE heap, DWORD flags, LPCVOID mem);
#define HEAP_ZERO_MEMORY 0x00000008u

/* ---- Virtual memory --------------------------------------------------- */
LPVOID VirtualAlloc(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protect);
BOOL   VirtualFree(LPVOID address, SIZE_T size, DWORD freeType);
BOOL   VirtualProtect(LPVOID address, SIZE_T size, DWORD newProtect, PDWORD oldProtect);

/* ---- Time ------------------------------------------------------------- */
VOID  GetSystemTimeAsFileTime(LPFILETIME ft);
VOID  GetSystemTimePreciseAsFileTime(LPFILETIME ft);   /* the same here: clock_gettime is precise */
LONG  CompareFileTime(const FILETIME *a, const FILETIME *b);   /* -1, 0, 1 */
VOID  GetSystemTime(LPSYSTEMTIME st);
VOID  GetLocalTime(LPSYSTEMTIME st);
DWORD GetTickCount(void);
ULONGLONG GetTickCount64(void);
BOOL  QueryPerformanceCounter(PLARGE_INTEGER count);
BOOL  QueryPerformanceFrequency(PLARGE_INTEGER freq);

/* ---- Misc ------------------------------------------------------------- */
VOID  OutputDebugStringA(LPCSTR str);
#if !defined(XBOX_WINNT_DXVK)
VOID  OutputDebugStringW(LPCWSTR str);
#endif
VOID  ExitProcess(UINT exitCode);
BOOL  IsDebuggerPresent(void);
VOID  DebugBreak(void);
BOOL  TerminateProcess(HANDLE process, UINT exitCode);
VOID  SecureZeroMemory(PVOID ptr, SIZE_T cnt);
unsigned int _clearfp(void);   /* clear pending FPU exception flags */

/* MSVC stack alloca alias. <alloca.h> provides the underlying function. */
#include <alloca.h>
#define _alloca(n) alloca(n)

/* ---- Win32 file API (POSIX-backed) ----------------------------------- */
#define GENERIC_READ             0x80000000u
#define GENERIC_WRITE            0x40000000u
#define GENERIC_EXECUTE          0x20000000u
#define GENERIC_ALL              0x10000000u
#define FILE_SHARE_READ          0x00000001u
#define FILE_SHARE_WRITE         0x00000002u
#define FILE_SHARE_DELETE        0x00000004u
#define CREATE_NEW               1
#define CREATE_ALWAYS            2
#define OPEN_EXISTING            3
#define OPEN_ALWAYS              4
#define TRUNCATE_EXISTING        5
#define FILE_ATTRIBUTE_READONLY  0x00000001u
#define FILE_ATTRIBUTE_HIDDEN    0x00000002u
#define FILE_ATTRIBUTE_SYSTEM    0x00000004u
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_ARCHIVE   0x00000020u
#define FILE_ATTRIBUTE_NORMAL    0x00000080u
#ifndef FILE_ATTRIBUTE_REPARSE_POINT
#define FILE_ATTRIBUTE_REPARSE_POINT 0x00000400u  /* a symbolic link here */
#endif
#define INVALID_FILE_SIZE        0xFFFFFFFFu

HANDLE CreateFileA(LPCSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ);
#endif
BOOL   ReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD nread, void *overlapped);
BOOL   WriteFile(HANDLE h, LPCVOID buf, DWORD len, LPDWORD nwritten, void *overlapped);
DWORD  GetFileSize(HANDLE h, LPDWORD high);
BOOL   GetFileSizeEx(HANDLE h, PLARGE_INTEGER size);
BOOL   SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, PLARGE_INTEGER newpos, DWORD method);
DWORD  SetFilePointer(HANDLE h, LONG dist, PLONG high, DWORD method);
BOOL   SetEndOfFile(HANDLE h);
HANDLE GetStdHandle(DWORD which);
DWORD  GetFileType(HANDLE h);
#ifndef INVALID_SET_FILE_POINTER
#define INVALID_SET_FILE_POINTER ((DWORD)-1)
#endif
#ifndef FILE_TYPE_UNKNOWN
#define FILE_TYPE_UNKNOWN 0x0000
#define FILE_TYPE_DISK    0x0001
#define FILE_TYPE_CHAR    0x0002
#define FILE_TYPE_PIPE    0x0003
#endif
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
DWORD  GetFileAttributesA(LPCSTR name);
typedef enum _GET_FILEEX_INFO_LEVELS {
    GetFileExInfoStandard,
    GetFileExMaxInfoLevel
} GET_FILEEX_INFO_LEVELS;
typedef struct _WIN32_FILE_ATTRIBUTE_DATA {
    DWORD    dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD    nFileSizeHigh;
    DWORD    nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA, *LPWIN32_FILE_ATTRIBUTE_DATA;
BOOL   GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info);
/* The folder or file behind a handle, as an absolute path without links
 * (/proc/self/fd); flags ignored (FILE_NAME_NORMALIZED is all there is). */
#ifndef FILE_NAME_NORMALIZED
#define FILE_NAME_NORMALIZED 0x0u
#endif
#ifndef FILE_FLAG_BACKUP_SEMANTICS
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u   /* a folder opens anyway here */
#endif
DWORD  GetFinalPathNameByHandleA(HANDLE h, LPSTR out, DWORD size, DWORD flags);
BOOL   CreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES sa);
BOOL   RemoveDirectoryA(LPCSTR path);
BOOL   DeleteFileA(LPCSTR path);
typedef struct _WIN32_FIND_DATAA {
    DWORD    dwFileAttributes;
    FILETIME ftCreationTime;
    FILETIME ftLastAccessTime;
    FILETIME ftLastWriteTime;
    DWORD    nFileSizeHigh;
    DWORD    nFileSizeLow;
    DWORD    dwReserved0;
    DWORD    dwReserved1;
    CHAR     cFileName[260];
    CHAR     cAlternateFileName[14];
} WIN32_FIND_DATAA, *PWIN32_FIND_DATAA, *LPWIN32_FIND_DATAA;
HANDLE FindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA fd);
BOOL   FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA fd);
BOOL   FindClose(HANDLE h);
BOOL   CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists);
BOOL   MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags);
BOOL   MoveFileA(LPCSTR from, LPCSTR to);
int    SHCreateDirectoryExA(HWND hwnd, LPCSTR path, const void *sa);
DWORD  GetModuleFileNameA(HMODULE mod, LPSTR out, DWORD size);
HMODULE GetModuleHandleA(LPCSTR name);
#ifndef GetModuleHandle
#define GetModuleHandle GetModuleHandleA
#endif
LPSTR  GetCommandLineA(void);
UINT   GetACP(void);
BOOL   SetStdHandle(DWORD which, HANDLE h);
BOOL   AllowSetForegroundWindow(DWORD pid);
#ifndef ASFW_ANY
#define ASFW_ANY ((DWORD)-1)
#endif
#ifndef FILE_FLAG_DELETE_ON_CLOSE
#define FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#endif
#ifndef ERROR_WRITE_FAULT
#define ERROR_WRITE_FAULT 29u
#endif
#ifndef MOVEFILE_REPLACE_EXISTING
#define MOVEFILE_REPLACE_EXISTING 0x00000001
#define MOVEFILE_COPY_ALLOWED     0x00000002
#define MOVEFILE_WRITE_THROUGH    0x00000008
#endif
DWORD  GetTempPathA(DWORD buflen, LPSTR buf);
BOOL   FlushFileBuffers(HANDLE h);
/* Last access / last write time of an open file (futimens); NULL leaves one
 * as it is. Linux keeps no settable creation time: that one is ignored. */
#ifndef FILE_WRITE_ATTRIBUTES
#define FILE_WRITE_ATTRIBUTES 0x00000100u
#endif
BOOL   SetFileTime(HANDLE h, const FILETIME *creation, const FILETIME *access,
                   const FILETIME *write);

/* ---- Keyboard + window helpers (stubs on POSIX) --------------------- */
SHORT GetAsyncKeyState(int vKey);
SHORT GetKeyState(int vKey);              /* 0x8000 = held, as the SDL3 window says (0 before it) */
/* Not Win32: where the two above get the keys and mouse buttons held
 * (video/fb_present_sdl3.c, once its window is open). */
void  xbox_SetKeyStateSource(SHORT (*fn)(int vKey));
LPARAM GetMessageExtraInfo(void);         /* 0: no pen / touch marker on POSIX */
HWND  FindWindowA(LPCSTR className, LPCSTR windowName);
HWND  GetActiveWindow(void);
BOOL  SetWindowTextA(HWND hwnd, LPCSTR text);
int   GetWindowTextA(HWND hwnd, LPSTR text, int count);
typedef BOOL (CALLBACK *WNDENUMPROC)(HWND hwnd, LPARAM lParam);
BOOL  EnumWindows(WNDENUMPROC enumProc, LPARAM lParam);

/* MessageBox + flags (stderr stub on POSIX). */
int   MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type);
#define MB_OK              0x00000000u
#define MB_OKCANCEL        0x00000001u
#define MB_ICONERROR       0x00000010u
#define MB_ICONWARNING     0x00000030u
#define MB_ICONINFORMATION 0x00000040u

/* Win32 virtual-key codes (subset the game checks via GetAsyncKeyState) */
#define VK_LBUTTON   0x01
#define VK_RBUTTON   0x02
#define VK_CANCEL    0x03
#define VK_MBUTTON   0x04
#define VK_BACK      0x08
#define VK_TAB       0x09
#define VK_RETURN    0x0D
#define VK_SHIFT     0x10
#define VK_CONTROL   0x11
#define VK_MENU      0x12
#define VK_PAUSE     0x13
#define VK_CAPITAL   0x14
#define VK_ESCAPE    0x1B
#define VK_SPACE     0x20
#define VK_PRIOR     0x21
#define VK_NEXT      0x22
#define VK_END       0x23
#define VK_HOME      0x24
#define VK_LEFT      0x25
#define VK_UP        0x26
#define VK_RIGHT     0x27
#define VK_DOWN      0x28
#define VK_INSERT    0x2D
#define VK_DELETE    0x2E
#define VK_MULTIPLY  0x6A
#define VK_ADD       0x6B
#define VK_SUBTRACT  0x6D
#define VK_DIVIDE    0x6F
#define VK_F1        0x70
#define VK_F2        0x71
#define VK_F3        0x72
#define VK_F4        0x73
#define VK_F5        0x74
#define VK_F12       0x7B
#define VK_OEM_PLUS  0xBB
#define VK_OEM_COMMA 0xBC
#define VK_OEM_MINUS 0xBD
#define VK_OEM_PERIOD 0xBE
/* The extra mouse buttons and the number pad (the keyboard stand-in in
 * src/input/xinput_device.c); guarded, as a game's own Win32 shim may have
 * them too. */
#ifndef VK_XBUTTON1
#define VK_XBUTTON1  0x05
#define VK_XBUTTON2  0x06
#endif
#ifndef VK_NUMPAD0
#define VK_NUMPAD0   0x60
#define VK_NUMPAD1   0x61
#define VK_NUMPAD2   0x62
#define VK_NUMPAD3   0x63
#define VK_NUMPAD4   0x64
#define VK_NUMPAD5   0x65
#define VK_NUMPAD6   0x66
#define VK_NUMPAD7   0x67
#define VK_NUMPAD8   0x68
#define VK_NUMPAD9   0x69
#endif

/* ---- Message-loop shims (PeekMessage etc. -- always "no messages") ---- */
typedef struct tagMSG {
    HWND     hwnd;
    UINT     message;
    WPARAM   wParam;
    LPARAM   lParam;
    DWORD    time;
    POINT    pt;
} MSG, *PMSG, *LPMSG;
#define PM_NOREMOVE  0x0000
#define PM_REMOVE    0x0001
#define WM_QUIT      0x0012
#define WM_KEYDOWN   0x0100
#define WM_KEYUP     0x0101
#define WM_CHAR      0x0102
BOOL    PeekMessageA(LPMSG msg, HWND wnd, UINT min, UINT max, UINT flags);
BOOL    TranslateMessage(const MSG *msg);
LRESULT DispatchMessageA(const MSG *msg);

/* ---- XInput's types (POSIX: the pads are SDL3's, src/input/sdl_pads.c, in
 * this shape; XInputGetState itself is a stub reporting none) ---------- */
typedef struct _XINPUT_GAMEPAD {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
} XINPUT_GAMEPAD;
typedef struct _XINPUT_STATE {
    DWORD          dwPacketNumber;
    XINPUT_GAMEPAD Gamepad;
} XINPUT_STATE;
DWORD XInputGetState(DWORD idx, XINPUT_STATE *state);

#define XINPUT_GAMEPAD_DPAD_UP        0x0001
#define XINPUT_GAMEPAD_DPAD_DOWN      0x0002
#define XINPUT_GAMEPAD_DPAD_LEFT      0x0004
#define XINPUT_GAMEPAD_DPAD_RIGHT     0x0008
#define XINPUT_GAMEPAD_START          0x0010
#define XINPUT_GAMEPAD_BACK           0x0020
#define XINPUT_GAMEPAD_LEFT_THUMB     0x0040
#define XINPUT_GAMEPAD_RIGHT_THUMB    0x0080
#define XINPUT_GAMEPAD_LEFT_SHOULDER  0x0100
#define XINPUT_GAMEPAD_RIGHT_SHOULDER 0x0200
#define XINPUT_GAMEPAD_A              0x1000
#define XINPUT_GAMEPAD_B              0x2000
#define XINPUT_GAMEPAD_X              0x4000
#define XINPUT_GAMEPAD_Y              0x8000
#define XINPUT_DEVTYPE_GAMEPAD        0x01
#define XINPUT_DEVSUBTYPE_GAMEPAD     0x01
#if !defined(XBOX_WINNT_DXVK)
int   MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR mb, int mbCount,
                          LPWSTR wide, int wideCount);
int   WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR wide, int wideCount,
                          LPSTR mb, int mbCount, LPCSTR defChar, PBOOL usedDef);
#endif

/* ---- Win32 error codes (subset used by RtlNtStatusToDosError) --------- */
#define ERROR_SUCCESS                 0u
#define ERROR_INVALID_FUNCTION        1u
#define ERROR_FILE_NOT_FOUND          2u
#define ERROR_PATH_NOT_FOUND          3u
#define ERROR_ACCESS_DENIED           5u
#define ERROR_INVALID_HANDLE          6u
#define ERROR_NOT_ENOUGH_MEMORY       8u
#define ERROR_NO_MORE_FILES           18u
#define ERROR_GEN_FAILURE             31u
#define ERROR_HANDLE_EOF              38u
#define ERROR_NOT_SUPPORTED           50u
#define ERROR_FILE_EXISTS             80u
#define ERROR_INVALID_PARAMETER       87u
#define ERROR_CALL_NOT_IMPLEMENTED    120u
#define ERROR_INSUFFICIENT_BUFFER     122u
#define ERROR_ALREADY_EXISTS          183u
#define ERROR_DIR_NOT_EMPTY           145u
#define ERROR_MORE_DATA               234u
#define ERROR_NOT_OWNER               288u
#define ERROR_MR_MID_NOT_FOUND        317u
#define ERROR_INVALID_ADDRESS         487u
#define ERROR_IO_PENDING              997u
#define ERROR_CANCELLED               1223u
#define ERROR_NO_SYSTEM_RESOURCES     1450u
#define ERROR_COMMITMENT_LIMIT        1455u
#define ERROR_DEVICE_NOT_CONNECTED    1167u

/* ---- COM HRESULT codes ------------------------------------------------ */
#ifndef S_OK
#define S_OK            ((HRESULT)0x00000000L)
#define S_FALSE         ((HRESULT)0x00000001L)
#define E_NOTIMPL       ((HRESULT)0x80004001L)
#define E_NOINTERFACE   ((HRESULT)0x80004002L)
#define E_POINTER       ((HRESULT)0x80004003L)
#define E_ABORT         ((HRESULT)0x80004004L)
#define E_FAIL          ((HRESULT)0x80004005L)
#define E_ACCESSDENIED  ((HRESULT)0x80070005L)
#define E_HANDLE        ((HRESULT)0x80070006L)
#define E_OUTOFMEMORY   ((HRESULT)0x8007000EL)
#define E_INVALIDARG    ((HRESULT)0x80070057L)
#endif
#ifndef SUCCEEDED
#define SUCCEEDED(hr)   (((HRESULT)(hr)) >= 0)
#define FAILED(hr)      (((HRESULT)(hr)) < 0)
#endif

/* ---- Exception records (SEH compile-shim; not yet emulated) ----------- */
#define EXCEPTION_MAXIMUM_PARAMETERS 15
typedef struct _EXCEPTION_RECORD {
    DWORD     ExceptionCode;
    DWORD     ExceptionFlags;
    struct _EXCEPTION_RECORD *ExceptionRecord;
    PVOID     ExceptionAddress;
    DWORD     NumberParameters;
    ULONG_PTR ExceptionInformation[EXCEPTION_MAXIMUM_PARAMETERS];
} EXCEPTION_RECORD, *PEXCEPTION_RECORD;

VOID RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
               PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue);
VOID RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);

/* Win32 VEH on POSIX (platform/veh_posix.c): on Linux x86-64 the handlers run
 * from sigaction(SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP) with a real CONTEXT
 * (xbox_winnt.h) that is written back on EXCEPTION_CONTINUE_EXECUTION; the
 * trap flag in EFlags single-steps (EXCEPTION_SINGLE_STEP). Elsewhere the
 * registration is accepted and never fires. */
#ifdef __linux__
typedef struct _EXCEPTION_POINTERS
{
    PEXCEPTION_RECORD ExceptionRecord;
    PCONTEXT ContextRecord;
} EXCEPTION_POINTERS, *PEXCEPTION_POINTERS;
#else
typedef void *PEXCEPTION_POINTERS;
#endif
typedef LONG (*PVECTORED_EXCEPTION_HANDLER)(PEXCEPTION_POINTERS info);
PVOID AddVectoredExceptionHandler(ULONG FirstHandler, PVECTORED_EXCEPTION_HANDLER Handler);
ULONG RemoveVectoredExceptionHandler(PVOID Handle);

#define EXCEPTION_CONTINUE_SEARCH       0
#define EXCEPTION_EXECUTE_HANDLER       1
#define EXCEPTION_CONTINUE_EXECUTION  (-1)
#define EXCEPTION_ACCESS_VIOLATION       0xC0000005u
#define EXCEPTION_STACK_OVERFLOW         0xC00000FDu
#define EXCEPTION_ILLEGAL_INSTRUCTION    0xC000001Du
#define EXCEPTION_INT_DIVIDE_BY_ZERO     0xC0000094u
#define EXCEPTION_FLT_DIVIDE_BY_ZERO     0xC000008Eu
#define EXCEPTION_FLT_INVALID_OPERATION  0xC0000090u
#define EXCEPTION_FLT_STACK_CHECK        0xC0000092u
#define EXCEPTION_FLT_OVERFLOW           0xC0000091u
#define EXCEPTION_FLT_UNDERFLOW          0xC0000093u
#define EXCEPTION_FLT_INEXACT_RESULT     0xC000008Fu
#define EXCEPTION_FLT_DENORMAL_OPERAND   0xC000008Du

/* For linux devices*/
#ifndef EXCEPTION_SINGLE_STEP
  #define EXCEPTION_SINGLE_STEP 0x80000004u
#endif
#ifndef EXCEPTION_BREAKPOINT
  #define EXCEPTION_BREAKPOINT 0x80000003u
#endif
#ifndef EXCEPTION_INT_OVERFLOW
  #define EXCEPTION_INT_OVERFLOW 0xC0000095u
#endif
#ifndef EXCEPTION_IN_PAGE_ERROR
  #define EXCEPTION_IN_PAGE_ERROR 0xC0000006u
#endif

/* The last handler before the default crash: EXCEPTION_CONTINUE_EXECUTION
 * resumes, anything else ends the process with the signal's own default action. */
typedef LONG (*LPTOP_LEVEL_EXCEPTION_FILTER)(PEXCEPTION_POINTERS info);
LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter);
/* Give the calling thread its own signal stack, so a handler can still run when
 * the thread's stack overflowed. CreateThread's threads get one by themselves. */
void xbox_veh_thread_init(void);
/* MSVC's __try { r = fn(arg); } __except (EXCEPTION_EXECUTE_HANDLER) {} on
 * POSIX: 0 = fn ran (its result in *result), 1 = it faulted (an access
 * violation, illegal instruction or divide error no vectored handler took).
 * The fault unwinds with siglongjmp, so fn must not hold locks or own
 * memory it would free later. */
int xbox_seh_try(int (*fn)(void *), void *arg, int *result);

/* ---- Memory query ----------------------------------------------------- */
typedef struct _MEMORY_BASIC_INFORMATION {
    PVOID  BaseAddress;
    PVOID  AllocationBase;
    DWORD  AllocationProtect;
    SIZE_T RegionSize;
    DWORD  State;
    DWORD  Protect;
    DWORD  Type;
} MEMORY_BASIC_INFORMATION, *PMEMORY_BASIC_INFORMATION;
SIZE_T VirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION buffer, SIZE_T length);

typedef struct _MEMORYSTATUSEX {
    DWORD     dwLength;
    DWORD     dwMemoryLoad;
    ULONGLONG ullTotalPhys;
    ULONGLONG ullAvailPhys;
    ULONGLONG ullTotalPageFile;
    ULONGLONG ullAvailPageFile;
    ULONGLONG ullTotalVirtual;
    ULONGLONG ullAvailVirtual;
    ULONGLONG ullAvailExtendedVirtual;
} MEMORYSTATUSEX, *LPMEMORYSTATUSEX;
BOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX buffer);

/* ---- File mapping (memfd-backed; gives true aliased mirror views) ----- */
#define FILE_MAP_COPY        0x00000001u
#define FILE_MAP_WRITE       0x00000002u
#define FILE_MAP_READ        0x00000004u
#define FILE_MAP_ALL_ACCESS  0x000F001Fu
HANDLE CreateFileMappingA(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCSTR name);
#if !defined(XBOX_WINNT_DXVK)
HANDLE CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCWSTR name);
#endif
LPVOID MapViewOfFile(HANDLE mapping, DWORD access,
                     DWORD offHigh, DWORD offLow, SIZE_T count);
LPVOID MapViewOfFileEx(HANDLE mapping, DWORD access,
                       DWORD offHigh, DWORD offLow, SIZE_T count, LPVOID baseAddr);
BOOL   UnmapViewOfFile(LPCVOID baseAddr);
#define CreateFileMapping CreateFileMappingA

/* ---- Aligned allocation ---------------------------------------------- */
void *_aligned_malloc(SIZE_T size, SIZE_T alignment);
void  _aligned_free(void *ptr);

/* ---- Case-insensitive string compare --------------------------------- */
int _stricmp(const char *a, const char *b);
int _strnicmp(const char *a, const char *b, SIZE_T n);

/* ---- MSVC CRT "safe" variants ---------------------------------------- */
/* strtok_s takes the same (str, delim, context) arguments as POSIX strtok_r
 * and returns the same thing, so the name is all that differs. */
#define strtok_s strtok_r
/* fopen_s / sscanf_s, declared only in the GPU renderer's files
 * (XBOX_WINNT_DXVK): a game may bring its own (Conker's compat_msvc.h:
 * static functions of the same names), and other files need no <stdio.h>
 * from here. xbox_fopen_s takes Windows paths like the file calls here ('\'
 * becomes '/'); xbox_sscanf_s drops the buffer size after each %c / %s / %[
 * pointer and keeps it as the field's width limit (win32_compat.c). */
#if defined(XBOX_WINNT_DXVK)
#include <stdio.h>
int xbox_fopen_s(FILE **f, const char *path, const char *mode);
int xbox_sscanf_s(const char *str, const char *fmt, ...);
#ifndef fopen_s
#define fopen_s  xbox_fopen_s
#endif
#ifndef sscanf_s                /* a game's own macro wins */
#define sscanf_s xbox_sscanf_s
#endif
#endif

/* ---- Wide-string helpers (operate on the 16-bit Xbox WCHAR) ----------
 * Named xbox_wcs* (not macros over wcs*) so they never collide with the
 * 32-bit-wchar_t CRT functions in <wchar.h>. On Windows xbox_winnt.h maps
 * these names to the real CRT functions. */
#if !defined(XBOX_WINNT_DXVK)
SIZE_T xbox_wcslen(const WCHAR *s);
int    xbox_wcsncmp(const WCHAR *a, const WCHAR *b, SIZE_T n);
WCHAR *xbox_wcscat(WCHAR *dst, const WCHAR *src);
WCHAR *xbox_wcscpy(WCHAR *dst, const WCHAR *src);
#endif

/* ---- Time conversion ------------------------------------------------- */
BOOL SystemTimeToFileTime(const SYSTEMTIME *st, LPFILETIME ft);
BOOL FileTimeToSystemTime(const FILETIME *ft, LPSYSTEMTIME st);
BOOL FileTimeToLocalFileTime(const FILETIME *ft, LPFILETIME lt);
DWORD GetFullPathNameA(LPCSTR name, DWORD size, LPSTR buf, LPSTR *file_part);

/* ---- Multimedia (winmm) shim: waveOut stubs that always report failure.
 * The APU has a waveOut fallback path; on Linux it just stays inactive
 * and the (real) SDL2 audio path will replace it later. */
typedef DWORD  MMRESULT;
typedef void  *HWAVEOUT;
#define MMSYSERR_NOERROR     0
#define MMSYSERR_INVALPARAM 11
#define WAVE_FORMAT_PCM      1
#define WAVE_MAPPER          ((UINT)-1)
#define CALLBACK_NULL        0x00000000
#define WHDR_DONE            0x00000001
#define WHDR_INQUEUE         0x00000010

typedef struct tWAVEFORMATEX {
    WORD  wFormatTag, nChannels;
    DWORD nSamplesPerSec, nAvgBytesPerSec;
    WORD  nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX;

typedef struct tWAVEHDR {
    LPSTR     lpData;
    DWORD     dwBufferLength;
    DWORD     dwBytesRecorded;
    DWORD_PTR dwUser;
    DWORD     dwFlags;
    DWORD     dwLoops;
    struct tWAVEHDR *lpNext;
    DWORD_PTR reserved;
} WAVEHDR;

static inline MMRESULT waveOutOpen(HWAVEOUT *h, UINT id, const WAVEFORMATEX *f,
                                   DWORD_PTR cb, DWORD_PTR inst, DWORD flags)
{ (void)h;(void)id;(void)f;(void)cb;(void)inst;(void)flags; return MMSYSERR_INVALPARAM; }
static inline MMRESULT waveOutPrepareHeader(HWAVEOUT h, WAVEHDR *hdr, UINT sz)
{ (void)h;(void)hdr;(void)sz; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutUnprepareHeader(HWAVEOUT h, WAVEHDR *hdr, UINT sz)
{ (void)h;(void)hdr;(void)sz; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutWrite(HWAVEOUT h, WAVEHDR *hdr, UINT sz)
{ (void)h;(void)hdr;(void)sz; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutReset(HWAVEOUT h) { (void)h; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutClose(HWAVEOUT h) { (void)h; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutPause(HWAVEOUT h) { (void)h; return MMSYSERR_NOERROR; }
static inline MMRESULT waveOutRestart(HWAVEOUT h) { (void)h; return MMSYSERR_NOERROR; }
/* winmm timer resolution: nothing to do, Linux sleeps are not tick-bound. */
static inline MMRESULT timeBeginPeriod(UINT ms) { (void)ms; return MMSYSERR_NOERROR; }
static inline MMRESULT timeEndPeriod(UINT ms) { (void)ms; return MMSYSERR_NOERROR; }

#ifdef __cplusplus
}
#endif

#endif /* !_WIN32 */
#endif /* WIN32_COMPAT_H */
