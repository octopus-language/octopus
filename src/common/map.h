#ifndef OC_COMMON_MAP_H
#define OC_COMMON_MAP_H

#include "common/arena.h"
#include "common/common.h"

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

#endif /* OC_COMMON_MAP_H */
