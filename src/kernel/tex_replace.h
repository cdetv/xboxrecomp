/**
 * Replacement textures (D3D11 back end; tex_replace.c): PNG files a player
 * puts in a folder, drawn in place of the title's own textures.
 *
 * A texture is known by the hash of its level-0 bytes (and palette), the
 * one nv2a_draw_d3d11.c's texture cache already takes, so it is found
 * wherever the title loads it to. RECOMP_TEX_REPLACE=<folder> holds the
 * PNGs, each named after the hash it replaces: 16 hex digits, then anything
 * ("0123456789abcdef_logo.png"). A PNG may be any size; it is drawn over
 * the same texture coordinates. RECOMP_TEX_HASH_DUMP=<folder> writes every
 * texture the title uploads, once per hash, as such a PNG
 * (<hash>_<w>x<h>_f<format>.png), to find a texture's hash.
 */
#ifndef TEX_REPLACE_H
#define TEX_REPLACE_H

#include <stddef.h>
#include <stdint.h>

/* Pack folders, read after RECOMP_TEX_REPLACE's (its PNGs right in it):
 * each pack with all its subfolders, in the order given; the first pack's
 * PNG wins on a hash two have, and any pack wins over the base folder. A
 * PNG in a pack goes by the namer when the title set one (its path inside
 * the pack, UTF-8 with '\' separators, e.g. "Level\Bank\wall.png" -> the
 * hash, 0 for none), else by the hash its name starts with, as in the base
 * folder. The namer is set before the first list that needs it.
 * tex_replace_set_packs may be called at any time from any thread: before
 * the first texture its list is the first one listed; after it, the back
 * end lists the folders again between two frames (tex_replace_reload) and
 * draws every texture again, so packs switch while the title runs. dirs are
 * UTF-8 paths; n = 0 for none. 0 when out of memory (nothing changes). */
typedef uint64_t (*TexReplaceNamer)(const char *path_in_pack, void *ctx);
void tex_replace_set_namer(TexReplaceNamer namer, void *ctx);
int  tex_replace_set_packs(const char *const *dirs, int n);

/* Single PNGs, each for one hash, above every pack: for a title that picks
 * a picture itself (one of many in a folder, whatever its name). paths are
 * UTF-8; n = 0 for none, at most 64 (the rest left out). Any time, any
 * thread, switched as a pack list is (the folders listed again between two
 * frames). A file that cannot be read is said once and its texture stays
 * with the packs' or the title's own. */
void tex_replace_set_files(const uint64_t *hashes, const char *const *paths, int n);

/* Layers: PNGs with alpha that are laid over a texture's own picture
 * instead of replacing it, for a title that changes only a part of one (a
 * sign's letter) and so ships nothing of the picture itself. Each is for
 * one hash; several for one hash go on in the order given. The picture
 * under them is a pack's or single file's when there is one for the hash,
 * else the title's own, enlarged to the first layer's size (every layer of
 * a hash has that size, or is left out). paths are UTF-8; n = 0 for none,
 * at most 64. Any time, any thread, switched as tex_replace_set_files'. */
void tex_replace_set_layers(const uint64_t *hashes, const char *const *paths, int n);

/* An editor: for the hashes given (at most 16) the title's fn changes the
 * texture's picture in place before it goes up (B8G8R8A8, w x h: the title's
 * own level 0, or a pack's picture, with any layers already on it), for a
 * fault in a picture that only a rule can describe (a light map's dark seam)
 * and that must not ship as a changed copy. fn runs on the back end's
 * thread; NULL or n = 0 for none. Any time, any thread, switched as
 * tex_replace_set_files'. */
typedef void (*TexReplaceEditor)(uint64_t hash, uint32_t *px, uint32_t w, uint32_t h, void *ctx);
void tex_replace_set_editor(const uint64_t *hashes, int n, TexReplaceEditor fn, void *ctx);

