/*
 * kernel_file.c - Xbox File I/O
 *
 * Implements the Nt*File kernel functions. All Xbox device paths are
 * translated through kernel_path.c before use.
 *
 * The Xbox kernel uses NT-style file I/O with ANSI strings in
 * OBJECT_ATTRIBUTES (unlike Windows NT, which uses Unicode).
 *
 * Two backends:
 *   _WIN32  -> Win32 CreateFileW / ReadFile / FindFirstFileW ...
 *   POSIX   -> open / read / write / stat / opendir ...
 * The Xbox semantics (disposition mapping, IO_STATUS_BLOCK, info classes)
 * are identical on both; only the host syscalls differ.
 */

#define _GNU_SOURCE   /* FNM_CASEFOLD */
#include "kernel.h"
#include "guest_text.h"     /* a title's 8-bit names <-> UTF-16, never the PC code page */
#include <string.h>
#include <ctype.h>
#include <stdio.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fnmatch.h>
#endif

/* File hooks for a title's own runtime code (both back ends): told of each
 * file opened (host path, not directories; wide on Windows, UTF-8 on POSIX),
 * each successful read (the file offset it started at and the bytes now in
 * the buffer, which the hook may change, e.g. to play an altered sound from a
 * streamed bank) and each close. NULL = none. They run on the thread doing
 * the I/O. */
void (*g_xbox_file_opened)(const xbox_host_char *host_path, HANDLE h);
void (*g_xbox_file_read)(HANDLE h, unsigned long long offset, void *buf,
                         unsigned long bytes);
void (*g_xbox_file_closed)(HANDLE h);
/* Before each write, with the file offset it goes to; the hook may change
 * the bytes about to be written (e.g. put back what its read hook altered). */
void (*g_xbox_file_write)(HANDLE h, unsigned long long offset, void *buf,
                          unsigned long bytes);

int (*g_xbox_disk_full)(const char *doing, unsigned long long bytes);

/* Whether to do a failed operation again: only when the drive is full
 * (GetLastError() / errno, kept for the caller) and the project says so. */
static int disk_full_again(const char *doing, unsigned long long bytes)
{
#ifdef _WIN32
    const DWORD err = GetLastError();
    int again = (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL
                 || err == ERROR_DISK_QUOTA_EXCEEDED)
                && g_xbox_disk_full && g_xbox_disk_full(doing, bytes);
    SetLastError(err);
#else
    const int err = errno;
    int again = (err == ENOSPC || err == EDQUOT)
                && g_xbox_disk_full && g_xbox_disk_full(doing, bytes);
    errno = err;
#endif
    return again;
}

/* Get the ANSI path from OBJECT_ATTRIBUTES (platform-independent). */
static const char* get_xbox_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    if (!ObjectAttributes || !ObjectAttributes->ObjectName ||
        !ObjectAttributes->ObjectName->Buffer)
        return NULL;
    return ObjectAttributes->ObjectName->Buffer;
}

/* Xbox volume geometry.
 *
 * FATX uses 16 KB clusters: 512-byte sectors, 32 sectors per cluster. That is
 * not cosmetic. A title's CRT startup asks for FileFsSizeInformation and
 * multiplies SectorsPerAllocationUnit by BytesPerSector, then *requires* the
 * product to equal the cluster size it was built for. Half-Life 2 checks for
 * 0x4000 and returns STATUS_DEVICE_NOT_READY (0xC000014F) otherwise, which
 * aborts CRT init before main ever runs -- the process then exits cleanly,
 * which reads as a title that did nothing rather than one that failed.
 *
 * Reporting the host's PC-typical 4 KB cluster (512 x 8) fails that check. */
#define XBOX_BYTES_PER_SECTOR       512u
#define XBOX_SECTORS_PER_CLUSTER    32u      /* 512 * 32 = 16384 */

/* ======================================================================== */
/* Shared by both backends. kernel_bridge.c calls xbox_LastFileError()
 * unconditionally, so defining it only under _WIN32 leaves every POSIX link
 * with an undefined symbol -- invisible until something links an executable,
 * because a static archive never resolves its own references.
 *
 * The POSIX backend does not populate this yet, so it reads 0 there; that is a
 * missing detail rather than a missing symbol, and it is visible here. */
uint32_t g_xbox_last_file_error;

uint32_t xbox_LastFileError(void)
{
    return g_xbox_last_file_error;
}

#if defined(_WIN32)
/* ====================  Win32 backend  =================================== */
/* ======================================================================== */
#include <RestartManager.h>     /* types only: rstrtmgr.dll is loaded when needed */
#include <stdlib.h>
#include <wctype.h>
#include "xbox_memory_layout.h"  /* RECOMP_TLS */

/* Convert Xbox create disposition to Win32 */
static DWORD xbox_disposition_to_win32(ULONG Disposition)
{
    switch (Disposition) {
        case XBOX_FILE_SUPERSEDE:    return CREATE_ALWAYS;
        case XBOX_FILE_OPEN:         return OPEN_EXISTING;
        case XBOX_FILE_CREATE:       return CREATE_NEW;
        case XBOX_FILE_OPEN_IF:      return OPEN_ALWAYS;
        case XBOX_FILE_OVERWRITE:    return TRUNCATE_EXISTING;
        case XBOX_FILE_OVERWRITE_IF: return CREATE_ALWAYS;
        default:                     return OPEN_EXISTING;
    }
}

/* Convert Xbox access mask to Win32 */
static DWORD xbox_access_to_win32(ACCESS_MASK Access)
{
    DWORD result = 0;
    if (Access & XBOX_GENERIC_READ)           result |= GENERIC_READ;
    if (Access & XBOX_GENERIC_WRITE)          result |= GENERIC_WRITE;
    if (Access & XBOX_GENERIC_ALL)            result |= GENERIC_ALL;
    if (Access & XBOX_FILE_READ_DATA)         result |= FILE_READ_DATA;
    if (Access & XBOX_FILE_WRITE_DATA)        result |= FILE_WRITE_DATA;
    if (Access & XBOX_FILE_APPEND_DATA)       result |= FILE_APPEND_DATA;
    if (Access & XBOX_FILE_READ_ATTRIBUTES)   result |= FILE_READ_ATTRIBUTES;
    if (Access & XBOX_FILE_WRITE_ATTRIBUTES)  result |= FILE_WRITE_ATTRIBUTES;
    if (Access & XBOX_SYNCHRONIZE)            result |= SYNCHRONIZE;
    if (Access & XBOX_DELETE)                  result |= DELETE;
    if (result == 0 || result == SYNCHRONIZE)
        result |= GENERIC_READ;
    return result;
}

/* Convert Xbox share access to Win32. A read-only open always lets other
 * readers in: on the Xbox one title owns its disc, here a second copy of the
 * game (two test copies, a host and a joiner on one PC) reads the same files,
 * and the title's exclusive read of a file the other copy had open at that
 * moment failed with a sharing violation and halted it ("missing data?",
 * Conker's sound bank, 2026-12-05). */
