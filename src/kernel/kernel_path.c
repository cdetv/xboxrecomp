/*
 * kernel_path.c - Xbox device-path translation
 *
 * Translates Xbox device-style paths to host filesystem paths:
 *   \Device\CdRom0\  -> <game_dir>/
 *   D:\               -> <game_dir>/
 *   T:\               -> <save_dir>/TitleData/
 *   U:\               -> <save_dir>/UserData/
 *   Z:\               -> <save_dir>/Cache/
 *   \Device\Harddisk0\Partition1\TDATA -> <save_dir>/TitleData/
 *   \Device\Harddisk0\Partition1\UDATA -> <save_dir>/UserData/
 *   \Device\Harddisk0\Partition1\CACHE -> <save_dir>/HddCache/
 *   \Device\Harddisk0\Partition1\ (rest) -> <game_dir>/
 *
 * The Win32 build emits UTF-16 paths (for CreateFileW); the Linux build
 * emits UTF-8 paths with '/' separators (for open()).
 */

#include "kernel.h"
#include "guest_text.h"     /* a title's 8-bit paths -> UTF-16, never the PC code page */
#include <stdio.h>
#include <string.h>
#include <ctype.h>

/* A project may set this to watch every guest path the kernel translates (for
 * example to print who opened a file). NULL by default. */
void (*g_xbox_path_hook)(const char *xbox_path) = NULL;

/* A project may set this to send a translated path elsewhere (kernel.h). */
int (*g_xbox_path_redirect)(const char *xbox_path,
                            xbox_host_char *host_path, DWORD buf_size) = NULL;

/*
 * Helper: check if an ANSI string starts with a prefix (case-insensitive).
 * Returns the number of chars consumed from the prefix, or 0 if no match.
 * Platform-independent.
 */
static int match_prefix(const char* path, const char* prefix)
{
    int i = 0;
    while (prefix[i]) {
        if (tolower((unsigned char)path[i]) != tolower((unsigned char)prefix[i]))
            return 0;
        i++;
    }
    return i;
}

/*
 * match_prefix for a rule prefix. A prefix ending in a separator matches as
 * before. One without -- "\Device\Harddisk0\Partition1\TDATA" -- matches only a
 * whole path component, so it takes the directory itself and anything under
 * it but not "TDATAX"; the separator after it is consumed so the remainder
 * does not start with one.
 */
static int match_rule(const char* path, const char* prefix)
{
    int  n = match_prefix(path, prefix);
    char last;

    if (!n)
        return 0;
    last = prefix[n - 1];
    if (last == '\\' || last == '/')
        return n;
    if (path[n] == '\0')
        return n;
    if (path[n] == '\\' || path[n] == '/')
        return n + 1;
    return 0;
}

/* A device-path translation rule, shared by both backends. */
typedef struct {
    const char* prefix;     /* Xbox path prefix (backslash form)         */
    int         to_save;    /* 1 = under save_dir, 0 = under game_dir    */
    const char* sub_win;    /* sub-directory, Win32 backslash form       */
    const char* sub_posix;  /* sub-directory, POSIX slash form           */
} path_rule;

