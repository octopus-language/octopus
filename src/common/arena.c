#include "common/arena.h"

#include <stdalign.h>
#include <string.h>

/* Strictest fundamental alignment. MSVC's C headers don't provide C11's `max_align_t`,
 * so use a union of the widest scalar types instead. */
typedef union {
    long double ld;
    long long ll;
    double d;
    void *p;
    void (*fp)(void);
} OcMaxAlign;

struct OcArenaBlock {
    OcArenaBlock *next;
    size_t capacity;
    size_t used;
    OcMaxAlign data[];
};

static OcArenaBlock *arena_block_create(size_t capacity) {
    if (capacity > SIZE_MAX - sizeof(OcArenaBlock)) {
        return NULL;
    }
    OcArenaBlock *block = (OcArenaBlock *)malloc(sizeof(OcArenaBlock) + capacity);
    if (block == NULL) {
        return NULL;
    }
    block->next = NULL;
    block->capacity = capacity;
    block->used = 0;
    return block;
}

void oc_arena_init(OcArena *arena, size_t block_size) {
    OC_ASSERT(arena != NULL);
    arena->head = NULL;
    arena->current = NULL;
    arena->default_block_size = block_size > 0 ? block_size : OC_ARENA_DEFAULT_BLOCK_SIZE;
    arena->total_allocated = 0;
    arena->total_reserved = 0;
}

void oc_arena_destroy(OcArena *arena) {
    if (arena == NULL) {
        return;
    }
    OcArenaBlock *block = arena->head;
    while (block != NULL) {
        OcArenaBlock *next = block->next;
        free(block);
        block = next;
    }
    arena->head = NULL;
    arena->current = NULL;
    arena->total_allocated = 0;
    arena->total_reserved = 0;
}

void oc_arena_reset(OcArena *arena) {
    OC_ASSERT(arena != NULL);
    OcArenaBlock *block = arena->head;
    while (block != NULL) {
        block->used = 0;
        block = block->next;
    }
    arena->current = arena->head;
    arena->total_allocated = 0;
}

void *oc_arena_alloc_aligned(OcArena *arena, size_t size, size_t align) {
    OC_ASSERT(arena != NULL);
    if (align == 0) {
        align = _Alignof(OcMaxAlign);
    }
    OC_ASSERT(oc_is_power_of_two(align));

    if (size == 0) {
        size = 1;
    }

    /* Try current block and any pre-existing next blocks (after a reset) */
    while (arena->current != NULL) {
        OcArenaBlock *blk = arena->current;
        unsigned char *base = (unsigned char *)blk->data;
        uintptr_t base_addr = (uintptr_t)base;
        size_t current_offset = blk->used;

        /* Align relative to actual address so alignments > OcMaxAlign work too */
        size_t misalign = (size_t)((base_addr + current_offset) & (align - 1u));
        size_t padding = (misalign == 0) ? 0 : (align - misalign);

        if (padding <= blk->capacity - current_offset &&
            size <= blk->capacity - current_offset - padding) {
            size_t start = current_offset + padding;
            blk->used = start + size;
            arena->total_allocated += size;
            return base + start;
        }

        if (blk->next != NULL) {
            arena->current = blk->next;
        } else {
            break;
        }
    }

    /* Need a new block  Include alignment slack if align > OcMaxAlign */
    size_t extra_align = align > _Alignof(OcMaxAlign) ? align : 0;
    if (size > SIZE_MAX - extra_align) {
        return NULL;
    }
    size_t needed = size + extra_align;
    size_t cap = oc_max_size(arena->default_block_size, needed);

    OcArenaBlock *new_block = arena_block_create(cap);
    if (new_block == NULL) {
        return NULL;
    }

    if (arena->head == NULL) {
        arena->head = new_block;
    } else {
        OC_ASSERT(arena->current != NULL);
        arena->current->next = new_block;
    }
    arena->current = new_block;
    arena->total_reserved += cap;

    unsigned char *base = (unsigned char *)new_block->data;
    uintptr_t base_addr = (uintptr_t)base;
    size_t misalign = (size_t)(base_addr & (align - 1u));
    size_t padding = (misalign == 0) ? 0 : (align - misalign);

    new_block->used = padding + size;
    arena->total_allocated += size;
    return base + padding;
}

void *oc_arena_alloc(OcArena *arena, size_t size) {
    return oc_arena_alloc_aligned(arena, size, _Alignof(OcMaxAlign));
}

void *oc_arena_alloc_zero(OcArena *arena, size_t size) {
    void *ptr = oc_arena_alloc(arena, size);
    if (ptr != NULL && size > 0) {
        memset(ptr, 0, size);
    }
    return ptr;
}

void *oc_arena_alloc_array(OcArena *arena, size_t count, size_t elem_size, size_t align) {
    if (count == 0 || elem_size == 0) {
        return oc_arena_alloc_aligned(arena, 1, align);
    }
    if (count > SIZE_MAX / elem_size) {
        return NULL;
    }
    return oc_arena_alloc_aligned(arena, count * elem_size, align);
}

char *oc_arena_strdup_n(OcArena *arena, const char *data, size_t len) {
    if (len > SIZE_MAX - 1) {
        return NULL;
    }
    char *copy = (char *)oc_arena_alloc_aligned(arena, len + 1, 1);
    if (copy == NULL) {
        return NULL;
    }
    if (len > 0 && data != NULL) {
        memcpy(copy, data, len);
    }
    copy[len] = '\0';
    return copy;
}
