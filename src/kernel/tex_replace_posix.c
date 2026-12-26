/**
 * Replacement textures on Linux (tex_replace.h): tex_replace.c's twin for
 * the GPU renderer on DXVK-native (XBOX_D3D11 without _WIN32, native Linux
 * N3.9), built only there (src/kernel/CMakeLists.txt).
 *
 * The same rules, order and [TEXREP] lines as tex_replace.c (Windows: wide
 * paths, FindFirstFileW, WIC): here UTF-8 paths, readdir and SDL3's own PNG
 * reader and writer (SDL_LoadPNG / SDL_SavePNG, SDL 3.4). Paths may come
 * with Windows' '\' separators (the title builds them so); they become '/'.
 * A folder's entries are taken in name order, ignoring case, as NTFS lists
 * them, so "the first one found wins in one folder" picks the same file.
 * The namer gets the path inside the pack with '\' separators, as on
 * Windows.
 */
#if defined(XBOX_D3D11) && !defined(_WIN32)

#include "tex_replace.h"

#include <SDL3/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TR_PATH 4096

typedef struct {
    uint64_t hash;
    int      prio;                      /* 0 = the first pack; the base folder last */
    int      seq;                       /* found order: the first wins in one folder */
    char    *path;
    struct Pic *pic;                    /* its decoded picture (tex_replace_pool.inc) */
} Replacement;

static int          s_init;
static int          s_dump;             /* RECOMP_TEX_HASH_DUMP set */
static char         s_dump_dir[TR_PATH];
static Replacement *s_rep;
static int          s_nrep, s_caprep;

#define MAX_PACKS 64
static char           *s_pack[MAX_PACKS];   /* the packs listed, in order */
static int             s_npack;
/* tex_replace_set_packs' list, from any thread, until the back end's thread
 * takes it (take_wanted). */
static pthread_mutex_t s_want_lock = PTHREAD_MUTEX_INITIALIZER;
static char           *s_want[MAX_PACKS];
static int             s_nwant;
static atomic_int      s_want_new;          /* s_want not taken yet */
static TexReplaceNamer s_namer;
static void           *s_namer_ctx;
/* tex_replace_set_files' single PNGs: asked for (under s_want_lock) and
 * listed. */
#define MAX_FILES 64
typedef struct {
    uint64_t hash;
    char     path[TR_PATH];
} OneFile;
static OneFile         s_wfile[MAX_FILES], s_file[MAX_FILES];
static int             s_nwfile, s_nfile;
static atomic_int      s_wfile_new;         /* s_wfile (or the layers' list) not taken yet */
/* tex_replace_set_layers' PNGs: tex_replace_layers.inc, included below. */
static void layers_take(void);
static void laid_free(void);
static int layers_listed(void);
/* The decoded pictures: tex_replace_pool.inc, included below. */
static atomic_int      s_ahead_new;         /* tex_replace_prefetch's list not taken yet */
static void ahead_take(void);
static void pool_relisted(void);

#define DUMPED_SLOTS 65536              /* hashes dumped so far (0 = empty) */
static uint64_t    *s_dumped;
static int          s_ndumped;

/* A folder path as given (UTF-8, '\' or '/'): '/' separators, no trailing
 * one. */
static void to_dir(const char *s, char *out)
{
    size_t n;
    char *q;
    snprintf(out, TR_PATH, "%s", s);
    for (q = out; *q; q++)
        if (*q == '\\')
            *q = '/';
    n = strlen(out);
    while (n > 1 && out[n - 1] == '/')
        out[--n] = '\0';
}

