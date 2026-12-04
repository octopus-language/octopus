#include "common/map.h"

#include <string.h>

#define OC_PTRMAP_MIN_CAP 16u

static uint64_t ptr_hash(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33u;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33u;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33u;
    return x;
}

static size_t next_pow2(size_t n) {
    size_t cap = OC_PTRMAP_MIN_CAP;
    while (cap < n && cap <= (SIZE_MAX / 2u)) {
        cap *= 2u;
    }
    return cap;
}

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
    size_t new_cap = old_cap == 0 ? OC_PTRMAP_MIN_CAP : old_cap * 2u;
    ptrmap_alloc_slots(map, arena, new_cap);

    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].key == NULL) continue;
        size_t idx = (size_t)(ptr_hash(old_slots[i].key) & (uint64_t)mask);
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
    size_t idx = (size_t)(ptr_hash(key) & (uint64_t)mask);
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
    size_t idx = (size_t)(ptr_hash(key) & (uint64_t)mask);
    for (;;) {
        const void *slot_key = map->slots[idx].key;
        if (slot_key == NULL) return NULL;
        if (slot_key == key) return map->slots[idx].val;
        idx = (idx + 1u) & mask;
    }
}
