/**
 * NV2A vertex programs on the GPU (D3D11). See nv2a_vsh_gpu.h.
 *
 * RECOMP_VSH_GPU_DUMP=1 prints each program's HLSL when it is first
 * compiled; a program that fails to compile prints its HLSL anyway (the
 * first four).
 */
#if defined(XBOX_D3D11)
#include "nv2a_vsh_gpu.h"
#include "shader_pack.h"
#include "nv2a_vsh_hlsl.h"
#include "nv2a_vsh_lit.h"
#include "nv2a_attr.h"
#include "nv2a_pb_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "host_d3d11.h"     /* windows.h, d3d11_1.h, dxgi1_2.h, d3dcompiler.h */

#define VSH_CACHE    512                /* programs kept */
#define VSH_RUN_MAX  1024               /* vertices per stream-out pass */
#define VSH_IN_SIZE  (NV2A_VSH_INPUTS * 16)

/* draw_state: the drawing shader not asked for yet, waiting for a worker,
 * made, or failed. Three kinds of drawing shader per program: kind 0 for
 * triangles (nv2a_vsh_gpu_draw_shader), kind 1 for a POINTS batch, each
 * point drawn as its sprite square (nv2a_vsh_gpu_point_shader), kind 2 for
 * a lit program's triangles drawn with per-pixel lighting (its lit
 * translation, nv2a_vsh_gpu_lit_shader). */
enum { DRAW_NONE, DRAW_QUEUED, DRAW_READY, DRAW_FAILED };
enum { DRAW_KINDS = 3 };
static const char *const k_kind_name[DRAW_KINDS] = { "", "point ", "lit " };

typedef struct {
    uint64_t hash;
    uint32_t count;
    int      failed;                    /* does not translate */
    int      check_tried;
    ID3D11VertexShader   *vs;           /* vs_check */
    ID3D11GeometryShader *gs;           /* vs_check's outputs to stream-out */
    volatile LONG         draw_state[DRAW_KINDS];
    ID3D11VertexShader   *draw_vs[DRAW_KINDS]; /* each entry, once READY */
    Nv2aVshLit            lit;          /* per-pixel lighting (nv2a_vsh_lit.h) */
} VshProg;

static ID3D11Device         *s_dev;
static ID3D11DeviceContext  *s_ctx;
static ID3D11Buffer *s_cb, *s_vb, *s_so, *s_stage;
static ID3D11InputLayout *s_layout;     /* ATTR0..15, from the first vs_check */
static VshProg s_prog[VSH_CACHE];
static VshProg s_spare;                 /* when the cache is full */
static uint32_t s_nprog, s_ncompiled, s_nfailed;
static VshProg *s_cur;                  /* the last prepared program */
void (*nv2a_vsh_gpu_new_program_hook)(uint64_t hash);

/* Step 3: the drawing shaders, compiled on worker threads (the D3D11
 * device is free-threaded) so a program seen for the first time costs the
 * executor nothing; its batches go through the CPU until the shader is
 * ready. fxc took 31 ms a program on average, 95 at most (It's War,
 * 2026-10-18): each one was a hitch when compiled on the executor. */
typedef struct {
    VshProg *p;
    char    *src;
    size_t   len;
    uint64_t key;                       /* src_key(src): the disk cache's name */
    int      kind;                      /* which drawing shader (DRAW_KINDS) */
} DrawJob;

/* RECOMP_VSH_GPU_CACHE=<folder>: every drawing shader compiled is kept
 * there as <key>.vso (its bytecode), and all of them are loaded on a
 * thread of their own when drawing starts, so a program compiles once per
 * machine instead of once per run. Worker threads alone did not hide a
 * compile: a new program's batches go the CPU way until its shader is
 * ready, and a burst of new effects -- It's War's boat opening, 27
 * programs in 4 s -- drew ~83,000 batches that way, 30 -> 22 fps
 * (2026-10-20). The key hashes the whole source and the compile options,
 * so a changed translator or head names new files and never loads an old
 * shader. Unset: no disk cache. 4096: the pre-compiler adds every program a
 * scan finds, ~830 in Conker's soak test (1024 until 2026-10-24). */
#define VSH_DISK_MAX 4096
typedef struct {
    uint64_t key;
    ID3D11VertexShader *vs;
    int pre;                            /* made by the pre-compiler this run */
} DiskShader;
static DiskShader s_disk[VSH_DISK_MAX];  /* under s_q_cs */
static uint32_t s_ndisk;
static char s_cache_dir[MAX_PATH];
static int s_cache_on = -1;
static const char *s_dhead, *s_dtail[DRAW_KINDS], *s_dentry[DRAW_KINDS];
static INIT_ONCE          s_q_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION   s_q_cs;
static CONDITION_VARIABLE s_q_work, s_q_done;
/* A program is queued once at most per kind. */
static DrawJob s_q[VSH_CACHE * DRAW_KINDS];
static uint32_t s_q_head, s_q_tail;
static volatile LONG s_workers;         /* 0 = not started, -1 = none */
static uint32_t s_dcompiled, s_dfailed; /* under s_q_cs */
static double s_dms;

/* Shader pre-compilation (nv2a_vsh_gpu_precompile): programs found in guest
 * memory before anything draws them, compiled into the disk cache by the
 * same workers, but only while no drawing shader is waiting: a program on
 * screen now comes before one that may be drawn later. A job holds the
 * program's words; decoding and the HLSL are the worker's, so the caller
 * (the scan thread) only copies. */
#define VSH_PRE_MAX 4096
typedef struct {
    uint32_t *words;                    /* count instructions of 4 words */
    uint32_t count;
} PreJob;
static PreJob s_pq[VSH_PRE_MAX];        /* under s_q_cs */
static uint32_t s_pq_head, s_pq_tail, s_pre_busy;
static uint32_t s_pre_compiled, s_pre_loaded, s_pre_had, s_pre_failed;
static uint32_t s_pre_dropped, s_pre_done_said;
static double s_pre_ms;
/* What the cbuffer holds: c[0..191], then the zero row (nv2a_vsh_hlsl.h). */
static float s_crows[NV2A_VSH_HLSL_CROWS][4];
static double s_compile_ms;
static int s_ready;

/* Step 2: the input ring, appended to batch after batch (NO_OVERWRITE) and
 * started again from the top with a DISCARD when full. Without the D3D11.1
 * option that allows NO_OVERWRITE on a buffer read through a view, every
 * batch DISCARDs. */
#define VSH_RING_SIZE  (32u << 20)
#define VSH_MERGE_GAP  64u              /* bytes between arrays copied anyway */
#define VSH_FETCH_SIZE (NV2A_VSH_INPUTS * 16)
static ID3D11Buffer *s_ring, *s_acb, *s_ib, *s_fso, *s_fstage;
static ID3D11ShaderResourceView *s_ring_srv;
static ID3D11VertexShader *s_fetch_vs;
static ID3D11GeometryShader *s_fetch_gs;
static int s_fetch_tried, s_no_overwrite;
static uint32_t s_ring_at;
static uint64_t s_in_batches, s_in_bytes, s_in_wraps;

/* RECOMP_VSH_INPUT_CACHE (on; =0 off): what was copied into the ring stays
 * there until the ring wraps (NO_OVERWRITE never writes over it), so a span
 * whose bytes are the same as when it was copied in this lap is drawn from
 * that copy, not copied again. Conker's field copied ~3.4 MB a frame of
 * vertices that never changed (characters bend on the GPU from fixed data;
 * RECOMP_VSH_INPUT_LOG, 2026-11-11): the copy was ~5% of the executor. Every
 * span is hashed at every draw, so bytes the game rewrites between two draws
 * of one frame are copied again. Needs NO_OVERWRITE on the ring. =2: in
 * even frames only (held-picture check: neighbouring frames must match). */
#define INCACHE_SLOTS 16384u
#define INCACHE_PROBE 32u
typedef struct {
    uintptr_t s0;
    uint32_t len, lap, off;
    uint64_t hash;
} InCache;
static InCache *s_incache;
static int s_incache_on = -1;
static uint32_t s_lap = 1;              /* ring laps; 0 = never in a lap */
static uint64_t s_in_hits, s_in_hit_bytes;

uint64_t nv2a_hash_fast(const void *p, size_t n, uint64_t h); /* d3d11 */

/* The slot for span (s0, len): its own, else an empty or old-lap one in its
 * probe run; NULL when all of them hold this lap's spans. */
static InCache *incache_slot(uintptr_t s0, uint32_t len)
{
    uint32_t i = (uint32_t)(((uint64_t)s0 * 0x9E3779B97F4A7C15ull ^ len) >> 40)
                 & (INCACHE_SLOTS - 1), k;
    InCache *spare = NULL;
    for (k = 0; k < INCACHE_PROBE; k++, i = (i + 1) & (INCACHE_SLOTS - 1)) {
        InCache *c = &s_incache[i];
        if (c->s0 == s0 && c->len == len)
            return c;
        if (!spare && c->lap != s_lap)
            spare = c;
    }
    return spare;
}

