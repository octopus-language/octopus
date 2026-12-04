#include "sema/sema_internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#define OC_PTRMAP_DEFAULT_BUCKETS 128u

struct OcPtrMapEntry {
    const void *key;
    const void *val;
    struct OcPtrMapEntry *next;
};

/* --- Pointer Side-Table --- */

static uint64_t ptr_hash(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33u;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33u;
    return x;
}

void oc_ptrmap_init(OcPtrMap *map, OcArena *arena, size_t bucket_count) {
    map->bucket_count = bucket_count > 0 ? bucket_count : OC_PTRMAP_DEFAULT_BUCKETS;
    map->buckets = OC_ARENA_NEW_ARRAY(arena, OcPtrMapEntry *, map->bucket_count);
    OC_ASSERT(map->buckets != NULL);
    memset(map->buckets, 0, map->bucket_count * sizeof(OcPtrMapEntry *));
}

void oc_ptrmap_put(OcPtrMap *map, OcArena *arena, const void *key, const void *val) {
    if (key == NULL || map->buckets == NULL) return;
    size_t idx = (size_t)(ptr_hash(key) % (uint64_t)map->bucket_count);
    for (OcPtrMapEntry *e = map->buckets[idx]; e != NULL; e = e->next) {
        if (e->key == key) {
            e->val = val;
            return;
        }
    }
    OcPtrMapEntry *node = OC_ARENA_NEW(arena, OcPtrMapEntry);
    OC_ASSERT(node != NULL);
    node->key = key;
    node->val = val;
    node->next = map->buckets[idx];
    map->buckets[idx] = node;
}

const void *oc_ptrmap_get(const OcPtrMap *map, const void *key) {
    if (key == NULL || map == NULL || map->buckets == NULL) return NULL;
    size_t idx = (size_t)(ptr_hash(key) % (uint64_t)map->bucket_count);
    for (OcPtrMapEntry *e = map->buckets[idx]; e != NULL; e = e->next) {
        if (e->key == key) {
            return e->val;
        }
    }
    return NULL;
}

/* --- Diagnostics & Unsafe Audit --- */

static void report_vdiag(OcSemaCtx *ctx, OcDiagSeverity sev, OcSpan span,
                         const char *fmt, va_list args) {
    if (sev == OC_DIAG_ERROR) {
        ctx->had_error = true;
    }
    if (ctx->diag == NULL) {
        return;
    }
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_vfmt(&buf, fmt, args);
    oc_diag_report(ctx->diag, sev, ctx->source, span, "%s", oc_strbuf_cstr(&buf));
    oc_strbuf_free(&buf);

    if (sev == OC_DIAG_ERROR && ctx->inst_stack != NULL && ctx->inst_stack->count > 0) {
        for (size_t i = ctx->inst_stack->count; i > 0; i--) {
            const OcInstStackFrame *f = &ctx->inst_stack->frames[i - 1u];
            oc_diag_report(ctx->diag, OC_DIAG_NOTE, f->source, f->span,
                           "in instantiation of '%s' requested here", f->desc);
        }
    }
}

void oc_sema_error(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_ERROR, span, fmt, args);
    va_end(args);
}

void oc_sema_warning(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_WARNING, span, fmt, args);
    va_end(args);
}

void oc_sema_note(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_NOTE, span, fmt, args);
    va_end(args);
}

size_t oc_sema_add_unsafe_entry(OcSemaCtx *ctx, OcUnsafeKind kind, OcSpan span,
                                OcStr enclosing_fn, OcStr detail) {
    OcSemaResult *res = ctx->res;
    if (res->unsafe_count >= res->unsafe_cap) {
        size_t new_cap = res->unsafe_cap == 0 ? 16u : res->unsafe_cap * 2u;
        OcUnsafeEntry *next = (OcUnsafeEntry *)realloc(
            res->unsafe_entries, new_cap * sizeof(OcUnsafeEntry));
        OC_ASSERT(next != NULL);
        res->unsafe_entries = next;
        res->unsafe_cap = new_cap;
    }
    size_t idx = res->unsafe_count++;
    res->unsafe_entries[idx] = (OcUnsafeEntry){
        .kind = kind,
        .source = ctx->source,
        .span = span,
        .enclosing_fn = enclosing_fn,
        .detail = detail,
        .op_flags = OC_UNSAFE_OP_NONE
    };
    return idx;
}

void oc_sema_record_unsafe_op(OcSemaCtx *ctx, uint32_t op_flag, OcSpan span, const char *desc) {
    if (ctx->unsafe_depth == 0u) {
        oc_sema_error(ctx, span, "%s requires an 'unsafe' block", desc);
        return;
    }
    if (ctx->has_active_unsafe_entry && ctx->active_unsafe_entry_idx < ctx->res->unsafe_count) {
        ctx->res->unsafe_entries[ctx->active_unsafe_entry_idx].op_flags |= op_flag;
    }
}

/* --- Symbol & Local Helpers --- */

OcSymbol *oc_sema_alloc_symbol(OcSemaCtx *ctx, OcSymbolKind kind, OcStr name, OcSpan span) {
    OcSymbol *sym = (OcSymbol *)oc_arena_alloc_zero(&ctx->res->arena, sizeof(OcSymbol));
    OC_ASSERT(sym != NULL);
    sym->kind = kind;
    sym->name = name;
    sym->span = span;
    sym->local_id = UINT32_MAX;
    return sym;
}

uint32_t oc_sema_register_local(OcSemaCtx *ctx, OcSymbol *sym, OcInitState init) {
    if (ctx->local_count >= ctx->local_cap) {
        size_t new_cap = ctx->local_cap == 0 ? 32u : ctx->local_cap * 2u;
        OcSymbol **next = (OcSymbol **)realloc(ctx->locals, new_cap * sizeof(OcSymbol *));
        OC_ASSERT(next != NULL);
        ctx->locals = next;
        ctx->local_cap = new_cap;
    }
    uint32_t id = (uint32_t)ctx->local_count++;
    ctx->locals[id] = sym;
    sym->local_id = id;

    oc_flow_ensure(&ctx->flow, ctx->local_count);
    memset(&ctx->flow.vars[id], 0, sizeof(OcLocalFlow));
    ctx->flow.vars[id].init = init;
    bool owns = (init != OC_INIT_UNINIT) && sym->type != NULL && oc_type_is_owning(sym->type);
    if (sym->is_self && sym->self_kind != OC_SELF_TAKE) {
        owns = false;
    }
    ctx->flow.vars[id].may_hold_resource = owns;
    return id;
}

/* --- Type Compatibility & Smart Diagnostics --- */

bool oc_sema_is_assignable(const OcType *dst, const OcType *src) {
    if (oc_type_is_error(dst) || oc_type_is_error(src)) {
        return true;
    }
    if (src->kind == OC_TY_NORETURN) {
        return true;
    }
    if (oc_type_eq(dst, src)) {
        return true;
    }

    /* Untyped literals */
    if (src->kind == OC_TY_UNTYPED_INT && oc_type_is_int(dst)) {
        return true;
    }
    if (src->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(dst)) {
        return true;
    }
    if (src->kind == OC_TY_NULL && dst->kind == OC_TY_OPTIONAL) {
        return true;
    }

    /* T -> ?T implicit optional lifting */
    if (dst->kind == OC_TY_OPTIONAL) {
        if (oc_sema_is_assignable(dst->as.optional.inner, src)) {
            return true;
        }
    }

    /* T -> T ! E / !T, and E -> T ! E / !T */
    if (dst->kind == OC_TY_ERROR_UNION) {
        if (oc_sema_is_assignable(dst->as.error_union.ok_type, src)) {
            return true;
        }
        if (src->kind == OC_TY_ERROR_SET) {
            if (dst->as.error_union.err_type == NULL ||
                oc_type_eq(dst->as.error_union.err_type, src)) {
                return true;
            }
        }
        if (src->kind == OC_TY_ANY_ERROR && dst->as.error_union.err_type == NULL) {
            return true;
        }
        if (src->kind == OC_TY_ERROR_UNION &&
            oc_sema_is_assignable(dst->as.error_union.ok_type, src->as.error_union.ok_type)) {
            if (dst->as.error_union.err_type == NULL ||
                (src->as.error_union.err_type != NULL &&
                 oc_type_eq(dst->as.error_union.err_type, src->as.error_union.err_type))) {
                return true;
            }
        }
    }

    /* Mutability weakening: *mut T -> *T, [*]mut T -> [*]T, []mut T -> []T */
    if (dst->kind == OC_TY_PTR && src->kind == OC_TY_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_MANY_PTR && src->kind == OC_TY_MANY_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_SLICE &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_DYN_PTR && src->kind == OC_TY_DYN_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }

    /* Pointer to array *[N]T -> []T, *mut [N]T -> []mut T */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_PTR && src->as.ptr.elem->kind == OC_TY_ARRAY &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem->as.array.elem) &&
        (!dst->as.ptr.is_mut || src->as.ptr.is_mut)) {
        return true;
    }

    /* Fixed array [N]T -> []T (or []mut T; mutability checked separately by caller) */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_ARRAY &&
        oc_type_eq(dst->as.ptr.elem, src->as.array.elem)) {
        return true;
    }

    return false;
}

