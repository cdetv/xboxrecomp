/* Directory listing with g_xbox_dir_entry_redirect: an entry the redirect
 * renames shows under its new name (and the title's pattern is matched
 * against that name), one it leaves alone shows under its own, and one it
 * answers with a negative value is left out of the listing altogether, also
 * when it is the first or the last entry found. Asset-free, Windows and POSIX;
 * the real NtQueryDirectoryFile thunk (ordinal 207) through a synthetic guest
 * stack, as tests/kernel_directory does. */
#include "../../src/kernel/kernel_file.c"
#include "xbox_memory_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
/* POSIX: the redirect takes UTF-8 names, folders list in readdir's order and
 * the compat layer has no MSVC CRT _s calls. */
#define strcpy_s(d, n, s) snprintf((d), (n), "%s", (s))
#define strcat_s(d, n, s) strncat((d), (s), (n) - strlen(d) - 1)
#ifndef FILE_LIST_DIRECTORY
#define FILE_LIST_DIRECTORY 0x0001
#endif
#define SEP "/"
#else
#define SEP "\\"
#endif
typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
void *recomp_lookup(ULONG a) { (void)a; abort(); }
void *recomp_lookup_manual(ULONG a) { (void)a; abort(); }
static uint8_t *mem;

/* Names with Hidden left out, Renamed shown as AAAA00000001, the rest as they are. */
#ifdef _WIN32
static int redirect(const WCHAR *dir, const WCHAR *name, char *guest, DWORD n)
{
    (void)dir;
    if (wcsstr(name, L"Hidden"))
        return -1;
    if (!wcscmp(name, L"Renamed")) {
        strcpy_s(guest, n, "AAAA00000001");
        return 1;
    }
    return 0;
}
#else
static int redirect(const char *dir, const char *name, char *guest, DWORD n)
{
    (void)dir;
    if (strstr(name, "Hidden"))
        return -1;
    if (!strcmp(name, "Renamed")) {
        strcpy_s(guest, n, "AAAA00000001");
        return 1;
    }
    return 0;
}
#endif

/* One query (ordinal 207): handle, pattern (NULL = none), RestartScan. The
 * entry's name into out; the status. */
#ifndef _WIN32
/* POSIX: a host handle is a 64-bit pointer the guest stack can't carry (the
 * bridge hands the title 32-bit tokens), so the call goes to the kernel
 * function itself; the listing code under test is the same. */
static uint32_t query(HANDLE h, const char *pattern, unsigned restart, char *out, size_t n)
{
    XBOX_IO_STATUS_BLOCK iosb;
    XBOX_ANSI_STRING pat;
    XBOX_FILE_DIRECTORY_INFORMATION *e = (void *)(mem + 0x31000);
    NTSTATUS st;
    if (pattern) {
        pat.Buffer = (PCHAR)pattern;
        pat.Length = (USHORT)strlen(pattern);
        pat.MaximumLength = pat.Length + 1;
    }
    memset(mem + 0x31000, 0, 512);
    st = xbox_NtQueryDirectoryFile(h, NULL, NULL, NULL, &iosb, e, 512,
                                   XboxFileDirectoryInformation,
                                   pattern ? &pat : NULL, (BOOLEAN)restart);
    out[0] = 0;
    if (!st && e->FileNameLength < n) {
        memcpy(out, e->FileName, e->FileNameLength);
        out[e->FileNameLength] = 0;
    }
    return (uint32_t)st;
}
#else
static uint32_t query(HANDLE h, const char *pattern, unsigned restart, char *out, size_t n)
{
    uint32_t *sp = (uint32_t *)(mem + 0x20000);
    XBOX_FILE_DIRECTORY_INFORMATION *e = (void *)(mem + 0x31000);
    memset(sp, 0, 64);
    sp[0] = 0xBEEF0001;
    sp[1] = (uint32_t)(uintptr_t)h; sp[5] = 0x30000; sp[6] = 0x31000;
    sp[7] = 512; sp[8] = 1; sp[9] = pattern ? 0x32000 : 0; sp[10] = restart;
    if (pattern) {
        *(uint16_t *)(mem + 0x32000) = (uint16_t)strlen(pattern);
        *(uint16_t *)(mem + 0x32002) = (uint16_t)strlen(pattern) + 1;
        *(uint32_t *)(mem + 0x32004) = 0x32100;
        strcpy((char *)mem + 0x32100, pattern);
    }
    memset(mem + 0x31000, 0, 512);
    g_esp = 0x20000;
    recomp_lookup_kernel(*(uint32_t *)(mem + 0x10000))();
    out[0] = 0;
    if (!g_eax && e->FileNameLength < n) {
        memcpy(out, e->FileName, e->FileNameLength);
        out[e->FileNameLength] = 0;
    }
    return g_eax;
}
#endif

