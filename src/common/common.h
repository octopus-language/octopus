#ifndef OC_COMMON_H
#define OC_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef OC_VERSION_STRING
#define OC_VERSION_STRING "0.1.0"
#endif

#define OC_ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))
#define OC_UNUSED(x) ((void)(x))

static inline size_t oc_min_size(size_t a, size_t b) {
    return a < b ? a : b;
}

static inline size_t oc_max_size(size_t a, size_t b) {
    return a > b ? a : b;
}

static inline bool oc_is_power_of_two(size_t x) {
    return x != 0 && (x & (x - 1)) == 0;
}

static inline bool oc_align_up(size_t value, size_t align, size_t *out) {
    if (!oc_is_power_of_two(align)) {
        return false;
    }
    size_t mask = align - 1;
    if (value > SIZE_MAX - mask) {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

_Noreturn static inline void oc_panic_assert(const char *expr, const char *file, int line) {
    fprintf(stderr, "octopus internal error: assertion failed (%s) at %s:%d\n",
            expr, file, line);
    abort();
}

_Noreturn static inline void oc_panic_unreachable(const char *file, int line) {
    fprintf(stderr, "octopus internal error: unreachable code reached at %s:%d\n",
            file, line);
    abort();
}

#define OC_ASSERT(cond) ((cond) ? (void)0 : oc_panic_assert(#cond, __FILE__, __LINE__))
#define OC_UNREACHABLE() oc_panic_unreachable(__FILE__, __LINE__)

#endif /* OC_COMMON_H */