/* The hash a file name starts with: 16 hex digits. 0 when it does not. */
static uint64_t name_hash(const char *name)
{
    uint64_t h = 0;
    int i;
    for (i = 0; i < 16; i++) {
        char c = name[i];
        int v = c >= '0' && c <= '9' ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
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

static Replacement *add_rep(uint64_t hash, int prio, const char *path)
{
    Replacement *r;
    char *p;
    if (s_nrep == s_caprep) {
        int cap = s_caprep ? s_caprep * 2 : 64;
        Replacement *n = (Replacement *)realloc(s_rep, (size_t)cap * sizeof *n);
        if (!n)
            return NULL;
        s_rep = n;
        s_caprep = cap;
    }
    if (!(p = strdup(path)))
        return NULL;
    r = &s_rep[s_nrep];
    memset(r, 0, sizeof *r);
    r->hash = hash;
    r->prio = prio;
    r->seq = s_nrep++;
    r->path = p;
    return r;
}

static void free_reps(void)
{
    int i;
    for (i = 0; i < s_nrep; i++)
        free(s_rep[i].path);
    s_nrep = 0;
}

/* A folder's entry names, without "." and "..", in NTFS's order (ignoring
 * case); NULL when it cannot be read. Free with free_names. */
static int cmp_name(const void *a, const void *b)
{
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    int c = strcasecmp(x, y);
    return c ? c : strcmp(x, y);
}

static char **list_dir(const char *dir, int *count)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char **v = NULL;
    int n = 0, cap = 0;

    *count = 0;
    if (!d)
        return NULL;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (n == cap) {
            char **nv;
            cap = cap ? cap * 2 : 64;
            nv = (char **)realloc(v, (size_t)cap * sizeof *nv);
            if (!nv)
                break;
            v = nv;
        }
        if (!(v[n] = strdup(e->d_name)))
            break;
        n++;
    }
    closedir(d);
    if (!v) {
        v = (char **)malloc(sizeof *v);
        if (!v)
            return NULL;
    }
    qsort(v, (size_t)n, sizeof *v, cmp_name);
    *count = n;
    return v;
}

static void free_names(char **v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int is_png(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && !strcasecmp(name + n - 4, ".png");
}

/* The base folder: its PNGs right in it, named by hash. */
static void scan(const char *dir, int prio)
{
    char path[TR_PATH];
    char **names;
    int i, count, n = 0, pngs = 0;

    names = list_dir(dir, &count);
    for (i = 0; names && i < count; i++)
        pngs += is_png(names[i]);
    if (!names || !pngs) {
        fprintf(stderr, "[TEXREP] no replacement textures in %s\n", dir);
        if (names)
            free_names(names, count);
        return;
    }
    for (i = 0; i < count; i++) {
        uint64_t h = name_hash(names[i]);
        if (!h || !is_png(names[i]))
            continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) >= (int)sizeof path
            || is_dir(path))
            continue;
        if (!add_rep(h, prio, path))
            break;
        n++;
    }
    free_names(names, count);
    fprintf(stderr, "[TEXREP] %d replacement texture(s) in %s\n", n, dir);
}

typedef struct {
    int  found, unmatched, too_long;
    char first_unmatched[TR_PATH];
} PackCount;

/* One pack: every PNG below root (rel = the folder inside it, "" at the
 * top, '\' separators as the namer wants it), by the namer, else by the
 * hash its name starts with. */
static void scan_pack(const char *root, const char *rel, int prio, int depth,
                      PackCount *c)
{
    char dir[TR_PATH], sub[TR_PATH], full[TR_PATH];
    char **names;
    int i, count;
    char *q;

    if (depth > 16)                     /* a folder link round in a loop */
        return;
    if (snprintf(dir, sizeof dir, rel[0] ? "%s/%s" : "%s%s", root, rel) >= (int)sizeof dir)
        return;
    for (q = dir; *q; q++)
        if (*q == '\\')
            *q = '/';
    names = list_dir(dir, &count);
    if (!names)
        return;
    for (i = 0; i < count; i++) {
        uint64_t h = 0;
        if (snprintf(sub, sizeof sub, rel[0] ? "%s\\%s" : "%s%s", rel,
                     names[i]) >= (int)sizeof sub
            || snprintf(full, sizeof full, "%s/%s", dir, names[i]) >= (int)sizeof full) {
            c->too_long++;
            continue;
        }
        if (is_dir(full)) {
            scan_pack(root, sub, prio, depth + 1, c);
            continue;
        }
        if (!is_png(names[i]))
            continue;
        if (s_namer)
            h = s_namer(sub, s_namer_ctx);
        if (!h)
            h = name_hash(names[i]);
        if (!h) {
            if (!c->unmatched++)
                snprintf(c->first_unmatched, sizeof c->first_unmatched, "%s", sub);
            continue;
        }
        if (add_rep(h, prio, full))
            c->found++;
    }
    free_names(names, count);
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
    const char *root;
    int         prio;
    PackCount  *c;
} SrcList;