static const path_rule s_rules[] = {
    { "\\Device\\CdRom0\\",                   0, NULL,         NULL          },
    /* Title and user data on E:, the save side of Partition1. XAPI mounts T:
     * and U: by linking them to Partition1\TDATA\<title id> and
     * Partition1\UDATA\<title id>, and resolve_symlink follows the link before
     * these rules run -- so without these two, every save and settings write
     * through T:/U: fell to the Partition1 rule below and landed in the game
     * dir, which is the extracted disc. Listed first so they win. */
    { "\\Device\\Harddisk0\\Partition1\\TDATA", 1, "\\TitleData", "/TitleData" },
    { "\\Device\\Harddisk0\\Partition1\\UDATA", 1, "\\UserData",  "/UserData"  },
    /* XAPI's utility-drive bookkeeping: XMountUtilityDrive keeps one
     * LocalCacheNN.bin per cache slot in Partition1\CACHE and creates the
     * directory when it is missing. Console state, not disc content -- under
     * the Partition1 rule below it was written into the game dir. Kept apart
     * from Cache (the Z: contents) so the two cannot collide. */
    { "\\Device\\Harddisk0\\Partition1\\CACHE", 1, "\\HddCache",  "/HddCache"  },
    { "\\Device\\Harddisk0\\Partition1\\",    0, NULL,         NULL          },
    /* The rest of the disk. Partition 0 is the whole raw device, 2 holds
     * system data, and 3-5 are the per-title caches behind X:, Y: and Z:.
     * Without these the path layer reported "Unrecognized Xbox path" and
     * NtOpenFile returned STATUS_OBJECT_PATH_NOT_FOUND; DSTEAL_JP probes
     * partition0 at startup and treats the failure as fatal.
     *
     * No trailing separator: the probe opens the device itself, with nothing
     * after it. Listed after Partition1 so that keeps its own mapping. */
    /* Partition2 is C:, the system partition. On a console that is where the
     * dashboard and its own assets live, and the dashboard opens them by
     * device path as well as through Y:, so a path *under* partition2 is an
     * ordinary asset read and belongs in the game dir -- the same place Y:
     * already goes. Only the bare device keeps the system-data image, which
     * is why this rule carries the trailing separator and is listed first. */
    { "\\Device\\Harddisk0\\Partition2\\",    0, NULL,         NULL          },
    { "C:\\",                                 0, NULL,         NULL          },
    { "\\??\\C:\\",                           0, NULL,         NULL          },
    { "\\Device\\Harddisk0\\Partition2",     1, "\\SystemData", "/SystemData" },
    { "\\Device\\Harddisk0\\Partition3",     1, "\\Cache",   "/Cache"      },
    { "\\Device\\Harddisk0\\Partition4",     1, "\\Cache",   "/Cache"      },
    { "\\Device\\Harddisk0\\Partition5",     1, "\\Cache",   "/Cache"      },
    { "D:\\",                                 0, NULL,         NULL          },
    { "d:\\",                                 0, NULL,         NULL          },
    /* Y: is the Xbox dashboard partition; the dashboard opens its assets
     * (e.g. "Y:\default.xip") from there. Map it to the game dir. */
    { "Y:\\",                                 0, NULL,         NULL          },
    { "y:\\",                                 0, NULL,         NULL          },
    { "T:\\",                                 1, "\\TitleData","/TitleData"  },
    { "U:\\",                                 1, "\\UserData", "/UserData"   },
    { "Z:\\",                                 1, "\\Cache",    "/Cache"      },
    { "\\??\\D:\\",                           0, NULL,         NULL          },
    { "\\??\\Y:\\",                           0, NULL,         NULL          },
    { "\\??\\y:\\",                           0, NULL,         NULL          },
    { "\\??\\T:\\",                           1, "\\TitleData","/TitleData"  },
};
#define PATH_RULE_COUNT ((int)(sizeof(s_rules) / sizeof(s_rules[0])))

/*
 * Rewrite a path through a drive letter the title mapped for itself.
 *
 * Titles do their own mounting. Wreckless calls IoCreateSymbolicLink at guest
 * 0x000E9B1D to link "\??\Z:" to "\Device\Harddisk0\Partition1\", then loads
 * every asset through z:\. kernel_io.c has recorded that link since it was
 * written, but nothing ever read the table back, so the static rule below --
 * Z: is the cache partition, which is true of the console in general and wrong
 * for this title -- sent every asset open to the save directory and it failed
 * with ERROR_FILE_NOT_FOUND.
 *
 * Accepts "Z:\rest" and "\??\Z:\rest"; the table is keyed on the "\??\Z:" form
 * the kernel actually registers.
 *
 * Deliberately conservative: the rewritten path is returned only when it
 * matches a static rule. A link whose target this layer has no rule for would
 * otherwise turn a path that translated adequately into one that does not
 * translate at all.
 *
 * Returns 1 and fills `out` on success, 0 to leave the path alone.
 */
static int resolve_symlink(const char* xbox_path, char* out, size_t out_size)
{
    char        link[8];
    const char* rest;
    const char* target;
    size_t      tlen, rlen;
    int         i;

    if (!xbox_path || !out || out_size == 0)
        return 0;

    if (match_prefix(xbox_path, "\\??\\") && xbox_path[4] && xbox_path[5] == ':')
        xbox_path += 4;
    if (!xbox_path[0] || xbox_path[1] != ':')
        return 0;
    rest = xbox_path + 2;

    link[0] = '\\';
    link[1] = '?';
    link[2] = '?';
    link[3] = '\\';
    link[4] = (char)toupper((unsigned char)xbox_path[0]);
    link[5] = ':';
    link[6] = '\0';

    target = xbox_LookupSymbolicLink(link);
    if (!target || !target[0])
        return 0;

    while (*rest == '\\' || *rest == '/')
        rest++;

    tlen = strlen(target);
    rlen = strlen(rest);
    if (tlen + rlen + 2 > out_size)
        return 0;

    memcpy(out, target, tlen);
    if (tlen && target[tlen - 1] != '\\' && target[tlen - 1] != '/')
        out[tlen++] = '\\';
    memcpy(out + tlen, rest, rlen);
    out[tlen + rlen] = '\0';

    for (i = 0; i < PATH_RULE_COUNT; i++) {
        if (match_rule(out, s_rules[i].prefix))
            return 1;           /* the target is somewhere we can place */
    }
    return 0;
}