void nv2a_vsh_gpu_cache_stats(uint64_t *hits, uint64_t *hit_bytes)
{
    *hits = s_in_hits;
    *hit_bytes = s_in_hit_bytes;
}

/* RECOMP_VSH_INPUT_LOG=1 ([VSHIN] every 300 flips): the bytes copied into the
 * input ring per frame, split by whether that exact source range was already
 * copied this frame (a repeat), was copied in an earlier frame with the same
 * bytes (unchanged), with other bytes (changed), or never (new). Tells how
 * much an upload-once cache could save. Diagnosis only: hashes every span. */
#define INLOG_SLOTS 65536u
typedef struct {
    uintptr_t s0;
    uint32_t len, flip;
    uint64_t hash;
} InLogSpan;
static InLogSpan *s_inlog;
static int s_inlog_on = -1;
static uint32_t s_inlog_flip0, s_inlog_last_flip;
static uint64_t s_inlog_b[4], s_inlog_n[4], s_inlog_full;
static uintptr_t s_inlog_lo[4], s_inlog_hi[4];

static uint64_t inlog_hash(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i;
    for (i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
    }
    for (; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static void inlog_span(uintptr_t s0, uintptr_t s1)
{
    static const char *kind[4] = { "repeat", "unchanged", "changed", "new" };
    uint32_t len = (uint32_t)(s1 - s0), flip = g_pb.flips, i, k;
    uint64_t h;
    InLogSpan *e = NULL;

    if (s_inlog_on < 0) {
        s_inlog_on = getenv("RECOMP_VSH_INPUT_LOG") != NULL;
        if (s_inlog_on)
            s_inlog = (InLogSpan *)calloc(INLOG_SLOTS, sizeof *s_inlog);
        if (!s_inlog)
            s_inlog_on = 0;
        s_inlog_flip0 = flip;
    }
    if (!s_inlog_on)
        return;
    if (flip - s_inlog_flip0 >= 300) {
        uint32_t f = flip - s_inlog_flip0;
        fprintf(stderr, "[VSHIN] per frame over %u frames:", f);
        for (k = 0; k < 4; k++)
            fprintf(stderr, " %s %.1f KB (%.0f spans, %08llX-%08llX)", kind[k],
                    (double)s_inlog_b[k] / 1024.0 / f,
                    (double)s_inlog_n[k] / f,
                    (unsigned long long)s_inlog_lo[k],
                    (unsigned long long)s_inlog_hi[k]);
        fprintf(stderr, "; table full %llu%c",
                (unsigned long long)s_inlog_full, 10);
        memset(s_inlog_b, 0, sizeof s_inlog_b);
        memset(s_inlog_n, 0, sizeof s_inlog_n);
        memset(s_inlog_lo, 0, sizeof s_inlog_lo);
        memset(s_inlog_hi, 0, sizeof s_inlog_hi);
        s_inlog_full = 0;
        s_inlog_flip0 = flip;
    }
    i = (uint32_t)(((uint64_t)s0 * 0x9E3779B97F4A7C15ull ^ len) >> 40)
        & (INLOG_SLOTS - 1);
    for (k = 0; k < 64; k++, i = (i + 1) & (INLOG_SLOTS - 1)) {
        InLogSpan *c = &s_inlog[i];
        if (!c->len || (c->s0 == s0 && c->len == len)) {
            e = c;
            break;
        }
    }
    if (!e) {
        s_inlog_full++;
        return;
    }
    if (e->len && e->flip == flip) {
        k = 0;
    } else {
        h = inlog_hash((const uint8_t *)s0, len);
        k = !e->len ? 3 : e->hash == h ? 1 : 2;
        e->s0 = s0;
        e->len = len;
        e->hash = h;
        e->flip = flip;
    }
    s_inlog_b[k] += len;
    s_inlog_n[k]++;
    {
        uintptr_t g = s0 - (uintptr_t)0x10000u; /* host = guest + 0x10000 */
        if (!s_inlog_lo[k] || g < s_inlog_lo[k]) s_inlog_lo[k] = g;
        if (g + len > s_inlog_hi[k]) s_inlog_hi[k] = g + len;
    }
}

static HRESULT make_input_buffers(ID3D11Device *dev)
{
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    D3D11_BUFFER_DESC bd;
    HRESULT hr;

    memset(&opt, 0, sizeof opt);
    if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(dev,
            D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof opt)))
        s_no_overwrite = opt.MapNoOverwriteOnDynamicBufferSRV != 0;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = VSH_RING_SIZE;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_ring);
    if (SUCCEEDED(hr)) {
        memset(&sv, 0, sizeof sv);
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx.NumElements = VSH_RING_SIZE / 4;
        sv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        hr = ID3D11Device_CreateShaderResourceView(dev,
                (ID3D11Resource *)s_ring, &sv, &s_ring_srv);
    }
    if (SUCCEEDED(hr)) {
        bd.ByteWidth = NV2A_VSH_INPUTS * 16;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.MiscFlags = 0;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_acb);
    }
    if (SUCCEEDED(hr)) {
        bd.ByteWidth = VSH_RUN_MAX * 4;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_ib);
    }
    if (SUCCEEDED(hr)) {
        bd.ByteWidth = VSH_RUN_MAX * VSH_FETCH_SIZE;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        bd.CPUAccessFlags = 0;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_fso);
    }
    if (SUCCEEDED(hr)) {
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_fstage);
    }
    return hr;
}

int nv2a_vsh_gpu_init(struct ID3D11Device *dev, struct ID3D11DeviceContext *ctx)
{
    D3D11_BUFFER_DESC bd;
    D3D11_SUBRESOURCE_DATA init;
    HRESULT hr;

    if (s_ready)
        return 1;
    s_dev = dev;
    s_ctx = ctx;

    /* The constants start as the interpreter's do, zero; whatever a title
     * wrote before this ran is still in the dirty range. */
    init.pSysMem = s_crows;
    init.SysMemPitch = init.SysMemSlicePitch = 0;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = sizeof s_crows;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = ID3D11Device_CreateBuffer(dev, &bd, &init, &s_cb);
    if (SUCCEEDED(hr)) {
        bd.ByteWidth = VSH_RUN_MAX * VSH_IN_SIZE;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_vb);
    }
    if (SUCCEEDED(hr)) {
        bd.ByteWidth = VSH_RUN_MAX * sizeof(Nv2aVshOutput);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        bd.CPUAccessFlags = 0;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_so);
    }
    if (SUCCEEDED(hr)) {
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateBuffer(dev, &bd, NULL, &s_stage);
    }
    if (SUCCEEDED(hr))
        hr = make_input_buffers(dev);
    if (FAILED(hr)) {
        fprintf(stderr, "[VSHGPU] buffers failed: 0x%08lX\n", (unsigned long)hr);
        return 0;
    }
    fprintf(stderr, "[VSHGPU] ready (input ring %u MB, %s)\n",
            VSH_RING_SIZE >> 20, s_no_overwrite ? "appended"
            : "no NO_OVERWRITE on views: DISCARD per batch");
    s_ready = 1;
    return 1;
}

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static int s_dump = -1, s_dumped_failures;

/* vs_check and its stream-out geometry shader for p, which is the program
 * nv2a_vsh_decoded has now. */
