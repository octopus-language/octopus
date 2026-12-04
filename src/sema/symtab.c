#include "sema/symtab.h"

#include <ctype.h>
#include <string.h>

#define OC_SCOPE_BUCKET_COUNT 32u
#define OC_SCOPE_MODULE_BUCKETS 128u

OcScope *oc_scope_new(OcArena *arena, OcScope *parent, OcScopeKind kind) {
    OC_ASSERT(arena != NULL);
    OcScope *s = (OcScope *)oc_arena_alloc_zero(arena, sizeof(OcScope));
    OC_ASSERT(s != NULL);
    s->kind = kind;
    s->arena = arena;
    s->parent = parent;
    s->depth = parent != NULL ? parent->depth + 1u : 0u;
    s->bucket_count = (kind == OC_SCOPE_MODULE || kind == OC_SCOPE_ROOT)
        ? OC_SCOPE_MODULE_BUCKETS
        : OC_SCOPE_BUCKET_COUNT;
    s->buckets = OC_ARENA_NEW_ARRAY(arena, OcSymbol *, s->bucket_count);
    OC_ASSERT(s->buckets != NULL);
    memset(s->buckets, 0, s->bucket_count * sizeof(OcSymbol *));
    return s;
}

static void scope_grow(OcScope *scope) {
    size_t new_cap = scope->bucket_count * 2u;
    OcSymbol **new_buckets = OC_ARENA_NEW_ARRAY(scope->arena, OcSymbol *, new_cap);
    OC_ASSERT(new_buckets != NULL);
    memset(new_buckets, 0, new_cap * sizeof(OcSymbol *));

    size_t mask = new_cap - 1u;
    for (OcSymbol *sym = scope->head; sym != NULL; sym = sym->next_in_scope) {
        size_t idx = (size_t)(oc_str_hash(sym->name) & (uint64_t)mask);
        sym->next_in_bucket = new_buckets[idx];
        new_buckets[idx] = sym;
    }
    scope->buckets = new_buckets;
    scope->bucket_count = new_cap;
}

OcSymbol *oc_scope_lookup_local(const OcScope *scope, OcStr name) {
    if (scope == NULL || name.len == 0) {
        return NULL;
    }
    size_t idx = (size_t)(oc_str_hash(name) & (uint64_t)(scope->bucket_count - 1u));
    for (OcSymbol *sym = scope->buckets[idx]; sym != NULL; sym = sym->next_in_bucket) {
        if (oc_str_eq(sym->name, name)) {
            return sym;
        }
    }
    return NULL;
}

OcSymbol *oc_scope_lookup(const OcScope *scope, OcStr name) {
    for (const OcScope *cur = scope; cur != NULL; cur = cur->parent) {
        OcSymbol *found = oc_scope_lookup_local(cur, name);
        if (found != NULL) {
            return found;
        }
    }
    return NULL;
}

bool oc_scope_insert(OcScope *scope, OcSymbol *sym) {
    OC_ASSERT(scope != NULL);
    OC_ASSERT(sym != NULL);

    if (oc_scope_lookup_local(scope, sym->name) != NULL) {
        return false;
    }

    if ((scope->count + 1u) * 10u >= scope->bucket_count * 7u) {
        scope_grow(scope);
    }

    size_t idx = (size_t)(oc_str_hash(sym->name) & (uint64_t)(scope->bucket_count - 1u));
    sym->scope_depth = scope->depth;
    sym->next_in_bucket = scope->buckets[idx];
    scope->buckets[idx] = sym;
    sym->next_in_scope = scope->head;
    scope->head = sym;
    scope->count++;
    return true;
}

/* Optimal string alignment (Damerau-Levenshtein) distance for typo suggestions. */
size_t oc_edit_distance(OcStr a, OcStr b) {
    if (a.len == 0) return b.len;
    if (b.len == 0) return a.len;
    if (a.len > 64u || b.len > 64u) {
        return a.len > b.len ? a.len - b.len : b.len - a.len;
    }

    size_t prev2[65];
    size_t prev1[65];
    size_t curr[65];

    for (size_t j = 0; j <= b.len; j++) {
        prev1[j] = j;
        prev2[j] = j;
    }

    for (size_t i = 1u; i <= a.len; i++) {
        curr[0] = i;
        unsigned char ca = (unsigned char)tolower((unsigned char)a.data[i - 1u]);
        for (size_t j = 1u; j <= b.len; j++) {
            unsigned char cb = (unsigned char)tolower((unsigned char)b.data[j - 1u]);
            size_t cost = (ca == cb) ? 0u : 1u;

            size_t del_cost = prev1[j] + 1u;
            size_t ins_cost = curr[j - 1u] + 1u;
            size_t sub_cost = prev1[j - 1u] + cost;
            size_t best = del_cost < ins_cost ? del_cost : ins_cost;
            if (sub_cost < best) best = sub_cost;

            if (i > 1u && j > 1u) {
                unsigned char ca_prev = (unsigned char)tolower((unsigned char)a.data[i - 2u]);
                unsigned char cb_prev = (unsigned char)tolower((unsigned char)b.data[j - 2u]);
                if (ca == cb_prev && ca_prev == cb) {
                    size_t trans_cost = prev2[j - 2u] + 1u;
                    if (trans_cost < best) best = trans_cost;
                }
            }
            curr[j] = best;
        }
        memcpy(prev2, prev1, (b.len + 1u) * sizeof(size_t));
        memcpy(prev1, curr, (b.len + 1u) * sizeof(size_t));
    }

    return prev1[b.len];
}

static size_t max_typo_distance(size_t query_len) {
    if (query_len <= 1u) return 0u;
    if (query_len <= 3u) return 1u;
    if (query_len <= 7u) return 2u;
    return 3u;
}

OcStr oc_find_closest_name(OcStr query, const OcStr *candidates, size_t count) {
    OcStr best = OC_STR_LIT("");
    size_t max_dist = max_typo_distance(query.len);
    if (max_dist == 0u || candidates == NULL || count == 0u) {
        return best;
    }

    size_t best_dist = max_dist + 1u;
    for (size_t i = 0; i < count; i++) {
        OcStr cand = candidates[i];
        if (cand.len == 0u || oc_str_eq(query, cand)) {
            continue;
        }
        size_t len_diff = query.len > cand.len ? query.len - cand.len : cand.len - query.len;
        if (len_diff > max_dist) {
            continue;
        }
        size_t d = oc_edit_distance(query, cand);
        if (d < best_dist) {
            best_dist = d;
            best = cand;
        }
    }
    return best;
}

OcStr oc_scope_find_closest(const OcScope *scope, OcStr query, bool require_type) {
    OcStr best = OC_STR_LIT("");
    size_t max_dist = max_typo_distance(query.len);
    if (max_dist == 0u || scope == NULL) {
        return best;
    }

    size_t best_dist = max_dist + 1u;
    for (const OcScope *cur = scope; cur != NULL; cur = cur->parent) {
        for (const OcSymbol *sym = cur->head; sym != NULL; sym = sym->next_in_scope) {
            bool is_type = (sym->kind == OC_SYM_TYPE);
            if (require_type && !is_type) continue;
            if (!require_type && is_type) continue;

            if (sym->name.len == 0u || oc_str_eq(query, sym->name)) {
                continue;
            }
            size_t len_diff = query.len > sym->name.len
                ? query.len - sym->name.len
                : sym->name.len - query.len;
            if (len_diff > max_dist) {
                continue;
            }
            size_t d = oc_edit_distance(query, sym->name);
            if (d < best_dist) {
                best_dist = d;
                best = sym->name;
            }
        }
    }
    return best;
}