static DWORD xbox_share_to_win32(ULONG Share, DWORD win_access)
{
    DWORD result = 0;
    if (Share & 0x01) result |= FILE_SHARE_READ;
    if (Share & 0x02) result |= FILE_SHARE_WRITE;
    if (Share & 0x04) result |= FILE_SHARE_DELETE;
    if (!(win_access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA
                        | FILE_WRITE_ATTRIBUTES | DELETE)))
        result |= FILE_SHARE_READ;
    return result;
}

/* Who holds a file an open could not have (ERROR_SHARING_VIOLATION /
 * ERROR_LOCK_VIOLATION): one log line naming the programs, this title marked.
 * A title reads a failed open as missing data and may halt, and the cause is
 * either another program (a second copy of the game, an antivirus scanner on
 * a file just written) or one of the title's own handles; the two need
 * opposite fixes. Conker 2026-12-21: the sound engine's open of a wave bank
 * the game had just copied to its Z: cache, refused now and then; the line
 * said "this game itself" (a second copy job of the game's still held the
 * copy). Restart Manager, loaded when first needed, so nothing more is linked. */
typedef DWORD (WINAPI *rm_start_fn)(DWORD *, DWORD, WCHAR *);
typedef DWORD (WINAPI *rm_register_fn)(DWORD, UINT, LPCWSTR *, UINT, RM_UNIQUE_PROCESS *,
                                       UINT, LPCWSTR *);
typedef DWORD (WINAPI *rm_getlist_fn)(DWORD, UINT *, UINT *, RM_PROCESS_INFO *, LPDWORD);
typedef DWORD (WINAPI *rm_end_fn)(DWORD);
static rm_start_fn s_rm_start;
static rm_register_fn s_rm_register;
static rm_getlist_fn s_rm_getlist;
static rm_end_fn s_rm_end;

static BOOL CALLBACK rm_load(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    HMODULE m = LoadLibraryW(L"rstrtmgr.dll");
    (void)once; (void)param; (void)ctx;
    if (m) {
        s_rm_start = (rm_start_fn)(void (*)(void))GetProcAddress(m, "RmStartSession");
        s_rm_register = (rm_register_fn)(void (*)(void))GetProcAddress(m, "RmRegisterResources");
        s_rm_getlist = (rm_getlist_fn)(void (*)(void))GetProcAddress(m, "RmGetList");
        s_rm_end = (rm_end_fn)(void (*)(void))GetProcAddress(m, "RmEndSession");
    }
    return TRUE;
}

static void log_file_holders(const WCHAR *path)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    WCHAR key[CCH_RM_SESSION_KEY + 1];
    RM_PROCESS_INFO info[8];
    UINT need = 0, n = 8, i;
    DWORD session, reasons = 0, r;
    LPCWSTR files[1];

    InitOnceExecuteOnce(&once, rm_load, NULL, NULL);
    memset(key, 0, sizeof key);
    if (!s_rm_start || !s_rm_register || !s_rm_getlist || !s_rm_end
            || s_rm_start(&session, 0, key) != ERROR_SUCCESS) {
        fprintf(stderr, "[FILE]   who holds it: unknown (no Restart Manager)\n");
        return;
    }
    files[0] = path;
    r = s_rm_register(session, 1, files, 0, NULL, 0, NULL);
    if (r == ERROR_SUCCESS)
        r = s_rm_getlist(session, &need, &n, info, &reasons);
    if (r == ERROR_MORE_DATA) {
        fprintf(stderr, "[FILE]   held by %u programs (too many to name)\n", need);
    } else if (r != ERROR_SUCCESS) {
        fprintf(stderr, "[FILE]   who holds it: unknown (Restart Manager error %lu)\n", r);
    } else if (!need) {
        fprintf(stderr, "[FILE]   who holds it: no program any more\n");
    } else {
        fprintf(stderr, "[FILE]   held by %u program(s):", need);
        for (i = 0; i < n && i < need; i++) {
            const DWORD pid = info[i].Process.dwProcessId;
            WCHAR exe[MAX_PATH];
            DWORD len = MAX_PATH;
            const WCHAR *base = L"?";
            HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (p && QueryFullProcessImageNameW(p, 0, exe, &len)) {
                const WCHAR *s = wcsrchr(exe, L'\\');
                base = s ? s + 1 : exe;
            }
            fprintf(stderr, " %S \"%S\" (pid %lu%s)", base, info[i].strAppName, pid,
                    pid == GetCurrentProcessId() ? ", this game itself" : "");
            if (p)
                CloseHandle(p);
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
    s_rm_end(session);
}

/* RECOMP_FILE_TRACE=<text>: every open of a host path holding <text> (case
 * ignored), with its access, share mode and the title's code that asked (the
 * guest return address of the kernel call), and every close of such a handle
 * with the bytes read and written through it; [FILETRACE] lines with the time
 * and thread. To see which of a title's handles holds a file when an open is
 * refused (Conker 2026-12-21: two copy jobs of one cache file). */
extern RECOMP_TLS uint32_t g_xbox_kernel_caller;
#define FTRACE_MAX 32
static struct { HANDLE h; ULONGLONG rd, wr; WCHAR path[MAX_PATH]; } s_ftrace[FTRACE_MAX];
static volatile LONG s_ftrace_n;            /* handles in the table: 0 = nothing to look up */
static SRWLOCK s_ftrace_lock = SRWLOCK_INIT;
static ULONGLONG s_ftrace_t0;

static const WCHAR *ftrace_text(void)
{
    static WCHAR text[128];
    static volatile LONG state;             /* 0 not read yet, 1 on, 2 off */
    if (state == 0) {
        const char *e = getenv("RECOMP_FILE_TRACE");
        int i;
        if (e && *e && MultiByteToWideChar(CP_UTF8, 0, e, -1, text, 128)) {
            for (i = 0; text[i]; i++)
                text[i] = towlower(text[i]);
            s_ftrace_t0 = GetTickCount64();
            state = 1;
        } else {
            state = 2;
        }
    }
    return state == 1 ? text : NULL;
}

static int ftrace_match(const WCHAR *path)
{
    const WCHAR *want = ftrace_text();
    WCHAR low[MAX_PATH];
    int i;
    if (!want || !path)
        return 0;
    for (i = 0; path[i] && i < MAX_PATH - 1; i++)
        low[i] = towlower(path[i]);
    low[i] = 0;
    return wcsstr(low, want) != NULL;
}

/* keep: 1 = a handle the title gets (followed to its close), 0 = closed at once */
static void ftrace_open(const WCHAR *path, DWORD access, DWORD share, DWORD disp, HANDLE h,
                        DWORD err, const char *who, int keep)
{
    int i;
    if (!ftrace_match(path))
        return;
    fprintf(stderr, "[FILETRACE] t=%llu ms tid %lu %s %08X: open %S access %08lX share %lX"
            " disposition %lu -> ", GetTickCount64() - s_ftrace_t0, GetCurrentThreadId(), who,
            g_xbox_kernel_caller, path, access, share, disp);
    if (h == INVALID_HANDLE_VALUE)
        fprintf(stderr, "refused (win32 err=%lu)\n", err);
    else
        fprintf(stderr, "handle %p\n", (void *)h);
    fflush(stderr);
    if (h == INVALID_HANDLE_VALUE || !keep)
        return;
    AcquireSRWLockExclusive(&s_ftrace_lock);
    for (i = 0; i < FTRACE_MAX; i++) {
        if (!s_ftrace[i].h) {
            s_ftrace[i].h = h;
            s_ftrace[i].rd = s_ftrace[i].wr = 0;
            wcsncpy_s(s_ftrace[i].path, MAX_PATH, path, _TRUNCATE);
            InterlockedIncrement(&s_ftrace_n);
            break;
        }
    }
    ReleaseSRWLockExclusive(&s_ftrace_lock);
}

/* bytes moved through a traced handle: rd 1 = read, 0 = written */
static void ftrace_io(HANDLE h, ULONGLONG bytes, int rd)
{
    int i;
    if (!s_ftrace_n)
        return;
    AcquireSRWLockExclusive(&s_ftrace_lock);
    for (i = 0; i < FTRACE_MAX; i++)
        if (s_ftrace[i].h == h) {
            if (rd)
                s_ftrace[i].rd += bytes;
            else
                s_ftrace[i].wr += bytes;
            break;
        }
    ReleaseSRWLockExclusive(&s_ftrace_lock);
}

static void ftrace_close(HANDLE h)
{
    int i;
    if (!s_ftrace_n)
        return;
    AcquireSRWLockExclusive(&s_ftrace_lock);
    for (i = 0; i < FTRACE_MAX; i++)
        if (s_ftrace[i].h == h) {
            fprintf(stderr, "[FILETRACE] t=%llu ms tid %lu caller %08X: close handle %p %S"
                    " (read %llu, wrote %llu bytes)\n", GetTickCount64() - s_ftrace_t0,
                    GetCurrentThreadId(), g_xbox_kernel_caller, (void *)h, s_ftrace[i].path,
                    s_ftrace[i].rd, s_ftrace[i].wr);
            fflush(stderr);
            s_ftrace[i].h = NULL;
            InterlockedDecrement(&s_ftrace_n);
            break;
        }
    ReleaseSRWLockExclusive(&s_ftrace_lock);
}

int xbox_FileInUse(const char *xbox_path)
{
    WCHAR host[MAX_PATH];
    HANDLE h;
    DWORD err;

    if (!xbox_path || !xbox_translate_path(xbox_path, host, MAX_PATH))
        return 0;
    /* What a title's read-only open turns into (xbox_share_to_win32). */
    h = CreateFileW(host, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    ftrace_open(host, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, h, err, "xbox_FileInUse, caller", 0);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return 0;
    }
    return err == ERROR_SHARING_VIOLATION;
}

/* Translate an Xbox OBJECT_ATTRIBUTES path to a Win32 wide path */
static BOOL translate_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                               WCHAR* win_path, DWORD buf_size)
{
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path)
        return FALSE;
    if (ObjectAttributes->RootDirectory && xbox_path[0] != '\\' &&
        !(xbox_path[0] && xbox_path[1] == ':')) {
        /* XDeleteSaveGame opens each child relative to its save directory. */
        DWORD used = GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory,
            win_path, buf_size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!used || used >= buf_size || used + 1 >= buf_size) return FALSE;
        if (win_path[used - 1] != L'\\') win_path[used++] = L'\\';
        int count = xbox_guest_text_to_wide(xbox_path, -1,
            win_path + used, (int)(buf_size - used));
        return count != 0;
    }
    return xbox_translate_path(xbox_path, win_path, buf_size);
}

