/**
 * The decoded replacement pictures, and the threads that decode them ahead
 * (tex_replace_prefetch). Included by tex_replace.c and tex_replace_posix.c
 * after tex_replace_layers.inc, whose LAYER_* macros and layer_decode it
 * uses; they define before it:
 *   POOL_CHAR, POOL_DUP(path)    a path's character type, a copy (malloc)
 *   POOL_LOCK / POOL_UNLOCK      the pool's own lock (never taken with the
 *                                wanted lists' lock held)
 *   POOL_WAIT(c)                 a condition on it: s_pool_work, s_pool_done
 *   POOL_WAKE(c) / POOL_WAKE1(c) all that wait for it / one of them
 *   pool_stamp(r)                r's file as it is now (date and size), 0
 *                                when it is not one on disk
 *   pool_threads(n)              starts n threads that call pool_turn for
 *                                ever, the number started
 *   pool_cpus(), pool_ram()      logical processors, memory in bytes
 *   pool_ms()                    a clock in ms
 *
 * A picture is known by its path and stamp, not by its place in the list:
 * a new list keeps every picture whose file is the same, so switching one
 * pack (a title does, for the buttons of the controller in use) does not
 * decode all the others again.
 *
 * tex_replace_find is as it was: the picture asked for is there when it
 * returns, decoded there and then when no thread had it yet. So what is
 * drawn never depends on the threads, only how long the caller waits.
 *
 * Kept up to a budget (a sixteenth of the memory, 512 MB to 1.75 GB;
 * RECOMP_TEX_KEEP_MB), and of those the caller has had (they are on the
 * GPU) or an earlier list wanted no more than POOL_HAD_MB: over either, such
 * ones go, the longest ago first, and are read again if they are needed.
 * Those wanted and not used yet stay; the threads wait while the budget is
 * full of them. RECOMP_TEX_THREADS=<n>: 0 = nothing ahead. The log has a
 * line for each picture the caller had to wait for, one line in all for
 * those read ahead (RECOMP_TEX_LOG=1: each).
 */
enum { PIC_NONE, PIC_QUEUED, PIC_BUSY, PIC_READY, PIC_FAILED };

typedef struct Pic {
    struct Pic *next;                   /* in its bucket */
    uint64_t    key;                    /* path and stamp */
    POOL_CHAR  *path;
    int         state;
    int         told;                   /* its line, or that it can't be read, was said */
    int         ahead;                  /* a thread read it (no line of its own) */
    int         had;                    /* the caller has had it since the last wanted list */
    uint32_t   *px;
    uint32_t    w, h;
    uint64_t    used;                   /* s_pool_tick at the last use */
} Pic;                                  /* never freed (a path); only px is */

#define PIC_BUCKETS 4096
#define POOL_HAD_MB 256
static Pic      *s_pic_head[PIC_BUCKETS];
static Pic     **s_pics;                /* every one, for the oldest */
static int       s_npics, s_cappics;
static Pic      *s_pic_held;            /* the last one tex_replace_find returned: in use */
static uint64_t  s_pool_tick, s_ahead_tick;     /* s_ahead_tick: the wanted list's start */
static size_t    s_pool_bytes, s_pool_budget;
static int       s_pool_n = -1;         /* threads; -1 = not started */
static int       s_pool_busy;
static Pic     **s_queue;
static int       s_queue_at, s_queue_n;
static uint32_t **s_old;                /* let go, freed by the threads: it takes the caller 0.1 ms each */
static int       s_nold, s_capold;
static int       s_ahead_done;
static int       s_ahead_fresh;         /* for tex_replace_moved_on */
static double    s_ahead_t0;

/* tex_replace_prefetch's list: asked for (under the wanted lists' lock) and
 * taken; kept, for a new pack list has other files for the same hashes. */
static uint64_t *s_wahead, *s_ahead;
static int       s_nwahead, s_nahead;