static void compile_check(VshProg *p, const Nv2aVshIns *ins, uint32_t count)
{
    static char src[96 * 1024];
    /* vs_check's outputs, in Nv2aVshOutput's order: 33 floats. */
    static const D3D11_SO_DECLARATION_ENTRY so[] = {
        {0, "TEXCOORD", 0, 0, 4, 0}, {0, "TEXCOORD", 1, 0, 4, 0},
        {0, "TEXCOORD", 2, 0, 4, 0}, {0, "TEXCOORD", 3, 0, 4, 0},
        {0, "TEXCOORD", 4, 0, 4, 0}, {0, "TEXCOORD", 5, 0, 4, 0},
        {0, "TEXCOORD", 6, 0, 4, 0}, {0, "TEXCOORD", 7, 0, 4, 0},
        {0, "TEXCOORD", 8, 0, 1, 0},
    };
    UINT stride = sizeof(Nv2aVshOutput);
    ID3DBlob *code = NULL, *err = NULL;
    size_t len;
    double t0 = now_ms(), ms;
    HRESULT hr;

    if (s_dump < 0)
        s_dump = getenv("RECOMP_VSH_GPU_DUMP") != NULL;
    p->check_tried = 1;
    len = nv2a_vsh_hlsl(ins, count, src, sizeof src);
    if (!len) {
        p->failed = 1;
        fprintf(stderr, "[VSHGPU] program %016llX: %u instructions do not"
                " translate\n", (unsigned long long)p->hash, count);
        s_nfailed++;
        return;
    }
    /* IEEE strictness: no folding x*0 to 0 or dropping NaN checks, which
     * the interpreter's results depend on. */
    hr = D3DCompile(src, len, "nv2a_vsh", NULL, NULL, "vs_check", "vs_5_0",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                    0, &code, &err);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &p->vs);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateGeometryShaderWithStreamOutput(s_dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), so,
                (UINT)(sizeof so / sizeof so[0]), &stride, 1,
                D3D11_SO_NO_RASTERIZED_STREAM, NULL, &p->gs);
    if (SUCCEEDED(hr) && !s_layout) {
        D3D11_INPUT_ELEMENT_DESC el[NV2A_VSH_INPUTS];
        UINT i;
        for (i = 0; i < NV2A_VSH_INPUTS; i++) {
            el[i].SemanticName = "ATTR";
            el[i].SemanticIndex = i;
            el[i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            el[i].InputSlot = 0;
            el[i].AlignedByteOffset = i * 16;
            el[i].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            el[i].InstanceDataStepRate = 0;
        }
        hr = ID3D11Device_CreateInputLayout(s_dev, el, NV2A_VSH_INPUTS,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), &s_layout);
    }
    ms = now_ms() - t0;
    s_compile_ms += ms;
    if (FAILED(hr)) {
        fprintf(stderr, "[VSHGPU] program %016llX: %u instructions, compile"
                " failed (0x%08lX): %s\n", (unsigned long long)p->hash, count,
                (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        if (!s_dump && s_dumped_failures++ < 4)
            fprintf(stderr, "%s\n", src);
        if (p->vs) { ID3D11VertexShader_Release(p->vs); p->vs = NULL; }
        if (p->gs) { ID3D11GeometryShader_Release(p->gs); p->gs = NULL; }
        s_nfailed++;
    } else {
        s_ncompiled++;
        fprintf(stderr, "[VSHGPU] program %016llX: %u instructions, %u bytes"
                " of HLSL, check shader compiled in %.1f ms\n",
                (unsigned long long)p->hash, count, (unsigned)len, ms);
    }
    if (s_dump)
        fprintf(stderr, "%s\n", src);
    if (code) ID3D10Blob_Release(code);
    if (err) ID3D10Blob_Release(err);
}

int nv2a_vsh_gpu_prepare(int *is_new)
{
    const Nv2aVshIns *ins;
    uint32_t count, i;
    uint64_t hash;
    VshProg *p;

    if (is_new)
        *is_new = 0;
    if (!s_ready || !(ins = nv2a_vsh_decoded(&count, &hash))) {
        s_cur = NULL;
        return 0;
    }
    if (s_cur && s_cur->hash == hash && s_cur->count == count)
        return !s_cur->failed;
    for (i = 0; i < s_nprog; i++)
        if (s_prog[i].hash == hash && s_prog[i].count == count) {
            s_cur = &s_prog[i];
            return !s_cur->failed;
        }
    if (is_new)
        *is_new = 1;
    if (s_nprog < VSH_CACHE) {
        p = &s_prog[s_nprog++];
    } else {
        /* Full: the newcomer is compiled into the spare every time it is
         * seen, for checks only (nothing draws from the spare). A title
         * with 512 programs is not one this was sized for. */
        static int said;
        if (!said++)
            fprintf(stderr, "[VSHGPU] program cache full (%d)\n", VSH_CACHE);
        if (s_spare.vs) ID3D11VertexShader_Release(s_spare.vs);
        if (s_spare.gs) ID3D11GeometryShader_Release(s_spare.gs);
        p = &s_spare;
    }
    memset(p, 0, sizeof *p);
    p->hash = hash;
    p->count = count;
    s_cur = p;
    /* Per-pixel lighting: is this one of the title's lit programs, and
     * where are its terms (nv2a_vsh_lit.c). Once per program, cheap.
     * RECOMP_VSHLIT_LOG=1: a [VSHLIT] line for each candidate. */
    {
        static int log = -1;
        if (log < 0)
            log = getenv("RECOMP_VSHLIT_LOG") != NULL;
        if (nv2a_vsh_lit_scan(ins, count, nv2a_vsh_lit_regs(), &p->lit)
            && log) {
            char d[200];
            nv2a_vsh_lit_describe(&p->lit, d, sizeof d);
            fprintf(stderr, "[VSHLIT] %016llX: %s\n",
                    (unsigned long long)hash, d);
        }
    }
    return 1;
}

const Nv2aVshLit *nv2a_vsh_gpu_lit(void)
{
    return s_cur ? &s_cur->lit : NULL;
}

int nv2a_vsh_gpu_constants(void)
{
    uint32_t lo, hi;

    if (!s_ready)
        return 0;
    /* All 3 KB whenever any changed. A box (UpdateSubresource1) is only
     * allowed on a constant buffer with COPY_DISCARD, which drops the rest,
     * or COPY_NO_OVERWRITE, which races batches still reading the old
     * values; with a box and neither, WARP left the buffer as it was. */
    if (nv2a_vsh_constants_take_dirty(&lo, &hi)) {
        memcpy(s_crows[lo], nv2a_vsh_constant(lo), (hi - lo + 1) * 16);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_cb,
                0, NULL, s_crows, 0, 0);
    }
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, NV2A_VSH_HLSL_CBUFFER, 1,
                                             &s_cb);
    return 1;
}

int nv2a_vsh_gpu_run(const float (*in)[NV2A_VSH_INPUTS][4], uint32_t count,
                     Nv2aVshOutput *out)
{
    VshProg *p = s_cur;
    UINT stride = VSH_IN_SIZE, zero = 0;
    ID3D11Buffer *none = NULL;
    uint32_t done = 0;

    if (!s_ready || !p || p->failed)
        return 0;
    if (!p->check_tried) {
        uint32_t nins;
        uint64_t hash;
        const Nv2aVshIns *ins = nv2a_vsh_decoded(&nins, &hash);
        if (!ins || hash != p->hash || nins != p->count)
            return 0;
        compile_check(p, ins, nins);
    }
    if (!p->vs || !s_layout)
        return 0;
    if (!nv2a_vsh_gpu_constants())
        return 0;
    while (done < count) {
        uint32_t m = count - done;
        D3D11_MAPPED_SUBRESOURCE ms;
        D3D11_BOX box;
        if (m > VSH_RUN_MAX)
            m = VSH_RUN_MAX;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vb, 0,
                D3D11_MAP_WRITE_DISCARD, 0, &ms)))
            return 0;
        memcpy(ms.pData, in[done], (size_t)m * VSH_IN_SIZE);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);

        ID3D11DeviceContext_IASetInputLayout(s_ctx, s_layout);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
                D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride,
                                               &zero);
        ID3D11DeviceContext_VSSetShader(s_ctx, p->vs, NULL, 0);
        ID3D11DeviceContext_GSSetShader(s_ctx, p->gs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(s_ctx, NULL, NULL, 0);
        ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &s_so, &zero);
        ID3D11DeviceContext_Draw(s_ctx, m, 0);
        ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &none, &zero);
        ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);

        box.left = 0;
        box.right = m * (UINT)sizeof(Nv2aVshOutput);
        box.top = box.front = 0;
        box.bottom = box.back = 1;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                (ID3D11Resource *)s_stage, 0, 0, 0, 0,
                (ID3D11Resource *)s_so, 0, &box);
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_stage,
                0, D3D11_MAP_READ, 0, &ms)))
            return 0;
        memcpy(&out[done], ms.pData, (size_t)m * sizeof(Nv2aVshOutput));
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_stage, 0);
        done += m;
    }
    return 1;
}

void nv2a_vsh_gpu_stats(uint32_t *compiled, uint32_t *failed, double *ms)
{
    *compiled = s_ncompiled;
    *failed = s_nfailed;
    *ms = s_compile_ms;
}

/* ---- step 3: drawing with them ----------------------------------------- */

/* The options compile_draw passes to D3DCompile, as part of every key. */
#define VSH_DRAW_PROFILE "vs_5_0"
#define VSH_DRAW_FLAGS   (D3DCOMPILE_OPTIMIZATION_LEVEL3 \
                          | D3DCOMPILE_IEEE_STRICTNESS)

static uint64_t src_key(const char *s, size_t n)
{
    static const char tag[] = "nv2a_vsh_draw v1 " VSH_DRAW_PROFILE;
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t flags = VSH_DRAW_FLAGS;
    size_t i;

    for (i = 0; i < sizeof tag; i++)
        h = (h ^ (uint8_t)tag[i]) * 0x100000001B3ull;
    for (i = 0; i < sizeof flags; i++)
        h = (h ^ ((flags >> (8 * i)) & 0xFF)) * 0x100000001B3ull;
    for (i = 0; i < n; i++)
        h = (h ^ (uint8_t)s[i]) * 0x100000001B3ull;
#if !defined(_WIN32)
    {
        /* Native Linux: the compiler is part of the key (vkd3d-shader's
         * version, d3dcompile_vkd3d.c), so a cache another compiler made
         * (Windows', Proton's, another vkd3d) is never read here, nor ours
         * there. Windows' keys stay as they were: its players keep their
         * caches. */
        const char *c = xbox_ShaderCompilerId();
        for (; *c; c++)
            h = (h ^ (uint8_t)*c) * 0x100000001B3ull;
    }
#endif
    return h;
}

