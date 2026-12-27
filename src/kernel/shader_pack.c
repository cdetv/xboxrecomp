/* The packed shader cache (shader_pack.h).
 *
 * File: "SPK1", u32 count; then per shader a Rec and its bytes. Never edited in
 * place but for Rec.used: a merge or prune writes a new file beside it and
 * renames. A record whose bytes do not match its sum is left out when the file
 * is read (that shader is compiled again), and the first record that makes no
 * sense ends the reading. */
#include "host_d3d11.h"      /* windows.h; nothing without the GPU renderer (XBOX_D3D11): stubs at the end */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shader_pack.h"

#if defined(XBOX_D3D11)

#define PACK_MAGIC 0x314B5053u          /* "SPK1" */
#define REC_MAGIC  0x31525053u          /* "SPR1" */
#define ONE_MAX    (1u << 20)           /* a shader's bytes, as the loose loader's limit */

typedef struct {
    uint32_t magic, size;
    uint64_t key, used;                 /* used: FILETIME */
    uint32_t sum, zero;
} Rec;                                  /* 32 bytes, no padding */

typedef struct { uint64_t key, used; uint32_t size, sum, at; } Entry;   /* at: the bytes' place in the file */
typedef struct { Entry *e; uint32_t n; uint8_t *data; } Pack;   /* sorted by key */

static const char *const k_ext[SHADER_PACK_KINDS] = { "vso", "cso" };
static struct { INIT_ONCE once; CRITICAL_SECTION cs; Pack p; FILE *touch; } s_k[SHADER_PACK_KINDS] = {
    { INIT_ONCE_STATIC_INIT }, { INIT_ONCE_STATIC_INIT } };

static const char *folder(void)
{
    const char *dir = getenv("RECOMP_VSH_GPU_CACHE"), *off = getenv("RECOMP_SHADER_PACK");
    return !dir || !dir[0] || !strcmp(dir, "0") || strlen(dir) > MAX_PATH - 40 || (off && off[0] == '0')
           ? NULL : dir;
}