/* Open handles on partition device images (kernel_path.c), with the size of
 * the partition behind each. An image holds only what has been written to
 * it, so the size a title is told and where a read stops come from here, not
 * from the file. A handful at most are ever open; a full table only means a
 * handle answers like a plain file. */
#define MAX_PART_HANDLES 16
static struct { HANDLE h; ULONGLONG bytes; } s_part_handles[MAX_PART_HANDLES];
static SRWLOCK s_part_lock = SRWLOCK_INIT;

static void part_handle_add(HANDLE h, ULONGLONG bytes)
{
    int i;
    AcquireSRWLockExclusive(&s_part_lock);
    for (i = 0; i < MAX_PART_HANDLES; i++) {
        if (!s_part_handles[i].h) {
            s_part_handles[i].h = h;
            s_part_handles[i].bytes = bytes;
            break;
        }
    }
    ReleaseSRWLockExclusive(&s_part_lock);
}

static void part_handle_drop(HANDLE h)
{
    int i;
    AcquireSRWLockExclusive(&s_part_lock);
    for (i = 0; i < MAX_PART_HANDLES; i++)
        if (s_part_handles[i].h == h)
            s_part_handles[i].h = NULL;
    ReleaseSRWLockExclusive(&s_part_lock);
}

ULONGLONG xbox_PartitionHandleBytes(HANDLE h)
{
    ULONGLONG bytes = 0;
    int i;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    AcquireSRWLockShared(&s_part_lock);
    for (i = 0; i < MAX_PART_HANDLES; i++) {
        if (s_part_handles[i].h == h) {
            bytes = s_part_handles[i].bytes;
            break;
        }
    }
    ReleaseSRWLockShared(&s_part_lock);
    return bytes;
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    WCHAR win_path[MAX_PATH];
    HANDLE h;
    DWORD flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
    (void)AllocationSize;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    /* A partition device opened as a directory.
     *
     * The path layer maps \Device\Harddisk0\PartitionN to a PartitionN.img
     * backing file, but a title asking for free space opens the partition with
     * FILE_DIRECTORY_FILE | FILE_OPEN_FOR_FREE_SPACE_QUERY -- it wants the
     * volume, not the bytes. Opening a regular file as a directory fails, and
     * the title reads STATUS_OBJECT_PATH_NOT_FOUND as "no such volume".
     *
     * Half-Life 2's CRT probes partition0 this way during startup and treats
     * the failure as fatal. Redirecting to the directory that holds the image
     * gives a handle that is valid for exactly what the caller is going to do
     * with it, which is NtQueryVolumeInformationFile. */
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES &&
        !(GetFileAttributesW(win_path) & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR *slash = wcsrchr(win_path, L'\\');
        if (slash && slash != win_path) {
            *slash = 0;
            xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                     "NtCreateFile: directory open of a device image, "
                     "using its containing directory instead");
        }
    }

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            while (!CreateDirectoryW(win_path, NULL) && disk_full_again("create", 0))
                ;
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess, xbox_access_to_win32(DesiredAccess)), NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
    } else {
        if (CreateOptions & XBOX_FILE_NO_INTERMEDIATE_BUFFERING)
            flags_and_attrs |= FILE_FLAG_NO_BUFFERING;
        if (FileAttributes & XBOX_FILE_ATTRIBUTE_READONLY)
            flags_and_attrs |= FILE_ATTRIBUTE_READONLY;
        do
            h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
                xbox_share_to_win32(ShareAccess, xbox_access_to_win32(DesiredAccess)), NULL,
                xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
        while (h == INVALID_HANDLE_VALUE && disk_full_again("create", 0));
    }
    if (ftrace_text()) {
        const DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        ftrace_open(win_path, xbox_access_to_win32(DesiredAccess),
                    xbox_share_to_win32(ShareAccess, xbox_access_to_win32(DesiredAccess)),
                    CreateDisposition, h, err, "caller",
                    !(CreateOptions & XBOX_FILE_DIRECTORY_FILE));
        SetLastError(err);
    }

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
            fprintf(stderr, "[FILE] %S is in use (win32 err=%lu)\n", win_path, err);
            log_file_holders(win_path);
        }
        /* Kept for the caller's trace. An NTSTATUS says "it did not open";
         * only the Win32 error distinguishes a title probing for a file that
         * is genuinely absent from one it cannot open because this runtime
         * already holds it open with a share mode the second open forbids --
         * and those need opposite responses. */
        g_xbox_last_file_error = (uint32_t)err;
        /* A warning, not a compiled-out trace: a failed open is how a title
         * silently decides a volume or asset is missing, and in a Release
         * build that decision was invisible. */
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "NtCreateFile FAILED: %S (err=%u)", win_path, err);
        if (IoStatusBlock) {
            IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;
            IoStatusBlock->Information = 0;
        }
        switch (err) {
            case ERROR_FILE_NOT_FOUND: return STATUS_OBJECT_NAME_NOT_FOUND;
            case ERROR_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
            case ERROR_ACCESS_DENIED:  return STATUS_ACCESS_DENIED;
            case ERROR_ALREADY_EXISTS: return STATUS_OBJECT_NAME_COLLISION;
            default:                   return STATUS_UNSUCCESSFUL;
        }
    }

    *FileHandle = h;
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE)) {
        int part = xbox_partition_image_number(win_path);
        if (part)
            part_handle_add(h, xbox_partition_image_bytes(part));
        if (g_xbox_file_opened)
            g_xbox_file_opened(win_path, h);
    }
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %S -> handle=%p", win_path, h);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_read = 0;
    BOOL result;
    OVERLAPPED ov;
    ULONGLONG part_bytes = xbox_PartitionHandleBytes(FileHandle);
    LARGE_INTEGER start;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    start.QuadPart = 0;
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        start = *ByteOffset;
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, &ov);
    } else {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        if (part_bytes || g_xbox_file_read)
            SetFilePointerEx(FileHandle, zero, &start, FILE_CURRENT);
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, NULL);
    }

    /* A partition image holds only what has been written to it (kernel_path.c),
     * so the rest of the partition reads as zeros, as an untouched disk does,
     * up to the partition's end. */
    if (part_bytes && bytes_read < Length &&
        (result || GetLastError() == ERROR_HANDLE_EOF) &&
        (ULONGLONG)start.QuadPart + bytes_read < part_bytes) {
        ULONGLONG room = part_bytes - ((ULONGLONG)start.QuadPart + bytes_read);
        DWORD fill = Length - bytes_read;
        LARGE_INTEGER pos;
        if (fill > room)
            fill = (DWORD)room;
        memset((uint8_t *)Buffer + bytes_read, 0, fill);
        bytes_read += fill;
        pos.QuadPart = start.QuadPart + bytes_read;
        SetFilePointerEx(FileHandle, pos, NULL, FILE_BEGIN);
        result = TRUE;
    }

    if (result || GetLastError() == ERROR_HANDLE_EOF) {
        IoStatusBlock->Information = bytes_read;
        if (bytes_read == 0 && Length > 0) {
            IoStatusBlock->Status = STATUS_END_OF_FILE;
            return STATUS_END_OF_FILE;
        }
        if (g_xbox_file_read && bytes_read)
            g_xbox_file_read(FileHandle, (unsigned long long)start.QuadPart, Buffer,
                             bytes_read);
        ftrace_io(FileHandle, bytes_read, 1);
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, GetLastError());
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_written = 0, part;
    BOOL result;
    OVERLAPPED ov;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    if (g_xbox_file_write && Buffer && Length) {
        LARGE_INTEGER at;
        if (ByteOffset && ByteOffset->QuadPart >= 0) {
            at = *ByteOffset;
        } else {
            LARGE_INTEGER zero;
            zero.QuadPart = 0;
            if (!SetFilePointerEx(FileHandle, zero, &at, FILE_CURRENT))
                at.QuadPart = -1;
        }
        if (at.QuadPart >= 0)
            g_xbox_file_write(FileHandle, (unsigned long long)at.QuadPart, Buffer, Length);
    }

    /* Again while the drive is full and the project says so, and for the rest
     * of a write only part of which fitted. */
    do {
        part = 0;
        if (ByteOffset && ByteOffset->QuadPart >= 0) {
            ULARGE_INTEGER at;
            at.QuadPart = (ULONGLONG)ByteOffset->QuadPart + bytes_written;
            memset(&ov, 0, sizeof(ov));
            ov.Offset = at.LowPart;
            ov.OffsetHigh = at.HighPart;
            result = WriteFile(FileHandle, (const char *)Buffer + bytes_written,
                               Length - bytes_written, &part, &ov);
        } else {
            result = WriteFile(FileHandle, (const char *)Buffer + bytes_written,
                               Length - bytes_written, &part, NULL);
        }
        bytes_written += part;
    } while (result ? part && bytes_written < Length
                    : disk_full_again("write", Length - bytes_written));

    if (result) {
        ftrace_io(FileHandle, bytes_written, 0);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = bytes_written;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, GetLastError());
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        if (g_xbox_file_closed)
            g_xbox_file_closed(Handle);
        ftrace_close(Handle);
        xbox_dir_context_drop(Handle);
        part_handle_drop(Handle);
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    WCHAR win_path[MAX_PATH];
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %S", win_path);
    if (DeleteFileW(win_path))    return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->AllocationSize.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->AllocationSize.QuadPart + 4095) & ~4095LL;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            /* A partition image: the partition's size, not what is written. */
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->NumberOfLinks = fi.nNumberOfLinks;
            info->DeletePending = FALSE;
            info->Directory = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            LARGE_INTEGER pos, zero;
            zero.QuadPart = 0;
            if (!SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT))
                return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (!SetFilePointerEx(FileHandle, info->CurrentByteOffset, NULL, FILE_BEGIN)) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetFilePosition failed: offset=%lld err=%u",
                    (long long)info->CurrentByteOffset.QuadPart, GetLastError());
                return STATUS_UNSUCCESSFUL;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            LARGE_INTEGER cur, zero = {0};
            SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
            SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
            BOOL sized;
            do
                sized = SetEndOfFile(FileHandle);
            while (!sized && disk_full_again("resize", (unsigned long long)info->EndOfFile.QuadPart));
            if (!sized) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetEndOfFile failed: size=%lld err=%u",
                    (long long)info->EndOfFile.QuadPart, GetLastError());
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
                return STATUS_UNSUCCESSFUL;
            }
            if (cur.QuadPart <= info->EndOfFile.QuadPart)
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            /* Reserve space for a file. Halo's save path calls this before
             * writing, and an unimplemented class here returned
             * STATUS_NOT_IMPLEMENTED, which the title turned into DOS error
             * 317 and reported as "couldn't open or create saved game file".
             *
             * Same payload shape as EndOfFile: one LARGE_INTEGER. Windows
             * FileAllocationInfo is the direct equivalent; if the filesystem
             * declines it, fall back to setting the size, since the caller
             * only needs the space to exist. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            FILE_ALLOCATION_INFO fai;
            fai.AllocationSize = info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo,
                                            &fai, sizeof(fai))) {
                LARGE_INTEGER cur, zero = {0};
                SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
                SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
                SetEndOfFile(FileHandle);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            FILE_DISPOSITION_INFO fdi;
            fdi.DeleteFile = info->DeleteFile;
            if (!SetFileInformationByHandle(FileHandle, FileDispositionInfo, &fdi, sizeof(fdi)))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "SetFileDispositionInfo failed: err=%u", GetLastError());
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            FILETIME ct, at, wt;
            ct.dwLowDateTime = info->CreationTime.LowPart;
            ct.dwHighDateTime = info->CreationTime.HighPart;
            at.dwLowDateTime = info->LastAccessTime.LowPart;
            at.dwHighDateTime = info->LastAccessTime.HighPart;
            wt.dwLowDateTime = info->LastWriteTime.LowPart;
            wt.dwHighDateTime = info->LastWriteTime.HighPart;
            SetFileTime(FileHandle, &ct, &at, &wt);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    (void)FileHandle; (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            ULARGE_INTEGER free_bytes, total_bytes, total_free;
            if (GetDiskFreeSpaceExW(NULL, &free_bytes, &total_bytes, &total_free)) {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                info->TotalAllocationUnits.QuadPart = total_bytes.QuadPart / cs;
                info->AvailableAllocationUnits.QuadPart = free_bytes.QuadPart / cs;
            } else {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default: {
            /* A game can ask thousands of times a second (Conker polls class 1
             * while it waits in a load): a few lines, not a flood. */
            static int warned;
            if (warned < 3) {
                warned++;
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "NtQueryVolumeInformationFile: unhandled class %d%s", FsInformationClass,
                    warned == 3 ? " (not logged again)" : "");
            }
            return STATUS_NOT_IMPLEMENTED;
        }
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    FlushFileBuffers(FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    WCHAR win_path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;

    if (!GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        /* Keep the two apart. A missing leaf is NAME_NOT_FOUND (error 2); a
         * missing parent directory is PATH_NOT_FOUND (error 3). Titles build
         * directory trees with a recursive helper that probes attributes and
         * only creates the parent first on error 3 -- folding both into
         * NAME_NOT_FOUND makes it create the leaf alone, which then fails. */
        if (err == ERROR_FILE_NOT_FOUND)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        if (err == ERROR_PATH_NOT_FOUND)
            return STATUS_OBJECT_PATH_NOT_FOUND;
        return STATUS_UNSUCCESSFUL;
    }

    FileInformation->CreationTime.LowPart    = fad.ftCreationTime.dwLowDateTime;
    FileInformation->CreationTime.HighPart   = fad.ftCreationTime.dwHighDateTime;
    FileInformation->LastAccessTime.LowPart  = fad.ftLastAccessTime.dwLowDateTime;
    FileInformation->LastAccessTime.HighPart = fad.ftLastAccessTime.dwHighDateTime;
    FileInformation->LastWriteTime.LowPart   = fad.ftLastWriteTime.dwLowDateTime;
    FileInformation->LastWriteTime.HighPart  = fad.ftLastWriteTime.dwHighDateTime;
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    FileInformation->AllocationSize.QuadPart = (FileInformation->EndOfFile.QuadPart + 4095) & ~4095LL;
    FileInformation->FileAttributes = fad.dwFileAttributes;
    return STATUS_SUCCESS;
}

