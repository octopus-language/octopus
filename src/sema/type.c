#include "sema/type.h"
#include "common/map.h"

#include <inttypes.h>
#include <limits.h>
#include <string.h>

#define OC_TYPE_INIT_CAP 256u
#define OC_TARGET_PTR_SIZE 8u
#define OC_TARGET_PTR_ALIGN 8u

static uint64_t hash_u64(uint64_t x) { return oc_hash_u64(x); }
static uint64_t hash_ptr(const void *p) { return oc_hash_ptr(p); }
static uint64_t hash_combine(uint64_t h, uint64_t v) { return oc_hash_combine(h, v); }

static OcType *alloc_prim(OcArena *arena, OcSemaTypeKind kind) {
    OcType *t = (OcType *)oc_arena_alloc_zero(arena, sizeof(OcType));
    OC_ASSERT(t != NULL);
    t->kind = kind;
    return t;
}

static void type_table_alloc_slots(OcTypeTable *tt, size_t cap) {
    tt->slots = OC_ARENA_NEW_ARRAY(tt->arena, OcTypeSlot, cap);
    OC_ASSERT(tt->slots != NULL);
    memset(tt->slots, 0, cap * sizeof(OcTypeSlot));
    tt->slot_cap = cap;
    tt->slot_count = 0;
}

static void type_table_grow(OcTypeTable *tt) {
    OcTypeSlot *old_slots = tt->slots;
    size_t old_cap = tt->slot_cap;
    size_t new_cap = old_cap == 0 ? OC_TYPE_INIT_CAP : old_cap * 2u;
    type_table_alloc_slots(tt, new_cap);

    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].type == NULL) continue;
        size_t idx = (size_t)(old_slots[i].hash & (uint64_t)mask);
        while (tt->slots[idx].type != NULL) {
            idx = (idx + 1u) & mask;
        }
        tt->slots[idx] = old_slots[i];
        tt->slot_count++;
    }
}

void oc_type_table_init(OcTypeTable *tt, OcArena *arena) {
    OC_ASSERT(tt != NULL);
    OC_ASSERT(arena != NULL);

    memset(tt, 0, sizeof(*tt));
    tt->arena = arena;

    tt->ty_error         = alloc_prim(arena, OC_TY_ERROR);
    tt->ty_void          = alloc_prim(arena, OC_TY_VOID);
    tt->ty_noreturn      = alloc_prim(arena, OC_TY_NORETURN);
    tt->ty_bool          = alloc_prim(arena, OC_TY_BOOL);
    tt->ty_str           = alloc_prim(arena, OC_TY_STR);
    tt->ty_i8            = alloc_prim(arena, OC_TY_I8);
    tt->ty_i16           = alloc_prim(arena, OC_TY_I16);
    tt->ty_i32           = alloc_prim(arena, OC_TY_I32);
    tt->ty_i64           = alloc_prim(arena, OC_TY_I64);
    tt->ty_isize         = alloc_prim(arena, OC_TY_ISIZE);
    tt->ty_u8            = alloc_prim(arena, OC_TY_U8);
    tt->ty_u16           = alloc_prim(arena, OC_TY_U16);
    tt->ty_u32           = alloc_prim(arena, OC_TY_U32);
    tt->ty_u64           = alloc_prim(arena, OC_TY_U64);
    tt->ty_usize         = alloc_prim(arena, OC_TY_USIZE);
    tt->ty_f32           = alloc_prim(arena, OC_TY_F32);
    tt->ty_f64           = alloc_prim(arena, OC_TY_F64);
    tt->ty_untyped_int   = alloc_prim(arena, OC_TY_UNTYPED_INT);
    tt->ty_untyped_float = alloc_prim(arena, OC_TY_UNTYPED_FLOAT);
    tt->ty_null          = alloc_prim(arena, OC_TY_NULL);
    tt->ty_any_error     = alloc_prim(arena, OC_TY_ANY_ERROR);

    type_table_alloc_slots(tt, OC_TYPE_INIT_CAP);
}

static OcType *intern_lookup_or_insert(OcTypeTable *tt, uint64_t hash, const OcType *probe) {
    if (tt->slots == NULL || (tt->slot_count + 1u) * 10u >= tt->slot_cap * 7u) {
        type_table_grow(tt);
    }
    size_t mask = tt->slot_cap - 1u;
    size_t idx = (size_t)(hash & (uint64_t)mask);
    for (;;) {
        OcTypeSlot *sl = &tt->slots[idx];
        if (sl->type == NULL) {
            OcType *created = OC_ARENA_NEW(tt->arena, OcType);
            OC_ASSERT(created != NULL);
            *created = *probe;

            if (probe->kind == OC_TY_FN && probe->as.fn_type.param_count > 0) {
                OcType **params_copy = OC_ARENA_NEW_ARRAY(tt->arena, OcType *, probe->as.fn_type.param_count);
                OC_ASSERT(params_copy != NULL);
                memcpy(params_copy, probe->as.fn_type.params,
                       probe->as.fn_type.param_count * sizeof(OcType *));
                created->as.fn_type.params = params_copy;
            }

            sl->type = created;
            sl->hash = hash;
            tt->slot_count++;
            return created;
        }
        if (sl->hash == hash && oc_type_eq(sl->type, probe)) {
            return sl->type;
        }
        idx = (idx + 1u) & mask;
    }
}