void oc_sema_report_type_mismatch(OcSemaCtx *ctx, OcSpan span, const char *context,
                                  const OcType *expected, const OcType *actual) {
    if (oc_type_is_error(expected) || oc_type_is_error(actual)) {
        return;
    }
    const char *exp_s = oc_type_to_cstr(&ctx->res->arena, expected);
    const char *act_s = oc_type_to_cstr(&ctx->res->arena, actual);

    /* Unwrapping optional ?T -> T */
    if (actual->kind == OC_TY_OPTIONAL && oc_sema_is_assignable(expected, actual->as.optional.inner)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: cannot use optional '%s' as '%s'; "
                      "unwrap with 'if let', 'orelse', or a null check",
                      context, act_s, exp_s);
        return;
    }

    /* Unwrapping error union T ! E -> T */
    if (actual->kind == OC_TY_ERROR_UNION &&
        oc_sema_is_assignable(expected, actual->as.error_union.ok_type)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: cannot use error union '%s' as '%s'; "
                      "handle with 'try' or 'catch'",
                      context, act_s, exp_s);
        return;
    }

    /* Mutability upgrade: *T -> *mut T or []T -> []mut T */
    if (((expected->kind == OC_TY_PTR && actual->kind == OC_TY_PTR) ||
         (expected->kind == OC_TY_SLICE && actual->kind == OC_TY_SLICE) ||
         (expected->kind == OC_TY_MANY_PTR && actual->kind == OC_TY_MANY_PTR)) &&
        expected->as.ptr.is_mut && !actual->as.ptr.is_mut &&
        oc_type_eq(expected->as.ptr.elem, actual->as.ptr.elem)) {
        oc_sema_error(ctx, span,
                      "mismatched mutability in %s: cannot pass immutable '%s' where mutable '%s' is expected",
                      context, act_s, exp_s);
        return;
    }

    /* Strict numeric mismatch -> explicit cast fix-it */
    if (oc_type_is_numeric(expected) && oc_type_is_numeric(actual)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: expected '%s', found '%s'; "
                      "consider explicit cast 'as %s'",
                      context, exp_s, act_s, exp_s);
        return;
    }

    /* Non-null pointer given null */
    if (actual->kind == OC_TY_NULL && expected->kind == OC_TY_PTR) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: pointer '%s' is non-null; use '?%s' for a nullable pointer",
                      context, exp_s, exp_s);
        return;
    }

    oc_sema_error(ctx, span, "mismatched types in %s: expected '%s', found '%s'",
                  context, exp_s, act_s);
}

/* --- Type Node Resolution --- */

static OcType *resolve_type_alias_sym(OcSemaCtx *ctx, OcSymbol *sym) {
    if (sym->is_resolved) {
        return sym->type;
    }
    if (sym->is_resolving) {
        oc_sema_error(ctx, sym->span, "cyclic type alias '" OC_STR_FMT "'", OC_STR_ARG(sym->name));
        sym->type = ctx->res->types.ty_error;
        sym->is_resolved = true;
        return sym->type;
    }
    sym->is_resolving = true;
    const OcItem *item = sym->item_decl;
    if (item != NULL && item->kind == OC_ITEM_TYPE_ALIAS && item->as.type_alias.target != NULL) {
        sym->type = oc_sema_resolve_type(ctx, item->as.type_alias.target);
    } else {
        sym->type = ctx->res->types.ty_error;
    }
    sym->is_resolving = false;
    sym->is_resolved = true;
    return sym->type;
}

static OcType *resolve_type_inner(OcSemaCtx *ctx, const OcTypeNode *node);

/* An interface names a set of types, not a type: it is only valid as a bound, in an `impl`
 * header (oc_sema_resolve_iface_ref) and behind `*dyn` */
OcType *oc_sema_resolve_type(OcSemaCtx *ctx, const OcTypeNode *node) {
    bool allow_iface = ctx->allow_iface_type;
    ctx->allow_iface_type = false;
    OcType *t = resolve_type_inner(ctx, node);
    if (!allow_iface && t != NULL && t->kind == OC_TY_INTERFACE) {
        oc_sema_error(ctx, node->span,
                      "interface '" OC_STR_FMT "' is not a type; use '*dyn " OC_STR_FMT "' or a generic bound",
                      OC_STR_ARG(t->as.iface_info->name), OC_STR_ARG(t->as.iface_info->name));
        return ctx->res->types.ty_error;
    }
    return t;
}