/* ======================================================================== */
/* Shared by both backends, for the same reason as xbox_LastFileError: the
 * bridge calls it unconditionally, and a _WIN32-only definition breaks every
 * POSIX link. The Win32 backend fills this during translation; the POSIX one
 * does not yet, so it reads empty there. */
static XBOX_THREAD_LOCAL wchar_t s_last_host_path_shared[MAX_PATH];

const wchar_t *xbox_LastHostPath(void)
{
    return s_last_host_path_shared;
}

#if defined(_WIN32)
/* ======================================================================== */

#include <shlobj.h>
#include <winioctl.h>

static WCHAR s_game_dir[MAX_PATH];
static WCHAR s_save_dir[MAX_PATH];
static BOOL  s_initialized = FALSE;

/*
 * The raw disk device, \Device\Harddisk0\Partition0.
 *
 * A title opens it to read the Xbox partition table at sector 4 (offset 0x800)
 * and find the cache partitions behind X:, Y: and Z: -- XAPI's utility-drive
 * mount does exactly that, and DSTEAL_JP calls HalReturnToFirmware when the
 * read fails. A directory cannot answer a 512-byte read at a file offset, so
 * the device is backed by an image file instead.
 *
 * The table is the standard retail geometry. This is emulating a device that
 * has to be there, not fabricating anything the title owns.
 */
#define XBOX_DISK_IMAGE_NAME   L"Partition0.img"
#define XBOX_PART_TABLE_OFFSET 0x800
#define XBOX_PART_IN_USE       0x80000000u

static void xbox_write_partition_table(const WCHAR *path)
{
    /* name[16], flags, lba_start, lba_size, reserved -- 32 bytes each */
    static const struct { const char *name; ULONG start, size; } parts[] = {
        { "XBOX_PART_X",  0x00000400, 0x00177000 },  /* X: cache      */
        { "XBOX_PART_Y",  0x00177400, 0x00177000 },  /* Y: cache      */
        { "XBOX_PART_Z",  0x002EE400, 0x00177000 },  /* Z: cache      */
        { "XBOX_PART_C",  0x00465400, 0x000FA000 },  /* C: system     */
        { "XBOX_PART_E",  0x0055F400, 0x00465400 },  /* E: game/save  */
    };
    unsigned char sector[512];
    HANDLE h;
    DWORD written;
    LARGE_INTEGER off;
    size_t i;

    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    memset(sector, 0, sizeof(sector));
    memcpy(sector, "****PARTINFO****", 16);
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        unsigned char *e = sector + 48 + i * 32;   /* 16 magic + 32 reserved */
        size_t n = strlen(parts[i].name);
        memset(e, ' ', 16);
        memcpy(e, parts[i].name, n < 16 ? n : 16);
        *(ULONG *)(e + 16) = XBOX_PART_IN_USE;
        *(ULONG *)(e + 20) = parts[i].start;
        *(ULONG *)(e + 24) = parts[i].size;
        *(ULONG *)(e + 28) = 0;
    }

    off.QuadPart = XBOX_PART_TABLE_OFFSET;
    if (SetFilePointerEx(h, off, NULL, FILE_BEGIN))
        WriteFile(h, sector, sizeof(sector), &written, NULL);
    CloseHandle(h);
}

/*
 * Map a partition device onto an image file.
 *
 * Matches "\Device\Harddisk0\PartitionN" with nothing below it, which is how a
 * device is opened. Anything with a path under it -- Partition1\TDATA and the
 * like -- is an ordinary filesystem access and falls through to the rules
 * table, which puts it in a directory.
 *
 * Partition0 is the whole disk and carries the partition table written above.
 * The rest start empty, which is what an unformatted partition looks like, so
 * a title that wants a filesystem there formats one.
 */
static BOOL xbox_partition_device_path(const char *xbox_path, WCHAR *out, DWORD n)
{
    static const char *prefix = "\\Device\\Harddisk0\\Partition";
    int len = match_prefix(xbox_path, prefix);
    int digit;
    const char *rest;

    if (!len)
        return FALSE;
    digit = xbox_path[len];
    if (digit < '0' || digit > '9')
        return FALSE;

    rest = xbox_path + len + 1;
    /* Nothing below it, allowing for a single trailing separator. */
    if (*rest == '\\' || *rest == '/')
        rest++;
    if (*rest != '\0')
        return FALSE;

    swprintf_s(out, n, L"%s\\Partition%c.img", s_save_dir, (WCHAR)digit);
    return TRUE;
}