OcType *oc_type_ptr(OcTypeTable *tt, OcType *elem, bool is_mut) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_PTR;
    probe.as.ptr.elem = elem;
    probe.as.ptr.is_mut = is_mut;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_PTR), hash_ptr(elem));
    h = hash_combine(h, is_mut ? 1u : 0u);
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_many_ptr(OcTypeTable *tt, OcType *elem, bool is_mut) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_MANY_PTR;
    probe.as.ptr.elem = elem;
    probe.as.ptr.is_mut = is_mut;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_MANY_PTR), hash_ptr(elem));
    h = hash_combine(h, is_mut ? 1u : 0u);
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_slice(OcTypeTable *tt, OcType *elem, bool is_mut) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_SLICE;
    probe.as.ptr.elem = elem;
    probe.as.ptr.is_mut = is_mut;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_SLICE), hash_ptr(elem));
    h = hash_combine(h, is_mut ? 1u : 0u);
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_array(OcTypeTable *tt, OcType *elem, uint64_t len) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_ARRAY;
    probe.as.array.elem = elem;
    probe.as.array.len = len;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_ARRAY), hash_ptr(elem));
    h = hash_combine(h, hash_u64(len));
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_optional(OcTypeTable *tt, OcType *inner) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_OPTIONAL;
    probe.as.optional.inner = inner;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_OPTIONAL), hash_ptr(inner));
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_error_union(OcTypeTable *tt, OcType *ok_type, OcType *err_type) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_ERROR_UNION;
    probe.as.error_union.ok_type = ok_type;
    probe.as.error_union.err_type = err_type;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_ERROR_UNION), hash_ptr(ok_type));
    h = hash_combine(h, hash_ptr(err_type));
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_fn(OcTypeTable *tt, OcType *const *params, size_t param_count, OcType *ret_type) {
    return oc_type_fn_ex(tt, params, param_count, ret_type, false, false);
}

OcType *oc_type_fn_ex(OcTypeTable *tt, OcType *const *params, size_t param_count, OcType *ret_type,
                      bool is_c_abi, bool is_variadic) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_FN;
    probe.as.fn_type.params = (OcType **)params;
    probe.as.fn_type.param_count = param_count;
    probe.as.fn_type.ret_type = ret_type != NULL ? ret_type : tt->ty_void;
    probe.as.fn_type.is_c_abi = is_c_abi;
    probe.as.fn_type.is_variadic = is_variadic;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_FN), hash_ptr(probe.as.fn_type.ret_type));
    h = hash_combine(h, (uint64_t)param_count);
    h = hash_combine(h, (is_c_abi ? 2u : 0u) | (is_variadic ? 1u : 0u));
    for (size_t i = 0; i < param_count; i++) {
        h = hash_combine(h, hash_ptr(params[i]));
    }
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_range(OcTypeTable *tt, OcType *elem, bool inclusive) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_RANGE;
    probe.as.range.elem = elem;
    probe.as.range.inclusive = inclusive;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_RANGE), hash_ptr(elem));
    h = hash_combine(h, inclusive ? 1u : 0u);
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_dyn_ptr(OcTypeTable *tt, OcType *iface, bool is_mut) {
    OcType probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = OC_TY_DYN_PTR;
    probe.as.ptr.elem = iface;
    probe.as.ptr.is_mut = is_mut;
    uint64_t h = hash_combine(hash_u64((uint64_t)OC_TY_DYN_PTR), hash_ptr(iface));
    h = hash_combine(h, is_mut ? 1u : 0u);
    return intern_lookup_or_insert(tt, h, &probe);
}

OcType *oc_type_new_interface(OcTypeTable *tt, OcInterfaceInfo *info) {
    OcType *t = alloc_prim(tt->arena, OC_TY_INTERFACE);
    t->as.iface_info = info;
    return t;
}

OcType *oc_type_new_struct(OcTypeTable *tt, OcStructInfo *info) {
    OcType *t = alloc_prim(tt->arena, OC_TY_STRUCT);
    t->as.struct_info = info;
    return t;
}

OcType *oc_type_new_enum(OcTypeTable *tt, OcEnumInfo *info) {
    OcType *t = alloc_prim(tt->arena, OC_TY_ENUM);
    t->as.enum_info = info;
    return t;
}

OcType *oc_type_new_error_set(OcTypeTable *tt, OcErrorSetInfo *info) {
    OcType *t = alloc_prim(tt->arena, OC_TY_ERROR_SET);
    t->as.error_set_info = info;
    return t;
}

OcType *oc_type_new_module(OcTypeTable *tt, OcStr name) {
    OcType *t = alloc_prim(tt->arena, OC_TY_MODULE);
    t->as.module_name = name;
    return t;
}