static uint64_t pic_key(const POOL_CHAR *p, uint64_t stamp)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (; *p; p++)
        h = (h ^ (uint64_t)*p) * 0x100000001B3ull;
    h = (h ^ stamp) * 0x9E3779B97F4A7C15ull;
    return h ^ h >> 32;
}

/* r's picture, made (empty) when there is none yet; NULL when out of memory.
 * On the back end's thread, which alone adds any. */
static Pic *pic_of(Replacement *r)
{
    Pic *p, **n;
    uint64_t key;

    if (r->pic)
        return r->pic;
    key = pic_key(r->path, pool_stamp(r));
    for (p = s_pic_head[key % PIC_BUCKETS]; p; p = p->next)
        if (p->key == key)
            return r->pic = p;
    if (!(p = (Pic *)calloc(1, sizeof *p)))
        return NULL;
    p->key = key;
    p->path = POOL_DUP(r->path);
    POOL_LOCK();
    if (s_npics == s_cappics) {
        int cap = s_cappics ? s_cappics * 2 : 1024;
        if ((n = (Pic **)realloc(s_pics, (size_t)cap * sizeof *n)) != NULL) {
            s_pics = n;
            s_cappics = cap;
        }
    }
    if (!p->path || s_npics == s_cappics) {
        POOL_UNLOCK();
        free(p->path);
        free(p);
        return NULL;
    }
    s_pics[s_npics++] = p;
    POOL_UNLOCK();
    p->next = s_pic_head[key % PIC_BUCKETS];
    s_pic_head[key % PIC_BUCKETS] = p;
    return r->pic = p;
}

/* Under the lock: px is freed by a thread of the pool, or here without one. */
static void pool_free(uint32_t *px)
{
    if (s_pool_n > 0 && s_nold == s_capold) {
        int cap = s_capold ? s_capold * 2 : 256;
        uint32_t **n = (uint32_t **)realloc(s_old, (size_t)cap * sizeof *n);
        if (n) {
            s_old = n;
            s_capold = cap;
        }
    }
    if (s_pool_n > 0 && s_nold < s_capold) {
        if (!s_nold++)
            POOL_WAKE1(s_pool_work);
        s_old[s_nold - 1] = px;
    } else {
        free(px);
    }
}

/* Under the lock: pictures had, or of earlier lists, go until there are no
 * more than POOL_HAD_MB of them and the budget holds. 1 when it holds. */
static int pool_trim(void)
{
    for (;;) {
        Pic *old = NULL;
        size_t had = 0;
        int i;
        for (i = 0; i < s_npics; i++) {
            Pic *p = s_pics[i];
            if (p->state != PIC_READY || p == s_pic_held
                || (!p->had && p->used >= s_ahead_tick))
                continue;
            had += (size_t)p->w * p->h * 4;
            if (!old || p->used < old->used)
                old = p;
        }
        if (!old || (had <= (size_t)POOL_HAD_MB << 20 && s_pool_bytes <= s_pool_budget))
            return s_pool_bytes <= s_pool_budget;
        s_pool_bytes -= (size_t)old->w * old->h * 4;
        pool_free(old->px);
        old->px = NULL;
        old->state = PIC_NONE;
    }
}

/* Under the lock (let go meanwhile): p decoded by this thread. */
static void pic_decode(Pic *p)
{
    uint32_t *px = NULL, w = 0, h = 0;
    int ok;

    p->state = PIC_BUSY;
    POOL_UNLOCK();
    ok = layer_decode(p->path, &px, &w, &h);
    POOL_LOCK();
    p->px = px;
    p->w = w;
    p->h = h;
    p->told = p->ahead = 0;
    p->state = ok ? PIC_READY : PIC_FAILED;
    if (ok)
        s_pool_bytes += (size_t)w * h * 4;
    POOL_WAKE(s_pool_done);
}

static void ahead_told(void)            /* under the lock, the last one done */
{
    fprintf(stderr, "[TEXREP] ahead: %d picture(s) read in %.0f ms on %d thread(s), %d left;"
            " %u MB kept\n", s_ahead_done, pool_ms() - s_ahead_t0, s_pool_n,
            s_queue_n - s_queue_at, (unsigned)(s_pool_bytes >> 20));
    s_ahead_done = 0;
}

