#ifndef OC_COMMON_MAP_H
#define OC_COMMON_MAP_H

#include "common/arena.h"
#include "common/common.h"
#include "common/str.h"

/* --- Hash Helpers --- */

uint64_t oc_hash_u64(uint64_t x);
uint64_t oc_hash_ptr(const void *p);
uint64_t oc_hash_bytes(const void *data, size_t len);
uint64_t oc_hash_combine(uint64_t h, uint64_t v);

/* --- Arena-Backed Pointer Map --- */

typedef struct {
    const void *key;
    const void *val;
} OcPtrMapSlot;

/* Arena-backed open-addressing hash map keyed by non-NULL pointers. */
typedef struct {
    OcPtrMapSlot *slots;
    size_t cap;
    size_t count;
} OcPtrMap;

void oc_ptrmap_init(OcPtrMap *map, OcArena *arena, size_t initial_cap);
void oc_ptrmap_put(OcPtrMap *map, OcArena *arena, const void *key, const void *val);
const void *oc_ptrmap_get(const OcPtrMap *map, const void *key);

/* --- Arena-Backed String Map --- */

typedef struct {
    OcStr key;
    uint64_t hash;
    const void *val;
    bool occupied;
} OcStrMapSlot;

/* Arena-backed open-addressing hash map keyed by OcStr. */
typedef struct {
    OcStrMapSlot *slots;
    size_t cap;
    size_t count;
} OcStrMap;

void oc_strmap_init(OcStrMap *map, OcArena *arena, size_t initial_cap);
void oc_strmap_put(OcStrMap *map, OcArena *arena, OcStr key, const void *val);
const void *oc_strmap_get(const OcStrMap *map, OcStr key);

/* --- Generic Malloc-Backed Hash Index (maps hash -> dense array index) --- */

typedef struct {
    uint64_t hash;
    size_t index_plus_1; /* 0 = empty, else dense array index + 1 */
} OcHashIndexSlot;

typedef struct {
    OcHashIndexSlot *slots;
    size_t cap;   /* Always 0 or a power of two */
    size_t count;
} OcHashIndex;

void oc_hash_index_init(OcHashIndex *hi);
void oc_hash_index_free(OcHashIndex *hi);
void oc_hash_index_clear(OcHashIndex *hi);
void oc_hash_index_insert(OcHashIndex *hi, uint64_t hash, size_t index);

#endif /* OC_COMMON_MAP_H */