bool oc_type_eq(const OcType *a, const OcType *b) {
    if (a == b) {
        return true;
    }
    if (a == NULL || b == NULL || a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_SLICE:
        case OC_TY_DYN_PTR:
            return a->as.ptr.is_mut == b->as.ptr.is_mut &&
                   oc_type_eq(a->as.ptr.elem, b->as.ptr.elem);
        case OC_TY_ARRAY:
            return a->as.array.len == b->as.array.len &&
                   oc_type_eq(a->as.array.elem, b->as.array.elem);
        case OC_TY_OPTIONAL:
            return oc_type_eq(a->as.optional.inner, b->as.optional.inner);
        case OC_TY_ERROR_UNION:
            return oc_type_eq(a->as.error_union.ok_type, b->as.error_union.ok_type) &&
                   oc_type_eq(a->as.error_union.err_type, b->as.error_union.err_type);
        case OC_TY_FN:
            if (a->as.fn_type.is_c_abi != b->as.fn_type.is_c_abi ||
                a->as.fn_type.is_variadic != b->as.fn_type.is_variadic) {
                return false;
            }
            if (a->as.fn_type.param_count != b->as.fn_type.param_count) {
                return false;
            }
            if (!oc_type_eq(a->as.fn_type.ret_type, b->as.fn_type.ret_type)) {
                return false;
            }
            for (size_t i = 0; i < a->as.fn_type.param_count; i++) {
                if (!oc_type_eq(a->as.fn_type.params[i], b->as.fn_type.params[i])) {
                    return false;
                }
            }
            return true;
        case OC_TY_RANGE:
            return a->as.range.inclusive == b->as.range.inclusive &&
                   oc_type_eq(a->as.range.elem, b->as.range.elem);
        case OC_TY_STRUCT:
            return a->as.struct_info == b->as.struct_info;
        case OC_TY_ENUM:
            return a->as.enum_info == b->as.enum_info;
        case OC_TY_ERROR_SET:
            return a->as.error_set_info == b->as.error_set_info;
        case OC_TY_INTERFACE:
            return a->as.iface_info == b->as.iface_info;
        case OC_TY_MODULE:
            return oc_str_eq(a->as.module_name, b->as.module_name);
        default:
            return true;
    }
}

bool oc_type_is_error(const OcType *t) {
    return t == NULL || t->kind == OC_TY_ERROR;
}

bool oc_type_is_signed_int(const OcType *t) {
    if (t == NULL) return false;
    switch (t->kind) {
        case OC_TY_I8:
        case OC_TY_I16:
        case OC_TY_I32:
        case OC_TY_I64:
        case OC_TY_ISIZE:
            return true;
        default:
            return false;
    }
}

bool oc_type_is_unsigned_int(const OcType *t) {
    if (t == NULL) return false;
    switch (t->kind) {
        case OC_TY_U8:
        case OC_TY_U16:
        case OC_TY_U32:
        case OC_TY_U64:
        case OC_TY_USIZE:
            return true;
        default:
            return false;
    }
}

bool oc_type_is_concrete_int(const OcType *t) {
    return oc_type_is_signed_int(t) || oc_type_is_unsigned_int(t);
}

bool oc_type_is_int(const OcType *t) {
    return oc_type_is_concrete_int(t) || (t != NULL && t->kind == OC_TY_UNTYPED_INT);
}

bool oc_type_is_float(const OcType *t) {
    if (t == NULL) return false;
    return t->kind == OC_TY_F32 || t->kind == OC_TY_F64 || t->kind == OC_TY_UNTYPED_FLOAT;
}

bool oc_type_is_numeric(const OcType *t) {
    return oc_type_is_int(t) || oc_type_is_float(t);
}

bool oc_type_is_pointer_like(const OcType *t) {
    if (t == NULL) return false;
    return t->kind == OC_TY_PTR || t->kind == OC_TY_MANY_PTR;
}

void oc_int_type_bounds(const OcType *t, int64_t *out_min_signed, uint64_t *out_max_unsigned,
                        bool *out_is_signed) {
    int64_t min_s = 0;
    uint64_t max_u = 0;
    bool is_signed = false;
    if (t != NULL) {
        switch (t->kind) {
            case OC_TY_I8:    is_signed = true;  min_s = INT8_MIN;  max_u = (uint64_t)INT8_MAX; break;
            case OC_TY_I16:   is_signed = true;  min_s = INT16_MIN; max_u = (uint64_t)INT16_MAX; break;
            case OC_TY_I32:   is_signed = true;  min_s = INT32_MIN; max_u = (uint64_t)INT32_MAX; break;
            case OC_TY_I64:
            case OC_TY_ISIZE: is_signed = true;  min_s = INT64_MIN; max_u = (uint64_t)INT64_MAX; break;
            case OC_TY_U8:    is_signed = false; min_s = 0;         max_u = UINT8_MAX; break;
            case OC_TY_U16:   is_signed = false; min_s = 0;         max_u = UINT16_MAX; break;
            case OC_TY_U32:   is_signed = false; min_s = 0;         max_u = UINT32_MAX; break;
            case OC_TY_U64:
            case OC_TY_USIZE: is_signed = false; min_s = 0;         max_u = UINT64_MAX; break;
            default: break;
        }
    }
    if (out_min_signed != NULL) *out_min_signed = min_s;
    if (out_max_unsigned != NULL) *out_max_unsigned = max_u;
    if (out_is_signed != NULL) *out_is_signed = is_signed;
}