/* Proton 11's d3dcompiler (Wine's, on vkd3d-shader; seen on a Steam Deck
 * 2026-11-20) has no isfinite: the draw shaders' "position not finite: drop
 * the vertex" test (s_hlsl_vsh_draw / s_hlsl_vsh_points) failed to compile and
 * every program batch stayed on the CPU. When the compiler says so, the
 * source is compiled again with each isfinite(x) written as
 * (abs(x) <= FLT_MAX), and the rest of the run starts with that form. NaN and
 * infinity fail that ordered compare (VSH_DRAW_FLAGS asks for IEEE
 * strictness), so it means the same. Windows' compiler never fails here, so
 * Windows keeps isfinite; RECOMP_VSH_NO_ISFINITE=1 forces the written-out
 * form (a test). The key stays the original source's: the cache finds the
 * shader either way. */
static volatile LONG s_no_isfinite = -1;    /* -1 not yet known, 0 kept, 1 written out */

static char *src_without_isfinite(const char *src, size_t len, size_t *out_len)
{
    static const char word[] = "isfinite(", head[] = "(abs(",
                      tail[] = ") <= 3.402823466e+38)";
    const size_t wl = sizeof word - 1, hl = sizeof head - 1, tl = sizeof tail - 1;
    size_t i, n = 0, uses = 0, cap;
    char *out;

    for (i = 0; i + wl <= len; i++)
        if (memcmp(src + i, word, wl) == 0)
            uses++;
    cap = len + uses * (hl + tl) + 1;
    out = (char *)malloc(cap);
    if (!out)
        return NULL;
    for (i = 0; i < len; ) {
        int starts = i + wl <= len && memcmp(src + i, word, wl) == 0
                     && (i == 0 || !(isalnum((unsigned char)src[i - 1])
                                     || src[i - 1] == '_'));
        if (starts) {
            size_t a = i + wl, b = a;
            int depth = 1;
            while (b < len && depth) {
                if (src[b] == '(') depth++;
                else if (src[b] == ')') depth--;
                if (depth) b++;
            }
            if (b < len) {                  /* src[a..b) is x, src[b] is ')' */
                memcpy(out + n, head, hl); n += hl;
                memcpy(out + n, src + a, b - a); n += b - a;
                memcpy(out + n, tail, tl); n += tl;
                i = b + 1;
                continue;
            }
        }
        out[n++] = src[i++];
    }
    out[n] = '\0';
    *out_len = n;
    return out;
}

static int blob_says(ID3DBlob *b, const char *what)
{
    const char *s;
    size_t n, w = strlen(what), i;

    if (!b)
        return 0;
    s = (const char *)ID3D10Blob_GetBufferPointer(b);
    n = ID3D10Blob_GetBufferSize(b);
    for (i = 0; s && i + w <= n; i++)
        if (memcmp(s + i, what, w) == 0)
            return 1;
    return 0;
}

/* D3DCompile of a draw source with the options of every key; falls back to
 * the written-out isfinite as said above. */
static HRESULT draw_compile(const char *src, size_t len, const char *entry,
                            ID3DBlob **code, ID3DBlob **err)
{
    LONG mode = s_no_isfinite;
    char *alt;
    size_t alt_len;
    HRESULT hr;

    if (mode < 0) {
        const char *e = getenv("RECOMP_VSH_NO_ISFINITE");
        if (e && e[0] == '1'
            && InterlockedCompareExchange(&s_no_isfinite, 1, -1) == -1)
            fprintf(stderr, "[VSHGPU] RECOMP_VSH_NO_ISFINITE: draw shaders"
                    " written without isfinite (abs(x) <= FLT_MAX)\n");
        mode = s_no_isfinite;
    }
    if (mode != 1) {
        hr = D3DCompile(src, len, "nv2a_vsh_draw", NULL, NULL, entry,
                        VSH_DRAW_PROFILE, VSH_DRAW_FLAGS, 0, code, err);
        if (SUCCEEDED(hr) || !blob_says(*err, "isfinite"))
            return hr;
        if (InterlockedExchange(&s_no_isfinite, 1) != 1)
            fprintf(stderr, "[VSHGPU] this shader compiler has no isfinite:"
                    " draw shaders written without it (abs(x) <= FLT_MAX)"
                    " from now on\n");
        ID3D10Blob_Release(*err);
        *err = NULL;
    }
    alt = src_without_isfinite(src, len, &alt_len);
    if (!alt)
        return E_OUTOFMEMORY;
    hr = D3DCompile(alt, alt_len, "nv2a_vsh_draw", NULL, NULL, entry,
                    VSH_DRAW_PROFILE, VSH_DRAW_FLAGS, 0, code, err);
    free(alt);
    return hr;
}

static int cache_on(void)
{
    if (s_cache_on < 0) {
        const char *e = getenv("RECOMP_VSH_GPU_CACHE");
        s_cache_on = e && e[0] && strcmp(e, "0") != 0
                     && strlen(e) < sizeof s_cache_dir - 32;
        if (s_cache_on) {
            strcpy(s_cache_dir, e);
            CreateDirectoryA(s_cache_dir, NULL);
        }
    }
    return s_cache_on;
}

static void cache_path(char *out, size_t cap, uint64_t key)
{
    snprintf(out, cap, "%s\\%016llX.vso", s_cache_dir,
             (unsigned long long)key);
}

/* Callers hold s_q_cs. */
static DiskShader *disk_find(uint64_t key)
{
    uint32_t i;
    for (i = 0; i < s_ndisk; i++)
        if (s_disk[i].key == key)
            return &s_disk[i];
    return NULL;
}

/* Callers hold s_q_cs. The shader kept for key: vs, or the one already
 * there (vs is then released). Shaders are never freed, as draw_vs. */
static ID3D11VertexShader *disk_add(uint64_t key, ID3D11VertexShader *vs,
                                    int pre)
{
    DiskShader *had = disk_find(key);
    if (had) {
        if (had->vs != vs)
            ID3D11VertexShader_Release(vs);
        return had->vs;
    }
    if (s_ndisk < VSH_DISK_MAX) {
        s_disk[s_ndisk].key = key;
        s_disk[s_ndisk].pre = pre;
        s_disk[s_ndisk++].vs = vs;
    }
    return vs;
}

/* RECOMP_SHADER_CACHE_TOUCH=1 (a title's shader pre-compile pass): a cache
 * file a level actually uses -- found by a scan, loaded for a draw, drawn
 * from the startup load -- or a combiner setup's file listed in
 * ps_setups.bin (drawn in an earlier run, nv2a_draw_d3d11.c ps_list_load)
 * gets its write time set to now, so the pass can tell what nothing used
 * (older than its start) and delete it. The startup loader, which reads
 * every file, touches nothing. Off: files are never written to after their
 * compile. Returns 1 when the file was there and got the time. */