/* A source: files that are not on disk (inside an archive the title reads).
 * Every path this file opens (a pack's PNG, a single file, a layer) is
 * offered to read first, and every pack folder to list, as UTF-8 with the
 * platform's separators.
 *   read: 0 = not the source's, the file is read from disk; 1 = the
 *     source's: *data is the whole file from malloc (freed here) and *size
 *     its bytes, or *data NULL when it has no such file.
 *   list: 0 = not the source's, a folder on disk; 1 = the source's: each
 *     was called for every file below dir with its path inside dir ('/' or
 *     '\' between the parts).
 * list runs on the back end's thread, read on any (several at once: the
 * pictures decoded ahead). Set before the first list (the first texture),
 * NULL for none. */
typedef struct {
    int (*read)(const char *path, void **data, size_t *size, void *ctx);
    int (*list)(const char *dir, void (*each)(const char *rel, void *each_ctx),
                void *each_ctx, void *ctx);
    void *ctx;
} TexReplaceSource;
void tex_replace_set_source(const TexReplaceSource *src);

/* Textures the title will want soon (a level's, as it starts to load): the
 * packs' pictures for these hashes are decoded ahead on threads of their
 * own, first in the list first, so the first frames that draw them don't
 * wait for them one by one. Only a hint: a hash nothing replaces, or more
 * than is kept in memory, does no harm, and tex_replace_find gives the same
 * pictures with or without it. A new list takes the place of what is left of
 * the last one, and stays wanted when the packs change; n = 0 for none. Any
 * time, any thread (the hashes are copied). */
void tex_replace_prefetch(const uint64_t *hashes, int n);

/* For the back end: 1 when hash has layers or an editor. */
int tex_replace_layered(uint64_t hash);

/* For the back end: hash's finished picture (B8G8R8A8, *w x *h, kept until
 * the next list): base (bw x bh, the picture under the layers) enlarged
 * with the layers over it. With base NULL only a picture finished earlier
 * is returned. NULL when there is none (no layer could be read). */
const uint32_t *tex_replace_layers_over(uint64_t hash, const uint32_t *base, uint32_t bw,
                                        uint32_t bh, uint32_t *w, uint32_t *h);

/* 1 when there are replacements (RECOMP_TEX_REPLACE or packs) or
 * RECOMP_TEX_HASH_DUMP is set (read once). */
int tex_replace_active(void);

/* For the back end, between two frames on its own thread: when
 * tex_replace_set_packs gave a new list since the folders were listed, they
 * are listed again (a decoded picture whose file is the same stays) and this
 * returns 1: every texture whose tex_replace_id is another one now must go.
 * 0 otherwise (cheap: a flag). */
int tex_replace_reload(void);

/* The replacement for hash: its pixels (B8G8R8A8, w x h, decoded ahead or
 * on first use), or NULL when there is none or it could not be read. They
 * stay until the next call; on the back end's thread. */
const uint32_t *tex_replace_find(uint64_t hash, uint32_t *w, uint32_t *h);

/* For the back end, on its own thread: 1 once after each new list of
 * tex_replace_prefetch, so the pictures of the level before can leave the
 * GPU. */
int tex_replace_moved_on(void);

/* Which picture tex_replace_find would give for hash now: 0 = none, a number
 * that stays the same as long as the file does (over a new pack list too),
 * or TEX_REPLACE_ID_LAYERED for one with layers or an editor (never taken
 * for the same). So a new list changes only what it changes. */
#define TEX_REPLACE_ID_LAYERED UINT64_MAX
uint64_t tex_replace_id(uint64_t hash);

/* 1 when RECOMP_TEX_HASH_DUMP is set. */
int tex_replace_dumping(void);

/* 1 when hash was not dumped yet in this run (and is now counted as
 * dumped), so the caller decodes the texture once. */
int tex_replace_dump_new(uint64_t hash);

/* Write px (B8G8R8A8, w x h) as <hash>_<w>x<h>_f<fmt>.png. */
void tex_replace_dump(uint64_t hash, const uint32_t *px, uint32_t w,
                      uint32_t h, uint32_t fmt);

#endif