/* Bounds of `t`, treating untyped / unknown integers as `i64`. */
static void int_eval_bounds(const OcType *t, int64_t *min_s, uint64_t *max_u, bool *is_signed,
                            uint32_t *bits) {
    if (t == NULL || !oc_type_is_concrete_int(t)) {
        *min_s = INT64_MIN;
        *max_u = (uint64_t)INT64_MAX;
        *is_signed = true;
    } else {
        oc_int_type_bounds(t, min_s, max_u, is_signed);
    }
    uint64_t span = *is_signed ? (*max_u << 1u) | 1u : *max_u; /* 2^bits - 1 */
    uint32_t n = 0;
    while (n < 64u && (span >> n) != 0u) n++;
    *bits = n;
}

uint64_t oc_int_canonical(const OcType *t, uint64_t raw) {
    int64_t min_s = 0;
    uint64_t max_u = 0;
    bool is_signed = false;
    uint32_t bits = 64u;
    int_eval_bounds(t, &min_s, &max_u, &is_signed, &bits);
    if (bits >= 64u) return raw;
    uint64_t mask = (UINT64_C(1) << bits) - 1u;
    raw &= mask;
    if (is_signed && raw > max_u) raw |= ~mask; /* sign-extend */
    return raw;
}

OcIntEvalStatus oc_int_eval(const OcType *t, OcIntOp op, uint64_t a, uint64_t b, uint64_t *out) {
    int64_t min_s = 0;
    uint64_t max_u = 0;
    bool sgn = false;
    uint32_t bits = 64u;
    int_eval_bounds(t, &min_s, &max_u, &sgn, &bits);
    a = oc_int_canonical(t, a);
    if (op != OC_INTOP_SHL && op != OC_INTOP_SHR) b = oc_int_canonical(t, b);
    int64_t sa = (int64_t)a;
    int64_t sb = (int64_t)b;
    int64_t max_s = (int64_t)max_u;
    uint64_t r = 0;

    switch (op) {
        case OC_INTOP_ADD:
        case OC_INTOP_SUB:
        case OC_INTOP_MUL:
            if (sgn) {
                int64_t v = 0;
                if (op == OC_INTOP_ADD) {
                    if ((sb > 0 && sa > INT64_MAX - sb) || (sb < 0 && sa < INT64_MIN - sb)) return OC_INTEVAL_OVERFLOW;
                    v = sa + sb;
                } else if (op == OC_INTOP_SUB) {
                    if ((sb < 0 && sa > INT64_MAX + sb) || (sb > 0 && sa < INT64_MIN + sb)) return OC_INTEVAL_OVERFLOW;
                    v = sa - sb;
                } else {
                    if (sa != 0 && sb != 0) {
                        if ((sa == -1 && sb == INT64_MIN) || (sb == -1 && sa == INT64_MIN)) return OC_INTEVAL_OVERFLOW;
                        bool ovf = (sa > 0) ? ((sb > 0) ? (sa > INT64_MAX / sb) : (sb < INT64_MIN / sa))
                                            : ((sb > 0) ? (sa < INT64_MIN / sb) : (sa < INT64_MAX / sb));
                        if (ovf) return OC_INTEVAL_OVERFLOW;
                    }
                    v = sa * sb;
                }
                if (v < min_s || v > max_s) return OC_INTEVAL_OVERFLOW;
                r = (uint64_t)v;
            } else {
                if (op == OC_INTOP_ADD) {
                    r = a + b;
                    if (r < a) return OC_INTEVAL_OVERFLOW;
                } else if (op == OC_INTOP_SUB) {
                    if (a < b) return OC_INTEVAL_OVERFLOW;
                    r = a - b;
                } else {
                    if (a != 0u && b > UINT64_MAX / a) return OC_INTEVAL_OVERFLOW;
                    r = a * b;
                }
                if (r > max_u) return OC_INTEVAL_OVERFLOW;
            }
            break;

        case OC_INTOP_WRAP_ADD: r = oc_int_canonical(t, a + b); break;
        case OC_INTOP_WRAP_SUB: r = oc_int_canonical(t, a - b); break;
        case OC_INTOP_WRAP_MUL: r = oc_int_canonical(t, a * b); break;

        case OC_INTOP_DIV:
        case OC_INTOP_MOD:
            if (b == 0u) return OC_INTEVAL_DIV_ZERO;
            if (sgn) {
                if (sb == -1) {
                    if (op == OC_INTOP_MOD) {
                        r = 0u;
                    } else {
                        if (sa == min_s) return OC_INTEVAL_OVERFLOW;
                        r = (uint64_t)(-sa);
                    }
                } else {
                    r = (uint64_t)(op == OC_INTOP_DIV ? sa / sb : sa % sb);
                }
            } else {
                r = (op == OC_INTOP_DIV) ? a / b : a % b;
            }
            break;

        case OC_INTOP_AND: r = a & b; break;
        case OC_INTOP_OR:  r = a | b; break;
        case OC_INTOP_XOR: r = a ^ b; break;

        case OC_INTOP_SHL:
        case OC_INTOP_SHR:
            /* `b` is the amount; a negative signed amount is a huge pattern and fails too */
            if (b >= bits) return OC_INTEVAL_SHIFT_RANGE;
            if (op == OC_INTOP_SHL) {
                r = oc_int_canonical(t, a << b);
            } else if (sgn && sa < 0) {
                r = ~((~a) >> b); /* arithmetic shift without implementation-defined `>>` */
            } else {
                r = a >> b;
            }
            break;
    }
    *out = oc_int_canonical(t, r);
    return OC_INTEVAL_OK;
}