int nv2a_vsh_gpu_cache_touch(const char *path)
{
    static int on = -1;
    uint64_t key;
    int kind;
    HANDLE h;
    FILETIME now;
    BOOL ok;

    if (on < 0) {
        const char *e = getenv("RECOMP_SHADER_CACHE_TOUCH");
        on = e && atoi(e) != 0;
    }
    if (!on || !path || !path[0])
        return 0;
    if (shader_pack_parse(path, &kind, &key) && shader_pack_touch(kind, key))
        return 1;
    h = CreateFileA(path, FILE_WRITE_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    GetSystemTimeAsFileTime(&now);
    ok = SetFileTime(h, NULL, NULL, &now);
    CloseHandle(h);
    return ok ? 1 : 0;
}

static void cache_touch(uint64_t key)
{
    char path[MAX_PATH];
    cache_path(path, sizeof path, key);
    nv2a_vsh_gpu_cache_touch(path);
}

/* The key's shader from vso.pack or <key>.vso, or NULL (absent, unreadable
 * or rejected). */
static ID3D11VertexShader *cache_load_file(uint64_t key)
{
    char path[MAX_PATH];
    ID3D11VertexShader *vs = NULL;
    FILE *f;
    long n;
    size_t pn;
    void *buf = shader_pack_get(SHADER_PACK_VSO, key, &pn);

    if (buf) {
        if (FAILED(ID3D11Device_CreateVertexShader(s_dev, buf, (SIZE_T)pn,
                                                   NULL, &vs)))
            vs = NULL;
        free(buf);
        if (vs)
            return vs;
    }
    cache_path(path, sizeof path, key);
    if (fopen_s(&f, path, "rb") || !f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = n > 0 && n < (1 << 20) ? malloc((size_t)n) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n
        && FAILED(ID3D11Device_CreateVertexShader(s_dev, buf, (SIZE_T)n,
                                                  NULL, &vs)))
        vs = NULL;
    free(buf);
    fclose(f);
    return vs;
}

/* Written beside its final name and renamed, so a run that stops halfway
 * never leaves a short file to be loaded next time. */
static void cache_save(uint64_t key, const void *code, size_t n)
{
    char path[MAX_PATH], tmp[MAX_PATH + 16];
    FILE *f;
    int ok;

    cache_path(path, sizeof path, key);
    snprintf(tmp, sizeof tmp, "%s.%lu", path,
             (unsigned long)GetCurrentThreadId());
    if (fopen_s(&f, tmp, "wb") || !f)
        return;
    ok = fwrite(code, 1, n, f) == n;
    ok = !fclose(f) && ok;
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
        DeleteFileA(tmp);
}

/* One shader for cache_loader: 1 when it is there now. */
static int cache_loader_one(uint64_t key)
{
    ID3D11VertexShader *vs;
    int had;
    EnterCriticalSection(&s_q_cs);
    had = disk_find(key) != NULL;       /* a draw was first */
    LeaveCriticalSection(&s_q_cs);
    if (had)
        return 1;
    if (!(vs = cache_load_file(key)))
        return 0;
    EnterCriticalSection(&s_q_cs);
    disk_add(key, vs, 0);
    LeaveCriticalSection(&s_q_cs);
    return 1;
}

/* Loads vso.pack and every loose <key>.vso in the folder, once, beside the
 * compile threads; then the loose files go into the packs (shader_pack.h),
 * not in a pre-compile pass (its clean-up goes by the files' times). */
#define PACK_MIN 64                     /* loose files of a kind worth a new pack */
static DWORD WINAPI cache_loader(LPVOID arg)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    uint32_t loaded = 0, bad = 0, packed, i;
    const char *tv = getenv("RECOMP_SHADER_CACHE_TOUCH");
    double t0 = now_ms();

    (void)arg;
    packed = shader_pack_count(SHADER_PACK_VSO);
    for (i = 0; i < packed; i++) {
        if (cache_loader_one(shader_pack_key(SHADER_PACK_VSO, i)))
            loaded++;
        else
            bad++;
    }
    shader_pack_drop_data(SHADER_PACK_VSO);
    snprintf(pattern, sizeof pattern, "%s\\*.vso", s_cache_dir);
    h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            unsigned long long key;
            char end;
            if (sscanf_s(fd.cFileName, "%16llX.vs%c", &key, &end, 1) != 2
                || end != 'o')
                continue;
            if (cache_loader_one((uint64_t)key))
                loaded++;
            else
                bad++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    fprintf(stderr, "[VSHGPU] shader cache: %u loaded (%u packed) from %s in"
            " %.0f ms%s\n", loaded, packed, s_cache_dir, now_ms() - t0,
            bad ? " (some files unreadable, compiled again when seen)" : "");
    if (!(tv && atoi(tv) != 0)) {
        t0 = now_ms();
        packed = shader_pack_merge(PACK_MIN);
        if (packed)
            fprintf(stderr, "[VSHGPU] shader cache: %u loose files packed in"
                    " %.0f ms\n", packed, now_ms() - t0);
    }
    return 0;
}