/* One file of a pack the source listed: as scan_pack takes a file. */
static void src_each(const char *rel, void *each_ctx)
{
    SrcList *l = (SrcList *)each_ctx;
    char sub[TR_PATH], full[TR_PATH], *q, *name;
    uint64_t h = 0;

    if (snprintf(sub, sizeof sub, "%s", rel) >= (int)sizeof sub
        || snprintf(full, sizeof full, "%s/%s", l->root, rel) >= (int)sizeof full) {
        l->c->too_long++;
        return;
    }
    for (q = full; *q; q++)
        if (*q == '\\')
            *q = '/';
    for (name = sub, q = sub; *q; q++) {        /* the namer's separators */
        if (*q == '/')
            *q = '\\';
        if (*q == '\\')
            name = q + 1;
    }
    if (!is_png(name))
        return;
    if (s_namer)
        h = s_namer(sub, s_namer_ctx);
    if (!h)
        h = name_hash(name);
    if (!h) {
        if (!l->c->unmatched++)
            snprintf(l->c->first_unmatched, sizeof l->c->first_unmatched, "%s", sub);
        return;
    }
    if (add_rep(h, l->prio, full))
        l->c->found++;
}

/* 1 when the pack is the source's (listed into s_rep). */
static int src_list(const char *root, int prio, PackCount *c)
{
    SrcList l;

    if (!s_src.list)
        return 0;
    l.root = root;
    l.prio = prio;
    l.c = c;
    return s_src.list(root, src_each, &l, s_src.ctx) != 0;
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
            free(s_rep[i].path);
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
    char *w[MAX_PACKS];
    int i, k = 0;

    for (i = 0; i < n && k < MAX_PACKS; i++) {
        if (!(w[k] = (char *)malloc(TR_PATH))) {
            while (k)
                free(w[--k]);
            return 0;
        }
        to_dir(dirs[i], w[k++]);
    }
    pthread_mutex_lock(&s_want_lock);
    for (i = 0; i < s_nwant; i++)
        free(s_want[i]);
    if (k)
        memcpy(s_want, w, (size_t)k * sizeof *w);
    s_nwant = k;
    atomic_store(&s_want_new, 1);
    pthread_mutex_unlock(&s_want_lock);
    return 1;
}

void tex_replace_set_files(const uint64_t *hashes, const char *const *paths, int n)
{
    int i, k = 0;

    pthread_mutex_lock(&s_want_lock);
    for (i = 0; i < n && k < MAX_FILES; i++) {
        if (!hashes[i] || !paths[i])
            continue;
        s_wfile[k].hash = hashes[i];
        to_dir(paths[i], s_wfile[k].path);
        k++;
    }
    s_nwfile = k;
    atomic_store(&s_wfile_new, 1);
    pthread_mutex_unlock(&s_want_lock);
}

/* 1 when the single files are other ones than before (not only the layers). */
static int take_files(void)
{
    int changed = 0;
    if (!atomic_load(&s_wfile_new))
        return 0;
    pthread_mutex_lock(&s_want_lock);
    changed = s_nfile != s_nwfile || memcmp(s_file, s_wfile, (size_t)s_nfile * sizeof *s_file);
    memcpy(s_file, s_wfile, sizeof s_file);
    s_nfile = s_nwfile;
    layers_take();
    atomic_store(&s_wfile_new, 0);
    pthread_mutex_unlock(&s_want_lock);
    return changed;
}

/* The list tex_replace_set_packs left, if there is one, becomes the packs
 * listed. 1 when it did. */
