/**
 * Layers (tex_replace_set_layers): PNGs with alpha laid over a texture's
 * own picture. Included by tex_replace.c and tex_replace_posix.c, which
 * define before it:
 *   LAYER_PATH        a path's type as an array (WCHAR[MAX_PATH], char[TR_PATH])
 *   LAYER_TO_PATH     (const char *utf8, path out)
 *   LAYER_LOCK / LAYER_UNLOCK / LAYER_SET_NEW   the wanted lists' lock and
 *                     the flag tex_replace_reload looks at
 *   LAYER_FMT         printf's conversion for a path ("%S", "%s")
 *   layer_decode      (path, &px, &w, &h): the PNG as B8G8R8A8, 1 when read
 *
 * The wanted list waits under the lock until the back end's thread takes
 * it with the single files (layers_take, inside take_files). A layer is
 * decoded when its texture first comes up; the finished picture (the base
 * enlarged to the first layer's size, every layer of that hash over it in
 * the order given) is kept until the next list, so a texture the title
 * evicts and loads again goes back up without any work.
 */

#define MAX_LAYERS 64

typedef struct {
    uint64_t  hash;
    LAYER_PATH path;
    uint32_t *px;                       /* decoded on first use */
    uint32_t  w, h;
    int       failed;                   /* could not be read, or another size: said once */
} Layer;

typedef struct {
    uint64_t  hash;
    uint32_t *px;
    uint32_t  w, h;
} Laid;

/* tex_replace_set_editor's: textures whose own picture the title changes in place. */
#define MAX_EDITED 16
static uint64_t         s_edited[MAX_EDITED];
static int              s_nedited;
static TexReplaceEditor s_editor;
static void            *s_editor_ctx;

static Layer s_wlayer[MAX_LAYERS], s_layer[MAX_LAYERS];
static int   s_nwlayer, s_nlayer;
static Laid  s_laid[MAX_LAYERS];        /* the finished pictures */
static int   s_nlaid;

void tex_replace_set_layers(const uint64_t *hashes, const char *const *paths, int n)
{
    int i, k = 0;

    LAYER_LOCK();
    for (i = 0; i < n && k < MAX_LAYERS; i++) {
        if (!hashes[i] || !paths[i])
            continue;
        memset(&s_wlayer[k], 0, sizeof s_wlayer[k]);
        s_wlayer[k].hash = hashes[i];
        LAYER_TO_PATH(paths[i], s_wlayer[k].path);
        k++;
    }
    s_nwlayer = k;
    LAYER_SET_NEW();
    LAYER_UNLOCK();
}

void tex_replace_set_editor(const uint64_t *hashes, int n, TexReplaceEditor fn, void *ctx)
{
    int i, k = 0;

    LAYER_LOCK();
    for (i = 0; fn && i < n && k < MAX_EDITED; i++)
        if (hashes[i])
            s_edited[k++] = hashes[i];
    s_editor = fn;
    s_editor_ctx = ctx;
    s_nedited = k;
    LAYER_SET_NEW();
    LAYER_UNLOCK();
}

static int edited(uint64_t hash)
{
    int i;
    for (i = 0; i < s_nedited; i++)
        if (s_edited[i] == hash)
            return 1;
    return 0;
}

/* The finished pictures go: their base (a pack's picture) may have changed. */
static void laid_free(void)
{
    int i;
    for (i = 0; i < s_nlaid; i++)
        free(s_laid[i].px);
    s_nlaid = 0;
}

/* The wanted list becomes the one listed. Under the lock, on the back end's
 * thread. */
static void layers_take(void)
{
    int i;
    for (i = 0; i < s_nlayer; i++)
        free(s_layer[i].px);
    laid_free();
    memcpy(s_layer, s_wlayer, sizeof s_layer);
    s_nlayer = s_nwlayer;
    if (s_nlayer)
        fprintf(stderr, "[TEXREP] %d layer(s) over textures' own pictures (the first: "
                LAYER_FMT ")\n", s_nlayer, s_layer[0].path);
}

static int layers_listed(void)
{
    return s_nlayer || s_nedited;
}

