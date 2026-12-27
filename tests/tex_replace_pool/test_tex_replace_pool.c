/* The replacement textures' decoded pictures and their threads (tex_replace_pool.inc), without a title or a GPU.
 * Makes PNGs with tex_replace_dump, then: the same pixels with and without tex_replace_prefetch; a new pack list keeps
 * a picture's id and drops the id of a changed or missing file; a budget smaller than the list neither hangs nor
 * changes a pixel; many new lists while the threads work. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define MKDIR(p) _mkdir(p)
#define SETENV(k, v) _putenv_s(k, v)
#define NAP(ms) Sleep(ms)
#else
#include <sys/stat.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0777)
#define SETENV(k, v) setenv(k, v, 1)
#define NAP(ms) usleep((ms) * 1000)
#endif
#include "../../src/kernel/tex_replace.h"

#define N 60
#define W 512
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static uint32_t px_of(int i, int v, uint32_t x, uint32_t y)
{
    return 0xFF000000u | ((uint32_t)(i * 37 + v * 91 + x) & 255u) << 16 | ((y * 3 + (uint32_t)i) & 255u) << 8 | ((x ^ y) & 255u);
}
static uint64_t hash_of(int i) { return 0x1111111111111111ull * (uint64_t)(i % 15 + 1) + (uint64_t)i; }

static void make(int i, int v)
{
    static uint32_t p[W * W];
    uint32_t x, y;
    for (y = 0; y < W; y++)
        for (x = 0; x < W; x++)
            p[y * W + x] = px_of(i, v, x, y);
    tex_replace_dump(hash_of(i), p, W, W, 0);
}

static int same(int i, int v)
{
    uint32_t w = 0, h = 0, x, y;
    const uint32_t *p = tex_replace_find(hash_of(i), &w, &h);
    if (!p || w != W || h != W)
        return 0;
    for (y = 0; y < W; y++)
        for (x = 0; x < W; x++)
            if (p[y * W + x] != px_of(i, v, x, y))
                return 0;
    return 1;
}

int main(void)
{
    const char *dir[1] = { "pool_test" };
    char path[256];
    uint64_t all[N + 1], id[N];
    int i, k;

    MKDIR("pool_test");
    SETENV("RECOMP_TEX_HASH_DUMP", "pool_test");
    SETENV("RECOMP_TEX_KEEP_MB", "16");         /* 60 pictures of 1 MB: more than fit */
    SETENV("RECOMP_TEX_THREADS", "8");
    CHECK(tex_replace_active());                /* the dump folder is known from here */
    for (i = 0; i < N; i++) {
        make(i, 0);
        all[i] = hash_of(i);
    }
    all[N] = 0xDEADull;                         /* nothing replaces it */
    tex_replace_set_packs(dir, 1);
    CHECK(tex_replace_reload() == 1);
    CHECK(tex_replace_reload() == 0);

    for (i = 0; i < N; i++)
        CHECK(same(i, 0));                      /* nothing ahead */
    CHECK(!tex_replace_moved_on());
    tex_replace_prefetch(all, N + 1);
    for (i = N - 1; i >= 0; i--)
        CHECK(same(i, 0));                      /* against the threads, from the other end */
    CHECK(tex_replace_moved_on() && !tex_replace_moved_on());
    CHECK(!tex_replace_find(0xDEADull, (uint32_t *)&i, (uint32_t *)&k) && !tex_replace_id(0xDEADull));

    for (i = 0; i < N; i++)
        CHECK((id[i] = tex_replace_id(hash_of(i))) != 0);
    NAP(1100);
    make(7, 1);                                 /* another picture in the same file */
    snprintf(path, sizeof path, "pool_test/%016llX_%ux%u_f00.png", (unsigned long long)hash_of(9), W, W);
    CHECK(remove(path) == 0);
    tex_replace_set_packs(dir, 1);
    CHECK(tex_replace_reload() == 1);
    for (i = 0; i < N; i++) {
        uint64_t now = tex_replace_id(hash_of(i));
        CHECK(i == 9 ? now == 0 : i == 7 ? now != id[i] && now != 0 : now == id[i]);
        CHECK(i == 9 || same(i, i == 7));
    }

    for (k = 0; k < 200; k++) {                 /* new lists and pack lists while the threads work */
        tex_replace_prefetch(all + k % 20, N - k % 20);
        if (k % 7 == 0)
            tex_replace_set_packs(dir, 1);
        tex_replace_reload();
        for (i = 0; i < 5; i++) {
            int j = (k * 13 + i * 7) % N;
            CHECK(j == 9 || same(j, j == 7));
        }
    }
    tex_replace_prefetch(NULL, 0);
    tex_replace_set_packs(NULL, 0);
    CHECK(tex_replace_reload() == 1);
    CHECK(!tex_replace_id(hash_of(0)));
    printf("ok\n");
    return 0;
}