static void compile_draw(DrawJob *j)
{
    ID3DBlob *code = NULL, *err = NULL;
    ID3D11VertexShader *vs = NULL;
    double t0 = now_ms(), ms;
    HRESULT hr;

    /* The loader may not have reached this one yet: its file first. */
    if (cache_on() && (vs = cache_load_file(j->key)) != NULL) {
        cache_touch(j->key);
        EnterCriticalSection(&s_q_cs);
        vs = disk_add(j->key, vs, 0);
        LeaveCriticalSection(&s_q_cs);
        fprintf(stderr, "[VSHGPU] program %016llX: draw shader from the"
                " cache file in %.1f ms\n", (unsigned long long)j->p->hash,
                now_ms() - t0);
        free(j->src);
        EnterCriticalSection(&s_q_cs);
        j->p->draw_vs[j->kind] = vs;
        j->p->draw_state[j->kind] = DRAW_READY;
        s_dcompiled++;
        WakeAllConditionVariable(&s_q_done);
        LeaveCriticalSection(&s_q_cs);
        return;
    }

    /* Optimisation levels 0, 1 and 3 took the same time (tests/nv2a_vsh_gpu,
     * 400 programs, 2026-10-18): the cost is in the source, not the level. */
    hr = draw_compile(j->src, j->len, s_dentry[j->kind], &code, &err);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &vs);
    if (SUCCEEDED(hr) && cache_on()) {
        cache_save(j->key, ID3D10Blob_GetBufferPointer(code),
                   ID3D10Blob_GetBufferSize(code));
        EnterCriticalSection(&s_q_cs);
        vs = disk_add(j->key, vs, 0);
        LeaveCriticalSection(&s_q_cs);
    }
    ms = now_ms() - t0;
    if (FAILED(hr)) {
        fprintf(stderr, "[VSHGPU] program %016llX: %sdraw shader failed"
                " (0x%08lX): %s\n", (unsigned long long)j->p->hash,
                k_kind_name[j->kind], (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        vs = NULL;
    } else {
        fprintf(stderr, "[VSHGPU] program %016llX: %u instructions, %sdraw"
                " shader compiled in %.1f ms\n", (unsigned long long)j->p->hash,
                j->p->count, k_kind_name[j->kind], ms);
    }
    if (s_dump > 0)
        fprintf(stderr, "%s\n", j->src);
    if (code) ID3D10Blob_Release(code);
    if (err) ID3D10Blob_Release(err);
    free(j->src);

    EnterCriticalSection(&s_q_cs);
    j->p->draw_vs[j->kind] = vs;
    j->p->draw_state[j->kind] = vs ? DRAW_READY : DRAW_FAILED;
    if (vs) s_dcompiled++; else s_dfailed++;
    s_dms += ms;
    WakeAllConditionVariable(&s_q_done);
    LeaveCriticalSection(&s_q_cs);
}

void nv2a_vsh_gpu_draw_source(const char *head, const char *tail,
                              const char *entry)
{
    s_dhead = head;
    s_dtail[0] = tail;
    s_dentry[0] = entry;
}

void nv2a_vsh_gpu_point_source(const char *tail, const char *entry)
{
    s_dtail[1] = tail;
    s_dentry[1] = entry;
}

void nv2a_vsh_gpu_lit_source(const char *tail, const char *entry)
{
    s_dtail[2] = tail;
    s_dentry[2] = entry;
}

/* head, the fetch of the inputs in `used`, the program, tail: into a buffer
 * of its own, for the worker, which frees it. NULL when the program does
 * not translate. Kind 2 translates the program with its lighting terms
 * captured (lit: its scan). */
static char *draw_source(const Nv2aVshIns *ins, uint32_t count, uint32_t used,
                         int kind, const Nv2aVshLit *lit, size_t *len)
{
    size_t cap = 160 * 1024, n, m;
    char *s = (char *)malloc(cap);

    if (!s)
        return NULL;
    n = 0;
    if (kind == 2) {
        /* What the lit maths (s_hlsl_vsh_lit's vertex view) read: the
         * program's word and the title's rows (0 for a row it has none
         * of: never read then, but fxc checks constant indices). */
        const Nv2aLitRegs *r = nv2a_vsh_lit_regs();
        int at;
        if (!r) { free(s); return NULL; }
        at = snprintf(s, cap, "#define K_LIT 0x%Xu\n#define K_LIT_KEY %du\n"
                      "#define K_LIT_COLOUR %du\n#define K_LIT_AMB %du\n"
                      "#define K_LIT_BLOBS %du\n", nv2a_vsh_lit_word(lit),
                      r->key_dir > 0 ? r->key_dir : 0,
                      r->key_col > 0 ? r->key_col : 0,
                      r->amb_first > 0 ? r->amb_first : 0,
                      r->blob_first > 0 ? r->blob_first : 0);
        if (at < 0 || (size_t)at >= cap) { free(s); return NULL; }
        n = (size_t)at;
    }
    m = strlen(s_dhead);
    if (n + m >= cap) { free(s); return NULL; }
    memcpy(s + n, s_dhead, m);
    n += m;
    m = nv2a_vsh_hlsl_fetch_only(s + n, cap - n);
    if (!m) { free(s); return NULL; }
    n += m;
    m = nv2a_vsh_hlsl_inputs(used, s + n, cap - n);
    if (!m) { free(s); return NULL; }
    n += m;
    m = kind == 2 ? nv2a_vsh_hlsl_lit(ins, count, lit, s + n, cap - n)
                  : nv2a_vsh_hlsl(ins, count, s + n, cap - n);
    if (!m) { free(s); return NULL; }
    n += m;
    m = strlen(s_dtail[kind]);
    if (n + m >= cap) { free(s); return NULL; }
    memcpy(s + n, s_dtail[kind], m + 1);
    *len = n + m;
    return s;
}

/* One program found in memory: its drawing shader made and kept in the disk
 * cache (and its file) unless it is there already, exactly as the drawing
 * path would make it, so that path finds it by the same key. No VshProg:
 * the program may never be drawn. A lit program also gets its lit kind
 * (2) while per-pixel lighting is on: a second pass, counted as a program
 * of its own. */
static void precompile_kind(const Nv2aVshIns *ins, uint32_t count,
                            uint32_t used, uint64_t hash, int kind,
                            const Nv2aVshLit *lit);

static void precompile_job(PreJob *pj)
{
    Nv2aVshIns ins[NV2A_VSH_SLOTS];
    Nv2aVshLit lit;
    uint32_t count, used;
    uint64_t hash;

    int two;

    count = nv2a_vsh_decode_words(pj->words, pj->count, ins, &used, &hash);
    free(pj->words);
    two = count && s_dentry[2] && nv2a_vsh_lit_mode()
          && nv2a_vsh_lit_scan(ins, count, nv2a_vsh_lit_regs(), &lit)
          && lit.layout != NV2A_LIT_NONE;
    if (two) {
        /* Busy for both, so a pre-compile pass never sees the queue
         * empty between the two. */
        EnterCriticalSection(&s_q_cs);
        s_pre_busy++;
        LeaveCriticalSection(&s_q_cs);
    }
    precompile_kind(ins, count, used, hash, 0, NULL);
    if (two)
        precompile_kind(ins, count, used, hash, 2, &lit);
}

static void precompile_kind(const Nv2aVshIns *ins, uint32_t count,
                            uint32_t used, uint64_t hash, int kind,
                            const Nv2aVshLit *lit)
{
    ID3DBlob *code = NULL, *err = NULL;
    ID3D11VertexShader *vs = NULL;
    uint64_t key = 0;
    size_t len = 0;
    char *src = NULL;
    double t0 = now_ms(), ms = 0.0;
    int had = 0, loaded = 0;
    HRESULT hr = E_FAIL;

    if (count)
        src = draw_source(ins, count, used, kind, lit, &len);
    if (src) {
        key = src_key(src, len);
        EnterCriticalSection(&s_q_cs);
        had = disk_find(key) != NULL;
        LeaveCriticalSection(&s_q_cs);
        if (!had && (vs = cache_load_file(key)) != NULL)
            loaded = 1;
        if (had || loaded)
            cache_touch(key);           /* a scan found it: used */
        if (!had && !loaded) {
            hr = draw_compile(src, len, s_dentry[kind], &code, &err);
            if (SUCCEEDED(hr))
                hr = ID3D11Device_CreateVertexShader(s_dev,
                        ID3D10Blob_GetBufferPointer(code),
                        ID3D10Blob_GetBufferSize(code), NULL, &vs);
            if (SUCCEEDED(hr))
                cache_save(key, ID3D10Blob_GetBufferPointer(code),
                           ID3D10Blob_GetBufferSize(code));
            else
                vs = NULL;
            ms = now_ms() - t0;
            if (vs)
                fprintf(stderr, "[VSHPRE] program %016llX: %u instructions,"
                        " %spre-compiled in %.1f ms\n", (unsigned long long)hash,
                        count, k_kind_name[kind], ms);
            else
                fprintf(stderr, "[VSHPRE] program %016llX: %sdraw shader failed"
                        " (0x%08lX): %s\n", (unsigned long long)hash,
                        k_kind_name[kind], (unsigned long)hr,
                        err ? (const char *)ID3D10Blob_GetBufferPointer(err)
                            : "");
        }
        free(src);
    }
    if (code) ID3D10Blob_Release(code);
    if (err) ID3D10Blob_Release(err);

    EnterCriticalSection(&s_q_cs);
    if (vs)
        disk_add(key, vs, 1);
    if (had) s_pre_had++;
    else if (loaded) s_pre_loaded++;
    else if (vs) s_pre_compiled++;
    else s_pre_failed++;
    s_pre_ms += ms;
    s_pre_busy--;
    /* Once all found so far are done: one line for the batch. */
    if (s_pq_head == s_pq_tail && !s_pre_busy) {
        uint32_t all = s_pre_compiled + s_pre_loaded + s_pre_had + s_pre_failed;
        if (all != s_pre_done_said) {
            s_pre_done_said = all;
            fprintf(stderr, "[VSHPRE] queue empty: %u compiled (%.0f ms on the"
                    " threads), %u from files, %u already cached, %u failed%s;"
                    " %u in the cache\n", s_pre_compiled, s_pre_ms,
                    s_pre_loaded, s_pre_had, s_pre_failed,
                    s_pre_dropped ? " (some dropped: queue full)" : "",
                    s_ndisk);
        }
    }
    LeaveCriticalSection(&s_q_cs);
}

static DWORD WINAPI draw_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        DrawJob j;
        PreJob pj;
        EnterCriticalSection(&s_q_cs);
        while (s_q_head == s_q_tail && s_pq_head == s_pq_tail)
            SleepConditionVariableCS(&s_q_work, &s_q_cs, INFINITE);
        if (s_q_head != s_q_tail) {
            j = s_q[s_q_head++ % (VSH_CACHE * DRAW_KINDS)];
            LeaveCriticalSection(&s_q_cs);
            compile_draw(&j);
        } else {
            pj = s_pq[s_pq_head++ % VSH_PRE_MAX];
            s_pre_busy++;
            LeaveCriticalSection(&s_q_cs);
            precompile_job(&pj);
        }
    }
}

/* The queue's lock and the disk cache's setting, once, from whichever
 * thread comes first: the executor's first drawing shader or the scan
 * thread's first program. */
static BOOL CALLBACK q_init(PINIT_ONCE once, PVOID arg, PVOID *ctx)
{
    (void)once; (void)arg; (void)ctx;
    InitializeCriticalSection(&s_q_cs);
    InitializeConditionVariable(&s_q_work);
    InitializeConditionVariable(&s_q_done);
    if (s_dump < 0)
        s_dump = getenv("RECOMP_VSH_GPU_DUMP") != NULL;
    cache_on();
    return TRUE;
}

static int start_workers(void)
{
    const char *e;
    int want, i;

    if (s_workers)
        return s_workers > 0;
    InitOnceExecuteOnce(&s_q_once, q_init, NULL, NULL);
    EnterCriticalSection(&s_q_cs);
    if (s_workers) {
        LeaveCriticalSection(&s_q_cs);
        return s_workers > 0;
    }
    /* RECOMP_VSH_GPU_THREADS=<n>: compile threads. A level start or a burst
     * of new effects brings a few dozen new programs at once, and each
     * one's batches go the CPU way until it is ready. Default: half the
     * logical processors less two, 2 to 6 (6 on 16; 2 until 2026-10-20),
     * below normal priority so a burst does not take the executor's or the
     * title's time. */
    e = getenv("RECOMP_VSH_GPU_THREADS");
    want = e ? atoi(e)
             : (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) / 2 - 2;
    if (!e && want > 6) want = 6;
    if (want < (e ? 1 : 2)) want = e ? 1 : 2;
    if (want > 8) want = 8;
    for (i = 0; i < want; i++) {
        HANDLE h = CreateThread(NULL, 0, draw_worker, NULL, 0, NULL);
        if (!h)
            break;
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(h);
    }
    s_workers = i ? i : -1;
    fprintf(stderr, "[VSHGPU] %d draw shader compile thread%s\n", i,
            i == 1 ? "" : "s");
    if (i && cache_on()) {
        HANDLE h = CreateThread(NULL, 0, cache_loader, NULL, 0, NULL);
        if (h) {
            SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(h);
        }
    }
    LeaveCriticalSection(&s_q_cs);
    return i > 0;
}

int nv2a_vsh_gpu_precompile(const uint32_t *words, uint32_t count)
{
    PreJob pj;
    int queued = 0;

    if (!count || count > NV2A_VSH_SLOTS)
        return 0;
    InitOnceExecuteOnce(&s_q_once, q_init, NULL, NULL);
    if (!cache_on())
        return 0;
    pj.words = (uint32_t *)malloc((size_t)count * 16);
    if (!pj.words)
        return 0;
    memcpy(pj.words, words, (size_t)count * 16);
    pj.count = count;
    EnterCriticalSection(&s_q_cs);
    if (s_pq_tail - s_pq_head < VSH_PRE_MAX) {
        s_pq[s_pq_tail++ % VSH_PRE_MAX] = pj;
        WakeConditionVariable(&s_q_work);
        queued = 1;
    } else if (!s_pre_dropped++) {
        fprintf(stderr, "[VSHPRE] queue full (%d): programs dropped\n",
                VSH_PRE_MAX);
    }
    LeaveCriticalSection(&s_q_cs);
    if (!queued)
        free(pj.words);
    /* The workers start with the first drawing shader; once the back end
     * has given its HLSL, the first program found may start them too. */
    else if (s_ready && s_dentry[0])
        start_workers();
    return queued;
}