static int take_wanted(void)
{
    int i;
    if (!atomic_load(&s_want_new))
        return 0;
    pthread_mutex_lock(&s_want_lock);
    for (i = 0; i < s_npack; i++)
        free(s_pack[i]);
    if (s_nwant)
        memcpy(s_pack, s_want, (size_t)s_nwant * sizeof *s_want);
    s_npack = s_nwant;
    s_nwant = 0;
    atomic_store(&s_want_new, 0);
    pthread_mutex_unlock(&s_want_lock);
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
        fprintf(stderr, "[TEXREP] %d single PNG(s) above the packs (the first: %s)\n",
                s_nfile, s_file[0].path);
    for (i = 0; i < s_npack; i++) {
        PackCount c;
        memset(&c, 0, sizeof c);
        if (src_list(s_pack[i], i, &c)) {
            ;                           /* inside the title's archive */
        } else if (!is_dir(s_pack[i])) {
            fprintf(stderr, "[TEXREP] pack %s: no such folder\n", s_pack[i]);
            continue;
        } else {
            scan_pack(s_pack[i], "", i, 0, &c);
        }
        fprintf(stderr, "[TEXREP] pack %s: %d replacement texture(s)", s_pack[i], c.found);
        if (c.unmatched)
            fprintf(stderr, "; %d PNG(s) named after no texture (the first: %s)",
                    c.unmatched, c.first_unmatched);
        if (c.too_long)
            fprintf(stderr, "; %d path(s) too long", c.too_long);
        fputc('\n', stderr);
    }
    e = getenv("RECOMP_TEX_REPLACE");
    if (e && *e) {
        char dir[TR_PATH];
        to_dir(e, dir);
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
        to_dir(e, s_dump_dir);
        mkdir(s_dump_dir, 0777);
        s_dumped = (uint64_t *)calloc(DUMPED_SLOTS, sizeof *s_dumped);
        s_dump = s_dumped != NULL;
        fprintf(stderr, "[TEXREP] dumping textures to %s\n", s_dump_dir);
    }
}

