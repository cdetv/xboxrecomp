/* FindFirstFileA / FindNextFileA / FindClose, CopyFileA, MoveFileExA on POSIX:
 * Windows-style patterns (backslashes, case-insensitive names, "*.*").
 * GetFileAttributes[Ex]A, a symbolic link's REPARSE_POINT, GetFinalPathNameByHandleA. */
#define _GNU_SOURCE
#include "win32_compat.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static void touch(const char *dir, const char *name, const char *text)
{
    char p[512];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    f = fopen(p, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static int count(const char *pattern, int *dirs)
{
    WIN32_FIND_DATAA fd;
    int n = 0;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (dirs) *dirs = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        n++;
        if (dirs && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) (*dirs)++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

int main(void)
{
    char dir[] = "/tmp/w32filesXXXXXX", pat[600], a[600], b[600];
    int dirs;
    if (!mkdtemp(dir)) { printf("mkdtemp failed\n"); return 1; }
    touch(dir, "One.TXT", "1");
    touch(dir, "two.txt", "22");
    touch(dir, "three.dat", "333");
    snprintf(a, sizeof a, "%s/Sub", dir);
    mkdir(a, 0777);

    snprintf(pat, sizeof pat, "%s\\*.txt", dir);           /* backslash, any case */
    CHECK(count(pat, NULL) == 2, "*.txt matched %d", count(pat, NULL));
    snprintf(pat, sizeof pat, "%s/*.*", dir);
    CHECK(count(pat, &dirs) == 4 && dirs == 1, "*.* matched %d (%d dirs)", count(pat, &dirs), dirs);
    snprintf(pat, sizeof pat, "%s/none*", dir);
    CHECK(FindFirstFileA(pat, &(WIN32_FIND_DATAA){0}) == INVALID_HANDLE_VALUE, "no match -> INVALID_HANDLE_VALUE");

    {   /* sizes and attributes */
        WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\three.dat", dir);
        HANDLE h = FindFirstFileA(pat, &fd);
        CHECK(h != INVALID_HANDLE_VALUE && fd.nFileSizeLow == 3 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
              "three.dat: size %u attrs %x", fd.nFileSizeLow, fd.dwFileAttributes);
        if (h != INVALID_HANDLE_VALUE) FindClose(h);
    }

    snprintf(a, sizeof a, "%s\\two.txt", dir);
    snprintf(b, sizeof b, "%s\\copy.txt", dir);
    CHECK(CopyFileA(a, b, TRUE), "copy");
    CHECK(!CopyFileA(a, b, TRUE), "copy over an existing file with fail_if_exists must fail");
    CHECK(CopyFileA(a, b, FALSE), "copy over an existing file without fail_if_exists");
    snprintf(a, sizeof a, "%s\\three.dat", dir);
    CHECK(!MoveFileExA(a, b, 0), "move onto an existing file without REPLACE must fail");
    CHECK(MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING), "move with REPLACE");
    snprintf(pat, sizeof pat, "%s/*", dir);
    CHECK(count(pat, NULL) == 4, "after the move: %d entries (want 4)", count(pat, NULL));

    {   /* attributes with backslashes; a symbolic link has REPARSE_POINT (Windows: links, junctions) */
        WIN32_FILE_ATTRIBUTE_DATA d;
        WIN32_FIND_DATAA fd;
        DWORD at;
        HANDLE h;
        char link[600], real[PATH_MAX], fin[PATH_MAX];   /* realpath wants PATH_MAX (gcc fortify) */

        snprintf(a, sizeof a, "%s\\Sub", dir);
        at = GetFileAttributesA(a);
        CHECK(at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)
              && !(at & FILE_ATTRIBUTE_REPARSE_POINT), "Sub: attrs %x", at);
        snprintf(a, sizeof a, "%s\\copy.txt", dir);
        CHECK(GetFileAttributesExA(a, GetFileExInfoStandard, &d) && d.nFileSizeLow == 3
              && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
              "copy.txt: ex size %u attrs %x", d.nFileSizeLow, d.dwFileAttributes);
        snprintf(a, sizeof a, "%s\\nothing", dir);
        CHECK(!GetFileAttributesExA(a, GetFileExInfoStandard, &d), "a missing file: ex must fail");
        CHECK(GetFileAttributesA(a) == INVALID_FILE_ATTRIBUTES, "a missing file: INVALID_FILE_ATTRIBUTES");

        snprintf(a, sizeof a, "%s/Sub", dir);
        snprintf(link, sizeof link, "%s/Link", dir);
        CHECK(symlink(a, link) == 0, "symlink");
        snprintf(b, sizeof b, "%s\\Link", dir);
        at = GetFileAttributesA(b);
        CHECK(at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)
              && (at & FILE_ATTRIBUTE_REPARSE_POINT), "Link: attrs %x", at);
        snprintf(pat, sizeof pat, "%s\\Lin*", dir);
        h = FindFirstFileA(pat, &fd);
        CHECK(h != INVALID_HANDLE_VALUE && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT),
              "Link in a listing: attrs %x", fd.dwFileAttributes);
        if (h != INVALID_HANDLE_VALUE) FindClose(h);

        /* the folder behind a handle opened through the link: the real path */
        h = CreateFileA(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS, NULL);
        CHECK(h != INVALID_HANDLE_VALUE, "open a folder through the link");
        if (h != INVALID_HANDLE_VALUE) {
            DWORD k = GetFinalPathNameByHandleA(h, fin, sizeof fin, FILE_NAME_NORMALIZED);
            CHECK(realpath(a, real) && k == strlen(real) && !strcmp(fin, real),
                  "final path %s (want %s)", fin, real);
            CHECK(GetFinalPathNameByHandleA(h, fin, 4, 0) == strlen(real) + 1,
                  "too small: the size needed");
            CloseHandle(h);
        }
        unlink(link);
    }

    printf("%s (%d failures)\n", s_fail ? "win32_files_posix FAILED" : "win32_files_posix ok", s_fail);
    return s_fail ? 1 : 0;
}