#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE file_handle;
    HANDLE find_handle;
    BOOL   first_done;
    WIN32_FIND_DATAW find_data;
    /* With g_xbox_dir_entry_redirect: the host folder listed, and the
     * title's pattern, matched against the names the title sees ("" = all). */
    WCHAR  dir[MAX_PATH];
    char   pattern[MAX_PATH];
} DIR_CONTEXT;

/* A project may set this to show a host folder's entries to the title under
 * other names (kernel.h). NULL by default. */
int (*g_xbox_dir_entry_redirect)(const WCHAR *host_dir, const WCHAR *host_name,
                                 char *guest_name, DWORD buf_size) = NULL;

/* The title's FATX wildcard pattern (* and ?, any case) against a name. */
static BOOL dir_pattern_match(const char *pat, const char *name)
{
    if (!*pat)
        return !*name;
    if (*pat == '*')
        return dir_pattern_match(pat + 1, name)
               || (*name && dir_pattern_match(pat, name + 1));
    if (!*name)
        return FALSE;
    if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*name))
        return FALSE;
    return dir_pattern_match(pat + 1, name + 1);
}

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

static DIR_CONTEXT* find_or_create_dir_context(HANDLE FileHandle, BOOL create)
{
    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle && s_dir_contexts[i].find_handle != NULL) {
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    if (!create) { LeaveCriticalSection(&s_dir_cs); return NULL; }
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].find_handle == NULL) {
            s_dir_contexts[i].file_handle = FileHandle;
            s_dir_contexts[i].first_done = FALSE;
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    LeaveCriticalSection(&s_dir_cs);
    return NULL;
}