int tex_replace_active(void)
{
    init();
    return s_nrep > 0 || s_dump || layers_listed();
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

int tex_replace_reload(void)
{
    double t0;
    int packs, files;
    ahead_take();
    if (!s_init || (!atomic_load(&s_want_new) && !atomic_load(&s_wfile_new)))
        return 0;                       /* not listed yet: init takes the list */
    t0 = now_ms();
    packs = take_wanted();
    files = take_files();
    laid_free();                        /* a pack's picture under them may be another now */
    if (!packs && !files)
        return 1;                       /* only the layers: the folders are as listed */
    free_reps();
    fprintf(stderr, "[TEXREP] new pack list (%d pack(s)): listing the folders again\n",
            s_npack);
    list_all();
    pool_relisted();
    fprintf(stderr, "[TEXREP] %d texture(s) replaced now (listed in %.0f ms)\n", s_nrep,
            now_ms() - t0);
    return 1;
}

typedef struct {
    const char *path;
    uint32_t   *px;
    uint32_t    w, h;
} Decoded;

/* Decode r's PNG into B8G8R8A8 rows (SDL's BGRA32: those bytes in memory,
 * straight alpha, as WIC's 32bppBGRA). 1 on success. On any thread. */
static int decode(Decoded *r)
{
    SDL_Surface *png = NULL, *conv = NULL;
    void *mem = NULL;
    size_t mem_n = 0;
    uint32_t y;
    int ok = 0;

    if (s_src.read && s_src.read(r->path, &mem, &mem_n, s_src.ctx)) {
        /* a file inside the title's archive */
        SDL_IOStream *io = mem ? SDL_IOFromConstMem(mem, mem_n) : NULL;
        if (io)
            png = SDL_LoadPNG_IO(io, true);
    } else {
        png = SDL_LoadPNG(r->path);
    }

    if (png)
        conv = SDL_ConvertSurface(png, SDL_PIXELFORMAT_BGRA32);
    if (conv && conv->w > 0 && conv->h > 0 && conv->w <= 16384 && conv->h <= 16384
        && SDL_LockSurface(conv)) {
        uint32_t w = (uint32_t)conv->w, h = (uint32_t)conv->h;
        r->px = (uint32_t *)malloc((size_t)w * h * 4);
        if (r->px) {
            for (y = 0; y < h; y++)
                memcpy(r->px + (size_t)y * w,
                       (const uint8_t *)conv->pixels + (size_t)y * (size_t)conv->pitch,
                       (size_t)w * 4);
            r->w = w;
            r->h = h;
            ok = 1;
        }
        SDL_UnlockSurface(conv);
    }
    SDL_DestroySurface(conv);
    SDL_DestroySurface(png);
    free(mem);
    return ok;
}

/* The layers (tex_replace.h): shared with tex_replace.c. */
static int layer_decode(const char *path, uint32_t **px, uint32_t *w, uint32_t *h)
{
    Decoded r;
    memset(&r, 0, sizeof r);
    r.path = path;
    if (!decode(&r))
        return 0;
    *px = r.px;
    *w = r.w;
    *h = r.h;
    return 1;
}
typedef char LayerPath[TR_PATH];
#define LAYER_PATH          LayerPath
#define LAYER_TO_PATH(s, o) to_dir(s, o)
#define LAYER_LOCK()        pthread_mutex_lock(&s_want_lock)
#define LAYER_UNLOCK()      pthread_mutex_unlock(&s_want_lock)
#define LAYER_SET_NEW()     atomic_store(&s_wfile_new, 1)
#define LAYER_FMT           "%s"
#include "tex_replace_layers.inc"

static pthread_mutex_t s_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pool_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  s_pool_done = PTHREAD_COND_INITIALIZER;
static void pool_turn(void);

static void *pool_main(void *p)
{
    for (;;)
        pool_turn();
    return p;
}

static int pool_threads(int n)
{
    int i, k = 0;
    for (i = 0; i < n; i++) {
        pthread_t t;
        if (!pthread_create(&t, NULL, pool_main, NULL)) {
            pthread_detach(t);
            k++;
        }
    }
    return k;
}

static int pool_cpus(void)
{
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
}

static uint64_t pool_ram(void)
{
    long n = sysconf(_SC_PHYS_PAGES), s = sysconf(_SC_PAGESIZE);
    return n > 0 && s > 0 ? (uint64_t)n * (uint64_t)s : 0;
}

static double pool_ms(void)
{
    return now_ms();
}

static uint64_t pool_stamp(const Replacement *r)
{
    struct stat st;
    if (stat(r->path, &st))
        return 0;
    return (((uint64_t)st.st_mtim.tv_sec << 30 ^ (uint64_t)st.st_mtim.tv_nsec)
            * 0x9E3779B97F4A7C15ull) ^ (uint64_t)st.st_size;
}

#define POOL_CHAR     char
#define POOL_DUP(p)   strdup(p)
#define POOL_LOCK()   pthread_mutex_lock(&s_pool_lock)
#define POOL_UNLOCK() pthread_mutex_unlock(&s_pool_lock)
#define POOL_WAIT(c)  pthread_cond_wait(&(c), &s_pool_lock)
#define POOL_WAKE(c)  pthread_cond_broadcast(&(c))
#define POOL_WAKE1(c) pthread_cond_signal(&(c))
#define AHEAD_SET(v)  atomic_store(&s_ahead_new, (v))
#define AHEAD_NEW()   (atomic_load(&s_ahead_new) != 0)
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
    char path[TR_PATH];
    SDL_Surface *s;

    snprintf(path, sizeof path, "%s/%016llX_%ux%u_f%02X.png", s_dump_dir,
             (unsigned long long)hash, w, h, fmt);
    s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_BGRA32,
                              (void *)px, (int)(w * 4));
    if (!s || !SDL_SavePNG(s, path))
        fprintf(stderr, "[TEXREP] could not write %s (%s)\n", path, SDL_GetError());
    SDL_DestroySurface(s);
}

#endif /* XBOX_D3D11 && !_WIN32 */