bool oc_int_type_fits_u64(const OcType *t, uint64_t magnitude, bool is_negative) {
    if (t == NULL) return false;
    if (t->kind == OC_TY_UNTYPED_INT) return true;
    if (!oc_type_is_concrete_int(t)) return false;

    int64_t min_s = 0;
    uint64_t max_u = 0;
    bool is_signed = false;
    oc_int_type_bounds(t, &min_s, &max_u, &is_signed);

    if (is_negative) {
        if (!is_signed) {
            return magnitude == 0u;
        }
        /* Max negative magnitude for signed N-bit integer is max_u + 1 */
        uint64_t max_neg_mag = max_u + 1u;
        return magnitude <= max_neg_mag;
    }
    return magnitude <= max_u;
}

static uint64_t align_up_u64(uint64_t val, uint64_t align) {
    if (align <= 1u) return val;
    uint64_t rem = val % align;
    if (rem == 0u) return val;
    return val + (align - rem);
}

/* A value padded to whole 8-byte words, at least one */
static uint64_t word_padded_u64(uint64_t size) {
    uint64_t w = align_up_u64(size, 8u);
    return w < 8u ? 8u : w;
}

/* A struct or enum stored by value in `t` whose members are not resolved yet, if any.
 * Bounded depth: a by-value cycle is reported separately as an infinitely sized type. */
static OcType *pending_member_layout(OcType *t, unsigned depth) {
    if (t == NULL || depth > 64u) return NULL;
    switch (t->kind) {
        case OC_TY_STRUCT:
            if (!t->as.struct_info->members_ready) return t;
            for (size_t i = 0; i < t->as.struct_info->field_count; i++) {
                OcType *p = pending_member_layout(t->as.struct_info->fields[i].type, depth + 1u);
                if (p != NULL) return p;
            }
            return NULL;
        case OC_TY_ENUM:
            if (!t->as.enum_info->members_ready) return t;
            for (size_t i = 0; i < t->as.enum_info->variant_count; i++) {
                const OcEnumVariantInfo *v = &t->as.enum_info->variants[i];
                for (size_t k = 0; k < v->payload_count; k++) {
                    OcType *p = pending_member_layout(v->payload_types[k], depth + 1u);
                    if (p != NULL) return p;
                }
            }
            return NULL;
        case OC_TY_ARRAY:
            return pending_member_layout(t->as.array.elem, depth + 1u);
        case OC_TY_OPTIONAL:
            return pending_member_layout(t->as.optional.inner, depth + 1u);
        case OC_TY_ERROR_UNION:
            return pending_member_layout(t->as.error_union.ok_type, depth + 1u);
        default:
            return NULL;
    }
}

OcType *oc_type_pending_member_layout(OcType *t) {
    return pending_member_layout(t, 0u);
}