/* Under the lock: what is still queued is not wanted any more. */
static void queue_drop(void)
{
    if (s_queue_at < s_queue_n && s_ahead_done)
        ahead_told();
    while (s_queue_at < s_queue_n) {
        Pic *p = s_queue[s_queue_at++];
        if (p->state == PIC_QUEUED)
            p->state = PIC_NONE;
    }
}

/* One of the queue's, waited for. On the pool's threads. */
static void pool_turn(void)
{
    Pic *p;

    POOL_LOCK();
    for (;;) {
        const int room = pool_trim();
        if (s_nold) {                   /* all there are, the lock let go */
            uint32_t **v = s_old;
            int i, n = s_nold;
            s_old = NULL;
            s_nold = s_capold = 0;
            POOL_UNLOCK();
            for (i = 0; i < n; i++)
                free(v[i]);
            free(v);
            POOL_LOCK();
        } else if (s_queue_at < s_queue_n && room) {
            break;
        } else {
            POOL_WAIT(s_pool_work);     /* nothing to do, or no room */
        }
    }
    p = s_queue[s_queue_at++];
    if (s_queue_at < s_queue_n)
        POOL_WAKE1(s_pool_work);        /* more to do: the next one, one by one */
    if (p->state == PIC_QUEUED) {
        s_pool_busy++;
        pic_decode(p);
        p->ahead = 1;
        s_ahead_done++;
        s_pool_busy--;
    }
    if (s_queue_at == s_queue_n && !s_pool_busy && s_ahead_done)
        ahead_told();
    POOL_UNLOCK();
}

static void pool_start(void)
{
    const char *e = getenv("RECOMP_TEX_THREADS"), *k = getenv("RECOMP_TEX_KEEP_MB");
    uint64_t b = pool_ram() / 16;
    int n = pool_cpus() / 2;

    if (b < 512ull << 20)
        b = 512ull << 20;
    if (b > 1792ull << 20)
        b = 1792ull << 20;
    if (k && atoi(k) > 0)
        b = (uint64_t)atoi(k) << 20;
    s_pool_budget = (size_t)b;
    n = n < 1 ? 1 : n > 8 ? 8 : n;
    if (e && *e)
        n = atoi(e) < 0 ? 0 : atoi(e) > 32 ? 32 : atoi(e);
    s_pool_n = n ? pool_threads(n) : 0;
}

static Replacement *rep_find(uint64_t hash)
{
    int lo = 0, hi = s_nrep - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s_rep[mid].hash == hash)
            return &s_rep[mid];
        if (s_rep[mid].hash < hash)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

/* The list in s_ahead looked up in the packs listed now and queued, in
 * place of what was still queued. fresh: a new list from the title; 0: new
 * packs under the same one, so only files not looked at yet are read (the
 * rest is on the GPU already, or was still queued). On the back end's
 * thread. */
static void ahead_queue(int fresh)
{
    Pic **q;
    int i, n = 0;

    if (s_pool_n < 0)
        pool_start();
    if (!s_pool_n || !(q = (Pic **)malloc((size_t)(s_nahead + 1) * sizeof *q)))
        return;
    for (i = 0; i < s_nahead; i++) {
        Replacement *r = rep_find(s_ahead[i]);
        Pic *p = r ? pic_of(r) : NULL;
        if (p)
            q[n++] = p;
    }
    POOL_LOCK();
    queue_drop();
    free(s_queue);
    s_queue = q;
    s_queue_at = s_queue_n = 0;
    if (fresh)
        s_ahead_tick = ++s_pool_tick;
    s_ahead_done = 0;
    s_ahead_t0 = pool_ms();
    for (i = 0; i < n; i++) {
        const int wanted = fresh || q[i]->used < s_ahead_tick || !q[i]->had;
        if (wanted) {
            q[i]->used = s_ahead_tick;  /* the list's own stay */
            q[i]->had = 0;
        }
        if (wanted && q[i]->state == PIC_NONE) {
            q[i]->state = PIC_QUEUED;
            q[s_queue_n++] = q[i];      /* never past i */
        }
    }
    if (s_queue_n)
        POOL_WAKE1(s_pool_work);
    POOL_UNLOCK();
}