static OcType *resolve_type_inner(OcSemaCtx *ctx, const OcTypeNode *node) {
    OcTypeTable *tt = &ctx->res->types;
    if (node == NULL) {
        return tt->ty_error;
    }

    switch (node->kind) {
        case OC_TYPE_NAMED: {
            if (node->as.named.segment_count == 0) {
                return tt->ty_error;
            }
            OcIdent first = node->as.named.segments[0];
            OcSymbol *sym = oc_scope_lookup(ctx->scope, first.name);
            if (sym == NULL) {
                OcStr sug = oc_scope_find_closest(ctx->scope, first.name, true);
                if (sug.len > 0) {
                    oc_sema_error(ctx, first.span,
                                  "unknown type '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                  OC_STR_ARG(first.name), OC_STR_ARG(sug));
                } else {
                    oc_sema_error(ctx, first.span, "unknown type '" OC_STR_FMT "'",
                                  OC_STR_ARG(first.name));
                }
                return tt->ty_error;
            }
            if (sym->kind == OC_SYM_IMPORT && node->as.named.segment_count == 2u) {
                if (sym->module_scope == NULL) {
                    return tt->ty_error;
                }
                OcIdent member_id = node->as.named.segments[1];
                OcSymbol *msym = oc_scope_lookup_local(sym->module_scope, member_id.name);
                if (msym == NULL) {
                    OcStr sug = oc_scope_find_closest(sym->module_scope, member_id.name, true);
                    if (sug.len > 0) {
                        oc_sema_error(ctx, member_id.span,
                                      "module '" OC_STR_FMT "' has no type '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                      OC_STR_ARG(first.name), OC_STR_ARG(member_id.name), OC_STR_ARG(sug));
                    } else {
                        oc_sema_error(ctx, member_id.span,
                                      "module '" OC_STR_FMT "' has no type '" OC_STR_FMT "'",
                                      OC_STR_ARG(first.name), OC_STR_ARG(member_id.name));
                    }
                    return tt->ty_error;
                }
                if (!msym->is_pub) {
                    oc_sema_error(ctx, member_id.span,
                                  "type '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                                  OC_STR_ARG(member_id.name), OC_STR_ARG(first.name));
                }
                if (msym->kind != OC_SYM_TYPE) {
                    oc_sema_error(ctx, member_id.span,
                                  "'" OC_STR_FMT "." OC_STR_FMT "' is not a type",
                                  OC_STR_ARG(first.name), OC_STR_ARG(member_id.name));
                    return tt->ty_error;
                }
                if (msym->is_generic) {
                    oc_sema_error(ctx, node->span,
                                  "generic type '" OC_STR_FMT "." OC_STR_FMT "' requires type arguments",
                                  OC_STR_ARG(first.name), OC_STR_ARG(member_id.name));
                    return tt->ty_error;
                }
                return msym->type != NULL ? msym->type : tt->ty_error;
            }
            if (sym->kind != OC_SYM_TYPE) {
                oc_sema_error(ctx, first.span, "'" OC_STR_FMT "' is not a type",
                              OC_STR_ARG(first.name));
                return tt->ty_error;
            }
            if (node->as.named.segment_count > 1u) {
                oc_sema_error(ctx, node->span, "qualified type paths require an imported module");
                return tt->ty_error;
            }
            if (sym->is_generic) {
                oc_sema_error(ctx, node->span,
                              "generic type '" OC_STR_FMT "' requires type arguments",
                              OC_STR_ARG(sym->name));
                return tt->ty_error;
            }
            if (!sym->is_resolved && sym->item_decl != NULL &&
                sym->item_decl->kind == OC_ITEM_TYPE_ALIAS) {
                return resolve_type_alias_sym(ctx, sym);
            }
            return sym->type != NULL ? sym->type : tt->ty_error;
        }

        case OC_TYPE_INSTANCE: {
            if (node->as.instance.segment_count == 0) {
                return tt->ty_error;
            }
            OcIdent first = node->as.instance.segments[0];
            OcSymbol *sym = oc_scope_lookup(ctx->scope, first.name);
            if (sym == NULL) {
                OcStr sug = oc_scope_find_closest(ctx->scope, first.name, true);
                if (sug.len > 0) {
                    oc_sema_error(ctx, first.span,
                                  "unknown type '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                  OC_STR_ARG(first.name), OC_STR_ARG(sug));
                } else {
                    oc_sema_error(ctx, first.span, "unknown type '" OC_STR_FMT "'",
                                  OC_STR_ARG(first.name));
                }
                return tt->ty_error;
            }
            OcSymbol *target_sym = sym;
            if (sym->kind == OC_SYM_IMPORT && node->as.instance.segment_count == 2u) {
                if (sym->module_scope == NULL) return tt->ty_error;
                OcIdent member_id = node->as.instance.segments[1];
                target_sym = oc_scope_lookup_local(sym->module_scope, member_id.name);
                if (target_sym == NULL) {
                    oc_sema_error(ctx, member_id.span,
                                  "module '" OC_STR_FMT "' has no type '" OC_STR_FMT "'",
                                  OC_STR_ARG(first.name), OC_STR_ARG(member_id.name));
                    return tt->ty_error;
                }
                if (!target_sym->is_pub) {
                    oc_sema_error(ctx, member_id.span,
                                  "type '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                                  OC_STR_ARG(member_id.name), OC_STR_ARG(first.name));
                }
            } else if (node->as.instance.segment_count > 1u) {
                oc_sema_error(ctx, node->span, "qualified type paths require an imported module");
                return tt->ty_error;
            }
            if (target_sym->kind != OC_SYM_TYPE) {
                oc_sema_error(ctx, node->span, "'" OC_STR_FMT "' is not a type",
                              OC_STR_ARG(target_sym->name));
                return tt->ty_error;
            }
            if (!target_sym->is_generic) {
                oc_sema_error(ctx, node->span,
                              "type '" OC_STR_FMT "' is not generic and does not accept type arguments",
                              OC_STR_ARG(target_sym->name));
                return tt->ty_error;
            }
            return oc_sema_instantiate_type(ctx, target_sym,
                                            node->as.instance.args, node->as.instance.arg_count,
                                            node->span);
        }

        case OC_TYPE_PTR: {
            if (node->as.ptr.elem != NULL && node->as.ptr.elem->kind == OC_TYPE_DYN) {
                OcInterfaceInfo *iface = oc_sema_resolve_iface_ref(ctx, node->as.ptr.elem->as.dyn_type.iface);
                if (iface == NULL) return tt->ty_error;
                if (!oc_sema_iface_dyn_ready(ctx, iface, node->span)) return tt->ty_error;
                return oc_type_dyn_ptr(tt, iface->self_type, node->as.ptr.is_mut);
            }
            OcType *elem = oc_sema_resolve_type(ctx, node->as.ptr.elem);
            if (oc_type_is_error(elem)) return tt->ty_error;
            return oc_type_ptr(tt, elem, node->as.ptr.is_mut);
        }

        case OC_TYPE_DYN:
            oc_sema_error(ctx, node->span, "'dyn' interface objects are only valid behind a pointer: "
                          "use '*dyn' or '*mut dyn'");
            return tt->ty_error;

        case OC_TYPE_MANY_PTR: {
            OcType *elem = oc_sema_resolve_type(ctx, node->as.ptr.elem);
            if (oc_type_is_error(elem)) return tt->ty_error;
            return oc_type_many_ptr(tt, elem, node->as.ptr.is_mut);
        }

        case OC_TYPE_SLICE: {
            OcType *elem = oc_sema_resolve_type(ctx, node->as.ptr.elem);
            if (oc_type_is_error(elem)) return tt->ty_error;
            return oc_type_slice(tt, elem, node->as.ptr.is_mut);
        }

        case OC_TYPE_ARRAY: {
            OcType *elem = oc_sema_resolve_type(ctx, node->as.array.elem);
            OcConstVal len_val;
            OcType *len_ty = NULL;
            if (!oc_sema_eval_const_expr(ctx, node->as.array.len_expr, tt->ty_usize,
                                         &len_val, &len_ty)) {
                oc_sema_error(ctx, node->as.array.len_expr != NULL ? node->as.array.len_expr->span : node->span,
                              "array length must be a compile-time constant integer");
                return tt->ty_error;
            }
            if (len_val.kind != OC_CONST_INT || len_val.is_negative) {
                oc_sema_error(ctx, node->as.array.len_expr->span,
                              "array length must be a non-negative integer");
                return tt->ty_error;
            }
            if (oc_type_is_error(elem)) return tt->ty_error;
            return oc_type_array(tt, elem, len_val.u64_val);
        }

        case OC_TYPE_OPTIONAL: {
            OcType *inner = oc_sema_resolve_type(ctx, node->as.optional.inner);
            if (oc_type_is_error(inner)) return tt->ty_error;
            return oc_type_optional(tt, inner);
        }

        case OC_TYPE_ERROR_UNION: {
            OcType *ok_ty = oc_sema_resolve_type(ctx, node->as.error_union.ok_type);
            OcType *err_ty = NULL;
            if (node->as.error_union.err_type != NULL) {
                err_ty = oc_sema_resolve_type(ctx, node->as.error_union.err_type);
                if (!oc_type_is_error(err_ty) && err_ty->kind != OC_TY_ERROR_SET) {
                    const char *es = oc_type_to_cstr(&ctx->res->arena, err_ty);
                    oc_sema_error(ctx, node->as.error_union.err_type->span,
                                  "error union error type must be an error set, found '%s'", es);
                    return tt->ty_error;
                }
            }
            if (oc_type_is_error(ok_ty)) return tt->ty_error;
            return oc_type_error_union(tt, ok_ty, err_ty);
        }

        case OC_TYPE_FN: {
            size_t pc = node->as.fn_type.param_count;
            OcType **params = NULL;
            if (pc > 0) {
                params = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcType *, pc);
                OC_ASSERT(params != NULL);
                for (size_t i = 0; i < pc; i++) {
                    params[i] = oc_sema_resolve_type(ctx, node->as.fn_type.params[i]);
                }
            }
            OcType *ret = node->as.fn_type.ret_type != NULL
                ? oc_sema_resolve_type(ctx, node->as.fn_type.ret_type)
                : tt->ty_void;
            return oc_type_fn(tt, params, pc, ret);
        }
    }

    return tt->ty_error;
}

/* --- Multi-Pass Module Analysis --- */

static void predeclare_primitives(OcSemaCtx *ctx) {
    OcTypeTable *tt = &ctx->res->types;
    struct {
        const char *name;
        OcType *type;
    } prims[] = {
        { "void",     tt->ty_void },
        { "noreturn", tt->ty_noreturn },
        { "bool",     tt->ty_bool },
        { "str",      tt->ty_str },
        { "i8",       tt->ty_i8 },
        { "i16",      tt->ty_i16 },
        { "i32",      tt->ty_i32 },
        { "i64",      tt->ty_i64 },
        { "isize",    tt->ty_isize },
        { "u8",       tt->ty_u8 },
        { "u16",      tt->ty_u16 },
        { "u32",      tt->ty_u32 },
        { "u64",      tt->ty_u64 },
        { "usize",    tt->ty_usize },
        { "f32",      tt->ty_f32 },
        { "f64",      tt->ty_f64 }
    };

    for (size_t i = 0; i < OC_ARRAY_LEN(prims); i++) {
        OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                             oc_str_from_cstr(prims[i].name),
                                             oc_span_make(0, 0));
        sym->type = prims[i].type;
        sym->is_resolved = true;
        oc_scope_insert(ctx->res->root_scope, sym);
    }
}

void oc_sema_insert_top_symbol(OcSemaCtx *ctx, OcSymbol *sym) {
    OcScope *mscope = ctx->cur_module_scope;
    OcSymbol *existing = oc_scope_lookup_local(mscope, sym->name);
    if (existing != NULL) {
        oc_sema_error(ctx, sym->span, "duplicate declaration of '" OC_STR_FMT "'",
                      OC_STR_ARG(sym->name));
        oc_sema_note(ctx, existing->span, "previous declaration of '" OC_STR_FMT "' is here",
                     OC_STR_ARG(existing->name));
        return;
    }
    sym->module_prefix = ctx->cur_module_prefix;
    sym->def_source = ctx->source;
    sym->def_module_scope = mscope;
    oc_scope_insert(mscope, sym);
}

static void insert_top_symbol(OcSemaCtx *ctx, OcSymbol *sym) {
    oc_sema_insert_top_symbol(ctx, sym);
}

void oc_sema_collect_interface(OcSemaCtx *ctx, const OcItem *item) {
    const OcIdent *name = &item->as.interface_decl.name;
    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, name->name, name->span);
    sym->is_pub = item->is_pub;
    sym->is_resolved = true;
    sym->item_decl = item;
    if (item->as.interface_decl.generic_param_count > 0) {
        oc_sema_validate_generic_params(ctx, item, item->as.interface_decl.generic_params,
                                        item->as.interface_decl.generic_param_count);
        sym->is_generic = true;
    } else {
        sym->type = oc_sema_new_interface_type(ctx, item, item, name->name, name->name, name->name,
                                               ctx->cur_module_prefix, item->is_pub, ctx->source,
                                               ctx->cur_module_scope, NULL, NULL, 0);
        oc_ptrmap_put(&ctx->res->item_types, &ctx->res->arena, item, sym->type);
    }
    insert_top_symbol(ctx, sym);
}

static void pass1_collect_decls(OcSemaCtx *ctx) {
    OcArena *arena = &ctx->res->arena;
    OcTypeTable *tt = &ctx->res->types;

    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        switch (item->kind) {
            case OC_ITEM_IMPORT: {
                OcIdent bind = item->as.import_decl.has_alias
                    ? item->as.import_decl.alias
                    : item->as.import_decl.path[item->as.import_decl.path_count - 1u];
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_IMPORT, bind.name, bind.span);
                sym->type = oc_type_new_module(tt, bind.name);
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                if (ctx->prog != NULL && ctx->cur_mod_index < ctx->prog->module_count) {
                    const OcLoadedModule *lm = &ctx->prog->modules[ctx->cur_mod_index];
                    if (lm->item_import_mod != NULL && lm->item_import_mod[i] < ctx->res->module_scope_count) {
                        size_t dep_idx = lm->item_import_mod[i];
                        sym->module_scope = ctx->res->module_scopes[dep_idx];
                        sym->module_prefix = oc_str_from_cstr(ctx->prog->modules[dep_idx].symbol_prefix);
                    }
                }
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_STRUCT: {
                if (item->as.struct_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.struct_decl.generic_params,
                                                    item->as.struct_decl.generic_param_count);
                    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                         item->as.struct_decl.name.name,
                                                         item->as.struct_decl.name.span);
                    sym->is_pub = item->is_pub;
                    sym->is_generic = true;
                    sym->is_resolved = true;
                    sym->item_decl = item;
                    insert_top_symbol(ctx, sym);
                    break;
                }

                OcStructInfo *info = (OcStructInfo *)oc_arena_alloc_zero(arena, sizeof(OcStructInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.struct_decl.name.name;
                info->base_name = info->name;
                info->mangled_name = info->name;
                info->module_prefix = ctx->cur_module_prefix;
                info->span = item->as.struct_decl.name.span;
                info->item = item;
                info->def_source = ctx->source;
                info->def_module_scope = ctx->cur_module_scope;
                info->type_scope = ctx->cur_module_scope;
                info->is_extern = item->as.struct_decl.is_extern;

                OcType *ty = oc_type_new_struct(tt, info);
                info->self_type = ty;
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_extern = info->is_extern;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_ptrmap_put(&ctx->res->item_types, arena, item, ty);

                if (info->is_extern) {
                    oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_EXTERN_STRUCT, item->span,
                                             OC_STR_LIT(""), info->name);
                }
                break;
            }

            case OC_ITEM_ENUM: {
                if (item->as.enum_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.enum_decl.generic_params,
                                                    item->as.enum_decl.generic_param_count);
                    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                         item->as.enum_decl.name.name,
                                                         item->as.enum_decl.name.span);
                    sym->is_pub = item->is_pub;
                    sym->is_generic = true;
                    sym->is_resolved = true;
                    sym->item_decl = item;
                    insert_top_symbol(ctx, sym);
                    break;
                }

                OcEnumInfo *info = (OcEnumInfo *)oc_arena_alloc_zero(arena, sizeof(OcEnumInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.enum_decl.name.name;
                info->base_name = info->name;
                info->mangled_name = info->name;
                info->module_prefix = ctx->cur_module_prefix;
                info->span = item->as.enum_decl.name.span;
                info->item = item;

                OcType *ty = oc_type_new_enum(tt, info);
                info->self_type = ty;
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_ptrmap_put(&ctx->res->item_types, arena, item, ty);
                break;
            }

            case OC_ITEM_ERROR: {
                OcErrorSetInfo *info = (OcErrorSetInfo *)oc_arena_alloc_zero(arena, sizeof(OcErrorSetInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.error_decl.name.name;
                info->span = item->as.error_decl.name.span;
                info->item = item;
                info->variants = item->as.error_decl.variants;
                info->variant_count = item->as.error_decl.variant_count;

                /* Check duplicate error variants */
                for (size_t a = 0; a < info->variant_count; a++) {
                    for (size_t b = a + 1u; b < info->variant_count; b++) {
                        if (oc_str_eq(info->variants[a].name, info->variants[b].name)) {
                            oc_sema_error(ctx, info->variants[b].span,
                                          "duplicate error variant '" OC_STR_FMT "' in error set '" OC_STR_FMT "'",
                                          OC_STR_ARG(info->variants[b].name), OC_STR_ARG(info->name));
                        }
                    }
                }

                OcType *ty = oc_type_new_error_set(tt, info);
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_ptrmap_put(&ctx->res->item_types, arena, item, ty);
                break;
            }

            case OC_ITEM_INTERFACE:
                oc_sema_collect_interface(ctx, item);
                break;

            case OC_ITEM_IMPL:
                oc_sema_collect_impl(ctx, item);
                break;

            case OC_ITEM_TYPE_ALIAS: {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                     item->as.type_alias.name.name,
                                                     item->as.type_alias.name.span);
                sym->is_pub = item->is_pub;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_CONST: {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_CONST,
                                                     item->as.const_decl.name.name,
                                                     item->as.const_decl.name.span);
                sym->is_pub = item->is_pub;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_FN:
            case OC_ITEM_EXTERN_FN: {
                if (item->as.fn_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.fn_decl.generic_params,
                                                    item->as.fn_decl.generic_param_count);
                }
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_FN,
                                                     item->as.fn_decl.name.name,
                                                     item->as.fn_decl.name.span);
                sym->is_pub = item->is_pub;
                sym->is_extern = (item->kind == OC_ITEM_EXTERN_FN);
                sym->is_generic = (item->as.fn_decl.generic_param_count > 0);
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);

                if (sym->is_extern) {
                    OcStrBuf det;
                    oc_strbuf_init(&det);
                    oc_strbuf_push_cstr(&det, "extern");
                    if (item->as.fn_decl.abi.len > 0) {
                        oc_strbuf_push_char(&det, ' ');
                        oc_strbuf_push_str(&det, item->as.fn_decl.abi);
                    }
                    oc_strbuf_push_cstr(&det, " fn ");
                    oc_strbuf_push_str(&det, sym->name);
                    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&det), det.len);
                    OcStr detail = copy != NULL ? oc_str_from_parts(copy, det.len) : sym->name;
                    oc_strbuf_free(&det);
                    oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_EXTERN_FN, item->span,
                                             OC_STR_LIT(""), detail);
                }
                break;
            }
        }
    }

    /* `@derive(...)` impls are generated once every declaration of the module is known */
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind == OC_ITEM_STRUCT || item->kind == OC_ITEM_ENUM ||
            item->kind == OC_ITEM_FN || item->kind == OC_ITEM_CONST) {
            for (size_t a = 0; a < item->attr_count; a++) {
                if (oc_str_eq_cstr(item->attrs[a].name.name, "derive")) {
                    oc_sema_collect_derives(ctx, item);
                    break;
                }
            }
        }
    }
}