bool oc_type_layout(OcType *t, uint64_t *out_size, uint64_t *out_align) {
    if (t == NULL) return false;

    uint64_t size = 0;
    uint64_t align = 1;

    switch (t->kind) {
        case OC_TY_ERROR:
            /* Already reported: lay it out as empty so dependent layouts don't cascade errors */
            size = 0; align = 1; break;

        case OC_TY_UNTYPED_INT:
        case OC_TY_UNTYPED_FLOAT:
        case OC_TY_NULL:
        case OC_TY_MODULE:
        case OC_TY_RANGE:
        case OC_TY_INTERFACE:
            return false;

        case OC_TY_VOID:
        case OC_TY_NORETURN:
            size = 0; align = 1; break;

        case OC_TY_BOOL:
        case OC_TY_I8:
        case OC_TY_U8:
            size = 1; align = 1; break;

        case OC_TY_I16:
        case OC_TY_U16:
            size = 2; align = 2; break;

        case OC_TY_I32:
        case OC_TY_U32:
        case OC_TY_F32:
        case OC_TY_ERROR_SET:
        case OC_TY_ANY_ERROR:
            size = 4; align = 4; break;

        case OC_TY_I64:
        case OC_TY_U64:
        case OC_TY_ISIZE:
        case OC_TY_USIZE:
        case OC_TY_F64:
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_FN:
            size = OC_TARGET_PTR_SIZE; align = OC_TARGET_PTR_ALIGN; break;

        case OC_TY_STR:
        case OC_TY_SLICE:
        case OC_TY_DYN_PTR:
            size = OC_TARGET_PTR_SIZE * 2u; align = OC_TARGET_PTR_ALIGN; break;

        case OC_TY_ARRAY: {
            uint64_t es = 0, ea = 1;
            if (!oc_type_layout(t->as.array.elem, &es, &ea)) {
                return false;
            }
            size = es * t->as.array.len;
            align = ea;
            break;
        }

        case OC_TY_OPTIONAL: {
            OcType *inner = t->as.optional.inner;
            /* Null-pointer optimization for ?*T, ?*mut T, ?[*]T, and ?[*]mut T */
            if (inner != NULL && (inner->kind == OC_TY_PTR || inner->kind == OC_TY_MANY_PTR)) {
                size = OC_TARGET_PTR_SIZE;
                align = OC_TARGET_PTR_ALIGN;
                break;
            }
            /* The payload, padded to whole 8-byte words, then an 8-byte presence word: the same
             * image as the value's register pair / stack home, so loads and stores copy it whole */
            uint64_t is = 0, ia = 1;
            if (!oc_type_layout(inner, &is, &ia)) {
                return false;
            }
            align = ia > 8u ? ia : 8u;
            size = align_up_u64(word_padded_u64(is) + 8u, align);
            break;
        }

        case OC_TY_ERROR_UNION: {
            /* The ok payload (padded to whole 8-byte words), then an 8-byte word holding 0 for ok
             * or the error code; an error is stored in the payload's first word */
            uint64_t ok_s = 0, ok_a = 1;
            if (!oc_type_layout(t->as.error_union.ok_type, &ok_s, &ok_a)) {
                return false;
            }
            align = ok_a > 8u ? ok_a : 8u;
            size = align_up_u64(word_padded_u64(ok_s) + 8u, align);
            break;
        }

        case OC_TY_STRUCT: {
            OcStructInfo *si = t->as.struct_info;
            if (!si->members_ready) {
                return false; /* not cached: the layout is computed once the fields exist */
            }
            if (si->layout_state == OC_LAYOUT_DONE) {
                size = si->size;
                align = si->align;
                break;
            }
            if (si->layout_state == OC_LAYOUT_COMPUTING || si->layout_state == OC_LAYOUT_ERROR) {
                si->layout_state = OC_LAYOUT_ERROR;
                return false;
            }
            si->layout_state = OC_LAYOUT_COMPUTING;
            uint64_t offset = 0;
            uint64_t max_align = 1;
            for (size_t i = 0; i < si->field_count; i++) {
                uint64_t fs = 0, fa = 1;
                if (!oc_type_layout(si->fields[i].type, &fs, &fa)) {
                    si->layout_state = OC_LAYOUT_ERROR;
                    return false;
                }
                if (si->is_union) {
                    si->fields[i].offset = 0;
                    if (fs > offset) offset = fs;
                    if (fa > max_align) max_align = fa;
                } else if (si->is_packed) {
                    si->fields[i].offset = offset;
                    offset += fs;
                } else {
                    offset = align_up_u64(offset, fa);
                    si->fields[i].offset = offset;
                    offset += fs;
                    if (fa > max_align) {
                        max_align = fa;
                    }
                }
            }
            if (si->is_packed) {
                max_align = 1;
            }
            if (si->explicit_align > max_align) {
                max_align = si->explicit_align;
            }
            si->align = max_align;
            si->size = si->is_packed ? offset : align_up_u64(offset, max_align);
            si->layout_state = OC_LAYOUT_DONE;
            size = si->size;
            align = si->align;
            break;
        }

        case OC_TY_ENUM: {
            OcEnumInfo *ei = t->as.enum_info;
            if (!ei->members_ready) {
                return false;
            }
            if (ei->layout_state == OC_LAYOUT_DONE) {
                size = ei->size;
                align = ei->align;
                break;
            }
            if (ei->layout_state == OC_LAYOUT_COMPUTING || ei->layout_state == OC_LAYOUT_ERROR) {
                ei->layout_state = OC_LAYOUT_ERROR;
                return false;
            }
            ei->layout_state = OC_LAYOUT_COMPUTING;
            /* A tag word, then each payload value in whole 8-byte words (the stack-home image) */
            uint64_t max_payload_size = 8u;
            uint64_t max_payload_align = 8u;
            for (size_t i = 0; i < ei->variant_count; i++) {
                uint64_t v_off = 0;
                for (size_t j = 0; j < ei->variants[i].payload_count; j++) {
                    uint64_t ps = 0, pa = 1;
                    if (!oc_type_layout(ei->variants[i].payload_types[j], &ps, &pa)) {
                        ei->layout_state = OC_LAYOUT_ERROR;
                        return false;
                    }
                    v_off += word_padded_u64(ps);
                    if (pa > max_payload_align) max_payload_align = pa;
                }
                if (v_off > max_payload_size) max_payload_size = v_off;
            }
            if (!ei->has_payloads) {
                uint64_t tag_size = ei->tag_size != 0u ? ei->tag_size : 4u;
                ei->size = tag_size;
                ei->align = tag_size;
            } else {
                ei->align = max_payload_align;
                ei->size = align_up_u64(8u + max_payload_size, max_payload_align);
            }
            ei->layout_state = OC_LAYOUT_DONE;
            size = ei->size;
            align = ei->align;
            break;
        }
    }

    if (out_size != NULL) *out_size = size;
    if (out_align != NULL) *out_align = align;
    return true;
}