void tex_replace_prefetch(const uint64_t *hashes, int n)
{
    uint64_t *v = NULL, *old;

    if (n > 0 && !(v = (uint64_t *)malloc((size_t)n * sizeof *v)))
        return;
    if (n > 0)
        memcpy(v, hashes, (size_t)n * sizeof *v);
    LAYER_LOCK();
    old = s_wahead;
    s_wahead = v;
    s_nwahead = n > 0 ? n : 0;
    AHEAD_SET(1);
    LAYER_UNLOCK();
    free(old);
}

/* On the back end's thread, before anything is looked up: a flag's test
 * when there is no new list. */
static void ahead_take(void)
{
    if (!AHEAD_NEW())
        return;
    init();
    LAYER_LOCK();
    free(s_ahead);
    s_ahead = s_wahead;
    s_nahead = s_nwahead;
    s_wahead = NULL;
    s_nwahead = 0;
    AHEAD_SET(0);
    LAYER_UNLOCK();
    ahead_queue(1);
    s_ahead_fresh = 1;
}

/* A new pack list is in s_rep: a file that could not be read gets another
 * try, and what the title wanted ahead is looked up again. */
static void pool_relisted(void)
{
    int i;
    POOL_LOCK();
    for (i = 0; i < s_npics; i++)
        if (s_pics[i]->state == PIC_FAILED)
            s_pics[i]->state = PIC_NONE;
    POOL_UNLOCK();
    if (s_nahead)
        ahead_queue(0);
}

int tex_replace_moved_on(void)
{
    const int f = s_ahead_fresh;
    s_ahead_fresh = 0;
    return f;
}

uint64_t tex_replace_id(uint64_t hash)
{
    Replacement *r;
    Pic *p;

    init();
    if (tex_replace_layered(hash))
        return TEX_REPLACE_ID_LAYERED;
    r = rep_find(hash);
    p = r ? pic_of(r) : NULL;
    return p ? p->key : 0;
}

const uint32_t *tex_replace_find(uint64_t hash, uint32_t *w, uint32_t *h)
{
    Replacement *r;
    Pic *p;
    static int all = -1;                /* RECOMP_TEX_LOG=1: a line for those read ahead too */
    int tell;

    if (all < 0) {
        const char *e = getenv("RECOMP_TEX_LOG");
        all = e && *e == '1';
    }
    init();
    ahead_take();
    if (s_pool_n < 0)
        pool_start();
    if (!(r = rep_find(hash)) || !(p = pic_of(r)))
        return NULL;
    POOL_LOCK();
    while (p->state == PIC_BUSY)
        POOL_WAIT(s_pool_done);
    if (p->state == PIC_NONE || p->state == PIC_QUEUED)
        pic_decode(p);                  /* no thread had it: here, as without them */
    tell = !p->told && (!p->ahead || p->state == PIC_FAILED || all);
    p->told = 1;
    if (p->state != PIC_READY) {
        POOL_UNLOCK();
        if (tell)
            fprintf(stderr, "[TEXREP] could not read " LAYER_FMT "\n", r->path);
        return NULL;
    }
    p->used = ++s_pool_tick;
    p->had = 1;
    s_pic_held = p;                     /* the caller reads it until its next find */
    pool_trim();
    if (s_queue_at < s_queue_n)
        POOL_WAKE1(s_pool_work);        /* there may be room again */
    *w = p->w;
    *h = p->h;
    POOL_UNLOCK();
    if (tell)
        fprintf(stderr, "[TEXREP] %016llX -> " LAYER_FMT " (%ux%u)\n",
                (unsigned long long)hash, r->path, p->w, p->h);
    return p->px;
}