static uint64_t now_ft(void)
{
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    return (uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime;
}

static uint32_t sum_of(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull ^ n, w;
    for (; n >= 8; p += 8, n -= 8) {
        memcpy(&w, p, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; n; p++, n--)
        h = (h ^ *p) * 0x100000001B3ull;
    return (uint32_t)(h ^ h >> 32);
}

static int by_key(const void *a, const void *b)
{
    const uint64_t x = ((const Entry *)a)->key, y = ((const Entry *)b)->key;
    return x < y ? -1 : x > y;
}

static Entry *find(const Pack *p, uint64_t key)
{
    Entry k;
    k.key = key;
    return p->n ? (Entry *)bsearch(&k, p->e, p->n, sizeof k, by_key) : NULL;
}

static uint8_t *read_all(const char *path, size_t *size)
{
    FILE *f = NULL;
    uint8_t *d = NULL;
    long n;
    if (fopen_s(&f, path, "rb") || !f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && (d = (uint8_t *)malloc((size_t)n)) != NULL && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }
    fclose(f);
    *size = d ? (size_t)n : 0;
    return d;
}

static void pack_free(Pack *p)
{
    free(p->e);
    free(p->data);
    memset(p, 0, sizeof *p);
}

/* The file read and checked; p empty when there is none. 0: it is there but
 * cannot be opened now (another copy of the program writes in it). */
static int pack_read(const char *path, Pack *p)
{
    size_t size, at = 8;
    uint32_t cap = 0, bad = 0, i, m;

    memset(p, 0, sizeof *p);
    p->data = read_all(path, &size);
    if (!p->data)
        return GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
    if (size < 8 || memcmp(p->data, "SPK1", 4)) {
        pack_free(p);
        return 1;
    }
    while (at + sizeof(Rec) <= size) {
        Rec r;
        memcpy(&r, p->data + at, sizeof r);
        at += sizeof r;
        if (r.magic != REC_MAGIC || !r.size || r.size >= ONE_MAX || r.size > size - at)
            break;
        if (sum_of(p->data + at, r.size) != r.sum) {
            bad++;
        } else {
            Entry *e;
            if (p->n == cap) {
                Entry *g = (Entry *)realloc(p->e, (cap = cap ? cap * 2 : 1024) * sizeof *g);
                if (!g)
                    break;
                p->e = g;
            }
            e = &p->e[p->n];
            e->key = r.key;
            e->used = r.used;
            e->size = r.size;
            e->sum = r.sum;
            e->at = (uint32_t)at;
            p->n++;
        }
        at += r.size;
    }
    if (bad || at != size)
        fprintf(stderr, "[SHPACK] %s: %u damaged, the rest from %u of %u bytes left out\n", path, bad,
                (unsigned)at, (unsigned)size);
    if (p->n)
        qsort(p->e, p->n, sizeof *p->e, by_key);
    for (i = m = 0; i < p->n; i++)
        if (!m || p->e[m - 1].key != p->e[i].key)
            p->e[m++] = p->e[i];
    p->n = m;
    return 1;
}

static void pack_path(int kind, char *out, size_t cap)
{
    snprintf(out, cap, "%s\\%s.pack", folder(), k_ext[kind]);
}

static BOOL CALLBACK open_once(PINIT_ONCE o, PVOID arg, PVOID *ctx)
{
    const int kind = (int)(intptr_t)arg;
    char path[MAX_PATH];
    (void)o;
    (void)ctx;
    InitializeCriticalSection(&s_k[kind].cs);
    if (folder()) {
        pack_path(kind, path, sizeof path);
        pack_read(path, &s_k[kind].p);
    }
    return TRUE;
}

static int ready(int kind)
{
    if (kind < 0 || kind >= SHADER_PACK_KINDS || !folder())
        return 0;
    InitOnceExecuteOnce(&s_k[kind].once, open_once, (PVOID)(intptr_t)kind, NULL);
    return 1;
}

void *shader_pack_get(int kind, uint64_t key, size_t *n)
{
    void *out = NULL;
    Entry e = { 0 }, *p;
    int have, mem = 0;

    if (!ready(kind))
        return NULL;
    EnterCriticalSection(&s_k[kind].cs);
    p = find(&s_k[kind].p, key);
    have = p != NULL;
    if (have) {
        e = *p;
        if (s_k[kind].p.data && (mem = 1, out = malloc(e.size)) != NULL)
            memcpy(out, s_k[kind].p.data + e.at, e.size);
    }
    LeaveCriticalSection(&s_k[kind].cs);
    if (have && !mem) {                 /* dropped from memory: the file, checked (another copy may have replaced it) */
        char path[MAX_PATH];
        FILE *f = NULL;
        pack_path(kind, path, sizeof path);
        if (!fopen_s(&f, path, "rb") && f) {
            if ((out = malloc(e.size)) != NULL
                && (fseek(f, (long)e.at, SEEK_SET) || fread(out, 1, e.size, f) != e.size
                    || sum_of((uint8_t *)out, e.size) != e.sum)) {
                free(out);
                out = NULL;
            }
            fclose(f);
        }
    }
    if (out)
        *n = e.size;
    return out;
}

uint32_t shader_pack_count(int kind)
{
    uint32_t n;
    if (!ready(kind))
        return 0;
    EnterCriticalSection(&s_k[kind].cs);
    n = s_k[kind].p.n;
    LeaveCriticalSection(&s_k[kind].cs);
    return n;
}

uint64_t shader_pack_key(int kind, uint32_t i)
{
    uint64_t key;
    if (!ready(kind))
        return 0;
    EnterCriticalSection(&s_k[kind].cs);
    key = i < s_k[kind].p.n ? s_k[kind].p.e[i].key : 0;
    LeaveCriticalSection(&s_k[kind].cs);
    return key;
}

void shader_pack_drop_data(int kind)
{
    if (!ready(kind))
        return;
    EnterCriticalSection(&s_k[kind].cs);
    free(s_k[kind].p.data);
    s_k[kind].p.data = NULL;
    LeaveCriticalSection(&s_k[kind].cs);
}

int shader_pack_touch(int kind, uint64_t key)
{
    Entry *e;
    int ok = 0;

    if (!ready(kind))
        return 0;
    EnterCriticalSection(&s_k[kind].cs);
    if ((e = find(&s_k[kind].p, key)) != NULL) {
        char path[MAX_PATH];
        FILE *f = s_k[kind].touch;
        e->used = now_ft();
        ok = 1;
        if (!f) {
            pack_path(kind, path, sizeof path);
            if (fopen_s(&f, path, "r+b"))
                f = NULL;
            s_k[kind].touch = f;
        }
        if (f && !fseek(f, (long)(e->at - sizeof(Rec) + offsetof(Rec, used)), SEEK_SET)) {
            fwrite(&e->used, sizeof e->used, 1, f);
            fflush(f);
        }
    }
    LeaveCriticalSection(&s_k[kind].cs);
    return ok;
}

int shader_pack_parse(const char *path, int *kind, uint64_t *key)
{
    size_t n = strlen(path), i;
    uint64_t k = 0;
    if (n < 20 || (n > 20 && path[n - 21] != '\\' && path[n - 21] != '/') || path[n - 4] != '.')
        return 0;
    for (*kind = 0; *kind < SHADER_PACK_KINDS && _stricmp(path + n - 3, k_ext[*kind]); ++*kind)
        ;
    if (*kind == SHADER_PACK_KINDS)
        return 0;
    for (i = n - 20; i < n - 4; i++) {
        const char c = path[i];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10
                    : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0)
            return 0;
        k = k << 4 | (uint64_t)d;
    }
    *key = k;
    return 1;
}

static int put(FILE *f, uint64_t key, uint64_t used, const uint8_t *d, uint32_t n)
{
    Rec r = { REC_MAGIC, n, key, used, sum_of(d, n), 0 };
    return fwrite(&r, sizeof r, 1, f) == 1 && fwrite(d, 1, n, f) == n;
}

typedef struct { uint64_t key, used; } Loose;

static Loose *loose_list(int kind, unsigned *count)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    Loose *l = NULL;
    unsigned n = 0, cap = 0;
    HANDLE h;

    snprintf(pattern, sizeof pattern, "%s\\*.%s", folder(), k_ext[kind]);
    h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            int k;
            uint64_t key;
            if (strlen(fd.cFileName) != 20 || !shader_pack_parse(fd.cFileName, &k, &key) || k != kind)
                continue;
            if (n == cap) {
                Loose *g = (Loose *)realloc(l, (cap = cap ? cap * 2 : 256) * sizeof *g);
                if (!g)
                    break;
                l = g;
            }
            l[n].key = key;
            l[n++].used = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    *count = n;
    return l;
}

