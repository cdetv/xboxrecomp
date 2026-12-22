/* The compiled-shader cache as two packed files, vso.pack and cso.pack, beside
 * the loose <key>.vso / <key>.cso it used to be made of (RECOMP_VSH_GPU_CACHE).
 * Thousands of small files cost seconds at a start: every one is opened, and
 * looked at by the virus scanner. New shaders are still written loose (one
 * small file, safe against a run that stops halfway); shader_pack_merge takes
 * the loose ones into the packs at a later start.
 * RECOMP_SHADER_PACK=0: packs neither read nor written. */
#ifndef XBOXRECOMP_SHADER_PACK_H
#define XBOXRECOMP_SHADER_PACK_H

#include <stddef.h>
#include <stdint.h>

enum { SHADER_PACK_VSO, SHADER_PACK_CSO, SHADER_PACK_KINDS };

/* The shader of that key, malloc'ed (*n its size), or NULL. */
void *shader_pack_get(int kind, uint64_t key, size_t *n);
/* How many the pack holds, and the i-th one's key (0 past the end). */
uint32_t shader_pack_count(int kind);
uint64_t shader_pack_key(int kind, uint32_t i);
/* The pack's data out of memory; later gets read the file. */
void shader_pack_drop_data(int kind);
/* The key's "last used" time set to now, in the file too: 1 when it holds it. */
int shader_pack_touch(int kind, uint64_t key);
/* Loose files into the packs once there are at least min_files of a kind,
 * then deleted. Returns how many went in. */
unsigned shader_pack_merge(unsigned min_files);
/* Entries last used before the FILETIME older_than out of the pack: how many. */
unsigned shader_pack_prune(int kind, uint64_t older_than);
/* The kind and key of a cache file's path (...\<16 hex digits>.vso|.cso): 1, or 0. */
int shader_pack_parse(const char *path, int *kind, uint64_t *key);

#endif