static bool can_hold_ref_depth(const OcType *t, uint32_t depth) {
    if (t == NULL || depth > 32u) return false;
    switch (t->kind) {
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_SLICE:
        case OC_TY_STR:
        case OC_TY_DYN_PTR:
            return true;
        case OC_TY_ARRAY:
            return can_hold_ref_depth(t->as.array.elem, depth + 1u);
        case OC_TY_OPTIONAL:
            return can_hold_ref_depth(t->as.optional.inner, depth + 1u);
        case OC_TY_ERROR_UNION:
            return can_hold_ref_depth(t->as.error_union.ok_type, depth + 1u);
        case OC_TY_STRUCT:
            for (size_t i = 0; i < t->as.struct_info->field_count; i++) {
                if (can_hold_ref_depth(t->as.struct_info->fields[i].type, depth + 1u)) {
                    return true;
                }
            }
            return false;
        case OC_TY_ENUM:
            for (size_t i = 0; i < t->as.enum_info->variant_count; i++) {
                for (size_t j = 0; j < t->as.enum_info->variants[i].payload_count; j++) {
                    if (can_hold_ref_depth(t->as.enum_info->variants[i].payload_types[j], depth + 1u)) {
                        return true;
                    }
                }
            }
            return false;
        default:
            return false;
    }
}

bool oc_type_can_hold_ref(const OcType *t) {
    return can_hold_ref_depth(t, 0u);
}

bool oc_struct_has_deinit(const OcStructInfo *info) {
    if (info == NULL) return false;
    return oc_struct_find_method(info, OC_STR_LIT("deinit")) != NULL;
}

static bool is_owning_depth(const OcType *t, uint32_t depth) {
    if (t == NULL || depth > 32u) return false;
    switch (t->kind) {
        case OC_TY_ARRAY:
            return is_owning_depth(t->as.array.elem, depth + 1u);
        case OC_TY_OPTIONAL:
            return is_owning_depth(t->as.optional.inner, depth + 1u);
        case OC_TY_ERROR_UNION:
            return is_owning_depth(t->as.error_union.ok_type, depth + 1u);
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            if (si == NULL) return false;
            if (oc_struct_has_deinit(si)) return true;
            for (size_t i = 0; i < si->field_count; i++) {
                if (is_owning_depth(si->fields[i].type, depth + 1u)) {
                    return true;
                }
            }
            return false;
        }
        case OC_TY_ENUM: {
            const OcEnumInfo *ei = t->as.enum_info;
            if (ei == NULL) return false;
            for (size_t i = 0; i < ei->variant_count; i++) {
                for (size_t j = 0; j < ei->variants[i].payload_count; j++) {
                    if (is_owning_depth(ei->variants[i].payload_types[j], depth + 1u)) {
                        return true;
                    }
                }
            }
            return false;
        }
        default:
            return false;
    }
}

bool oc_type_is_owning(const OcType *t) {
    return is_owning_depth(t, 0u);
}