/* base (bw x bh) enlarged to w x h, bilinear, texel middles on texel middles. */
static void layer_enlarge(uint32_t *out, uint32_t w, uint32_t h, const uint32_t *base,
                          uint32_t bw, uint32_t bh)
{
    uint32_t x, y, c;

    if (w == bw && h == bh) {
        memcpy(out, base, (size_t)w * h * 4);
        return;
    }
    for (y = 0; y < h; y++) {
        float fy = ((float)y + 0.5f) * (float)bh / (float)h - 0.5f;
        int y0 = (int)floorf(fy), y1;
        float ty = fy - (float)y0;
        y1 = y0 + 1;
        if (y0 < 0) y0 = 0;
        if (y1 < 0) y1 = 0;
        if (y0 > (int)bh - 1) y0 = (int)bh - 1;
        if (y1 > (int)bh - 1) y1 = (int)bh - 1;
        for (x = 0; x < w; x++) {
            float fx = ((float)x + 0.5f) * (float)bw / (float)w - 0.5f;
            int x0 = (int)floorf(fx), x1;
            float tx = fx - (float)x0;
            uint32_t p00, p01, p10, p11, v = 0;
            x1 = x0 + 1;
            if (x0 < 0) x0 = 0;
            if (x1 < 0) x1 = 0;
            if (x0 > (int)bw - 1) x0 = (int)bw - 1;
            if (x1 > (int)bw - 1) x1 = (int)bw - 1;
            p00 = base[(size_t)y0 * bw + x0];
            p01 = base[(size_t)y0 * bw + x1];
            p10 = base[(size_t)y1 * bw + x0];
            p11 = base[(size_t)y1 * bw + x1];
            for (c = 0; c < 32; c += 8) {
                float a = (float)((p00 >> c) & 0xFF) * (1.0f - tx) + (float)((p01 >> c) & 0xFF) * tx;
                float b = (float)((p10 >> c) & 0xFF) * (1.0f - tx) + (float)((p11 >> c) & 0xFF) * tx;
                v |= (uint32_t)(a * (1.0f - ty) + b * ty + 0.5f) << c;
            }
            out[(size_t)y * w + x] = v;
        }
    }
}

/* One layer over out (both n pixels, straight alpha). */
static void layer_over(uint32_t *out, const uint32_t *px, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t s = px[i], d = out[i], a = s >> 24, na, c, v;
        if (!a)
            continue;
        if (a == 255) {
            out[i] = s;
            continue;
        }
        na = 255 - a;
        v = (a * 255 + (d >> 24) * na + 127) / 255 << 24;
        for (c = 0; c < 24; c += 8)
            v |= (((s >> c) & 0xFF) * a + ((d >> c) & 0xFF) * na + 127) / 255 << c;
        out[i] = v;
    }
}

int tex_replace_layered(uint64_t hash)
{
    int i;
    init();
    for (i = 0; i < s_nlayer; i++)
        if (s_layer[i].hash == hash)
            return 1;
    return edited(hash);
}

const uint32_t *tex_replace_layers_over(uint64_t hash, const uint32_t *base, uint32_t bw,
                                        uint32_t bh, uint32_t *w, uint32_t *h)
{
    uint32_t *out = NULL, cw = 0, ch = 0;
    int i, laid = 0;

    init();
    for (i = 0; i < s_nlaid; i++)
        if (s_laid[i].hash == hash) {
            *w = s_laid[i].w;
            *h = s_laid[i].h;
            return s_laid[i].px;
        }
    if (!base || !bw || !bh || s_nlaid == MAX_LAYERS)
        return NULL;
    for (i = 0; i < s_nlayer; i++) {
        Layer *l = &s_layer[i];
        if (l->hash != hash || l->failed)
            continue;
        if (!l->px && !layer_decode(l->path, &l->px, &l->w, &l->h)) {
            l->failed = 1;
            fprintf(stderr, "[TEXREP] could not read the layer " LAYER_FMT "\n", l->path);
            continue;
        }
        if (!out) {
            cw = l->w;
            ch = l->h;
            if (!(out = (uint32_t *)malloc((size_t)cw * ch * 4)))
                return NULL;
            layer_enlarge(out, cw, ch, base, bw, bh);
        }
        if (l->w != cw || l->h != ch) {
            l->failed = 1;
            fprintf(stderr, "[TEXREP] the layer " LAYER_FMT " is %ux%u, the first one for its "
                    "texture %ux%u: left out\n", l->path, l->w, l->h, cw, ch);
            continue;
        }
        layer_over(out, l->px, (size_t)cw * ch);
        free(l->px);                    /* the finished picture is kept instead */
        l->px = NULL;
        laid++;
    }
    if (edited(hash) && s_editor) {         /* the title's own change, after the layers */
        if (!out) {
            cw = bw;
            ch = bh;
            if (!(out = (uint32_t *)malloc((size_t)cw * ch * 4)))
                return NULL;
            memcpy(out, base, (size_t)cw * ch * 4);
        }
        s_editor(hash, out, cw, ch, s_editor_ctx);
        fprintf(stderr, "[TEXREP] %016llX: its picture changed by the title (%ux%u)\n",
                (unsigned long long)hash, cw, ch);
    }
    if (!out)
        return NULL;
    fprintf(stderr, "[TEXREP] %016llX: %d layer(s) over its own picture (%ux%u -> %ux%u)\n",
            (unsigned long long)hash, laid, bw, bh, cw, ch);
    s_laid[s_nlaid].hash = hash;
    s_laid[s_nlaid].px = out;
    s_laid[s_nlaid].w = cw;
    s_laid[s_nlaid].h = ch;
    s_nlaid++;
    *w = cw;
    *h = ch;
    return out;
}