void oc_sema_check_struct_attrs(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info) {
    for (size_t i = 0; i < item->attr_count; i++) {
        const OcAttr *attr = &item->attrs[i];
        if (oc_str_eq_cstr(attr->name.name, "packed")) {
            if (attr->arg_count != 0) {
                oc_sema_error(ctx, attr->span, "'@packed' does not accept arguments");
            }
            info->is_packed = true;
        } else if (oc_str_eq_cstr(attr->name.name, "align")) {
            if (attr->arg_count != 1u) {
                oc_sema_error(ctx, attr->span, "'@align' expects exactly 1 integer argument");
                continue;
            }
            OcConstVal cv;
            OcType *ct = NULL;
            if (!oc_sema_eval_const_expr(ctx, attr->args[0], ctx->res->types.ty_usize, &cv, &ct) ||
                cv.kind != OC_CONST_INT || cv.is_negative ||
                cv.u64_val == 0 || !oc_is_power_of_two((size_t)cv.u64_val)) {
                oc_sema_error(ctx, attr->args[0]->span,
                              "'@align' argument must be a power-of-two positive integer");
                continue;
            }
            info->explicit_align = cv.u64_val;
        } else if (oc_str_eq_cstr(attr->name.name, "derive")) {
            /* Handled in pass 1 (oc_sema_collect_derives) */
        } else {
            oc_sema_warning(ctx, attr->span, "unknown attribute '@" OC_STR_FMT "'",
                            OC_STR_ARG(attr->name.name));
        }
    }
}

