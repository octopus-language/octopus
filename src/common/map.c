#include "common/map.h"

#include <stdlib.h>
#include <string.h>

#define OC_MAP_MIN_CAP 16u

/* --- Hash Helpers --- */

uint64_t oc_hash_u64(uint64_t x) {
    x ^= x >> 33u;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33u;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33u;
    return x;
}

uint64_t oc_hash_ptr(const void *p) {
    return oc_hash_u64((uint64_t)(uintptr_t)p);
}

uint64_t oc_hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

uint64_t oc_hash_combine(uint64_t h, uint64_t v) {
    return h ^ (v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6u) + (h >> 2u));
}

static size_t next_pow2(size_t n) {
    size_t cap = OC_MAP_MIN_CAP;
    while (cap < n && cap <= (SIZE_MAX / 2u)) {
        cap *= 2u;
    }
    return cap;
}

/* --- OcPtrMap --- */

static void ptrmap_alloc_slots(OcPtrMap *map, OcArena *arena, size_t cap) {
    map->slots = OC_ARENA_NEW_ARRAY(arena, OcPtrMapSlot, cap);
    OC_ASSERT(map->slots != NULL);
    memset(map->slots, 0, cap * sizeof(OcPtrMapSlot));
    map->cap = cap;
    map->count = 0;
}

static void ptrmap_grow(OcPtrMap *map, OcArena *arena) {
    OcPtrMapSlot *old_slots = map->slots;
    size_t old_cap = map->cap;
    size_t new_cap = old_cap == 0 ? OC_MAP_MIN_CAP : old_cap * 2u;
    ptrmap_alloc_slots(map, arena, new_cap);

    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].key == NULL) continue;
        size_t idx = (size_t)(oc_hash_ptr(old_slots[i].key) & (uint64_t)mask);
        while (map->slots[idx].key != NULL) {
            idx = (idx + 1u) & mask;
        }
        map->slots[idx] = old_slots[i];
        map->count++;
    }
}

void oc_ptrmap_init(OcPtrMap *map, OcArena *arena, size_t initial_cap) {
    OC_ASSERT(map != NULL && arena != NULL);
    size_t cap = next_pow2(initial_cap > 0 ? initial_cap : 64u);
    ptrmap_alloc_slots(map, arena, cap);
}

