/* shader_pack.c: loose files packed, read back (from memory and from the file), touched, pruned, a damaged record
 * left out. Each stage runs in a process of its own (the packs are read once per process). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shader_pack.h"

static char s_dir[MAX_PATH];
static int s_bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_bad++; } } while (0)

static size_t size_of(unsigned i) { return 100 + i * 37 % 5000; }
static uint8_t byte_of(unsigned i, size_t at) { return (uint8_t)(i * 7 + at * 13 + (at >> 8)); }

static void loose(unsigned i, const char *ext)
{
    char p[MAX_PATH];
    FILE *f;
    snprintf(p, sizeof p, "%s\\%016llX.%s", s_dir, 0x1000ull * (i * 2654435761u) + i, ext);
    f = fopen(p, "wb");
    for (size_t k = 0; k < size_of(i); k++)
        fputc(byte_of(i, k), f);
    fclose(f);
}

static int same(int kind, unsigned i)
{
    size_t n = 0;
    uint8_t *d = (uint8_t *)shader_pack_get(kind, 0x1000ull * (i * 2654435761u) + i, &n);
    int ok = d && n == size_of(i);
    for (size_t k = 0; ok && k < n; k++)
        ok = d[k] == byte_of(i, k);
    free(d);
    return ok;
}

static unsigned files(const char *pat)
{
    char p[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    unsigned n = 0;
    snprintf(p, sizeof p, "%s\\%s", s_dir, pat);
    if ((h = FindFirstFileA(p, &fd)) == INVALID_HANDLE_VALUE)
        return 0;
    do n++; while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

static int stage(int s)
{
    unsigned i;
    char p[MAX_PATH];
    FILE *f;
    switch (s) {
    case 1:                             /* nothing there, then a merge */
        CHECK(!shader_pack_count(0) && !same(0, 1));
        for (i = 0; i < 300; i++) loose(i, "vso");
        for (i = 0; i < 20; i++) loose(i, "cso");
        CHECK(shader_pack_merge(64) == 300);
        CHECK(files("*.vso") == 0 && files("*.cso") == 20 && shader_pack_count(0) == 300);
        for (i = 0; i < 300; i++) CHECK(same(0, i));
        break;
    case 2:                             /* read back, dropped, more added */
        CHECK(shader_pack_count(0) == 300);
        for (i = 0; i < 300; i++) CHECK(same(0, i));
        shader_pack_drop_data(0);
        for (i = 0; i < 300; i++) CHECK(same(0, i));
        for (i = 290; i < 400; i++) loose(i, "vso");
        CHECK(shader_pack_merge(10) == 130 && shader_pack_count(0) == 400 && shader_pack_count(1) == 20);
        for (i = 0; i < 400; i++) CHECK(same(0, i));
        break;
    case 3: {                           /* half touched, the rest pruned */
        FILETIME t;
        Sleep(50);
        GetSystemTimeAsFileTime(&t);
        Sleep(50);
        for (i = 0; i < 200; i++) CHECK(shader_pack_touch(0, 0x1000ull * (i * 2654435761u) + i));
        CHECK(!shader_pack_touch(0, 12345));
        CHECK(shader_pack_prune(0, (uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime) == 200);
        for (i = 0; i < 400; i++) CHECK(same(0, i) == (i < 200));
        CHECK(shader_pack_prune(1, 1) == 0 && shader_pack_count(1) == 20);
        break;
    }
    case 4:                             /* one byte wrong, and a cut file */
        snprintf(p, sizeof p, "%s\\vso.pack", s_dir);
        f = fopen(p, "r+b");
        fseek(f, 8 + 32 + 5, SEEK_SET);
        i = (unsigned)fgetc(f) ^ 0x5Au;
        fseek(f, 8 + 32 + 5, SEEK_SET);
        fputc((int)i, f);
        fclose(f);
        CHECK(shader_pack_count(0) == 199);
        break;
    case 5:
        snprintf(p, sizeof p, "%s\\cso.pack", s_dir);
        f = fopen(p, "wb");
        fwrite("SPK1\1\0\0\0SPR1", 1, 12, f);
        fclose(f);
        CHECK(shader_pack_count(1) == 0 && !same(1, 1));
        loose(3, "cso");
        CHECK(shader_pack_merge(1) == 1 && same(1, 3));
        break;
    }
    return s_bad != 0;
}

int main(int argc, char **argv)
{
    char tmp[MAX_PATH], cmd[2 * MAX_PATH];
    int s, bad = 0;
    if (argc == 3) {
        strcpy(s_dir, argv[2]);
        return stage(atoi(argv[1]));
    }
    GetTempPathA(sizeof tmp, tmp);
    snprintf(s_dir, sizeof s_dir, "%sshader_pack_%lu", tmp, GetCurrentProcessId());
    CreateDirectoryA(s_dir, NULL);
    SetEnvironmentVariableA("RECOMP_VSH_GPU_CACHE", s_dir);
    for (s = 1; s <= 5; s++) {
        STARTUPINFOA si = { sizeof si };
        PROCESS_INFORMATION pi;
        DWORD code = 1;
        snprintf(cmd, sizeof cmd, "\"%s\" %d \"%s\"", argv[0], s, s_dir);
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &code);
        }
        printf("stage %d: %s\n", s, code ? "FAILED" : "ok");
        bad |= code != 0;
    }
    snprintf(cmd, sizeof cmd, "%s\\vso.pack", s_dir); DeleteFileA(cmd);
    snprintf(cmd, sizeof cmd, "%s\\cso.pack", s_dir); DeleteFileA(cmd);
    RemoveDirectoryA(s_dir);
    return bad;
}