OcType *oc_sema_resolve_fn_signature(OcSemaCtx *ctx, const OcItem *fn_item,
                                     OcStructInfo *owner_struct,
                                     OcSelfKind *out_self_kind) {
    OcArena *arena = &ctx->res->arena;
    OcTypeTable *tt = &ctx->res->types;
    size_t pc = fn_item->as.fn_decl.param_count;

    if (out_self_kind != NULL) *out_self_kind = OC_SELF_NONE;

    /* Count non-self params for OcType fn_type (methods store non-self params in fn_type) */
    size_t sig_param_count = 0;
    for (size_t i = 0; i < pc; i++) {
        const OcParam *p = &fn_item->as.fn_decl.params[i];
        if (p->is_self) {
            if (owner_struct == NULL && !ctx->sig_allows_self) {
                oc_sema_error(ctx, p->span, "'self' parameter is only allowed in methods");
            } else if (i != 0) {
                oc_sema_error(ctx, p->span, "'self' must be the first parameter of a method");
            } else {
                if (out_self_kind != NULL) *out_self_kind = p->self_kind;
            }
        } else {
            sig_param_count++;
        }
    }

    /* Check duplicate parameter names */
    for (size_t i = 0; i < pc; i++) {
        for (size_t j = i + 1u; j < pc; j++) {
            if (!oc_str_eq_cstr(fn_item->as.fn_decl.params[i].name.name, "_") &&
                oc_str_eq(fn_item->as.fn_decl.params[i].name.name,
                          fn_item->as.fn_decl.params[j].name.name)) {
                oc_sema_error(ctx, fn_item->as.fn_decl.params[j].span,
                              "duplicate parameter '" OC_STR_FMT "'",
                              OC_STR_ARG(fn_item->as.fn_decl.params[j].name.name));
            }
        }
    }

    OcType **param_types = NULL;
    if (sig_param_count > 0) {
        param_types = OC_ARENA_NEW_ARRAY(arena, OcType *, sig_param_count);
        OC_ASSERT(param_types != NULL);
        size_t k = 0;
        for (size_t i = 0; i < pc; i++) {
            const OcParam *p = &fn_item->as.fn_decl.params[i];
            if (!p->is_self) {
                param_types[k++] = oc_sema_resolve_type(ctx, p->type);
            }
        }
    }

    OcType *ret_ty = fn_item->as.fn_decl.ret_type != NULL
        ? oc_sema_resolve_type(ctx, fn_item->as.fn_decl.ret_type)
        : tt->ty_void;

    return oc_type_fn(tt, param_types, sig_param_count, ret_ty);
}

void oc_sema_check_field_defaults(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info) {
    for (size_t f = 0; f < info->field_count && f < item->as.struct_decl.field_count; f++) {
        const OcExpr *dv = item->as.struct_decl.fields[f].default_value;
        if (dv == NULL) continue;
        OcType *fty = info->fields[f].type;
        if (!oc_type_is_error(fty) && oc_type_is_owning(fty)) {
            oc_sema_error(ctx, dv->span,
                          "field '" OC_STR_FMT "' of owning type '%s' cannot have a default value",
                          OC_STR_ARG(info->fields[f].name),
                          oc_type_to_cstr(&ctx->res->arena, fty));
            continue;
        }
        OcExprInfo di = oc_sema_check_expr_rvalue(ctx, dv, fty);
        if (oc_sema_check_coerce(ctx, dv, &di, fty, "field default")) {
            (void)oc_sema_check_field_default_const(ctx, dv, info->fields[f].name);
        }
    }
}

void oc_sema_populate_struct_members(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info) {
    OcArena *arena = &ctx->res->arena;
    oc_sema_check_struct_attrs(ctx, item, info);

    size_t fc = item->as.struct_decl.field_count;
    if (fc > 0) {
        info->fields = OC_ARENA_NEW_ARRAY(arena, OcStructFieldInfo, fc);
        OC_ASSERT(info->fields != NULL);
        info->field_count = fc;
        for (size_t f = 0; f < fc; f++) {
            const OcStructField *af = &item->as.struct_decl.fields[f];
            for (size_t prev = 0; prev < f; prev++) {
                if (oc_str_eq(info->fields[prev].name, af->name.name)) {
                    oc_sema_error(ctx, af->name.span,
                                  "duplicate field '" OC_STR_FMT "' in struct '" OC_STR_FMT "'",
                                  OC_STR_ARG(af->name.name), OC_STR_ARG(info->name));
                }
            }
            info->fields[f] = (OcStructFieldInfo){
                .name = af->name.name,
                .span = af->span,
                .type = oc_sema_resolve_type(ctx, af->type),
                .offset = 0,
                .default_value = af->default_value,
                /* C-layout `extern struct` fields are always public */
                .is_pub = af->is_pub || item->as.struct_decl.is_extern
            };
        }
    }
    info->members_ready = true;

    size_t mc = item->as.struct_decl.method_count;
    if (mc > 0) {
        info->methods = OC_ARENA_NEW_ARRAY(arena, OcMethodInfo, mc);
        OC_ASSERT(info->methods != NULL);
        info->method_count = mc;
        for (size_t m = 0; m < mc; m++) {
            const OcItem *mi = item->as.struct_decl.methods[m];
            OcStr mname = mi->as.fn_decl.name.name;
            for (size_t prev = 0; prev < m; prev++) {
                if (oc_str_eq(info->methods[prev].name, mname)) {
                    oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                  "duplicate method '" OC_STR_FMT "' in struct '" OC_STR_FMT "'",
                                  OC_STR_ARG(mname), OC_STR_ARG(info->name));
                }
            }
            if (mi->as.fn_decl.generic_param_count > 0) {
                if (oc_str_eq_cstr(mname, "deinit")) {
                    oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                  "method 'deinit' cannot be generic");
                }
                oc_sema_validate_generic_params(ctx, mi,
                                                mi->as.fn_decl.generic_params,
                                                mi->as.fn_decl.generic_param_count);
                OcSelfKind sk = OC_SELF_NONE;
                if (mi->as.fn_decl.param_count > 0 && mi->as.fn_decl.params[0].is_self) {
                    sk = mi->as.fn_decl.params[0].self_kind;
                }
                info->methods[m] = (OcMethodInfo){
                    .name = mname,
                    .span = mi->span,
                    .item = mi,
                    .fn_type = NULL,
                    .self_kind = sk,
                    .is_pub = mi->is_pub,
                    .is_generic = true
                };
                continue;
            }
            OcSelfKind sk = OC_SELF_NONE;
            OcType *mty = oc_sema_resolve_fn_signature(ctx, mi, info, &sk);
            if (oc_str_eq_cstr(mname, "deinit")) {
                if (sk != OC_SELF_TAKE) {
                    oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                  "method 'deinit' must take 'take self' as its receiver");
                }
                if (mty != NULL && mty->kind == OC_TY_FN && mty->as.fn_type.param_count != 0u) {
                    oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                  "method 'deinit' cannot take extra parameters");
                }
                if (mty != NULL && mty->kind == OC_TY_FN &&
                    !oc_type_is_error(mty->as.fn_type.ret_type) &&
                    mty->as.fn_type.ret_type->kind != OC_TY_VOID) {
                    oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                  "method 'deinit' must return 'void'");
                }
            }
            info->methods[m] = (OcMethodInfo){
                .name = mname,
                .span = mi->span,
                .item = mi,
                .fn_type = mty,
                .self_kind = sk,
                .is_pub = mi->is_pub,
                .is_generic = false
            };
            oc_ptrmap_put(&ctx->res->item_types, arena, mi, mty);
        }
    }
}

void oc_sema_populate_enum_variants(OcSemaCtx *ctx, const OcItem *item, OcEnumInfo *info) {
    OcArena *arena = &ctx->res->arena;
    size_t vc = item->as.enum_decl.variant_count;
    if (vc > 0) {
        info->variants = OC_ARENA_NEW_ARRAY(arena, OcEnumVariantInfo, vc);
        OC_ASSERT(info->variants != NULL);
        info->variant_count = vc;
        for (size_t v = 0; v < vc; v++) {
            const OcEnumVariant *av = &item->as.enum_decl.variants[v];
            for (size_t prev = 0; prev < v; prev++) {
                if (oc_str_eq(info->variants[prev].name, av->name.name)) {
                    oc_sema_error(ctx, av->name.span,
                                  "duplicate variant '" OC_STR_FMT "' in enum '" OC_STR_FMT "'",
                                  OC_STR_ARG(av->name.name), OC_STR_ARG(info->name));
                }
            }
            OcType **ptypes = NULL;
            if (av->payload_count > 0) {
                info->has_payloads = true;
                ptypes = OC_ARENA_NEW_ARRAY(arena, OcType *, av->payload_count);
                OC_ASSERT(ptypes != NULL);
                for (size_t p = 0; p < av->payload_count; p++) {
                    ptypes[p] = oc_sema_resolve_type(ctx, av->payload_types[p]);
                }
            }
            info->variants[v] = (OcEnumVariantInfo){
                .name = av->name.name,
                .span = av->span,
                .payload_types = ptypes,
                .payload_count = av->payload_count,
                .tag_value = (uint32_t)v
            };
        }
    }
    info->members_ready = true;
}