/* Partition sizes in sectors, the same geometry as the table above; the index
 * is the partition number. 0 is the whole disk: its image holds the table and
 * nothing answers for its size but the image itself. */
static const ULONGLONG s_part_sectors[6] = {
    0,             /* 0: whole disk           */
    0x00465400ull, /* 1: E: game and saves    */
    0x000FA000ull, /* 2: C: system            */
    0x00177000ull, /* 3: X: cache             */
    0x00177000ull, /* 4: Y: cache             */
    0x00177000ull, /* 5: Z: cache             */
};

ULONGLONG xbox_partition_image_bytes(int n)
{
    if (n < 1 || n > 5)
        return 0;
    return s_part_sectors[n] * 512ull;
}

int xbox_partition_image_number(const WCHAR *host_path)
{
    WCHAR prefix[MAX_PATH];
    size_t n;
    WCHAR d;

    if (!host_path || !s_save_dir[0])
        return 0;
    swprintf_s(prefix, MAX_PATH, L"%s\\Partition", s_save_dir);
    n = wcslen(prefix);
    if (_wcsnicmp(host_path, prefix, n) != 0)
        return 0;
    d = host_path[n];
    if (d < L'1' || d > L'5' || _wcsicmp(host_path + n + 1, L".img") != 0)
        return 0;
    return (int)(d - L'0');
}

/* Cut an image from before images were sized by what is written.
 *
 * Only an image exactly the partition's full size is one of those; anything
 * else has been sized by writes already and is left alone. Sparse and as
 * made, its allocated ranges are what a title wrote (the Z: a title formats
 * is ~0.1 MB), so it is cut after the last one and keeps its data. Fully
 * allocated -- a copy wrote the zeros out, or the drive has no sparse files --
 * there is no telling data from zeros without reading gigabytes, so it is
 * emptied: a blank partition is one a title formats again, and these hold
 * only what a title keeps on the console's own disk (caches), never saves. */
static void xbox_shrink_full_size_image(const WCHAR *image, int p)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    LARGE_INTEGER size, cut;
    FILE_ALLOCATED_RANGE_BUFFER query, ranges[64];
    ULONGLONG allocated = 0, last_end = 0;
    BOOL known = TRUE;
    HANDLE h;

    if (!GetFileAttributesExW(image, GetFileExInfoStandard, &fa))
        return;
    size.LowPart = fa.nFileSizeLow;
    size.HighPart = (LONG)fa.nFileSizeHigh;
    if ((ULONGLONG)size.QuadPart != xbox_partition_image_bytes(p))
        return;

    h = CreateFileW(image, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    query.FileOffset.QuadPart = 0;
    query.Length.QuadPart = size.QuadPart;
    for (;;) {
        DWORD got = 0, i, count;
        BOOL ok = DeviceIoControl(h, FSCTL_QUERY_ALLOCATED_RANGES, &query,
                                  sizeof(query), ranges, sizeof(ranges), &got,
                                  NULL);
        if (!ok && GetLastError() != ERROR_MORE_DATA) {
            known = FALSE;
            break;
        }
        count = got / sizeof(ranges[0]);
        for (i = 0; i < count; i++) {
            ULONGLONG end = (ULONGLONG)ranges[i].FileOffset.QuadPart +
                            (ULONGLONG)ranges[i].Length.QuadPart;
            allocated += (ULONGLONG)ranges[i].Length.QuadPart;
            if (end > last_end)
                last_end = end;
        }
        if (ok || count == 0)
            break;
        query.FileOffset.QuadPart = (LONGLONG)last_end;
        query.Length.QuadPart = size.QuadPart - (LONGLONG)last_end;
    }

    if (known && allocated < (ULONGLONG)size.QuadPart)
        cut.QuadPart = (LONGLONG)((last_end + 511) & ~511ull);
    else
        cut.QuadPart = 0;
    if (SetFilePointerEx(h, cut, NULL, FILE_BEGIN) && SetEndOfFile(h))
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "Partition%d.img was full size (%llu MB, %llu MB of it on "
                 "disk): %s, now %llu KB", p,
                 (unsigned long long)(size.QuadPart >> 20),
                 (unsigned long long)((known ? allocated
                                             : (ULONGLONG)size.QuadPart) >> 20),
                 cut.QuadPart ? "cut after its data" : "emptied",
                 (unsigned long long)(cut.QuadPart >> 10));
    CloseHandle(h);
}

