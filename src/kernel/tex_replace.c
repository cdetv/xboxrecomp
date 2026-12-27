/**
 * Replacement textures: the PNG folder, the pack folders and the hash dump
 * (tex_replace.h).
 *
 * The folders are listed on first use: the packs (each with its
 * subfolders, named by the title's namer or by hash) and the base folder
 * (its PNGs right in it, by hash), every hash kept from the highest one
 * (the first pack; the base folder last). Each PNG is decoded (WIC) the
 * first time its hash comes up, or ahead of that on threads of its own
 * (tex_replace_prefetch), then kept up to a budget: a texture the title
 * evicts and loads again goes back up without touching the file
 * (tex_replace_pool.inc). A new pack list (tex_replace_set_packs after the
 * first texture) is listed again by the back end between two frames
 * (tex_replace_reload); a decoded picture stays when its file is the same.
 * Files added or changed while the game runs are seen from then.
 */
#include "tex_replace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* With the GPU renderer, its only user (XBOX_D3D11: src/kernel/CMakeLists.txt).
 * The PNGs are decoded by WIC, Windows only; Linux's twin is
 * tex_replace_posix.c (SDL3's PNG reader, native Linux N3.9). */
#if defined(XBOX_D3D11) && defined(_WIN32)

#define COBJMACROS
#include <windows.h>
#include <wincodec.h>

typedef struct {
    uint64_t hash;
    int      prio;                      /* 0 = the first pack; the base folder last */
    int      seq;                       /* found order: the first wins in one folder */
    WCHAR    path[MAX_PATH];
    uint64_t stamp;                     /* the file's date and size; 0 = none known */
    struct Pic *pic;                    /* its decoded picture (tex_replace_pool.inc) */
} Replacement;

static int          s_init;
static int          s_dump;             /* RECOMP_TEX_HASH_DUMP set */
static WCHAR        s_dump_dir[MAX_PATH];
static Replacement *s_rep;
static int          s_nrep, s_caprep;

#define MAX_PACKS 64
static WCHAR          *s_pack[MAX_PACKS];   /* the packs listed, in order */
static int             s_npack;
/* tex_replace_set_packs' list, from any thread, until the back end's thread
 * takes it (take_wanted). */
static SRWLOCK         s_want_lock = SRWLOCK_INIT;
static WCHAR          *s_want[MAX_PACKS];
static int             s_nwant;
static volatile LONG   s_want_new;          /* s_want not taken yet */
static TexReplaceNamer s_namer;
static void           *s_namer_ctx;
/* tex_replace_set_files' single PNGs: asked for (under s_want_lock) and
 * listed. */
#define MAX_FILES 64
typedef struct {
    uint64_t hash;
    WCHAR    path[MAX_PATH];
} OneFile;
static OneFile         s_wfile[MAX_FILES], s_file[MAX_FILES];
static int             s_nwfile, s_nfile;
static volatile LONG   s_wfile_new;         /* s_wfile (or the layers' list) not taken yet */
/* tex_replace_set_layers' PNGs: tex_replace_layers.inc, included below. */
static void layers_take(void);
static void laid_free(void);
static int layers_listed(void);
/* The decoded pictures: tex_replace_pool.inc, included below. */
static volatile LONG   s_ahead_new;         /* tex_replace_prefetch's list not taken yet */
static void ahead_take(void);
static void pool_relisted(void);

#define DUMPED_SLOTS 65536              /* hashes dumped so far (0 = empty) */
static uint64_t    *s_dumped;
static int          s_ndumped;

static __declspec(thread) int t_com;
static __declspec(thread) IWICImagingFactory *s_wic;     /* each decoding thread its own */

static IWICImagingFactory *wic(void)
{
    if (!t_com) {
        /* S_FALSE or RPC_E_CHANGED_MODE: COM is already up on this thread,
         * which is all WIC needs. */
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        t_com = 1;
    }
    if (!s_wic && FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                                          CLSCTX_INPROC_SERVER,
                                          &IID_IWICImagingFactory,
                                          (void **)&s_wic)))
        s_wic = NULL;
    return s_wic;
}