/* Checks a top-level constant's initializer in its module scope and records its type and value */
static void resolve_const_item(OcSemaCtx *ctx, OcSymbol *sym) {
    OcTypeTable *tt = &ctx->res->types;
    const OcItem *item = sym->item_decl;
    const OcExpr *value = item->as.const_decl.value;
    OcScope *saved_scope = ctx->scope;
    ctx->scope = ctx->cur_module_scope;
    sym->is_resolving = true;

    OcType *ann_ty = item->as.const_decl.type_ann != NULL
        ? oc_sema_resolve_type(ctx, item->as.const_decl.type_ann)
        : NULL;
    OcExprInfo init_info = oc_sema_check_expr_rvalue(ctx, value, ann_ty);
    OcType *final_ty = NULL;
    if (ann_ty != NULL) {
        oc_sema_check_coerce(ctx, value, &init_info, ann_ty, "constant declaration");
        final_ty = ann_ty;
    } else {
        final_ty = oc_sema_default_type(ctx, init_info.type);
        if (final_ty->kind == OC_TY_NULL) {
            oc_sema_error(ctx, value->span,
                          "cannot infer type of 'null' constant without an explicit optional type");
            final_ty = tt->ty_error;
        }
    }

    if (!oc_type_is_error(final_ty) && oc_type_is_owning(final_ty)) {
        oc_sema_error(ctx, item->as.const_decl.name.span,
                      "constant '" OC_STR_FMT "' cannot have owning type '%s'",
                      OC_STR_ARG(sym->name),
                      oc_type_to_cstr(&ctx->res->arena, final_ty));
    } else if (init_info.is_const) {
        sym->const_val = init_info.const_val;
    } else if (!oc_type_is_error(final_ty)) {
        oc_sema_check_const_initializer(ctx, value, sym->name);
    }
    /* A self-referential cycle has already reported and marked the symbol */
    if (sym->type == NULL || !oc_type_is_error(sym->type)) {
        sym->type = final_ty;
    }
    sym->is_resolving = false;
    sym->is_resolved = true;
    oc_ptrmap_put(&ctx->res->item_types, &ctx->res->arena, item, sym->type);
    ctx->scope = saved_scope;
}

void oc_sema_resolve_const_sym(OcSemaCtx *ctx, OcSymbol *sym) {
    if (sym == NULL || sym->kind != OC_SYM_CONST || sym->is_resolved) return;
    const OcItem *item = sym->item_decl;
    if (item == NULL || item->kind != OC_ITEM_CONST || item->as.const_decl.value == NULL) return;
    /* Constants of other modules were resolved when their module was analyzed */
    if (!oc_str_eq(sym->module_prefix, ctx->cur_module_prefix)) return;
    if (sym->is_resolving) {
        oc_sema_error(ctx, item->as.const_decl.name.span,
                      "constant '" OC_STR_FMT "' depends on its own value", OC_STR_ARG(sym->name));
        sym->type = ctx->res->types.ty_error;
        return;
    }
    /* `comptime` initializers may call functions, so they wait until signatures are known */
    if (!ctx->comptime_consts_ready && item->as.const_decl.value->kind == OC_EXPR_COMPTIME) return;
    resolve_const_item(ctx, sym);
}

/* The root module's `main` is the program entry point: `fn main()` or `fn main() -> i32` */
static void check_main_decl(OcSemaCtx *ctx) {
    if (ctx->prog != NULL && ctx->cur_mod_index != ctx->prog->root_index) return;
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if ((item->kind != OC_ITEM_FN && item->kind != OC_ITEM_EXTERN_FN) ||
            !oc_str_eq_cstr(item->as.fn_decl.name.name, "main")) {
            continue;
        }
        OcSpan span = item->as.fn_decl.name.span;
        if (item->kind == OC_ITEM_EXTERN_FN) {
            oc_sema_error(ctx, span, "the program entry point 'main' cannot be an 'extern' declaration");
            continue;
        }
        if (item->as.fn_decl.generic_param_count > 0) {
            oc_sema_error(ctx, span, "the program entry point 'main' cannot have generic parameters");
            continue;
        }
        if (item->as.fn_decl.param_count > 0) {
            oc_sema_error(ctx, item->as.fn_decl.params[0].name.span,
                          "the program entry point 'main' takes no parameters");
            oc_sema_note(ctx, span, "declare it as 'fn main()' or 'fn main() -> i32'");
        }
        const OcType *fty = oc_sema_item_type(ctx->res, item);
        if (fty == NULL || fty->kind != OC_TY_FN) continue;
        const OcType *ret = fty->as.fn_type.ret_type;
        if (ret != NULL && !oc_type_is_error(ret) && ret->kind != OC_TY_VOID && ret->kind != OC_TY_I32) {
            oc_sema_error(ctx, span,
                          "the program entry point 'main' must return 'i32' (the exit status) or nothing, not '%s'",
                          oc_type_to_cstr(&ctx->res->arena, ret));
        }
    }
}

static void pass2_resolve_signatures(OcSemaCtx *ctx) {
    OcArena *arena = &ctx->res->arena;

    /* 2a: Resolve type aliases */
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind != OC_ITEM_TYPE_ALIAS) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.type_alias.name.name);
        if (sym == NULL || sym->item_decl != item) continue;
        OcType *resolved = resolve_type_alias_sym(ctx, sym);
        oc_ptrmap_put(&ctx->res->item_types, arena, item, resolved);
    }

    /* 2a': Interface declarations and the bounds of generic declarations */
    oc_sema_resolve_interfaces(ctx);

    /* 2b: Resolve structs (fields + method signatures), enums, and functions */
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        switch (item->kind) {
            case OC_ITEM_STRUCT: {
                if (item->as.struct_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.struct_decl.name.name);
                if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                    sym->type->kind != OC_TY_STRUCT) break;
                oc_sema_populate_struct_members(ctx, item, sym->type->as.struct_info);
                break;
            }

            case OC_ITEM_ENUM: {
                if (item->as.enum_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.enum_decl.name.name);
                if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                    sym->type->kind != OC_TY_ENUM) break;
                oc_sema_populate_enum_variants(ctx, item, sym->type->as.enum_info);
                break;
            }

            case OC_ITEM_FN:
            case OC_ITEM_EXTERN_FN: {
                if (item->as.fn_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.fn_decl.name.name);
                if (sym == NULL || sym->item_decl != item) break;
                sym->type = oc_sema_resolve_fn_signature(ctx, item, NULL, NULL);
                sym->is_resolved = true;
                oc_ptrmap_put(&ctx->res->item_types, arena, item, sym->type);
                break;
            }

            default:
                break;
        }
    }

    /* 2c: Validate struct/enum layouts (catches infinite recursive value types!) */
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.struct_decl.name.name);
            if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_STRUCT) {
                uint64_t sz = 0, al = 1;
                if (!oc_type_layout(sym->type, &sz, &al)) {
                    oc_sema_error(ctx, item->as.struct_decl.name.span,
                                  "recursive struct '" OC_STR_FMT "' has infinite size; "
                                  "use a pointer or optional pointer to break the cycle",
                                  OC_STR_ARG(item->as.struct_decl.name.name));
                }
            }
        } else if (item->kind == OC_ITEM_ENUM && item->as.enum_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.enum_decl.name.name);
            if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_ENUM) {
                uint64_t sz = 0, al = 1;
                if (!oc_type_layout(sym->type, &sz, &al)) {
                    oc_sema_error(ctx, item->as.enum_decl.name.span,
                                  "recursive enum '" OC_STR_FMT "' has infinite size; "
                                  "use a pointer to break the cycle",
                                  OC_STR_ARG(item->as.enum_decl.name.name));
                }
            }
        }
    }
    /* 2c': Field defaults are constants of the field's type */
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind != OC_ITEM_STRUCT || item->as.struct_decl.generic_param_count > 0) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.struct_decl.name.name);
        if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_STRUCT) {
            oc_sema_check_field_defaults(ctx, item, sym->type->as.struct_info);
        }
    }

    /* 2c'': Impl headers (coherence, orphan rule) and members (against their interface) */
    oc_sema_resolve_impls(ctx);

    /* 2d: Resolve top-level constants in declaration order, after struct and enum members exist
     * (so struct, enum and `sizeof` constants work). A constant needed earlier, such as an
     * array length in a struct field or a constant declared later, is resolved on first use. */
    ctx->comptime_consts_ready = true;
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind != OC_ITEM_CONST) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.const_decl.name.name);
        if (sym == NULL || sym->item_decl != item) continue;
        oc_sema_resolve_const_sym(ctx, sym);
    }
    ctx->comptime_consts_ready = false;

    check_main_decl(ctx);
}

#define OC_BODY_IN_PROGRESS ((const void *)&oc_body_state_tags[0])
#define OC_BODY_DONE        ((const void *)&oc_body_state_tags[1])
static const char oc_body_state_tags[2] = { 0, 0 };