/* A closed directory handle takes its enumeration with it. Host handle values
 * are reused, and a search abandoned part-way (a title that stops at the first
 * match) otherwise carried on under the next directory opened at the same
 * value: its first answer was the old search's next entry. */
void xbox_dir_context_drop(HANDLE FileHandle)
{
    if (!s_dir_cs_init)
        return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            if (s_dir_contexts[i].find_handle &&
                s_dir_contexts[i].find_handle != INVALID_HANDLE_VALUE)
                FindClose(s_dir_contexts[i].find_handle);
            s_dir_contexts[i].find_handle = NULL;
            s_dir_contexts[i].file_handle = NULL;
            s_dir_contexts[i].first_done = FALSE;
        }
    }
    LeaveCriticalSection(&s_dir_cs);
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    DIR_CONTEXT* ctx;
    PXBOX_FILE_DIRECTORY_INFORMATION entry;
    (void)Event; (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    ctx = find_or_create_dir_context(FileHandle, TRUE);
    if (!ctx)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (RestartScan || !ctx->first_done) {
        if (ctx->find_handle && ctx->find_handle != INVALID_HANDLE_VALUE) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
        }
        WCHAR search_path[MAX_PATH];
        WCHAR dir_path[MAX_PATH];
        DWORD path_len = GetFinalPathNameByHandleW(FileHandle, dir_path, MAX_PATH,
                                                   FILE_NAME_NORMALIZED);
        if (path_len == 0 || path_len >= MAX_PATH) {
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        WCHAR* clean_path = dir_path;
        if (wcsncmp(clean_path, L"\\\\?\\", 4) == 0)
            clean_path += 4;
        ctx->pattern[0] = '\0';
        wcscpy_s(ctx->dir, MAX_PATH, clean_path);
        if (g_xbox_dir_entry_redirect) {
            /* The host names may differ from the title's: list everything
             * and match the pattern against the title's names below. */
            if (FileName && FileName->Buffer && FileName->Length < MAX_PATH) {
                memcpy(ctx->pattern, FileName->Buffer, FileName->Length);
                ctx->pattern[FileName->Length] = '\0';
            }
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        } else if (FileName && FileName->Buffer) {
            WCHAR pattern_wide[MAX_PATH];
            xbox_guest_text_to_wide(FileName->Buffer, FileName->Length,
                                    pattern_wide, MAX_PATH);
            pattern_wide[FileName->Length] = L'\0';
            swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, pattern_wide);
        } else {
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        }
        ctx->find_handle = FindFirstFileW(search_path, &ctx->find_data);
        if (ctx->find_handle == INVALID_HANDLE_VALUE) {
            ctx->find_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        ctx->first_done = TRUE;
    } else {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    /* FATX enumeration never exposes the host's dot directories; with the
     * entry redirect, entries the pattern doesn't match are skipped too. */
    char filename_ansi[MAX_PATH];
    int name_len;
    for (;;) {
        BOOL dot = !wcscmp(ctx->find_data.cFileName, L".") ||
                   !wcscmp(ctx->find_data.cFileName, L"..");
        if (!dot) {
            /* > 0: listed under the name written; 0: under its own name;
             * < 0: hidden from the title (kernel.h). */
            int shown = g_xbox_dir_entry_redirect
                ? g_xbox_dir_entry_redirect(ctx->dir, ctx->find_data.cFileName,
                                            filename_ansi, MAX_PATH)
                : 0;
            if (shown == 0)
                xbox_guest_text_from_wide(ctx->find_data.cFileName, -1,
                                          filename_ansi, MAX_PATH);
            if (shown >= 0
                && (!ctx->pattern[0] || dir_pattern_match(ctx->pattern, filename_ansi)))
                break;
        }
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);
    name_len = (int)strlen(filename_ansi);

    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    entry->CreationTime.LowPart   = ctx->find_data.ftCreationTime.dwLowDateTime;
    entry->CreationTime.HighPart  = ctx->find_data.ftCreationTime.dwHighDateTime;
    entry->LastAccessTime.LowPart = ctx->find_data.ftLastAccessTime.dwLowDateTime;
    entry->LastAccessTime.HighPart = ctx->find_data.ftLastAccessTime.dwHighDateTime;
    entry->LastWriteTime.LowPart  = ctx->find_data.ftLastWriteTime.dwLowDateTime;
    entry->LastWriteTime.HighPart = ctx->find_data.ftLastWriteTime.dwHighDateTime;
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = ((LONGLONG)ctx->find_data.nFileSizeHigh << 32) | ctx->find_data.nFileSizeLow;
    entry->AllocationSize.QuadPart = (entry->EndOfFile.QuadPart + 4095) & ~4095LL;
    entry->FileAttributes = ctx->find_data.dwFileAttributes;
    entry->FileNameLength = name_len;
    {
        ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
        if (name_len > 0 && (header_size + name_len) <= Length)
            memcpy(entry->FileName, filename_ansi, name_len);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = header_size + name_len;
    }
    return STATUS_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  POSIX backend  =================================== */
/* ======================================================================== */

/* No share modes here: an open is never refused because the file is in use. */
int xbox_FileInUse(const char *xbox_path)
{
    (void)xbox_path;
    return 0;
}

/* Convert Xbox access mask + disposition to POSIX open() flags. */
static int posix_open_flags(ACCESS_MASK access, ULONG disposition)
{
    int wantWrite = (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL |
                               XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA)) != 0;
    int rw = wantWrite ? O_RDWR : O_RDONLY;
    int extra;

    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:    extra = O_CREAT | O_TRUNC; break;
        case XBOX_FILE_OPEN:         extra = 0;                 break;
        case XBOX_FILE_CREATE:       extra = O_CREAT | O_EXCL;  break;
        case XBOX_FILE_OPEN_IF:      extra = O_CREAT;           break;
        case XBOX_FILE_OVERWRITE:    extra = O_TRUNC;           break;
        case XBOX_FILE_OVERWRITE_IF: extra = O_CREAT | O_TRUNC; break;
        default:                     extra = 0;                 break;
    }
    /* O_TRUNC / O_CREAT imply write intent */
    if ((extra & (O_TRUNC | O_CREAT)) && rw == O_RDONLY)
        rw = O_RDWR;
    if (access & XBOX_FILE_APPEND_DATA)
        extra |= O_APPEND;
    return rw | extra;
}