void xbox_path_init(const char* game_dir, const char* save_dir)
{
    WCHAR save_base[MAX_PATH];

    /* The fallbacks used to name Burnout 3 specifically, so any other title
     * that passed NULL silently pointed its game dir and its saves at another
     * game's folders. Generic now -- a caller that wants a title-specific
     * location should pass one. */
    if (game_dir) {
        MultiByteToWideChar(CP_UTF8, 0, game_dir, -1, s_game_dir, MAX_PATH);
    } else {
        /* Neutral default: the CWD's "game" subdirectory, which is the
         * layout the game projects use (see templates/new-game). */
        GetCurrentDirectoryW(MAX_PATH, s_game_dir);
    }

    if (save_dir) {
        MultiByteToWideChar(CP_UTF8, 0, save_dir, -1, s_save_dir, MAX_PATH);
    } else {
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, save_base))) {
            swprintf_s(s_save_dir, MAX_PATH, L"%s\\xboxrecomp", save_base);
        } else {
            GetCurrentDirectoryW(MAX_PATH, s_save_dir);
            wcscat_s(s_save_dir, MAX_PATH, L"\\SaveData");
        }
    }

    size_t len = wcslen(s_game_dir);
    if (len > 0 && s_game_dir[len - 1] == L'\\')
        s_game_dir[len - 1] = L'\0';

    len = wcslen(s_save_dir);
    if (len > 0 && s_save_dir[len - 1] == L'\\')
        s_save_dir[len - 1] = L'\0';

    /* Absolute, because SHCreateDirectoryExW below only accepts a fully
     * qualified path: handed the relative "saves" a host passes, it fails with
     * ERROR_BAD_PATHNAME and creates nothing. The partition images then cannot
     * be created either, and a title that opens \Device\Harddisk0\Partition1\
     * at boot gets STATUS_OBJECT_PATH_NOT_FOUND and quits to the dashboard.
     * It only ever worked where someone had made the directory by hand. */
    {
        WCHAR full[MAX_PATH];
        if (GetFullPathNameW(s_save_dir, MAX_PATH, full, NULL))
            wcscpy_s(s_save_dir, MAX_PATH, full);
    }

    /* Create the save-side directories. T:/U:/Z: map into subdirectories of
     * save_dir, and a title that opens a file there with a create disposition
     * fails if the parent does not exist -- which reads as "cannot create save
     * file" and sends the title down its init-failure path. Halo asserts
     * exactly that at saved games/game_state_xbox.c:97 and then unwinds,
     * clearing global_d3d_device on the way out, so a missing directory
     * surfaces as a graphics failure.
     *
     * Cheap and idempotent: SHCreateDirectoryExW builds intermediates and is
     * happy if they already exist. */
    {
        static const WCHAR *subs[] = { L"TitleData", L"UserData", L"Cache",
                                       L"SystemData" };
        WCHAR image[MAX_PATH];
        WCHAR dir[MAX_PATH];
        SHCreateDirectoryExW(NULL, s_save_dir, NULL);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            swprintf_s(dir, MAX_PATH, L"%s\\%s", s_save_dir, subs[i]);
            SHCreateDirectoryExW(NULL, dir, NULL);
        }
        swprintf_s(image, MAX_PATH, L"%s\\%s", s_save_dir, XBOX_DISK_IMAGE_NAME);
        xbox_write_partition_table(image);
        /* The other partition devices. Each image is only as long as what a
         * title has written to it: the partition's size comes from the table
         * (xbox_partition_image_bytes, which the size queries answer with),
         * and a read past the image's end returns zeros (kernel_file.c), the
         * way an untouched stretch of a real disk reads.
         *
         * They used to be set to the full partition size here, as sparse
         * files: 4.9 GB listed, ~0 on disk. Copying the folder (Explorer, a
         * backup, another drive) writes every one of those zeros out, and a
         * drive without sparse files (exFAT, FAT32) holds them in full from
         * the start. Images from then are cut back below. Still marked
         * sparse, so a write far into an image leaves the gap unallocated. */
        for (int p = 1; p <= 5; p++) {
            HANDLE h;
            DWORD ret;

            swprintf_s(image, MAX_PATH, L"%s\\Partition%d.img", s_save_dir, p);
            xbox_shrink_full_size_image(image, p);
            h = CreateFileW(image, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL);
            CloseHandle(h);
        }
    }

    s_initialized = TRUE;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%S, save=%S", s_game_dir, s_save_dir);
}