bool oc_sema_ensure_fn_body_checked_in_scope(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                             OcStructInfo *owner_struct, OcScope *fn_parent_scope) {
    if (fn_item == NULL || fn_type == NULL || fn_type->kind != OC_TY_FN) return true;
    const void *state = oc_ptrmap_get(ctx->body_state, fn_item);
    if (state == OC_BODY_DONE) return true;
    if (state == OC_BODY_IN_PROGRESS) return false;
    oc_ptrmap_put(ctx->body_state, &ctx->res->arena, fn_item, OC_BODY_IN_PROGRESS);

    /* Check with a clean per-function state at `fn_parent_scope`, then restore the caller's */
    OcSemaCtx saved = *ctx;
    ctx->scope = fn_parent_scope != NULL ? fn_parent_scope : ctx->cur_module_scope;
    ctx->locals = NULL;
    ctx->local_count = 0;
    ctx->local_cap = 0;
    oc_flow_init(&ctx->flow);
    ctx->loop_stack = NULL;
    ctx->loop_stack_count = 0;
    ctx->loop_stack_cap = 0;

    oc_sema_check_fn_body(ctx, fn_item, fn_type, owner_struct);

    bool nested_error = ctx->had_error;
    oc_flow_free(&ctx->flow);
    free(ctx->locals);
    for (size_t i = 0; i < ctx->loop_stack_count; i++) {
        oc_flow_free(&ctx->loop_stack[i].break_flow);
        oc_flow_free(&ctx->loop_stack[i].continue_flow);
    }
    free(ctx->loop_stack);
    *ctx = saved;
    ctx->had_error = ctx->had_error || nested_error;

    oc_ptrmap_put(ctx->body_state, &ctx->res->arena, fn_item, OC_BODY_DONE);
    return true;
}

bool oc_sema_ensure_fn_body_checked(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                    OcStructInfo *owner_struct) {
    return oc_sema_ensure_fn_body_checked_in_scope(ctx, fn_item, fn_type, owner_struct,
                                                   ctx->cur_module_scope);
}

static void pass3_check_bodies(OcSemaCtx *ctx) {
    for (size_t i = 0; i < ctx->mod->item_count; i++) {
        const OcItem *item = ctx->mod->items[i];
        if (item->kind == OC_ITEM_FN && item->as.fn_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.fn_decl.name.name);
            if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                sym->type->kind != OC_TY_FN) {
                continue;
            }
            (void)oc_sema_ensure_fn_body_checked(ctx, item, sym->type, NULL);
        } else if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->cur_module_scope, item->as.struct_decl.name.name);
            if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                sym->type->kind != OC_TY_STRUCT) {
                continue;
            }
            OcStructInfo *info = sym->type->as.struct_info;
            for (size_t m = 0; m < info->method_count; m++) {
                if (info->methods[m].is_generic) continue;
                (void)oc_sema_ensure_fn_body_checked(ctx, info->methods[m].item, info->methods[m].fn_type, info);
            }
        }
    }
    oc_sema_check_impl_bodies(ctx);
}

/* The built-in prelude: `Ordering`, `Eq`, `Ord`, `Hash`, `Iterator` and the impls for primitive
 * types. It is analyzed into the root scope, so every module sees it; impl bodies are checked
 * (and lowered) only when used. */
static void load_prelude(OcSemaCtx *ctx) {
    OcStrBuf text;
    oc_strbuf_init(&text);
    oc_sema_prelude_text(&text);
    OcGenModule *gm = oc_sema_compile_generated(ctx, "<prelude>", &text);
    oc_strbuf_free(&text);
    if (gm == NULL) return;

    ctx->mod = &gm->module;
    ctx->source = &gm->source;
    ctx->cur_module_scope = ctx->res->root_scope;
    ctx->scope = ctx->res->root_scope;
    ctx->cur_module_prefix = OC_STR_LIT("core__");
    ctx->cur_mod_index = SIZE_MAX;
    pass1_collect_decls(ctx);
    pass2_resolve_signatures(ctx);

    OcScope *root = ctx->res->root_scope;
    OcSymbol *ord = oc_scope_lookup_local(root, OC_STR_LIT("Ordering"));
    if (ord != NULL) ctx->res->ty_ordering = ord->type;
    OcSymbol *eq = oc_scope_lookup_local(root, OC_STR_LIT("Eq"));
    if (eq != NULL && eq->type != NULL) ctx->res->iface_eq = eq->type->as.iface_info;
    OcSymbol *cmp = oc_scope_lookup_local(root, OC_STR_LIT("Ord"));
    if (cmp != NULL && cmp->type != NULL) ctx->res->iface_ord = cmp->type->as.iface_info;
    OcSymbol *hash = oc_scope_lookup_local(root, OC_STR_LIT("Hash"));
    if (hash != NULL && hash->type != NULL) ctx->res->iface_hash = hash->type->as.iface_info;
    OcSymbol *iter = oc_scope_lookup_local(root, OC_STR_LIT("Iterator"));
    if (iter != NULL) ctx->res->iface_iterator_item = iter->item_decl;

    ctx->mod = NULL;
    ctx->source = NULL;
    ctx->cur_module_scope = NULL;
    ctx->scope = NULL;
    ctx->cur_module_prefix = OC_STR_LIT("");
    ctx->cur_mod_index = 0;
}

/* --- Public Entry Points --- */

static void init_sema_result_base(OcSemaResult *out_result, const OcModule *root_mod) {
    memset(out_result, 0, sizeof(*out_result));
    oc_arena_init(&out_result->arena, OC_ARENA_DEFAULT_BLOCK_SIZE);
    out_result->module = root_mod;

    oc_type_table_init(&out_result->types, &out_result->arena);
    out_result->root_scope = oc_scope_new(&out_result->arena, NULL, OC_SCOPE_ROOT);

    oc_ptrmap_init(&out_result->expr_types, &out_result->arena, 512u);
    oc_ptrmap_init(&out_result->expr_symbols, &out_result->arena, 512u);
    oc_ptrmap_init(&out_result->expr_consts, &out_result->arena, 256u);
    oc_ptrmap_init(&out_result->expr_const_strs, &out_result->arena, 64u);
    oc_ptrmap_init(&out_result->expr_folded, &out_result->arena, 256u);
    oc_ptrmap_init(&out_result->item_types, &out_result->arena, 128u);
    oc_ptrmap_init(&out_result->stmt_types, &out_result->arena, 256u);
    oc_ptrmap_init(&out_result->impl_fn_owner, &out_result->arena, 128u);
    oc_ptrmap_init(&out_result->method_calls, &out_result->arena, 128u);
    oc_ptrmap_init(&out_result->op_calls, &out_result->arena, 64u);
    oc_ptrmap_init(&out_result->dyn_coercions, &out_result->arena, 64u);
    oc_ptrmap_init(&out_result->for_iters, &out_result->arena, 32u);
    oc_ptrmap_init(&out_result->derive_origins, &out_result->arena, 32u);
}

bool oc_sema_analyze(const OcModule *mod, OcDiagEngine *diag, OcSemaResult *out_result) {
    OC_ASSERT(mod != NULL);
    OC_ASSERT(out_result != NULL);

    init_sema_result_base(out_result, mod);
    out_result->module_scope = oc_scope_new(&out_result->arena, out_result->root_scope, OC_SCOPE_MODULE);

    OcSemaCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod = mod;
    ctx.source = mod->source;
    ctx.diag = diag;
    ctx.res = out_result;
    ctx.cur_module_scope = out_result->module_scope;
    ctx.scope = out_result->module_scope;
    OcPtrMap body_state;
    oc_ptrmap_init(&body_state, &out_result->arena, 256u);
    ctx.body_state = &body_state;
    OcGenericCache generic_cache = { 0 };
    OcInstStack inst_stack = { 0 };
    ctx.generic_cache = &generic_cache;
    ctx.inst_stack = &inst_stack;
    oc_flow_init(&ctx.flow);

    predeclare_primitives(&ctx);
    load_prelude(&ctx);
    ctx.mod = mod;
    ctx.source = mod->source;
    ctx.cur_module_scope = out_result->module_scope;
    ctx.scope = out_result->module_scope;
    pass1_collect_decls(&ctx);
    pass2_resolve_signatures(&ctx);
    pass3_check_bodies(&ctx);

    oc_generic_cache_free(&generic_cache);
    oc_flow_free(&ctx.flow);
    free(ctx.locals);
    for (size_t i = 0; i < ctx.loop_stack_count; i++) {
        oc_flow_free(&ctx.loop_stack[i].break_flow);
        oc_flow_free(&ctx.loop_stack[i].continue_flow);
    }
    free(ctx.loop_stack);

    out_result->ok = !ctx.had_error;
    return out_result->ok;
}