static void loose_path(int kind, uint64_t key, char *out, size_t cap)
{
    snprintf(out, cap, "%s\\%016llX.%s", folder(), (unsigned long long)key, k_ext[kind]);
}

/* The pack written anew: its entries last used at or after older_than, then
 * the loose files l (done[i] set for each taken). 1 when it is in place. */
static int rewrite(int kind, uint64_t older_than, const Loose *l, unsigned nl, uint8_t *done, unsigned *gone)
{
    char path[MAX_PATH], tmp[MAX_PATH + 16], lp[MAX_PATH];
    Pack p, was;
    FILE *f = NULL;
    uint32_t head[2] = { PACK_MAGIC, 0 }, i;
    int ok, keep;

    pack_path(kind, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.%lu", path, (unsigned long)GetCurrentProcessId());
    EnterCriticalSection(&s_k[kind].cs);
    if (s_k[kind].touch)
        fclose(s_k[kind].touch);
    s_k[kind].touch = NULL;
    LeaveCriticalSection(&s_k[kind].cs);
    if (!pack_read(path, &p))           /* as it is now: another copy of the program may have changed it */
        return 0;
    if (fopen_s(&f, tmp, "wb") || !f) {
        pack_free(&p);
        return 0;
    }
    ok = fwrite(head, sizeof head, 1, f) == 1;
    for (i = 0; ok && i < p.n; i++) {
        if (p.e[i].used < older_than) {
            ++*gone;
            continue;
        }
        ok = put(f, p.e[i].key, p.e[i].used, p.data + p.e[i].at, p.e[i].size);
        head[1]++;
    }
    for (i = 0; ok && i < nl; i++) {
        size_t n;
        uint8_t *d;
        if (find(&p, l[i].key)) {
            done[i] = 1;                /* there already */
            continue;
        }
        loose_path(kind, l[i].key, lp, sizeof lp);
        if ((d = read_all(lp, &n)) != NULL && n < ONE_MAX) {
            ok = put(f, l[i].key, l[i].used, d, (uint32_t)n);
            done[i] = 1;
            head[1]++;
        }
        free(d);
    }
    ok = ok && !fseek(f, 0, SEEK_SET) && fwrite(head, sizeof head, 1, f) == 1;
    ok = !fclose(f) && ok;
    pack_free(&p);
    if (ok)
        pack_read(tmp, &p);             /* what was written, read back */
    if (!ok || p.n != head[1]) {
        pack_free(&p);
        DeleteFileA(tmp);
        return 0;
    }
    EnterCriticalSection(&s_k[kind].cs);
    if (s_k[kind].touch)
        fclose(s_k[kind].touch);
    s_k[kind].touch = NULL;
    ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
    if (ok) {
        keep = s_k[kind].p.data != NULL || kind == SHADER_PACK_CSO;
        was = s_k[kind].p;
        s_k[kind].p = p;
        p = was;
        if (!keep) {
            free(s_k[kind].p.data);
            s_k[kind].p.data = NULL;
        }
    }
    LeaveCriticalSection(&s_k[kind].cs);
    pack_free(&p);
    if (!ok)
        DeleteFileA(tmp);
    return ok;
}

unsigned shader_pack_merge(unsigned min_files)
{
    unsigned took = 0;
    int kind;

    for (kind = 0; kind < SHADER_PACK_KINDS; kind++) {
        unsigned n = 0, i, gone = 0;
        Loose *l;
        uint8_t *done;
        if (!ready(kind))
            return 0;
        l = loose_list(kind, &n);
        done = n && n >= min_files ? (uint8_t *)calloc(n, 1) : NULL;
        if (done && rewrite(kind, 0, l, n, done, &gone))
            for (i = 0; i < n; i++)
                if (done[i]) {
                    char lp[MAX_PATH];
                    loose_path(kind, l[i].key, lp, sizeof lp);
                    DeleteFileA(lp);
                    took++;
                }
        free(done);
        free(l);
    }
    return took;
}

unsigned shader_pack_prune(int kind, uint64_t older_than)
{
    unsigned gone = 0;
    if (!ready(kind) || !shader_pack_count(kind))
        return 0;
    return rewrite(kind, older_than, NULL, 0, NULL, &gone) ? gone : 0;
}

#else   /* no GPU renderer: no shaders to keep */

void *shader_pack_get(int kind, uint64_t key, size_t *n) { (void)kind; (void)key; (void)n; return NULL; }
uint32_t shader_pack_count(int kind) { (void)kind; return 0; }
uint64_t shader_pack_key(int kind, uint32_t i) { (void)kind; (void)i; return 0; }
void shader_pack_drop_data(int kind) { (void)kind; }
int shader_pack_touch(int kind, uint64_t key) { (void)kind; (void)key; return 0; }
unsigned shader_pack_merge(unsigned min_files) { (void)min_files; return 0; }
unsigned shader_pack_prune(int kind, uint64_t older_than) { (void)kind; (void)older_than; return 0; }
int shader_pack_parse(const char *path, int *kind, uint64_t *key) { (void)path; (void)kind; (void)key; return 0; }

#endif