void oc_ptrmap_put(OcPtrMap *map, OcArena *arena, const void *key, const void *val) {
    if (map == NULL || key == NULL) return;
    if (map->slots == NULL || (map->count + 1u) * 10u >= map->cap * 7u) {
        ptrmap_grow(map, arena);
    }
    size_t mask = map->cap - 1u;
    size_t idx = (size_t)(oc_hash_ptr(key) & (uint64_t)mask);
    for (;;) {
        if (map->slots[idx].key == NULL) {
            map->slots[idx].key = key;
            map->slots[idx].val = val;
            map->count++;
            return;
        }
        if (map->slots[idx].key == key) {
            map->slots[idx].val = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

const void *oc_ptrmap_get(const OcPtrMap *map, const void *key) {
    if (map == NULL || map->slots == NULL || key == NULL) return NULL;
    size_t mask = map->cap - 1u;
    size_t idx = (size_t)(oc_hash_ptr(key) & (uint64_t)mask);
    for (;;) {
        const void *slot_key = map->slots[idx].key;
        if (slot_key == NULL) return NULL;
        if (slot_key == key) return map->slots[idx].val;
        idx = (idx + 1u) & mask;
    }
}

/* --- OcStrMap --- */

static void strmap_alloc_slots(OcStrMap *map, OcArena *arena, size_t cap) {
    map->slots = OC_ARENA_NEW_ARRAY(arena, OcStrMapSlot, cap);
    OC_ASSERT(map->slots != NULL);
    memset(map->slots, 0, cap * sizeof(OcStrMapSlot));
    map->cap = cap;
    map->count = 0;
}

static void strmap_grow(OcStrMap *map, OcArena *arena) {
    OcStrMapSlot *old_slots = map->slots;
    size_t old_cap = map->cap;
    size_t new_cap = old_cap == 0 ? OC_MAP_MIN_CAP : old_cap * 2u;
    strmap_alloc_slots(map, arena, new_cap);

    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < old_cap; i++) {
        if (!old_slots[i].occupied) continue;
        size_t idx = (size_t)(old_slots[i].hash & (uint64_t)mask);
        while (map->slots[idx].occupied) {
            idx = (idx + 1u) & mask;
        }
        map->slots[idx] = old_slots[i];
        map->count++;
    }
}

void oc_strmap_init(OcStrMap *map, OcArena *arena, size_t initial_cap) {
    OC_ASSERT(map != NULL && arena != NULL);
    size_t cap = next_pow2(initial_cap > 0 ? initial_cap : 64u);
    strmap_alloc_slots(map, arena, cap);
}

void oc_strmap_put(OcStrMap *map, OcArena *arena, OcStr key, const void *val) {
    if (map == NULL) return;
    if (map->slots == NULL || (map->count + 1u) * 10u >= map->cap * 7u) {
        strmap_grow(map, arena);
    }
    uint64_t h = oc_str_hash(key);
    size_t mask = map->cap - 1u;
    size_t idx = (size_t)(h & (uint64_t)mask);
    for (;;) {
        if (!map->slots[idx].occupied) {
            map->slots[idx].key = key;
            map->slots[idx].hash = h;
            map->slots[idx].val = val;
            map->slots[idx].occupied = true;
            map->count++;
            return;
        }
        if (map->slots[idx].hash == h && oc_str_eq(map->slots[idx].key, key)) {
            map->slots[idx].val = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

const void *oc_strmap_get(const OcStrMap *map, OcStr key) {
    if (map == NULL || map->slots == NULL) return NULL;
    uint64_t h = oc_str_hash(key);
    size_t mask = map->cap - 1u;
    size_t idx = (size_t)(h & (uint64_t)mask);
    for (;;) {
        if (!map->slots[idx].occupied) return NULL;
        if (map->slots[idx].hash == h && oc_str_eq(map->slots[idx].key, key)) {
            return map->slots[idx].val;
        }
        idx = (idx + 1u) & mask;
    }
}

/* --- OcHashIndex --- */

void oc_hash_index_init(OcHashIndex *hi) {
    OC_ASSERT(hi != NULL);
    hi->slots = NULL;
    hi->cap = 0;
    hi->count = 0;
}

void oc_hash_index_free(OcHashIndex *hi) {
    if (hi == NULL) return;
    free(hi->slots);
    hi->slots = NULL;
    hi->cap = 0;
    hi->count = 0;
}

void oc_hash_index_clear(OcHashIndex *hi) {
    if (hi == NULL) return;
    if (hi->slots != NULL && hi->cap > 0) {
        memset(hi->slots, 0, hi->cap * sizeof(OcHashIndexSlot));
    }
    hi->count = 0;
}

static void hash_index_grow(OcHashIndex *hi) {
    OcHashIndexSlot *old_slots = hi->slots;
    size_t old_cap = hi->cap;
    size_t new_cap = old_cap == 0 ? OC_MAP_MIN_CAP : old_cap * 2u;
    OcHashIndexSlot *new_slots = (OcHashIndexSlot *)calloc(new_cap, sizeof(OcHashIndexSlot));
    OC_ASSERT(new_slots != NULL);

    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].index_plus_1 == 0u) continue;
        size_t pos = (size_t)(old_slots[i].hash & (uint64_t)mask);
        while (new_slots[pos].index_plus_1 != 0u) {
            pos = (pos + 1u) & mask;
        }
        new_slots[pos] = old_slots[i];
    }
    free(old_slots);
    hi->slots = new_slots;
    hi->cap = new_cap;
}

void oc_hash_index_insert(OcHashIndex *hi, uint64_t hash, size_t index) {
    OC_ASSERT(hi != NULL);
    if (hi->slots == NULL || (hi->count + 1u) * 10u >= hi->cap * 7u) {
        hash_index_grow(hi);
    }
    size_t mask = hi->cap - 1u;
    size_t pos = (size_t)(hash & (uint64_t)mask);
    while (hi->slots[pos].index_plus_1 != 0u) {
        pos = (pos + 1u) & mask;
    }
    hi->slots[pos].hash = hash;
    hi->slots[pos].index_plus_1 = index + 1u;
    hi->count++;
}