static void to_wide_dir(const char *s, WCHAR *out)
{
    size_t n;
    WCHAR *q;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, MAX_PATH);
    for (q = out; *q; q++)
        if (*q == L'/')
            *q = L'\\';
    n = wcslen(out);
    while (n > 1 && out[n - 1] == L'\\')
        out[--n] = L'\0';
}

/* The hash a file name starts with: 16 hex digits. 0 when it does not. */
static uint64_t name_hash(const WCHAR *name)
{
    uint64_t h = 0;
    int i;
    for (i = 0; i < 16; i++) {
        WCHAR c = name[i];
        int v = c >= L'0' && c <= L'9' ? c - L'0'
              : c >= L'a' && c <= L'f' ? c - L'a' + 10
              : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
        if (v < 0)
            return 0;
        h = h << 4 | (uint64_t)v;
    }
    return h;
}

/* By hash, then the highest folder, then found order. */
static int cmp_rep(const void *a, const void *b)
{
    const Replacement *x = (const Replacement *)a, *y = (const Replacement *)b;
    if (x->hash != y->hash)
        return x->hash < y->hash ? -1 : 1;
    if (x->prio != y->prio)
        return x->prio < y->prio ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static Replacement *add_rep(uint64_t hash, int prio, const WCHAR *path)
{
    Replacement *r;
    if (s_nrep == s_caprep) {
        int cap = s_caprep ? s_caprep * 2 : 64;
        Replacement *n = (Replacement *)realloc(s_rep, (size_t)cap * sizeof *n);
        if (!n)
            return NULL;
        s_rep = n;
        s_caprep = cap;
    }
    r = &s_rep[s_nrep];
    memset(r, 0, sizeof *r);
    r->hash = hash;
    r->prio = prio;
    r->seq = s_nrep++;
    wcscpy_s(r->path, MAX_PATH, path);
    return r;
}

/* A file's date and size, from a folder's listing (free there). */
static uint64_t stamp_of(FILETIME t, DWORD size)
{
    return (((uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime) * 0x9E3779B97F4A7C15ull) ^ size;
}

/* The base folder: its PNGs right in it, named by hash. */
static void scan(const WCHAR *dir, int prio)
{
    WCHAR pat[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    int n = 0;

    swprintf_s(pat, MAX_PATH, L"%s\\*.png", dir);
    f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[TEXREP] no replacement textures in %S\n", dir);
        return;
    }
    do {
        uint64_t h = name_hash(fd.cFileName);
        if (!h || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName) < 0)
            continue;
        {
            Replacement *r = add_rep(h, prio, path);
            if (!r)
                break;
            r->stamp = stamp_of(fd.ftLastWriteTime, fd.nFileSizeLow);
        }
        n++;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    fprintf(stderr, "[TEXREP] %d replacement texture(s) in %S\n", n, dir);
}

typedef struct {
    int   found, unmatched, too_long;
    WCHAR first_unmatched[MAX_PATH];
} PackCount;

static int is_png(const WCHAR *name)
{
    size_t n = wcslen(name);
    return n > 4 && !_wcsicmp(name + n - 4, L".png");
}

/* The title's source (tex_replace.h): files inside an archive. */
static TexReplaceSource s_src;

void tex_replace_set_source(const TexReplaceSource *src)
{
    if (src)
        s_src = *src;
    else
        memset(&s_src, 0, sizeof s_src);
}

typedef struct {
    const WCHAR *root;
    int          prio;
    PackCount   *c;
} SrcList;

/* One file of a pack the source listed: as scan_pack takes a file. */
static void src_each(const char *rel, void *each_ctx)
{
    SrcList *l = (SrcList *)each_ctx;
    WCHAR sub[MAX_PATH], full[MAX_PATH], *q, *name;
    uint64_t h = 0;

    if (!MultiByteToWideChar(CP_UTF8, 0, rel, -1, sub, MAX_PATH)) {
        l->c->too_long++;
        return;
    }
    for (name = sub, q = sub; *q; q++) {
        if (*q == L'/')
            *q = L'\\';
        if (*q == L'\\')
            name = q + 1;
    }
    if (!is_png(name))
        return;
    if (_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", l->root, sub) < 0) {
        l->c->too_long++;
        return;
    }
    if (s_namer) {
        char u[MAX_PATH * 3];
        if (WideCharToMultiByte(CP_UTF8, 0, sub, -1, u, (int)sizeof u, NULL, NULL))
            h = s_namer(u, s_namer_ctx);
    }
    if (!h)
        h = name_hash(name);
    if (!h) {
        if (!l->c->unmatched++)
            wcscpy_s(l->c->first_unmatched, MAX_PATH, sub);
        return;
    }
    if (add_rep(h, l->prio, full))
        l->c->found++;
}

/* 1 when the pack is the source's (listed into s_rep). */
static int src_list(const WCHAR *root, int prio, PackCount *c)
{
    char u[MAX_PATH * 3];
    SrcList l;

    if (!s_src.list
        || !WideCharToMultiByte(CP_UTF8, 0, root, -1, u, (int)sizeof u, NULL, NULL))
        return 0;
    l.root = root;
    l.prio = prio;
    l.c = c;
    return s_src.list(u, src_each, &l, s_src.ctx) != 0;
}

/* One pack: every PNG below root (rel = the folder inside it, "" at the
 * top), by the namer, else by the hash its name starts with. */
static void scan_pack(const WCHAR *root, const WCHAR *rel, int prio, int depth,
                      PackCount *c)
{
    WCHAR pat[MAX_PATH], sub[MAX_PATH], full[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;

    if (depth > 16)                     /* a folder link round in a loop */
        return;
    if (_snwprintf_s(pat, MAX_PATH, _TRUNCATE, rel[0] ? L"%s\\%s\\*" : L"%s%s\\*",
                     root, rel) < 0)
        return;
    f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE)
        return;
    do {
        uint64_t h = 0;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (_snwprintf_s(sub, MAX_PATH, _TRUNCATE, rel[0] ? L"%s\\%s" : L"%s%s",
                         rel, fd.cFileName) < 0
            || _snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", root, sub) < 0) {
            c->too_long++;
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_pack(root, sub, prio, depth + 1, c);
            continue;
        }
        if (!is_png(fd.cFileName))
            continue;
        if (s_namer) {
            char u[MAX_PATH * 3];
            if (WideCharToMultiByte(CP_UTF8, 0, sub, -1, u, (int)sizeof u, NULL, NULL))
                h = s_namer(u, s_namer_ctx);
        }
        if (!h)
            h = name_hash(fd.cFileName);
        if (!h) {
            if (!c->unmatched++)
                wcscpy_s(c->first_unmatched, MAX_PATH, sub);
            continue;
        }
        {
            Replacement *r = add_rep(h, prio, full);
            if (r) {
                r->stamp = stamp_of(fd.ftLastWriteTime, fd.nFileSizeLow);
                c->found++;
            }
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

/* Sorted for tex_replace_find, each hash once: the highest folder's. */
static void finish(void)
{
    int i, j, hidden = 0;
    if (!s_nrep)
        return;
    qsort(s_rep, (size_t)s_nrep, sizeof *s_rep, cmp_rep);
    for (i = j = 0; i < s_nrep; i++) {
        if (j && s_rep[j - 1].hash == s_rep[i].hash) {
            hidden++;
            continue;
        }
        if (i != j)
            s_rep[j] = s_rep[i];
        j++;
    }
    s_nrep = j;
    if (s_npack || s_nfile)
        fprintf(stderr, "[TEXREP] %d texture(s) replaced; %d PNG(s) left out for one "
                "higher up that replaces the same texture\n", s_nrep, hidden);
}

void tex_replace_set_namer(TexReplaceNamer namer, void *ctx)
{
    s_namer = namer;
    s_namer_ctx = ctx;
}

int tex_replace_set_packs(const char *const *dirs, int n)
{
    WCHAR *w[MAX_PACKS];
    int i, k = 0;

    for (i = 0; i < n && k < MAX_PACKS; i++) {
        if (!(w[k] = (WCHAR *)malloc(MAX_PATH * sizeof(WCHAR)))) {
            while (k)
                free(w[--k]);
            return 0;
        }
        to_wide_dir(dirs[i], w[k++]);
    }
    AcquireSRWLockExclusive(&s_want_lock);
    for (i = 0; i < s_nwant; i++)
        free(s_want[i]);
    if (k)
        memcpy(s_want, w, (size_t)k * sizeof *w);
    s_nwant = k;
    InterlockedExchange(&s_want_new, 1);
    ReleaseSRWLockExclusive(&s_want_lock);
    return 1;
}

void tex_replace_set_files(const uint64_t *hashes, const char *const *paths, int n)
{
    int i, k = 0;

    AcquireSRWLockExclusive(&s_want_lock);
    for (i = 0; i < n && k < MAX_FILES; i++) {
        if (!hashes[i] || !paths[i])
            continue;
        s_wfile[k].hash = hashes[i];
        to_wide_dir(paths[i], s_wfile[k].path);
        k++;
    }
    s_nwfile = k;
    InterlockedExchange(&s_wfile_new, 1);
    ReleaseSRWLockExclusive(&s_want_lock);
}

/* 1 when the single files are other ones than before (not only the layers). */
static int take_files(void)
{
    int changed = 0;
    if (!s_wfile_new)
        return 0;
    AcquireSRWLockExclusive(&s_want_lock);
    changed = s_nfile != s_nwfile || memcmp(s_file, s_wfile, (size_t)s_nfile * sizeof *s_file);
    memcpy(s_file, s_wfile, sizeof s_file);
    s_nfile = s_nwfile;
    layers_take();
    InterlockedExchange(&s_wfile_new, 0);
    ReleaseSRWLockExclusive(&s_want_lock);
    return changed;
}

/* The list tex_replace_set_packs left, if there is one, becomes the packs
 * listed. 1 when it did. */
static int take_wanted(void)
{
    int i;
    if (!s_want_new)
        return 0;
    AcquireSRWLockExclusive(&s_want_lock);
    for (i = 0; i < s_npack; i++)
        free(s_pack[i]);
    if (s_nwant)
        memcpy(s_pack, s_want, (size_t)s_nwant * sizeof *s_want);
    s_npack = s_nwant;
    s_nwant = 0;
    InterlockedExchange(&s_want_new, 0);
    ReleaseSRWLockExclusive(&s_want_lock);
    return 1;
}

/* Every folder listed into s_rep (empty before): the packs in order, then
 * the base folder underneath. */
static void list_all(void)
{
    const char *e;
    int i;
    for (i = 0; i < s_nfile; i++)       /* the single PNGs above every pack */
        add_rep(s_file[i].hash, -1, s_file[i].path);
    if (s_nfile)
        fprintf(stderr, "[TEXREP] %d single PNG(s) above the packs (the first: %S)\n",
                s_nfile, s_file[0].path);
    for (i = 0; i < s_npack; i++) {
        DWORD a = GetFileAttributesW(s_pack[i]);
        PackCount c;
        memset(&c, 0, sizeof c);
        if (src_list(s_pack[i], i, &c)) {
            ;                           /* inside the title's archive */
        } else if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            fprintf(stderr, "[TEXREP] pack %S: no such folder\n", s_pack[i]);
            continue;
        } else {
            scan_pack(s_pack[i], L"", i, 0, &c);
        }
        fprintf(stderr, "[TEXREP] pack %S: %d replacement texture(s)", s_pack[i], c.found);
        if (c.unmatched)
            fprintf(stderr, "; %d PNG(s) named after no texture (the first: %S)",
                    c.unmatched, c.first_unmatched);
        if (c.too_long)
            fprintf(stderr, "; %d path(s) too long", c.too_long);
        fputc('\n', stderr);
    }
    e = getenv("RECOMP_TEX_REPLACE");
    if (e && *e) {
        WCHAR dir[MAX_PATH];
        to_wide_dir(e, dir);
        scan(dir, s_npack);             /* underneath every pack */
    }
    finish();
}

static void init(void)
{
    const char *e;
    if (s_init)
        return;
    s_init = 1;
    take_wanted();
    take_files();
    list_all();
    e = getenv("RECOMP_TEX_HASH_DUMP");
    if (e && *e) {
        to_wide_dir(e, s_dump_dir);
        CreateDirectoryW(s_dump_dir, NULL);
        s_dumped = (uint64_t *)calloc(DUMPED_SLOTS, sizeof *s_dumped);
        s_dump = s_dumped != NULL;
        fprintf(stderr, "[TEXREP] dumping textures to %S\n", s_dump_dir);
    }
}

int tex_replace_active(void)
{
    init();
    return s_nrep > 0 || s_dump || layers_listed();
}

int tex_replace_reload(void)
{
    LARGE_INTEGER t0, t1, f;
    int packs, files;
    ahead_take();
    if (!s_init || (!s_want_new && !s_wfile_new))
        return 0;                       /* not listed yet: init takes the list */
    QueryPerformanceCounter(&t0);
    packs = take_wanted();
    files = take_files();
    laid_free();                        /* a pack's picture under them may be another now */
    if (!packs && !files)
        return 1;                       /* only the layers: the folders are as listed */
    s_nrep = 0;
    fprintf(stderr, "[TEXREP] new pack list (%d pack(s)): listing the folders again\n",
            s_npack);
    list_all();
    pool_relisted();
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    fprintf(stderr, "[TEXREP] %d texture(s) replaced now (listed in %.0f ms)\n", s_nrep,
            (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart);
    return 1;
}

typedef struct {
    WCHAR     path[MAX_PATH];
    uint32_t *px;
    uint32_t  w, h;
} Decoded;

/* Decode r's PNG into B8G8R8A8 rows. 1 on success. On any thread. */
static int decode(Decoded *r)
{
    IWICImagingFactory *f = wic();
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICBitmapSource *conv = NULL;
    IWICStream *st = NULL;
    void *mem = NULL;
    size_t mem_n = 0;
    UINT w = 0, h = 0;
    HRESULT hr;

    if (!f)
        return 0;
    if (s_src.read) {                   /* a file inside the title's archive */
        char u[MAX_PATH * 3];
        if (WideCharToMultiByte(CP_UTF8, 0, r->path, -1, u, (int)sizeof u, NULL, NULL)
            && s_src.read(u, &mem, &mem_n, s_src.ctx) && (!mem || mem_n > 0x7FFFFFFFu)) {
            free(mem);
            return 0;
        }
    }
    if (mem) {
        hr = IWICImagingFactory_CreateStream(f, &st);
        if (SUCCEEDED(hr))
            hr = IWICStream_InitializeFromMemory(st, (BYTE *)mem, (DWORD)mem_n);
        if (SUCCEEDED(hr))
            hr = IWICImagingFactory_CreateDecoderFromStream(f, (IStream *)st, NULL,
                    WICDecodeMetadataCacheOnDemand, &dec);
    } else {
        hr = IWICImagingFactory_CreateDecoderFromFilename(f, r->path, NULL,
                GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    }
    if (SUCCEEDED(hr))
        hr = IWICBitmapDecoder_GetFrame(dec, 0, &fr);
    if (SUCCEEDED(hr))
        hr = WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA,
                                    (IWICBitmapSource *)fr, &conv);
    if (SUCCEEDED(hr))
        hr = IWICBitmapSource_GetSize(conv, &w, &h);
    if (SUCCEEDED(hr) && (!w || !h || w > 16384 || h > 16384))
        hr = E_FAIL;
    if (SUCCEEDED(hr)) {
        r->px = (uint32_t *)malloc((size_t)w * h * 4);
        hr = r->px ? IWICBitmapSource_CopyPixels(conv, NULL, w * 4,
                                                 w * h * 4, (BYTE *)r->px)
                   : E_OUTOFMEMORY;
    }
    if (conv) IWICBitmapSource_Release(conv);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (st) IWICStream_Release(st);
    free(mem);
    if (FAILED(hr)) {
        free(r->px);
        r->px = NULL;
        return 0;
    }
    r->w = w;
    r->h = h;
    return 1;
}

/* The layers (tex_replace.h): shared with tex_replace_posix.c. */
static int layer_decode(const WCHAR *path, uint32_t **px, uint32_t *w, uint32_t *h)
{
    Decoded r;
    memset(&r, 0, sizeof r);
    wcscpy_s(r.path, MAX_PATH, path);
    if (!decode(&r))
        return 0;
    *px = r.px;
    *w = r.w;
    *h = r.h;
    return 1;
}
typedef WCHAR LayerPath[MAX_PATH];
#define LAYER_PATH          LayerPath
#define LAYER_TO_PATH(s, o) to_wide_dir(s, o)
#define LAYER_LOCK()        AcquireSRWLockExclusive(&s_want_lock)
#define LAYER_UNLOCK()      ReleaseSRWLockExclusive(&s_want_lock)
#define LAYER_SET_NEW()     InterlockedExchange(&s_wfile_new, 1)
#define LAYER_FMT           "%S"
#include "tex_replace_layers.inc"

static SRWLOCK            s_pool_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_pool_work = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE s_pool_done = CONDITION_VARIABLE_INIT;
static void pool_turn(void);

static DWORD WINAPI pool_main(LPVOID p)
{
    (void)p;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
        pool_turn();
}

static int pool_threads(int n)
{
    int i, k = 0;
    for (i = 0; i < n; i++) {
        HANDLE t = CreateThread(NULL, 0, pool_main, NULL, 0, NULL);
        if (t) {
            CloseHandle(t);
            k++;
        }
    }
    return k;
}

static int pool_cpus(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
}

static uint64_t pool_ram(void)
{
    MEMORYSTATUSEX m;
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
}

static double pool_ms(void)
{
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* The listing's, else (a single file) asked for. */
static uint64_t pool_stamp(const Replacement *r)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (r->stamp)
        return r->stamp;
    return GetFileAttributesExW(r->path, GetFileExInfoStandard, &a)
           ? stamp_of(a.ftLastWriteTime, a.nFileSizeLow) : 0;
}

#define POOL_CHAR     WCHAR
#define POOL_DUP(p)   _wcsdup(p)
#define POOL_LOCK()   AcquireSRWLockExclusive(&s_pool_lock)
#define POOL_UNLOCK() ReleaseSRWLockExclusive(&s_pool_lock)
#define POOL_WAIT(c)  SleepConditionVariableSRW(&(c), &s_pool_lock, INFINITE, 0)
#define POOL_WAKE(c)  WakeAllConditionVariable(&(c))
#define POOL_WAKE1(c) WakeConditionVariable(&(c))
#define AHEAD_SET(v)  InterlockedExchange(&s_ahead_new, (v))
#define AHEAD_NEW()   (s_ahead_new != 0)
#include "tex_replace_pool.inc"


int tex_replace_dumping(void)
{
    init();
    return s_dump;
}

int tex_replace_dump_new(uint64_t hash)
{
    uint32_t i;
    if (!s_dump || !hash || s_ndumped >= DUMPED_SLOTS / 2)
        return 0;
    for (i = (uint32_t)(hash * 0x9E3779B97F4A7C15ull >> 48);
         s_dumped[i]; i = (i + 1) & (DUMPED_SLOTS - 1))
        if (s_dumped[i] == hash)
            return 0;
    s_dumped[i] = hash;
    s_ndumped++;
    return 1;
}

void tex_replace_dump(uint64_t hash, const uint32_t *px, uint32_t w,
                      uint32_t h, uint32_t fmt)
{
    IWICImagingFactory *f = wic();
    IWICStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    WCHAR path[MAX_PATH];
    HRESULT hr;

    if (!f)
        return;
    swprintf_s(path, MAX_PATH, L"%s\\%016llX_%ux%u_f%02X.png", s_dump_dir,
               (unsigned long long)hash, w, h, fmt);
    hr = IWICImagingFactory_CreateStream(f, &st);
    if (SUCCEEDED(hr))
        hr = IWICStream_InitializeFromFilename(st, path, GENERIC_WRITE);
    if (SUCCEEDED(hr))
        hr = IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng,
                                              NULL, &enc);
    if (SUCCEEDED(hr))
        hr = IWICBitmapEncoder_Initialize(enc, (IStream *)st,
                                          WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr))
        hr = IWICBitmapEncoder_CreateNewFrame(enc, &fr, NULL);
    if (SUCCEEDED(hr))
        hr = IWICBitmapFrameEncode_Initialize(fr, NULL);
    if (SUCCEEDED(hr))
        hr = IWICBitmapFrameEncode_SetSize(fr, w, h);
    if (SUCCEEDED(hr))
        hr = IWICBitmapFrameEncode_SetPixelFormat(fr, &pf);
    if (SUCCEEDED(hr) && memcmp(&pf, &GUID_WICPixelFormat32bppBGRA,
                                sizeof pf))
        hr = E_FAIL;                    /* PNG always takes 32bppBGRA */
    if (SUCCEEDED(hr))
        hr = IWICBitmapFrameEncode_WritePixels(fr, h, w * 4, w * h * 4,
                                               (BYTE *)px);
    if (SUCCEEDED(hr))
        hr = IWICBitmapFrameEncode_Commit(fr);
    if (SUCCEEDED(hr))
        hr = IWICBitmapEncoder_Commit(enc);
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    if (FAILED(hr))
        fprintf(stderr, "[TEXREP] could not write %S (0x%08lX)\n", path,
                (unsigned long)hr);
}

#elif !defined(XBOX_D3D11)

void tex_replace_set_namer(TexReplaceNamer namer, void *ctx)
{
    (void)namer; (void)ctx;
}
int tex_replace_set_packs(const char *const *dirs, int n)
{
    (void)dirs; (void)n;
    return 1;
}
void tex_replace_set_files(const uint64_t *hashes, const char *const *paths, int n)
{
    (void)hashes; (void)paths; (void)n;
}
void tex_replace_set_layers(const uint64_t *hashes, const char *const *paths, int n)
{
    (void)hashes; (void)paths; (void)n;
}
void tex_replace_set_editor(const uint64_t *hashes, int n, TexReplaceEditor fn, void *ctx)
{
    (void)hashes; (void)n; (void)fn; (void)ctx;
}
void tex_replace_set_source(const TexReplaceSource *src)
{
    (void)src;
}
int tex_replace_layered(uint64_t hash) { (void)hash; return 0; }
const uint32_t *tex_replace_layers_over(uint64_t hash, const uint32_t *base, uint32_t bw,
                                        uint32_t bh, uint32_t *w, uint32_t *h)
{
    (void)hash; (void)base; (void)bw; (void)bh; (void)w; (void)h;
    return NULL;
}
void tex_replace_prefetch(const uint64_t *hashes, int n)
{
    (void)hashes; (void)n;
}
int tex_replace_active(void) { return 0; }
int tex_replace_reload(void) { return 0; }
const uint32_t *tex_replace_find(uint64_t hash, uint32_t *w, uint32_t *h)
{
    (void)hash; (void)w; (void)h;
    return NULL;
}
int tex_replace_dumping(void) { return 0; }
int tex_replace_dump_new(uint64_t hash) { (void)hash; return 0; }
void tex_replace_dump(uint64_t hash, const uint32_t *px, uint32_t w,
                      uint32_t h, uint32_t fmt)
{
    (void)hash; (void)px; (void)w; (void)h; (void)fmt;
}

#endif