bool oc_sema_analyze_program(const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *out_result) {
    OC_ASSERT(prog != NULL && prog->module_count > 0 && out_result != NULL);

    const OcModule *root_mod = &prog->modules[prog->root_index].ast;
    init_sema_result_base(out_result, root_mod);

    out_result->module_scope_count = prog->module_count;
    out_result->module_scopes = OC_ARENA_NEW_ARRAY(&out_result->arena, OcScope *, prog->module_count);
    OC_ASSERT(out_result->module_scopes != NULL);
    for (size_t m = 0; m < prog->module_count; m++) {
        out_result->module_scopes[m] = oc_scope_new(&out_result->arena, out_result->root_scope, OC_SCOPE_MODULE);
    }
    out_result->module_scope = out_result->module_scopes[prog->root_index];

    OcSemaCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.prog = prog;
    ctx.diag = diag;
    ctx.res = out_result;
    OcPtrMap body_state;
    oc_ptrmap_init(&body_state, &out_result->arena, 256u);
    ctx.body_state = &body_state;
    OcGenericCache generic_cache = { 0 };
    OcInstStack inst_stack = { 0 };
    ctx.generic_cache = &generic_cache;
    ctx.inst_stack = &inst_stack;
    oc_flow_init(&ctx.flow);
    predeclare_primitives(&ctx);
    load_prelude(&ctx);

    /* Analyze modules in topological order (dependencies before dependents) */
    for (size_t m = 0; m < prog->module_count; m++) {
        ctx.cur_mod_index = m;
        ctx.mod = &prog->modules[m].ast;
        ctx.source = prog->modules[m].source;
        ctx.cur_module_scope = out_result->module_scopes[m];
        ctx.scope = ctx.cur_module_scope;
        ctx.cur_module_prefix = oc_str_from_cstr(prog->modules[m].symbol_prefix);

        pass1_collect_decls(&ctx);
        pass2_resolve_signatures(&ctx);
        pass3_check_bodies(&ctx);
    }

    oc_generic_cache_free(&generic_cache);
    oc_flow_free(&ctx.flow);
    free(ctx.locals);
    for (size_t i = 0; i < ctx.loop_stack_count; i++) {
        oc_flow_free(&ctx.loop_stack[i].break_flow);
        oc_flow_free(&ctx.loop_stack[i].continue_flow);
    }
    free(ctx.loop_stack);

    out_result->ok = !ctx.had_error;
    return out_result->ok;
}

void oc_sema_result_destroy(OcSemaResult *res) {
    if (res == NULL) return;
    free(res->inst_fns);
    free(res->unsafe_entries);
    free(res->impls);
    free(res->vtables);
    for (size_t i = 0; i < res->gen_module_count; i++) {
        OcGenModule *gm = res->gen_modules[i];
        oc_module_destroy(&gm->module);
        oc_token_list_free(&gm->tokens);
        oc_source_free(&gm->source);
        free(gm);
    }
    free(res->gen_modules);
    oc_arena_destroy(&res->arena);
    memset(res, 0, sizeof(*res));
}

const OcType *oc_sema_expr_type(const OcSemaResult *res, const OcExpr *expr) {
    if (res == NULL || expr == NULL) return NULL;
    return (const OcType *)oc_ptrmap_get(&res->expr_types, expr);
}

const OcSymbol *oc_sema_expr_symbol(const OcSemaResult *res, const OcExpr *expr) {
    if (res == NULL || expr == NULL) return NULL;
    return (const OcSymbol *)oc_ptrmap_get(&res->expr_symbols, expr);
}

const OcType *oc_sema_item_type(const OcSemaResult *res, const OcItem *item) {
    if (res == NULL || item == NULL) return NULL;
    return (const OcType *)oc_ptrmap_get(&res->item_types, item);
}

const OcType *oc_sema_stmt_type(const OcSemaResult *res, const OcStmt *stmt) {
    if (res == NULL || stmt == NULL) return NULL;
    return (const OcType *)oc_ptrmap_get(&res->stmt_types, stmt);
}

bool oc_sema_expr_const_u64(const OcSemaResult *res, const OcExpr *expr, uint64_t *out_val) {
    if (res == NULL || expr == NULL) return false;
    const uint64_t *p = (const uint64_t *)oc_ptrmap_get(&res->expr_consts, expr);
    if (p == NULL) return false;
    if (out_val != NULL) *out_val = *p;
    return true;
}

bool oc_sema_expr_const_str(const OcSemaResult *res, const OcExpr *expr, OcStr *out_val) {
    if (res == NULL || expr == NULL) return false;
    const OcStr *p = (const OcStr *)oc_ptrmap_get(&res->expr_const_strs, expr);
    if (p == NULL) return false;
    if (out_val != NULL) *out_val = *p;
    return true;
}

const OcMethodCall *oc_sema_method_call(const OcSemaResult *res, const OcExpr *call_expr) {
    if (res == NULL || call_expr == NULL) return NULL;
    return (const OcMethodCall *)oc_ptrmap_get(&res->method_calls, call_expr);
}

const OcOpCall *oc_sema_op_call(const OcSemaResult *res, const OcExpr *bin_expr) {
    if (res == NULL || bin_expr == NULL) return NULL;
    return (const OcOpCall *)oc_ptrmap_get(&res->op_calls, bin_expr);
}

const OcVtableInfo *oc_sema_dyn_coercion(const OcSemaResult *res, const OcExpr *expr) {
    if (res == NULL || expr == NULL) return NULL;
    return (const OcVtableInfo *)oc_ptrmap_get(&res->dyn_coercions, expr);
}

const OcForIter *oc_sema_for_iter(const OcSemaResult *res, const OcStmt *for_stmt) {
    if (res == NULL || for_stmt == NULL) return NULL;
    return (const OcForIter *)oc_ptrmap_get(&res->for_iters, for_stmt);
}

bool oc_sema_comptime_if_taken(const OcSemaResult *res, const OcStmt *stmt) {
    if (res == NULL || stmt == NULL) return false;
    const uint64_t *p = (const uint64_t *)oc_ptrmap_get(&res->expr_consts, stmt);
    return p != NULL && *p != 0u;
}

static void format_unsafe_ops(uint32_t flags, OcStrBuf *out) {
    if (flags == OC_UNSAFE_OP_NONE) {
        oc_strbuf_push_cstr(out, "none");
        return;
    }
    bool first = true;
    struct {
        uint32_t bit;
        const char *label;
    } ops[] = {
        { OC_UNSAFE_OP_EXTERN_CALL, "extern-call" },
        { OC_UNSAFE_OP_RAW_DEREF,   "raw-ptr-deref" },
        { OC_UNSAFE_OP_RAW_INDEX,   "raw-ptr-index" },
        { OC_UNSAFE_OP_PTR_ARITH,   "ptr-arith" },
        { OC_UNSAFE_OP_PTR_CAST,    "unchecked-cast" }
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(ops); i++) {
        if ((flags & ops[i].bit) != 0u) {
            if (!first) oc_strbuf_push_cstr(out, ", ");
            oc_strbuf_push_cstr(out, ops[i].label);
            first = false;
        }
    }
}

void oc_sema_format_unsafe_audit(const OcSemaResult *res, OcStrBuf *out) {
    OC_ASSERT(res != NULL);
    OC_ASSERT(out != NULL);

    const OcSourceFile *src = res->module != NULL ? res->module->source : NULL;
    size_t block_count = 0;
    size_t extern_count = 0;
    for (size_t i = 0; i < res->unsafe_count; i++) {
        if (res->unsafe_entries[i].kind == OC_UNSAFE_BLOCK) {
            block_count++;
        } else {
            extern_count++;
        }
    }

    oc_strbuf_push_fmt(out, "Unsafe Audit: %s (%zu unsafe block%s, %zu extern %s)\n",
                       src != NULL ? src->path : "<module>",
                       block_count, block_count == 1u ? "" : "s",
                       extern_count, extern_count == 1u ? "boundary" : "boundaries");

    for (size_t i = 0; i < res->unsafe_count; i++) {
        const OcUnsafeEntry *e = &res->unsafe_entries[i];
        const OcSourceFile *esrc = e->source != NULL ? e->source : src;
        OcLineCol lc = esrc != NULL ? oc_source_line_col(esrc, e->span.start)
                                    : (OcLineCol){ .line = 0, .col = 0 };
        oc_strbuf_push_fmt(out, "  %s:%" PRIu32 ":%" PRIu32 " ",
                           esrc != NULL ? esrc->path : "<module>", lc.line, lc.col);
        switch (e->kind) {
            case OC_UNSAFE_BLOCK:
                oc_strbuf_push_fmt(out, "[unsafe block] in fn '" OC_STR_FMT "' (ops: ",
                                   OC_STR_ARG(e->enclosing_fn));
                format_unsafe_ops(e->op_flags, out);
                oc_strbuf_push_cstr(out, ")\n");
                break;
            case OC_UNSAFE_EXTERN_FN:
                oc_strbuf_push_fmt(out, "[extern fn] " OC_STR_FMT "\n",
                                   OC_STR_ARG(e->detail));
                break;
            case OC_UNSAFE_EXTERN_STRUCT:
                oc_strbuf_push_fmt(out, "[extern struct] " OC_STR_FMT "\n",
                                   OC_STR_ARG(e->detail));
                break;
        }
    }
}

void oc_sema_print_unsafe_audit(const OcSemaResult *res, FILE *stream) {
    OC_ASSERT(res != NULL);
    OC_ASSERT(stream != NULL);
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_sema_format_unsafe_audit(res, &buf);
    fwrite(oc_strbuf_cstr(&buf), 1u, buf.len, stream);
    oc_strbuf_free(&buf);
}