void oc_type_format(const OcType *t, OcStrBuf *out) {
    if (t == NULL) {
        oc_strbuf_push_cstr(out, "<unknown>");
        return;
    }
    switch (t->kind) {
        case OC_TY_ERROR:         oc_strbuf_push_cstr(out, "<error>"); break;
        case OC_TY_VOID:          oc_strbuf_push_cstr(out, "void"); break;
        case OC_TY_NORETURN:      oc_strbuf_push_cstr(out, "noreturn"); break;
        case OC_TY_BOOL:          oc_strbuf_push_cstr(out, "bool"); break;
        case OC_TY_STR:           oc_strbuf_push_cstr(out, "str"); break;
        case OC_TY_I8:            oc_strbuf_push_cstr(out, "i8"); break;
        case OC_TY_I16:           oc_strbuf_push_cstr(out, "i16"); break;
        case OC_TY_I32:           oc_strbuf_push_cstr(out, "i32"); break;
        case OC_TY_I64:           oc_strbuf_push_cstr(out, "i64"); break;
        case OC_TY_ISIZE:         oc_strbuf_push_cstr(out, "isize"); break;
        case OC_TY_U8:            oc_strbuf_push_cstr(out, "u8"); break;
        case OC_TY_U16:           oc_strbuf_push_cstr(out, "u16"); break;
        case OC_TY_U32:           oc_strbuf_push_cstr(out, "u32"); break;
        case OC_TY_U64:           oc_strbuf_push_cstr(out, "u64"); break;
        case OC_TY_USIZE:         oc_strbuf_push_cstr(out, "usize"); break;
        case OC_TY_F32:           oc_strbuf_push_cstr(out, "f32"); break;
        case OC_TY_F64:           oc_strbuf_push_cstr(out, "f64"); break;
        case OC_TY_UNTYPED_INT:   oc_strbuf_push_cstr(out, "{integer}"); break;
        case OC_TY_UNTYPED_FLOAT: oc_strbuf_push_cstr(out, "{float}"); break;
        case OC_TY_NULL:          oc_strbuf_push_cstr(out, "null"); break;
        case OC_TY_ANY_ERROR:     oc_strbuf_push_cstr(out, "anyerror"); break;
        case OC_TY_PTR:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "*mut " : "*");
            oc_type_format(t->as.ptr.elem, out);
            break;
        case OC_TY_MANY_PTR:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "[*]mut " : "[*]");
            oc_type_format(t->as.ptr.elem, out);
            break;
        case OC_TY_SLICE:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "[]mut " : "[]");
            oc_type_format(t->as.ptr.elem, out);
            break;
        case OC_TY_ARRAY:
            oc_strbuf_push_fmt(out, "[%" PRIu64 "]", t->as.array.len);
            oc_type_format(t->as.array.elem, out);
            break;
        case OC_TY_OPTIONAL:
            oc_strbuf_push_char(out, '?');
            oc_type_format(t->as.optional.inner, out);
            break;
        case OC_TY_ERROR_UNION:
            if (t->as.error_union.err_type == NULL) {
                oc_strbuf_push_char(out, '!');
                oc_type_format(t->as.error_union.ok_type, out);
            } else {
                oc_type_format(t->as.error_union.ok_type, out);
                oc_strbuf_push_cstr(out, " ! ");
                oc_type_format(t->as.error_union.err_type, out);
            }
            break;
        case OC_TY_FN:
            oc_strbuf_push_cstr(out, t->as.fn_type.is_c_abi ? "extern \"C\" fn(" : "fn(");
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                if (i > 0) oc_strbuf_push_cstr(out, ", ");
                oc_type_format(t->as.fn_type.params[i], out);
            }
            if (t->as.fn_type.is_variadic) oc_strbuf_push_cstr(out, t->as.fn_type.param_count > 0 ? ", ..." : "...");
            oc_strbuf_push_char(out, ')');
            if (t->as.fn_type.ret_type != NULL && t->as.fn_type.ret_type->kind != OC_TY_VOID) {
                oc_strbuf_push_cstr(out, " -> ");
                oc_type_format(t->as.fn_type.ret_type, out);
            }
            break;
        case OC_TY_RANGE:
            oc_strbuf_push_cstr(out, "range<");
            oc_type_format(t->as.range.elem, out);
            oc_strbuf_push_char(out, '>');
            break;
        case OC_TY_STRUCT:
            oc_strbuf_push_str(out, t->as.struct_info->name);
            break;
        case OC_TY_ENUM:
            oc_strbuf_push_str(out, t->as.enum_info->name);
            break;
        case OC_TY_ERROR_SET:
            oc_strbuf_push_str(out, t->as.error_set_info->name);
            break;
        case OC_TY_MODULE:
            oc_strbuf_push_cstr(out, "module ");
            oc_strbuf_push_str(out, t->as.module_name);
            break;
        case OC_TY_INTERFACE:
            oc_strbuf_push_str(out, t->as.iface_info->name);
            break;
        case OC_TY_DYN_PTR:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "*mut dyn " : "*dyn ");
            oc_type_format(t->as.ptr.elem, out);
            break;
    }
}

const char *oc_type_to_cstr(OcArena *arena, const OcType *t) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_type_format(t, &buf);
    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&buf), buf.len);
    oc_strbuf_free(&buf);
    return copy != NULL ? copy : "<type>";
}

const OcStructFieldInfo *oc_struct_find_field(const OcStructInfo *info, OcStr name) {
    if (info == NULL) return NULL;
    for (size_t i = 0; i < info->field_count; i++) {
        if (oc_str_eq(info->fields[i].name, name)) {
            return &info->fields[i];
        }
    }
    return NULL;
}

const OcMethodInfo *oc_struct_find_method(const OcStructInfo *info, OcStr name) {
    if (info == NULL) return NULL;
    for (size_t i = 0; i < info->method_count; i++) {
        if (oc_str_eq(info->methods[i].name, name)) {
            return &info->methods[i];
        }
    }
    return NULL;
}

const OcEnumVariantInfo *oc_enum_find_variant(const OcEnumInfo *info, OcStr name) {
    if (info == NULL) return NULL;
    for (size_t i = 0; i < info->variant_count; i++) {
        if (oc_str_eq(info->variants[i].name, name)) {
            return &info->variants[i];
        }
    }
    return NULL;
}

uint32_t oc_error_code(const OcErrorSetInfo *info, OcStr name) {
    if (info == NULL) return 0u;
    for (size_t i = 0; i < info->variant_count; i++) {
        if (oc_str_eq(info->variants[i].name, name)) return info->first_code + (uint32_t)i;
    }
    return 0u;
}

bool oc_error_set_has_variant(const OcErrorSetInfo *info, OcStr name) {
    if (info == NULL) return false;
    for (size_t i = 0; i < info->variant_count; i++) {
        if (oc_str_eq(info->variants[i].name, name)) {
            return true;
        }
    }
    return false;
}