/* Every name the title sees for pattern, joined by spaces in listing order. */
static void list(HANDLE h, const char *pattern, char *all, size_t n)
{
    char name[300];
    all[0] = 0;
    for (unsigned i = 0; i < 16 && !query(h, pattern, i == 0, name, sizeof name); i++) {
        if (all[0])
            strcat_s(all, n, " ");
        strcat_s(all, n, name);
    }
}

static int has(const char *all, const char *name)
{
    size_t k = strlen(name);
    for (const char *p = all; (p = strstr(p, name)); p += k)
        if ((p == all || p[-1] == ' ') && (p[k] == ' ' || !p[k]))
            return 1;
    return 0;
}

int main(void)
{
    static const char *const dirs[] = { "Hidden0", "Kept", "Renamed", "ZZHidden" };
    char root[MAX_PATH], path[MAX_PATH], sub[MAX_PATH], all[600];
    HANDLE h;
    int ok = 1;

    GetTempPathA(MAX_PATH, root);
    sprintf(path, "%sdir-hide-test-%lu", root, (unsigned long)GetCurrentProcessId());
    if (!CreateDirectoryA(path, NULL))
        return 10;
    for (int i = 0; i < 4; i++) {
        sprintf(sub, "%s" SEP "%s", path, dirs[i]);
        CreateDirectoryA(sub, NULL);
    }
    h = CreateFileA(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE
                    | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
#ifdef _WIN32
    if (h == INVALID_HANDLE_VALUE || (uintptr_t)h > UINT32_MAX)
#else
    if (h == INVALID_HANDLE_VALUE)
#endif
        return 11;
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem)
        return 12;
    g_xbox_mem_offset = (ptrdiff_t)mem;
    *(uint32_t *)(mem + 0x10000) = 0x800000CF;
    xbox_path_init(path, NULL);
    xbox_kernel_set_thunk_address(0x10000, 1);
    xbox_kernel_bridge_init();

    /* Without the redirect: all four. */
    list(h, "*", all, sizeof all);
    if (!has(all, "Hidden0") || !has(all, "ZZHidden") || !has(all, "Kept") || !has(all, "Renamed")) {
        fprintf(stderr, "FAIL no redirect: \"%s\"\n", all);
        ok = 0;
    }
    g_xbox_dir_entry_redirect = redirect;
    list(h, "*", all, sizeof all);
#ifdef _WIN32
    if (strcmp(all, "Kept AAAA00000001")) {     /* (NTFS lists by name) */
#else
    if (strlen(all) != strlen("Kept AAAA00000001") || !has(all, "Kept")
        || !has(all, "AAAA00000001")) {         /* (readdir's own order) */
#endif
        fprintf(stderr, "FAIL with the redirect, *: \"%s\"\n", all);
        ok = 0;
    }
    list(h, NULL, all, sizeof all);
    if (has(all, "Hidden0") || has(all, "ZZHidden") || !has(all, "Kept")) {
        fprintf(stderr, "FAIL with the redirect, no pattern: \"%s\"\n", all);
        ok = 0;
    }
    list(h, "Hid*", all, sizeof all);
    if (all[0]) {
        fprintf(stderr, "FAIL Hid* found hidden entries: \"%s\"\n", all);
        ok = 0;
    }
    list(h, "AAAA*", all, sizeof all);
    if (strcmp(all, "AAAA00000001")) {
        fprintf(stderr, "FAIL AAAA*: \"%s\"\n", all);
        ok = 0;
    }
    xbox_NtClose(h);
    for (int i = 0; i < 4; i++) {
        sprintf(sub, "%s" SEP "%s", path, dirs[i]);
        RemoveDirectoryA(sub);
    }
    RemoveDirectoryA(path);
    VirtualFree(mem, 0, MEM_RELEASE);
    if (!ok)
        return 1;
    puts("PASS: hidden entries left out (first, last, any pattern), renamed and kept ones listed");
    return 0;
}