/* The host path the last translation produced.
 *
 * A caller that wants to act on the file a title just opened -- playing an FMV
 * the host can decode itself, say -- has the guest path but not the host one,
 * and re-deriving it would duplicate every rule above. */
/* Thread-local: several threads open files at once, and a plain static let one
 * thread's translation overwrite another's between the translate and the read.
 * That showed up as the FMV trigger firing on roughly two runs in three. */

static void xbox_remember_host_path(const wchar_t *p)
{
    if (p) wcsncpy_s(s_last_host_path_shared, MAX_PATH, p, _TRUNCATE);
}



BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    const char*  remainder = NULL;
    const WCHAR* base_dir  = NULL;
    const char*  sub_dir   = NULL;
    int          skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
    }

    if (xbox_partition_device_path(xbox_path, host_path_buf, buf_size)) {
        fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
        fflush(stderr);
        return TRUE;
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = match_rule(xbox_path, s_rules[i].prefix);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].sub_win;
            goto translate;
        }
    }

    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    xbox_guest_text_to_wide(xbox_path, -1, host_path_buf, buf_size);
    return TRUE;

translate:
    if (g_xbox_path_hook)
        g_xbox_path_hook(xbox_path);
    fprintf(stderr, "  [PATH] %s\n", xbox_path);
    fflush(stderr);
    {
        WCHAR remainder_wide[MAX_PATH];
        xbox_guest_text_to_wide(remainder, -1, remainder_wide, MAX_PATH);

        for (WCHAR* p = remainder_wide; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }

        if (sub_dir) {
            WCHAR sub_wide[MAX_PATH];
            xbox_guest_text_to_wide(sub_dir, -1, sub_wide, MAX_PATH);
            swprintf_s(host_path_buf, buf_size, L"%s%s\\%s", base_dir, sub_wide, remainder_wide);

            WCHAR dir_path[MAX_PATH];
            swprintf_s(dir_path, MAX_PATH, L"%s%s", base_dir, sub_wide);
            CreateDirectoryW(s_save_dir, NULL);
            CreateDirectoryW(dir_path, NULL);
        } else {
            swprintf_s(host_path_buf, buf_size, L"%s\\%s", base_dir, remainder_wide);
        }

        /* An empty remainder means the title opened the device itself, so
         * the join above leaves a trailing separator -- which CreateFileW
         * rejects even with FILE_FLAG_BACKUP_SEMANTICS, turning an existing
         * directory into STATUS_OBJECT_PATH_NOT_FOUND. */
        {
            size_t n = wcslen(host_path_buf);
            while (n > 1 && (host_path_buf[n - 1] == L'\\'
                             || host_path_buf[n - 1] == L'/'))
                host_path_buf[--n] = L'\0';
        }

        if (g_xbox_path_redirect
            && g_xbox_path_redirect(xbox_path, host_path_buf, buf_size)) {
            fprintf(stderr, "  [PATH]   -> %S\n", host_path_buf);
            fflush(stderr);
        }

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %S", xbox_path, host_path_buf);
        xbox_remember_host_path(host_path_buf);
        return TRUE;
    }
}

/* ======================================================================== */
#else /* !_WIN32  -- POSIX / Linux */
/* ======================================================================== */

#include <unistd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <dirent.h>
#include <strings.h>

static char s_game_dir[MAX_PATH];
static char s_save_dir[MAX_PATH];
static BOOL s_initialized = FALSE;

/* Strip a single trailing '/' (but never the root '/'). */
static void strip_trailing_slash(char* s)
{
    size_t len = strlen(s);
    if (len > 1 && s[len - 1] == '/')
        s[len - 1] = '\0';
}

/* Recursively create a directory and all missing parents. */
static void mkdir_p(const char* path)
{
    char tmp[MAX_PATH];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return;
    memcpy(tmp, path, len + 1);

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
}

/* The partition devices, as on Windows (the comments above
 * xbox_write_partition_table and xbox_partition_device_path): each backed by
 * <save>/PartitionN.img, partition 0 the whole disk with the retail table at
 * 0x800 (XNet's config volume and XAPI's cache-drive mount read it), the
 * others only as long as what a title wrote (a read past the end returns
 * zeros, kernel_file.c; the size queries answer the partition's size). */
#include <fcntl.h>

static const ULONGLONG s_part_sectors_posix[6] = {
    0, 0x00465400ull, 0x000FA000ull, 0x00177000ull, 0x00177000ull, 0x00177000ull,
};

ULONGLONG xbox_partition_image_bytes(int n)
{
    if (n < 1 || n > 5)
        return 0;
    return s_part_sectors_posix[n] * 512ull;
}

