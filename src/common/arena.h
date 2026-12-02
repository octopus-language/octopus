#ifndef OC_COMMON_ARENA_H
#define OC_COMMON_ARENA_H

#include "common/common.h"

#define OC_ARENA_DEFAULT_BLOCK_SIZE ((size_t)(64u * 1024u))

typedef struct OcArenaBlock OcArenaBlock;

typedef struct {
    OcArenaBlock *head;
    OcArenaBlock *current;
    size_t default_block_size;
    size_t total_allocated;
    size_t total_reserved;
} OcArena;

void oc_arena_init(OcArena *arena, size_t block_size);
void oc_arena_destroy(OcArena *arena);
void oc_arena_reset(OcArena *arena);

void *oc_arena_alloc_aligned(OcArena *arena, size_t size, size_t align);
void *oc_arena_alloc(OcArena *arena, size_t size);
void *oc_arena_alloc_zero(OcArena *arena, size_t size);
void *oc_arena_alloc_array(OcArena *arena, size_t count, size_t elem_size, size_t align);
char *oc_arena_strdup_n(OcArena *arena, const char *data, size_t len);

#define OC_ARENA_NEW(arena, T) \
    ((T *)oc_arena_alloc_aligned((arena), sizeof(T), _Alignof(T)))

#define OC_ARENA_NEW_ARRAY(arena, T, count) \
    ((T *)oc_arena_alloc_array((arena), (count), sizeof(T), _Alignof(T)))

#endif /* OC_COMMON_ARENA_H */