void nv2a_vsh_gpu_precompile_stats(uint32_t *compiled, uint32_t *had,
                                   uint32_t *failed, uint32_t *waiting)
{
    InitOnceExecuteOnce(&s_q_once, q_init, NULL, NULL);
    EnterCriticalSection(&s_q_cs);
    *compiled = s_pre_compiled + s_pre_loaded;
    *had = s_pre_had;
    *failed = s_pre_failed;
    *waiting = s_pq_tail - s_pq_head + s_pre_busy;
    LeaveCriticalSection(&s_q_cs);
}

static ID3D11VertexShader *draw_shader_kind(int wait, int kind)
{
    VshProg *p = s_cur;

    if (!s_ready || !p || p->failed || p == &s_spare || !s_dentry[kind]
        || (kind == 2 && p->lit.layout == NV2A_LIT_NONE))
        return NULL;
    if (p->draw_state[kind] == DRAW_READY)
        return p->draw_vs[kind];
    if (p->draw_state[kind] == DRAW_FAILED)
        return NULL;
    if (p->draw_state[kind] == DRAW_NONE) {
        const Nv2aVshIns *ins;
        uint32_t count, used = 0;
        uint64_t hash;
        DrawJob j;
        DiskShader *d;
        if (!start_workers()) {
            p->draw_state[kind] = DRAW_FAILED;
            return NULL;
        }
        ins = nv2a_vsh_decoded(&count, &hash);
        if (!ins || hash != p->hash || count != p->count
            || !nv2a_vsh_prepare(&used))
            return NULL;
        j.p = p;
        j.kind = kind;
        j.src = draw_source(ins, count, used, kind, &p->lit, &j.len);
        if (!j.src) {
            fprintf(stderr, "[VSHGPU] program %016llX: %u instructions do not"
                    " translate\n", (unsigned long long)p->hash, count);
            p->failed = 1;
            return NULL;
        }
        j.key = src_key(j.src, j.len);
        /* RECOMP_VSH_SOURCE_LOG=1: where the program's first instruction came
         * in (push buffer address; the recorded buffer it was in, 0 = the
         * ring), once per program: which programs a title keeps in recorded
         * buffers, for shader pre-compilation. */
        {
            static int src_log = -1;
            if (src_log < 0)
                src_log = getenv("RECOMP_VSH_SOURCE_LOG") != NULL;
            if (src_log) {
                uint32_t va, buf;
                nv2a_vsh_start_source(&va, &buf);
                fprintf(stderr, "[VSHORIGIN] program %016llX: %u instructions"
                        " from %08X, buffer %08X\n",
                        (unsigned long long)p->hash, count, va, buf);
            }
        }
        {   /* the first kind asked for this program */
            int k2, first = 1;
            for (k2 = 0; k2 < DRAW_KINDS; k2++)
                if (k2 != kind && p->draw_state[k2] != DRAW_NONE)
                    first = 0;
            if (nv2a_vsh_gpu_new_program_hook && first)
                nv2a_vsh_gpu_new_program_hook(p->hash);
        }
        EnterCriticalSection(&s_q_cs);
        if (cache_on() && (d = disk_find(j.key)) != NULL) {
            /* Loaded at startup or pre-compiled: drawn on the GPU from its
             * first batch. */
            int pre = d->pre;
            p->draw_vs[kind] = d->vs;
            p->draw_state[kind] = DRAW_READY;
            s_dcompiled++;
            LeaveCriticalSection(&s_q_cs);
            free(j.src);
            cache_touch(j.key);         /* drawn: used */
            fprintf(stderr, "[VSHGPU] program %016llX: draw shader from the"
                    " cache%s%s\n", (unsigned long long)p->hash,
                    pre ? " (pre-compiled)" : "",
                    kind == 1 ? " (points)" : kind == 2 ? " (lit)" : "");
            return p->draw_vs[kind];
        }
        p->draw_state[kind] = DRAW_QUEUED;
        s_q[s_q_tail++ % (VSH_CACHE * DRAW_KINDS)] = j;
        WakeConditionVariable(&s_q_work);
        LeaveCriticalSection(&s_q_cs);
    }
    if (wait) {
        EnterCriticalSection(&s_q_cs);
        while (p->draw_state[kind] == DRAW_QUEUED)
            SleepConditionVariableCS(&s_q_done, &s_q_cs, INFINITE);
        LeaveCriticalSection(&s_q_cs);
    }
    return p->draw_state[kind] == DRAW_READY ? p->draw_vs[kind] : NULL;
}

struct ID3D11VertexShader *nv2a_vsh_gpu_draw_shader(int wait)
{
    return draw_shader_kind(wait, 0);
}

struct ID3D11VertexShader *nv2a_vsh_gpu_point_shader(int wait)
{
    return draw_shader_kind(wait, 1);
}

struct ID3D11VertexShader *nv2a_vsh_gpu_lit_shader(int wait)
{
    return draw_shader_kind(wait, 2);
}

void nv2a_vsh_gpu_bind_ps_constants(void)
{
    if (s_ready)
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, NV2A_VSH_HLSL_CBUFFER,
                                                 1, &s_cb);
}

void nv2a_vsh_gpu_draw_stats(uint32_t *compiled, uint32_t *failed,
                             uint32_t *queued, double *ms)
{
    *compiled = *failed = *queued = 0;
    *ms = 0.0;
    if (s_workers <= 0)
        return;
    EnterCriticalSection(&s_q_cs);
    *compiled = s_dcompiled;
    *failed = s_dfailed;
    *queued = s_q_tail - s_q_head;
    *ms = s_dms;
    LeaveCriticalSection(&s_q_cs);
}

/* ---- step 2: the inputs read on the GPU -------------------------------- */

typedef struct {
    uintptr_t s0, s1;                   /* source bytes [s0, s1) */
    uint32_t at;                        /* where in the ring */
    int copy;                           /* 1: copied in this call */
    InCache *c;                         /* its cache slot, or NULL */
    uint64_t hash;
} Span;