int xbox_partition_image_number(const char *host_path)
{
    char prefix[MAX_PATH];
    size_t n;
    char d;

    if (!host_path || !s_save_dir[0])
        return 0;
    snprintf(prefix, sizeof prefix, "%s/Partition", s_save_dir);
    n = strlen(prefix);
    if (strncasecmp(host_path, prefix, n) != 0)
        return 0;
    d = host_path[n];
    if (d < '1' || d > '5' || strcasecmp(host_path + n + 1, ".img") != 0)
        return 0;
    return d - '0';
}

static void xbox_write_partition_table_posix(const char *path)
{
    static const struct { const char *name; ULONG start, size; } parts[] = {
        { "XBOX_PART_X",  0x00000400, 0x00177000 },  /* X: cache      */
        { "XBOX_PART_Y",  0x00177400, 0x00177000 },  /* Y: cache      */
        { "XBOX_PART_Z",  0x002EE400, 0x00177000 },  /* Z: cache      */
        { "XBOX_PART_C",  0x00465400, 0x000FA000 },  /* C: system     */
        { "XBOX_PART_E",  0x0055F400, 0x00465400 },  /* E: game/save  */
    };
    unsigned char sector[512];
    size_t i;
    int fd = open(path, O_WRONLY | O_CREAT, 0644);

    if (fd < 0)
        return;
    memset(sector, 0, sizeof(sector));
    memcpy(sector, "****PARTINFO****", 16);
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        unsigned char *e = sector + 48 + i * 32;
        size_t n = strlen(parts[i].name);
        ULONG v[4] = { 0x80000000u, parts[i].start, parts[i].size, 0 };
        memset(e, ' ', 16);
        memcpy(e, parts[i].name, n < 16 ? n : 16);
        memcpy(e + 16, v, sizeof v);
    }
    if (pwrite(fd, sector, sizeof(sector), 0x800) != (ssize_t)sizeof(sector))
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "%s: partition table not written", path);
    close(fd);
}

/* "\Device\Harddisk0\PartitionN" with nothing below it (one trailing
 * separator allowed) -> <save>/PartitionN.img. */
static BOOL xbox_partition_device_path_posix(const char *xbox_path, char *out, DWORD n)
{
    static const char prefix[] = "\\Device\\Harddisk0\\Partition";
    size_t len = sizeof(prefix) - 1;
    const char *rest;
    char digit;

    if (strncasecmp(xbox_path, prefix, len) != 0)
        return FALSE;
    digit = xbox_path[len];
    if (digit < '0' || digit > '9')
        return FALSE;
    rest = xbox_path + len + 1;
    if (*rest == '\\' || *rest == '/')
        rest++;
    if (*rest != '\0')
        return FALSE;
    snprintf(out, n, "%s/Partition%c.img", s_save_dir, digit);
    return TRUE;
}

void xbox_path_init(const char* game_dir, const char* save_dir)
{
    if (game_dir) {
        snprintf(s_game_dir, sizeof(s_game_dir), "%s", game_dir);
    } else {
        /* Neutral default: CWD/"game", the layout game projects use. */
        char cwd[MAX_PATH];
        if (!getcwd(cwd, sizeof(cwd)))
            snprintf(cwd, sizeof(cwd), ".");
        snprintf(s_game_dir, sizeof(s_game_dir), "%s/game", cwd);
    }

    if (save_dir) {
        snprintf(s_save_dir, sizeof(s_save_dir), "%s", save_dir);
    } else {
        /* XDG base-directory spec: $XDG_DATA_HOME or ~/.local/share */
        const char* xdg = getenv("XDG_DATA_HOME");
        if (xdg && xdg[0]) {
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/xboxrecomp", xdg);
        } else {
            const char* home = getenv("HOME");
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/.local/share/xboxrecomp",
                     (home && home[0]) ? home : ".");
        }
    }

    strip_trailing_slash(s_game_dir);
    strip_trailing_slash(s_save_dir);

    /* The save-side folders and the partition images, as on Windows: a title
     * that opens a file there with a create disposition fails without its
     * parent, and \Device\Harddisk0\PartitionN needs its image. */
    {
        static const char *subs[] = { "TitleData", "UserData", "Cache", "SystemData" };
        char p[MAX_PATH];
        mkdir_p(s_save_dir);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            snprintf(p, sizeof p, "%s/%s", s_save_dir, subs[i]);
            mkdir_p(p);
        }
        snprintf(p, sizeof p, "%s/Partition0.img", s_save_dir);
        xbox_write_partition_table_posix(p);
        for (int i = 1; i <= 5; i++) {
            int fd;
            snprintf(p, sizeof p, "%s/Partition%d.img", s_save_dir, i);
            fd = open(p, O_WRONLY | O_CREAT, 0644);     /* kept as it is when there */
            if (fd >= 0)
                close(fd);
        }
    }

    s_initialized = TRUE;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%s, save=%s",
             s_game_dir, s_save_dir);
}