static void unix_to_filetime(time_t sec, long nsec, LARGE_INTEGER* out)
{
    /* 100-ns ticks since 1601-01-01 */
    ULONGLONG t = 116444736000000000ULL
                + (ULONGLONG)sec * 10000000ULL
                + (ULONGLONG)nsec / 100ULL;
    out->LowPart  = (DWORD)(t & 0xFFFFFFFFULL);
    out->HighPart = (LONG)(t >> 32);
}

static ULONG mode_to_xbox_attrs(mode_t m)
{
    ULONG a = 0;
    if (S_ISDIR(m))      a |= XBOX_FILE_ATTRIBUTE_DIRECTORY;
    if (!(m & S_IWUSR))  a |= XBOX_FILE_ATTRIBUTE_READONLY;
    if (a == 0)          a = XBOX_FILE_ATTRIBUTE_NORMAL;
    return a;
}

/* 1 when the directory holding host_path exists. After sp00nznet/xboxrecomp
 * v0.17 (MIT); static here: NtCreateFile and NtQueryFullAttributesFile tell a
 * missing folder (PATH_NOT_FOUND) from a missing file (NAME_NOT_FOUND) by it. */
static int xbox_host_parent_exists(const char *host_path)
{
    char dir[MAX_PATH];
    const char *cut;
    struct stat st;

    if (!host_path)
        return 0;
    cut = strrchr(host_path, '/');
    if (!cut || cut == host_path || (size_t)(cut - host_path) >= sizeof dir)
        return 0;
    memcpy(dir, host_path, (size_t)(cut - host_path));
    dir[cut - host_path] = '\0';
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

static NTSTATUS errno_to_status(int e)
{
    switch (e) {
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case ENOMEM:  return STATUS_NO_MEMORY;
        default:      return STATUS_UNSUCCESSFUL;
    }
}

/* Handles on partition images and the partition's size, as on Windows: the
 * image holds only what was written, the size queries answer the partition's
 * size and a read past the image's end returns zeros. */
#include <pthread.h>
#define MAX_PART_HANDLES 16
static struct { HANDLE h; ULONGLONG bytes; } s_part_handles[MAX_PART_HANDLES];
static pthread_mutex_t s_part_lock = PTHREAD_MUTEX_INITIALIZER;

static void part_handle_add(HANDLE h, ULONGLONG bytes)
{
    pthread_mutex_lock(&s_part_lock);
    for (int i = 0; i < MAX_PART_HANDLES; i++)
        if (!s_part_handles[i].h) {
            s_part_handles[i].h = h;
            s_part_handles[i].bytes = bytes;
            break;
        }
    pthread_mutex_unlock(&s_part_lock);
}

static void part_handle_drop(HANDLE h)
{
    pthread_mutex_lock(&s_part_lock);
    for (int i = 0; i < MAX_PART_HANDLES; i++)
        if (s_part_handles[i].h == h)
            s_part_handles[i].h = NULL;
    pthread_mutex_unlock(&s_part_lock);
}

ULONGLONG xbox_PartitionHandleBytes(HANDLE h)
{
    ULONGLONG bytes = 0;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    pthread_mutex_lock(&s_part_lock);
    for (int i = 0; i < MAX_PART_HANDLES; i++)
        if (s_part_handles[i].h == h) {
            bytes = s_part_handles[i].bytes;
            break;
        }
    pthread_mutex_unlock(&s_part_lock);
    return bytes;
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    char host_path[MAX_PATH];
    (void)AllocationSize; (void)FileAttributes; (void)ShareAccess;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    /* A partition device opened as a directory (a free-space query): its
     * image's folder, as on Windows. */
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        struct stat dst;
        char *slash;
        if (stat(host_path, &dst) == 0 && !S_ISDIR(dst.st_mode)
                && (slash = strrchr(host_path, '/')) != NULL && slash != host_path)
            *slash = '\0';
    }

    int fd;
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            while (mkdir(host_path, 0755) != 0 && disk_full_again("create", 0))
                ;                     /* EEXIST is fine */
        fd = open(host_path, O_RDONLY | O_DIRECTORY);
    } else {
        do
            fd = open(host_path, posix_open_flags(DesiredAccess, CreateDisposition), 0644);
        while (fd < 0 && disk_full_again("create", 0));
    }

    if (fd < 0) {
        int e = errno;
        XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile FAILED: %s (errno=%d)", host_path, e);
        /* The host side of a failed open (the bridge's [FILE] line follows with
         * the status): which file on this disk, and why. Win32's codes for the
         * two the bridge names, as the Windows backend leaves them. */
        fprintf(stderr, "  [FILE] %s: %s\n", host_path, strerror(e));
        /* A missing folder on the way is PATH_NOT_FOUND (error 3), a missing
         * file in a folder that exists NAME_NOT_FOUND (error 2), as NT and the
         * Windows backend tell them apart; POSIX says ENOENT for both. Titles
         * act on the difference: Conker asks for a character's package
         * (aid\zpackage\characters\<name>\...) first and, on error 3, for its
         * loose model; on error 2 it halts (the Vampire Rat cheat's bat). */
        NTSTATUS st = (e == ENOENT && !xbox_host_parent_exists(host_path))
                    ? STATUS_OBJECT_PATH_NOT_FOUND : errno_to_status(e);
        g_xbox_last_file_error = st == STATUS_OBJECT_PATH_NOT_FOUND ? 3u
                               : e == ENOENT ? 2u : (uint32_t)(10000 + e);
        if (IoStatusBlock) {
            IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;  /* as the Windows backend */
            IoStatusBlock->Information = 0;
        }
        return st;
    }

    *FileHandle = w32_open_handle(fd, host_path);
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE)) {
        int part = xbox_partition_image_number(host_path);
        if (part)
            part_handle_add(*FileHandle, xbox_partition_image_bytes(part));
        if (g_xbox_file_opened)
            g_xbox_file_opened(host_path, *FileHandle);
    }
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %s -> handle=%p", host_path, *FileHandle);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

    ULONGLONG part_bytes = xbox_PartitionHandleBytes(FileHandle);
    off_t start = (part_bytes || g_xbox_file_read) ? lseek(fd, 0, SEEK_CUR) : 0;
    ssize_t n = read(fd, Buffer, Length);
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }
    /* A partition image: the rest of the partition reads as zeros. */
    if (part_bytes && start >= 0 && (size_t)n < Length
            && (ULONGLONG)start + (ULONGLONG)n < part_bytes) {
        ULONGLONG room = part_bytes - ((ULONGLONG)start + (ULONGLONG)n);
        size_t fill = Length - (size_t)n;
        if (fill > room)
            fill = (size_t)room;
        memset((uint8_t *)Buffer + n, 0, fill);
        n += (ssize_t)fill;
        lseek(fd, start + n, SEEK_SET);
    }

    IoStatusBlock->Information = (ULONG_PTR)n;
    if (n == 0 && Length > 0) {
        IoStatusBlock->Status = STATUS_END_OF_FILE;
        return STATUS_END_OF_FILE;
    }
    if (g_xbox_file_read && n > 0 && start >= 0)
        g_xbox_file_read(FileHandle, (unsigned long long)start, Buffer, (unsigned long)n);
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

    /* Before the write, as on Windows: the hook may change the bytes. */
    if (g_xbox_file_write && Buffer && Length) {
        off_t at = lseek(fd, 0, SEEK_CUR);
        if (at >= 0)
            g_xbox_file_write(FileHandle, (unsigned long long)at, Buffer, Length);
    }

    /* A drive that fills up takes part of a write and refuses the rest: again
     * for the rest, as on Windows. */
    size_t done = 0;
    ssize_t n;
    do {
        n = write(fd, (const char *)Buffer + done, Length - done);
        if (n > 0)
            done += (size_t)n;
    } while (n < 0 ? disk_full_again("write", Length - done) : n > 0 && done < Length);
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)done;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        if (g_xbox_file_closed)
            g_xbox_file_closed(Handle);
        part_handle_drop(Handle);
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %s", host_path);
    if (unlink(host_path) == 0) return STATUS_SUCCESS;
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    struct stat st;
    if (FileInformationClass != XboxFilePositionInformation) {
        if (fstat(fd, &st) != 0)
            return STATUS_UNSUCCESSFUL;
    }

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            info->EndOfFile.QuadPart = st.st_size;
            /* A partition image: the partition's size, not what is written. */
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->NumberOfLinks = (ULONG)st.st_nlink;
            info->DeletePending = FALSE;
            info->Directory = S_ISDIR(st.st_mode) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            off_t pos = lseek(fd, 0, SEEK_CUR);
            if (pos < 0) return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset.QuadPart = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = st.st_size;
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (lseek(fd, (off_t)info->CurrentByteOffset.QuadPart, SEEK_SET) < 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            int sized;
            do
                sized = ftruncate(fd, (off_t)info->EndOfFile.QuadPart) == 0;
            while (!sized && disk_full_again("resize", (unsigned long long)info->EndOfFile.QuadPart));
            if (!sized)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            /* POSIX: unlinking an open file removes it on last close -- this
             * matches NT "delete on close" semantics exactly. */
            if (info->DeleteFile) {
                const char* p = w32_handle_path(FileHandle);
                if (p) unlink(p);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation:
            /* Setting file times is non-essential for the game; accept it. */
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            struct statvfs vfs;
            int fd = w32_handle_fd(FileHandle);
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
            if (fd >= 0 && fstatvfs(fd, &vfs) == 0) {
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                ULONGLONG total = (ULONGLONG)vfs.f_blocks * vfs.f_frsize;
                ULONGLONG avail = (ULONGLONG)vfs.f_bavail * vfs.f_frsize;
                info->TotalAllocationUnits.QuadPart = total / cs;
                info->AvailableAllocationUnits.QuadPart = avail / cs;
            } else {
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default: {
            /* A game can ask thousands of times a second (Conker polls class 1
             * while it waits in a load): a few lines, not a flood. */
            static int warned;
            if (warned < 3) {
                warned++;
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "NtQueryVolumeInformationFile: unhandled class %d%s", FsInformationClass,
                    warned == 3 ? " (not logged again)" : "");
            }
            return STATUS_NOT_IMPLEMENTED;
        }
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    int fd = w32_handle_fd(FileHandle);
    if (fd >= 0) fsync(fd);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    char host_path[MAX_PATH];
    struct stat st;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (stat(host_path, &st) != 0) {
        /* A missing parent is PATH_NOT_FOUND, as NtCreateFile reports it and
         * as the console does: Conker's "create directory with parents"
         * recurses only on that error. After Txukie/xboxrecomp-conker patch
         * 0004 (MIT). */
        int e = errno;
        if (e == ENOTDIR || (e == ENOENT && !xbox_host_parent_exists(host_path)))
            return STATUS_OBJECT_PATH_NOT_FOUND;
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    unix_to_filetime(st.st_ctime, 0, &FileInformation->CreationTime);
    unix_to_filetime(st.st_atime, 0, &FileInformation->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &FileInformation->LastWriteTime);
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = st.st_size;
    FileInformation->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    FileInformation->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return STATUS_SUCCESS;
}

/* Directory enumeration state, keyed by the directory's Nt handle. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE handle;
    DIR*   dir;
    char   pattern[64];
    char   real[MAX_PATH];  /* the folder's realpath, for g_xbox_dir_entry_redirect */
} DIR_CONTEXT;

/* As on Windows (kernel.h): a project shows a host folder's entries to the
 * title under other names; the title's pattern is then matched against
 * those names. NULL by default. */
int (*g_xbox_dir_entry_redirect)(const char *host_dir, const char *host_name,
                                 char *guest_name, DWORD buf_size) = NULL;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    (void)Event; (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);

    /* Locate or create the per-handle enumeration context. */
    DIR_CONTEXT* ctx = NULL;
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].handle == FileHandle) { ctx = &s_dir_contexts[i]; break; }
    if (!ctx) {
        for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
            if (s_dir_contexts[i].handle == NULL) { ctx = &s_dir_contexts[i]; break; }
        if (!ctx) { LeaveCriticalSection(&s_dir_cs); return STATUS_INSUFFICIENT_RESOURCES; }
        ctx->handle = FileHandle;
        ctx->dir = NULL;
    }

    if (RestartScan || ctx->dir == NULL) {
        if (ctx->dir) { closedir(ctx->dir); ctx->dir = NULL; }
        const char* dpath = w32_handle_path(FileHandle);
        if (!dpath) { LeaveCriticalSection(&s_dir_cs); return STATUS_UNSUCCESSFUL; }
        ctx->dir = opendir(dpath);
        if (!ctx->dir) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        {
            char real[PATH_MAX];
            snprintf(ctx->real, sizeof ctx->real, "%s", realpath(dpath, real) ? real : dpath);
        }
        if (FileName && FileName->Buffer && FileName->Length > 0) {
            USHORT n = FileName->Length;
            if (n >= sizeof(ctx->pattern)) n = sizeof(ctx->pattern) - 1;
            memcpy(ctx->pattern, FileName->Buffer, n);
            ctx->pattern[n] = '\0';
        } else {
            strcpy(ctx->pattern, "*");
        }
    }

    /* Advance to the next entry matching the search pattern (against the
     * name the title sees, when the entry redirect gives one). */
    struct dirent* de;
    const char* dpath = w32_handle_path(FileHandle);
    struct stat st;
    char shown[MAX_PATH];
    for (;;) {
        de = readdir(ctx->dir);
        if (!de) {
            closedir(ctx->dir);
            ctx->dir = NULL;
            ctx->handle = NULL;
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        /* > 0: listed under the name written; 0: under its own name;
         * < 0: hidden from the title (kernel.h), as on Windows. */
        int listed = g_xbox_dir_entry_redirect
            ? g_xbox_dir_entry_redirect(ctx->real, de->d_name, shown, sizeof shown)
            : 0;
        if (listed < 0)
            continue;
        if (listed == 0)
            snprintf(shown, sizeof shown, "%s", de->d_name);
        if (fnmatch(ctx->pattern, shown, FNM_CASEFOLD) == 0)
            break;
    }

    char full[MAX_PATH];
    snprintf(full, sizeof(full), "%s/%s", dpath ? dpath : ".", de->d_name);
    if (stat(full, &st) != 0)
        memset(&st, 0, sizeof(st));
    LeaveCriticalSection(&s_dir_cs);

    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);

    int name_len = (int)strlen(shown);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(st.st_ctime, 0, &entry->CreationTime);
    unix_to_filetime(st.st_atime, 0, &entry->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = st.st_size;
    entry->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    entry->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    entry->FileNameLength = name_len;

    ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
    if (name_len > 0 && (header_size + (ULONG)name_len) <= Length)
        memcpy(entry->FileName, shown, name_len);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = header_size + name_len;
    return STATUS_SUCCESS;
}