int nv2a_vsh_gpu_inputs(const Nv2aVshArray a[NV2A_VSH_INPUTS], uint32_t used,
                        uint32_t lo, uint32_t hi)
{
    uint32_t rows[NV2A_VSH_INPUTS][4];
    uintptr_t start[NV2A_VSH_INPUTS];
    Span sp[NV2A_VSH_INPUTS], t;
    D3D11_MAPPED_SUBRESOURCE ms;
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
    uint32_t k, j, ns = 0, total = 0;

    if (!s_ready)
        return 0;
    memset(rows, 0, sizeof rows);
    /* Each array's bytes for indices lo..hi (to its last), sorted by where
     * they start; then neighbours that overlap or nearly touch are merged,
     * so an interleaved vertex is copied once and not once per attribute. */
    for (k = 0; k < NV2A_VSH_INPUTS; k++) {
        const Nv2aVshArray *x = &a[k];
        uint32_t bytes = nv2a_attr_bytes(x->type, x->size);
        uint32_t top = hi < x->last ? hi : x->last;
        uint64_t len;
        if (!(used >> k & 1) || !x->src || !x->size || !x->stride || !bytes
            || lo > top)
            continue;
        len = (uint64_t)(top - lo) * x->stride + bytes;
        if (len > VSH_RING_SIZE)
            return 0;
        start[k] = (uintptr_t)x->src + (uintptr_t)lo * x->stride;
        rows[k][1] = x->stride;
        rows[k][2] = NV2A_VSH_HLSL_FETCH_KIND(x->type) | (x->size << 8);
        rows[k][3] = x->last;
        t.s0 = start[k];
        t.s1 = start[k] + (uintptr_t)len;
        for (j = ns++; j > 0 && sp[j - 1].s0 > t.s0; j--)
            sp[j] = sp[j - 1];
        sp[j] = t;
    }
    for (k = 0, j = 0; k < ns; k++) {
        if (j && sp[k].s0 <= sp[j - 1].s1 + VSH_MERGE_GAP) {
            if (sp[k].s1 > sp[j - 1].s1)
                sp[j - 1].s1 = sp[k].s1;
        } else {
            sp[j++] = sp[k];
        }
    }
    ns = j;
    for (k = 0; k < ns; k++) {
        uint64_t len = sp[k].s1 - sp[k].s0;
        if ((uint64_t)total + len > VSH_RING_SIZE)
            return 0;
        total += ((uint32_t)len + 15u) & ~15u;
    }

    if (s_inlog_on)
        for (k = 0; k < ns; k++)
            inlog_span(sp[k].s0, sp[k].s1);
    if (s_incache_on < 0) {
        const char *e = getenv("RECOMP_VSH_INPUT_CACHE");
        s_incache_on = !s_no_overwrite || (e && e[0] == '0') ? 0
                     : e && e[0] == '2' ? 2 : 1;
        if (s_incache_on)
            s_incache = (InCache *)calloc(INCACHE_SLOTS, sizeof *s_incache);
        if (!s_incache)
            s_incache_on = 0;
        fprintf(stderr, "[VSHGPU] input cache %s%c", s_incache_on == 2
                ? "on in even frames only (=2)" : s_incache_on ? "on" : "off",
                10);
    }
    /* Spans copied in this lap with the same bytes are drawn from there. */
    total = 0;
    for (k = 0; k < ns; k++) {
        uint32_t len = (uint32_t)(sp[k].s1 - sp[k].s0);
        sp[k].copy = 1;
        sp[k].c = NULL;
        if (s_incache_on == 1 || (s_incache_on == 2 && !(g_pb.flips & 1))) {
            InCache *c = incache_slot(sp[k].s0, len);
            sp[k].hash = nv2a_hash_fast((const void *)sp[k].s0, len,
                                        0xCBF29CE484222325ull);
            sp[k].c = c;
            if (c && c->s0 == sp[k].s0 && c->len == len && c->lap == s_lap
                && c->hash == sp[k].hash) {
                sp[k].copy = 0;
                sp[k].at = c->off;
                continue;
            }
        }
        total += (len + 15u) & ~15u;
    }
    if (total) {
        uint32_t at;
        if (!s_no_overwrite || s_ring_at + total > VSH_RING_SIZE) {
            if (s_no_overwrite)
                s_in_wraps++;
            how = D3D11_MAP_WRITE_DISCARD;
            s_ring_at = 0;
            /* A new lap: nothing from the old one is there any more. */
            s_lap = s_lap + 1 ? s_lap + 1 : 1;
            total = 0;
            for (k = 0; k < ns; k++) {
                sp[k].copy = 1;
                total += ((uint32_t)(sp[k].s1 - sp[k].s0) + 15u) & ~15u;
            }
        }
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ring, 0,
                how, 0, &ms)))
            return 0;
        for (k = 0, at = s_ring_at; k < ns; k++) {
            uint32_t len = (uint32_t)(sp[k].s1 - sp[k].s0);
            if (!sp[k].copy)
                continue;
            memcpy((uint8_t *)ms.pData + at, (const void *)sp[k].s0, len);
            sp[k].at = at;
            if (sp[k].c) {
                sp[k].c->s0 = sp[k].s0;
                sp[k].c->len = len;
                sp[k].c->lap = s_lap;
                sp[k].c->off = at;
                sp[k].c->hash = sp[k].hash;
            }
            at += (len + 15u) & ~15u;
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ring, 0);
        s_ring_at += total;
        s_in_bytes += total;
    }
    for (k = 0; k < ns; k++)
        if (!sp[k].copy) {
            s_in_hits++;
            s_in_hit_bytes += sp[k].s1 - sp[k].s0;
        }
    if (ns) {
        /* Element 0's address, modulo 2^32: the shader's d.x + i * d.y
         * lands on element i for every i from lo up. */
        for (k = 0; k < NV2A_VSH_INPUTS; k++) {
            if (!rows[k][2])
                continue;
            for (j = ns - 1; sp[j].s0 > start[k]; j--)
                ;
            rows[k][0] = sp[j].at
                       + (uint32_t)(start[k] - sp[j].s0)
                       - lo * a[k].stride;
        }
    }
    s_in_batches++;
    {
        /* The fetch rows go into the constant buffer ring when it is on
         * (nv2a_cring_*, executor cheaper wins step 3): not written at all
         * when they equal the last draw's. */
        uint32_t first, num;
        if (nv2a_cring_use()
            && nv2a_cring_put(NV2A_CRING_ROWS, rows, sizeof rows, &first,
                              &num)) {
            nv2a_cring_bind_vs(NV2A_VSH_HLSL_FETCH_CBUFFER, first, num);
            goto rows_done;
        }
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_acb, 0,
            D3D11_MAP_WRITE_DISCARD, 0, &ms)))
        return 0;
    memcpy(ms.pData, rows, sizeof rows);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_acb, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx,
            NV2A_VSH_HLSL_FETCH_CBUFFER, 1, &s_acb);
rows_done:
    ID3D11DeviceContext_VSSetShaderResources(s_ctx,
            NV2A_VSH_HLSL_FETCH_SRV, 1, &s_ring_srv);
    return 1;
}

static int make_fetch_shader(void)
{
    static char src[16 * 1024];
    D3D11_SO_DECLARATION_ENTRY so[NV2A_VSH_INPUTS];
    UINT stride = VSH_FETCH_SIZE, i;
    ID3DBlob *code = NULL, *err = NULL;
    size_t len;
    HRESULT hr = E_FAIL;

    if (s_fetch_tried)
        return s_fetch_vs != NULL;
    s_fetch_tried = 1;
    for (i = 0; i < NV2A_VSH_INPUTS; i++) {
        so[i].Stream = 0;
        so[i].SemanticName = "TEXCOORD";
        so[i].SemanticIndex = i;
        so[i].StartComponent = 0;
        so[i].ComponentCount = 4;
        so[i].OutputSlot = 0;
    }
    len = nv2a_vsh_hlsl_fetch(src, sizeof src);
    if (len)
        hr = D3DCompile(src, len, "nv2a_vsh_fetch", NULL, NULL, "vs_fetch",
                        "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3
                        | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, &err);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateVertexShader(s_dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &s_fetch_vs);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateGeometryShaderWithStreamOutput(s_dev,
                ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), so, NV2A_VSH_INPUTS, &stride,
                1, D3D11_SO_NO_RASTERIZED_STREAM, NULL, &s_fetch_gs);
    if (FAILED(hr)) {
        fprintf(stderr, "[VSHGPU] fetch shader failed (0x%08lX): %s\n",
                (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        if (s_fetch_vs) {
            ID3D11VertexShader_Release(s_fetch_vs);
            s_fetch_vs = NULL;
        }
    }
    if (code) ID3D10Blob_Release(code);
    if (err) ID3D10Blob_Release(err);
    return s_fetch_vs != NULL;
}

int nv2a_vsh_gpu_fetch(const uint32_t *idx, uint32_t count,
                       float (*out)[NV2A_VSH_INPUTS][4])
{
    ID3D11Buffer *none = NULL;
    UINT zero = 0;
    uint32_t done = 0;

    if (!s_ready || !make_fetch_shader())
        return 0;
    while (done < count) {
        uint32_t m = count - done;
        D3D11_MAPPED_SUBRESOURCE ms;
        D3D11_BOX box;
        if (m > VSH_RUN_MAX)
            m = VSH_RUN_MAX;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ib, 0,
                D3D11_MAP_WRITE_DISCARD, 0, &ms)))
            return 0;
        memcpy(ms.pData, idx + done, (size_t)m * 4);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ib, 0);

        ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx,
                D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_ib,
                DXGI_FORMAT_R32_UINT, 0);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_fetch_vs, NULL, 0);
        ID3D11DeviceContext_GSSetShader(s_ctx, s_fetch_gs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(s_ctx, NULL, NULL, 0);
        ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &s_fso, &zero);
        ID3D11DeviceContext_DrawIndexed(s_ctx, m, 0, 0);
        ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &none, &zero);
        ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);

        box.left = 0;
        box.right = m * VSH_FETCH_SIZE;
        box.top = box.front = 0;
        box.bottom = box.back = 1;
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx,
                (ID3D11Resource *)s_fstage, 0, 0, 0, 0,
                (ID3D11Resource *)s_fso, 0, &box);
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_fstage,
                0, D3D11_MAP_READ, 0, &ms)))
            return 0;
        memcpy(&out[done], ms.pData, (size_t)m * VSH_FETCH_SIZE);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_fstage, 0);
        done += m;
    }
    return 1;
}

void nv2a_vsh_gpu_input_stats(uint64_t *batches, uint64_t *bytes,
                              uint64_t *wraps)
{
    *batches = s_in_batches;
    *bytes = s_in_bytes;
    *wraps = s_in_wraps;
}

#else /* !XBOX_D3D11: Linux without XBOXRECOMP_DXVK */
#include <stdint.h>

void nv2a_vsh_gpu_precompile_stats(uint32_t *compiled, uint32_t *had,
                                   uint32_t *failed, uint32_t *waiting)
{
    if (compiled) *compiled = 0;
    if (had) *had = 0;
    if (failed) *failed = 0;
    if (waiting) *waiting = 0;
}

void nv2a_vsh_gpu_draw_stats(uint32_t *compiled, uint32_t *failed,
                             uint32_t *queued, double *ms)
{
    if (compiled) *compiled = 0;
    if (failed) *failed = 0;
    if (queued) *queued = 0;
    if (ms) *ms = 0.0;
}

#endif /* XBOX_D3D11 */