/* The disc and FATX ignore case, a POSIX host does not: the title asks for
 * D:\dvddata\audio\dsp, the disc dump spells it Audio\dsp.
 * After Txukie/xboxrecomp-conker patch 0005 (MIT).
 *
 * If the translated path does not exist, walk it below `fixed` (the host
 * base, left alone) one component at a time and take the directory entry
 * that matches ignoring case. An exact match wins; the first component with
 * no match ends the walk and the rest stays as written, so creating a new
 * file still works. The path only ever changes in place, never grows. */
static void fold_path_case(char *path, size_t fixed)
{
    struct stat st;
    size_t total = strlen(path);
    char *p;

    if (fixed >= total || stat(path, &st) == 0)
        return;
    p = path + fixed;
    while (*p == '/')
        p++;
    while (*p) {
        char *end = strchr(p, '/');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char saved = end ? *end : '\0';

        if (end)
            *end = '\0';
        if (stat(path, &st) != 0 && p > path) {
            /* p[-1] is the '/' before this component. */
            DIR *d;
            struct dirent *de;
            int found = 0;

            p[-1] = '\0';
            d = opendir(p - 1 == path ? "/" : path);
            p[-1] = '/';
            if (d) {
                while ((de = readdir(d)) != NULL) {
                    if (strlen(de->d_name) == len && strncasecmp(de->d_name, p, len) == 0) {
                        memcpy(p, de->d_name, len);
                        found = 1;
                        break;
                    }
                }
                closedir(d);
            }
            if (!found) {
                if (end)
                    *end = saved;
                return;
            }
        }
        if (!end)
            return;
        *end = saved;
        p = end + 1;
    }
}

BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    const char* remainder = NULL;
    const char* base_dir  = NULL;
    const char* sub_dir   = NULL;
    int         skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
    }

    if (xbox_partition_device_path_posix(xbox_path, host_path_buf, buf_size)) {
        fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
        fflush(stderr);
        return TRUE;
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = match_rule(xbox_path, s_rules[i].prefix);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].sub_posix;
            goto translate;
        }
    }

    /* Unrecognized path: pass through, just normalize separators. */
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    snprintf(host_path_buf, buf_size, "%s", xbox_path);
    for (char* p = host_path_buf; *p; p++)
        if (*p == '\\') *p = '/';
    return TRUE;

translate:
    /* As the Windows half: every translated path in the log, so a [FILE] failure
     * (and the game's own [FATAL] "last file above") names the file. */
    if (g_xbox_path_hook)
        g_xbox_path_hook(xbox_path);
    fprintf(stderr, "  [PATH] %s\n", xbox_path);
    fflush(stderr);
    {
        char remainder_posix[MAX_PATH];
        snprintf(remainder_posix, sizeof(remainder_posix), "%s", remainder);

        /* Xbox paths use backslashes -> POSIX slashes. */
        for (char* p = remainder_posix; *p; p++)
            if (*p == '\\') *p = '/';

        if (sub_dir) {
            snprintf(host_path_buf, buf_size, "%s%s/%s",
                     base_dir, sub_dir, remainder_posix);

            /* Ensure the save directory tree exists. */
            char dir_path[MAX_PATH];
            snprintf(dir_path, sizeof(dir_path), "%s%s", base_dir, sub_dir);
            mkdir_p(dir_path);
        } else {
            snprintf(host_path_buf, buf_size, "%s/%s", base_dir, remainder_posix);
        }

        {
            size_t n = strlen(host_path_buf);
            while (n > 1 && host_path_buf[n - 1] == '/')
                host_path_buf[--n] = '\0';
        }

        fold_path_case(host_path_buf, strlen(base_dir) + (sub_dir ? strlen(sub_dir) : 0));

        /* A redirect may build its path with Windows separators (code shared
         * with the Windows build): the kernel opens it with plain POSIX calls. */
        if (g_xbox_path_redirect
            && g_xbox_path_redirect(xbox_path, host_path_buf, buf_size))
            for (char* p = host_path_buf; *p; p++)
                if (*p == '\\') *p = '/';

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %s", xbox_path, host_path_buf);
        return TRUE;
    }
}

#endif /* _WIN32 */