#endif /* _WIN32 */

/* ======================================================================== */
/* ====================  Platform-independent  ============================ */
/* ======================================================================== */

NTSTATUS __stdcall xbox_NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG ShareAccess, ULONG OpenOptions)
{
    /* NtOpenFile is NtCreateFile with FILE_OPEN disposition */
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes,
        IoStatusBlock, NULL, 0, ShareAccess, XBOX_FILE_OPEN, OpenOptions);
}

NTSTATUS __stdcall xbox_IoCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG Disposition, ULONG CreateOptions, ULONG Options)
{
    (void)Options;
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
        AllocationSize, FileAttributes, ShareAccess, Disposition, CreateOptions);
}

NTSTATUS __stdcall xbox_NtFsControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG FsControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtFsControlFile(0x%X) - stub", FsControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtDeviceIoControlFile(0x%X) - stub", IoControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtOpenSymbolicLinkObject(
    PHANDLE LinkHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    /*
     * Xbox uses symbolic links for drive-letter mapping (D: -> \Device\CdRom0).
     * Path translation handles this transparently, so return a dummy handle.
     */
    if (LinkHandle)
        *LinkHandle = (HANDLE)(ULONG_PTR)0xDEAD0001;
    XBOX_TRACE(XBOX_LOG_FILE, "NtOpenSymbolicLinkObject(%s) - stub",
        get_xbox_path(ObjectAttributes) ? get_xbox_path(ObjectAttributes) : "?");
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQuerySymbolicLinkObject(
    HANDLE LinkHandle, PXBOX_ANSI_STRING LinkTarget, PULONG ReturnedLength)
{
    (void)LinkHandle;
    const char* target = "\\Device\\CdRom0";
    if (LinkTarget && LinkTarget->Buffer) {
        USHORT len = (USHORT)strlen(target);
        if (len < LinkTarget->MaximumLength) {
            memcpy(LinkTarget->Buffer, target, len + 1);
            LinkTarget->Length = len;
        }
    }
    if (ReturnedLength)
        *ReturnedLength = (ULONG)strlen(target);
    return STATUS_SUCCESS;
}
