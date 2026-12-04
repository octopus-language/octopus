#include "sema/sema_internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* --- Cache & Instantiation Stack Helpers --- */

void oc_generic_cache_free(OcGenericCache *cache) {
    if (cache == NULL) return;
    free(cache->entries);
    cache->entries = NULL;
    cache->count = 0;
    cache->cap = 0;
    oc_hash_index_free(&cache->index);
}

static uint64_t hash_type_structural(const OcType *t) {
    if (t == NULL) return 0u;
    uint64_t h = oc_hash_u64((uint64_t)t->kind);
    switch (t->kind) {
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_SLICE:
        case OC_TY_DYN_PTR:
            h = oc_hash_combine(h, t->as.ptr.is_mut ? 1u : 0u);
            return oc_hash_combine(h, oc_hash_ptr(t->as.ptr.elem));
        case OC_TY_ARRAY:
            h = oc_hash_combine(h, oc_hash_u64(t->as.array.len));
            return oc_hash_combine(h, oc_hash_ptr(t->as.array.elem));
        case OC_TY_OPTIONAL:
            return oc_hash_combine(h, oc_hash_ptr(t->as.optional.inner));
        case OC_TY_ERROR_UNION:
            h = oc_hash_combine(h, oc_hash_ptr(t->as.error_union.ok_type));
            return oc_hash_combine(h, oc_hash_ptr(t->as.error_union.err_type));
        case OC_TY_FN:
            h = oc_hash_combine(h, oc_hash_ptr(t->as.fn_type.ret_type));
            h = oc_hash_combine(h, (uint64_t)t->as.fn_type.param_count);
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                h = oc_hash_combine(h, oc_hash_ptr(t->as.fn_type.params[i]));
            }
            return h;
        case OC_TY_RANGE:
            h = oc_hash_combine(h, t->as.range.inclusive ? 1u : 0u);
            return oc_hash_combine(h, oc_hash_ptr(t->as.range.elem));
        case OC_TY_STRUCT:
            return oc_hash_combine(h, oc_hash_ptr(t->as.struct_info));
        case OC_TY_ENUM:
            return oc_hash_combine(h, oc_hash_ptr(t->as.enum_info));
        case OC_TY_ERROR_SET:
            return oc_hash_combine(h, oc_hash_ptr(t->as.error_set_info));
        case OC_TY_INTERFACE:
            return oc_hash_combine(h, oc_hash_ptr(t->as.iface_info));
        case OC_TY_MODULE:
            return oc_hash_combine(h, oc_str_hash(t->as.module_name));
        default:
            return h;
    }
}

static uint64_t hash_generic_key(const OcItem *tmpl, const OcStructInfo *owner_struct,
                                 const OcGenericArgVal *args, size_t arg_count) {
    uint64_t h = oc_hash_combine(oc_hash_ptr(tmpl), oc_hash_ptr(owner_struct));
    h = oc_hash_combine(h, (uint64_t)arg_count);
    for (size_t i = 0; i < arg_count; i++) {
        const OcGenericArgVal *a = &args[i];
        h = oc_hash_combine(h, a->is_const ? 1u : 0u);
        h = oc_hash_combine(h, hash_type_structural(a->type));
        if (a->is_const) {
            h = oc_hash_combine(h, (uint64_t)a->const_val.kind);
            switch (a->const_val.kind) {
                case OC_CONST_INT:
                    h = oc_hash_combine(h, a->const_val.is_negative ? 1u : 0u);
                    h = oc_hash_combine(h, oc_hash_u64(a->const_val.u64_val));
                    break;
                case OC_CONST_BOOL:
                    h = oc_hash_combine(h, a->const_val.bool_val ? 1u : 0u);
                    break;
                case OC_CONST_STR:
                    h = oc_hash_combine(h, oc_str_hash(a->const_val.str_val));
                    break;
                default:
                    break;
            }
        }
    }
    return h;
}

static bool generic_arg_val_eq(const OcGenericArgVal *a, const OcGenericArgVal *b) {
    if (a->is_const != b->is_const) return false;
    if (!a->is_const) {
        return oc_type_eq(a->type, b->type);
    }
    if (!oc_type_eq(a->type, b->type)) return false;
    if (a->const_val.kind != b->const_val.kind) return false;
    switch (a->const_val.kind) {
        case OC_CONST_INT:
            return a->const_val.is_negative == b->const_val.is_negative &&
                   a->const_val.u64_val == b->const_val.u64_val;
        case OC_CONST_BOOL:
            return a->const_val.bool_val == b->const_val.bool_val;
        case OC_CONST_STR:
            return oc_str_eq(a->const_val.str_val, b->const_val.str_val);
        default:
            return true;
    }
}

OcGenericInstEntry *oc_generic_cache_find(OcGenericCache *cache, const OcItem *tmpl,
                                      const OcStructInfo *owner_struct,
                                      const OcGenericArgVal *args, size_t arg_count) {
    if (cache == NULL || cache->index.cap == 0u) return NULL;
    uint64_t h = hash_generic_key(tmpl, owner_struct, args, arg_count);
    size_t mask = cache->index.cap - 1u;
    for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
        OcHashIndexSlot sl = cache->index.slots[pos];
        if (sl.index_plus_1 == 0u) break;
        if (sl.hash != h) continue;
        OcGenericInstEntry *e = &cache->entries[sl.index_plus_1 - 1u];
        if (e->template_item != tmpl || e->owner_struct != owner_struct ||
            e->arg_count != arg_count) {
            continue;
        }
        bool match = true;
        for (size_t j = 0; j < arg_count; j++) {
            if (!generic_arg_val_eq(&e->args[j], &args[j])) {
                match = false;
                break;
            }
        }
        if (match) return e;
    }
    return NULL;
}

OcGenericInstEntry *oc_generic_cache_insert(OcGenericCache *cache, OcArena *arena,
                                        const OcItem *tmpl, const OcStructInfo *owner_struct,
                                        const OcGenericArgVal *args, size_t arg_count) {
    if (cache->count >= cache->cap) {
        size_t nc = cache->cap == 0 ? 32u : cache->cap * 2u;
        OcGenericInstEntry *next = (OcGenericInstEntry *)realloc(
            cache->entries, nc * sizeof(OcGenericInstEntry));
        OC_ASSERT(next != NULL);
        cache->entries = next;
        cache->cap = nc;
    }
    OcGenericArgVal *arg_copy = NULL;
    if (arg_count > 0) {
        arg_copy = OC_ARENA_NEW_ARRAY(arena, OcGenericArgVal, arg_count);
        OC_ASSERT(arg_copy != NULL);
        memcpy(arg_copy, args, arg_count * sizeof(OcGenericArgVal));
    }
    size_t idx = cache->count++;
    OcGenericInstEntry *e = &cache->entries[idx];
    memset(e, 0, sizeof(*e));
    e->template_item = tmpl;
    e->owner_struct = owner_struct;
    e->args = arg_copy;
    e->arg_count = arg_count;
    oc_hash_index_insert(&cache->index, hash_generic_key(tmpl, owner_struct, arg_copy, arg_count), idx);
    return e;
}

void oc_sema_record_inst_fn(OcSemaCtx *ctx, const OcItem *item, const OcStructInfo *owner_struct,
                            const OcSourceFile *source, OcScope *mod_scope, OcStr mod_prefix) {
    OcSemaResult *res = ctx->env->res;
    if (oc_ptrmap_get(&ctx->env->inst_fn_seen, item) != NULL) {
        return;
    }
    oc_ptrmap_put(&ctx->env->inst_fn_seen, &res->arena, item, item);
    if (res->inst_fn_count >= res->inst_fn_cap) {
        size_t nc = res->inst_fn_cap == 0 ? 32u : res->inst_fn_cap * 2u;
        OcInstFnEntry *next = (OcInstFnEntry *)realloc(res->inst_fns, nc * sizeof(OcInstFnEntry));
        OC_ASSERT(next != NULL);
        res->inst_fns = next;
        res->inst_fn_cap = nc;
    }
    res->inst_fns[res->inst_fn_count++] = (OcInstFnEntry){
        .item = item,
        .owner_struct = owner_struct,
        .source = source,
        .mod_scope = mod_scope,
        .mod_prefix = mod_prefix
    };
}

bool oc_sema_inst_stack_push(OcSemaCtx *ctx, OcSpan use_span, const char *desc) {
    if (ctx->env->inst_stack.count >= OC_MAX_GENERIC_DEPTH) {
        oc_sema_error(ctx, use_span,
                      "generic instantiation depth limit (%u) exceeded while instantiating '%s'",
                      OC_MAX_GENERIC_DEPTH, desc);
        return false;
    }
    ctx->env->inst_stack.frames[ctx->env->inst_stack.count++] = (OcInstStackFrame){
        .source = ctx->mod.source,
        .span = use_span,
        .desc = desc
    };
    return true;
}

void oc_sema_inst_stack_pop(OcSemaCtx *ctx) {
    if (ctx->env->inst_stack.count > 0) {
        ctx->env->inst_stack.count--;
    }
}

/* --- Display & Mangling Helpers --- */

static void format_const_arg_display(const OcConstVal *cv, OcStrBuf *out) {
    if (cv->kind == OC_CONST_BOOL) {
        oc_strbuf_push_cstr(out, cv->bool_val ? "true" : "false");
    } else if (cv->kind == OC_CONST_INT) {
        if (cv->is_negative) {
            oc_strbuf_push_fmt(out, "%" PRId64, cv->i64_val);
        } else {
            oc_strbuf_push_fmt(out, "%" PRIu64, cv->u64_val);
        }
    } else {
        oc_strbuf_push_cstr(out, "?");
    }
}

static void format_const_arg_mangled(const OcConstVal *cv, OcStrBuf *out) {
    if (cv->kind == OC_CONST_BOOL) {
        oc_strbuf_push_cstr(out, cv->bool_val ? "true" : "false");
    } else if (cv->kind == OC_CONST_INT) {
        if (cv->is_negative) {
            oc_strbuf_push_fmt(out, "n%" PRIu64, cv->u64_val);
        } else {
            oc_strbuf_push_fmt(out, "%" PRIu64, cv->u64_val);
        }
    } else {
        oc_strbuf_push_cstr(out, "c");
    }
}

void oc_sema_mangle_type(const OcType *t, OcStrBuf *out) {
    if (t == NULL) {
        oc_strbuf_push_cstr(out, "err");
        return;
    }
    switch (t->kind) {
        case OC_TY_VOID:      oc_strbuf_push_cstr(out, "void"); break;
        case OC_TY_NORETURN:  oc_strbuf_push_cstr(out, "noreturn"); break;
        case OC_TY_BOOL:      oc_strbuf_push_cstr(out, "bool"); break;
        case OC_TY_STR:       oc_strbuf_push_cstr(out, "str"); break;
        case OC_TY_I8:        oc_strbuf_push_cstr(out, "i8"); break;
        case OC_TY_I16:       oc_strbuf_push_cstr(out, "i16"); break;
        case OC_TY_I32:       oc_strbuf_push_cstr(out, "i32"); break;
        case OC_TY_I64:       oc_strbuf_push_cstr(out, "i64"); break;
        case OC_TY_ISIZE:     oc_strbuf_push_cstr(out, "isize"); break;
        case OC_TY_U8:        oc_strbuf_push_cstr(out, "u8"); break;
        case OC_TY_U16:       oc_strbuf_push_cstr(out, "u16"); break;
        case OC_TY_U32:       oc_strbuf_push_cstr(out, "u32"); break;
        case OC_TY_U64:       oc_strbuf_push_cstr(out, "u64"); break;
        case OC_TY_USIZE:     oc_strbuf_push_cstr(out, "usize"); break;
        case OC_TY_F32:       oc_strbuf_push_cstr(out, "f32"); break;
        case OC_TY_F64:       oc_strbuf_push_cstr(out, "f64"); break;
        case OC_TY_PTR:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "ptr_mut_" : "ptr_");
            oc_sema_mangle_type(t->as.ptr.elem, out);
            break;
        case OC_TY_MANY_PTR:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "mptr_mut_" : "mptr_");
            oc_sema_mangle_type(t->as.ptr.elem, out);
            break;
        case OC_TY_SLICE:
            oc_strbuf_push_cstr(out, t->as.ptr.is_mut ? "slice_mut_" : "slice_");
            oc_sema_mangle_type(t->as.ptr.elem, out);
            break;
        case OC_TY_ARRAY:
            oc_strbuf_push_fmt(out, "arr%" PRIu64 "_", t->as.array.len);
            oc_sema_mangle_type(t->as.array.elem, out);
            break;
        case OC_TY_OPTIONAL:
            oc_strbuf_push_cstr(out, "opt_");
            oc_sema_mangle_type(t->as.optional.inner, out);
            break;
        case OC_TY_ERROR_UNION:
            if (t->as.error_union.err_type == NULL) {
                oc_strbuf_push_cstr(out, "err_");
                oc_sema_mangle_type(t->as.error_union.ok_type, out);
            } else {
                oc_strbuf_push_cstr(out, "erru_");
                oc_sema_mangle_type(t->as.error_union.ok_type, out);
                oc_strbuf_push_cstr(out, "_X_");
                oc_sema_mangle_type(t->as.error_union.err_type, out);
                oc_strbuf_push_cstr(out, "_E");
            }
            break;
        case OC_TY_FN:
            oc_strbuf_push_fmt(out, "fn%zu_", t->as.fn_type.param_count);
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                if (i > 0) oc_strbuf_push_char(out, '_');
                oc_sema_mangle_type(t->as.fn_type.params[i], out);
            }
            oc_strbuf_push_cstr(out, "_R_");
            oc_sema_mangle_type(t->as.fn_type.ret_type, out);
            oc_strbuf_push_cstr(out, "_E");
            break;
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            bool nested = si->generic_arg_count > 0;
            if (nested) oc_strbuf_push_cstr(out, "S_");
            if (si->module_prefix.len > 0) oc_strbuf_push_str(out, si->module_prefix);
            oc_strbuf_push_str(out, si->mangled_name.len > 0 ? si->mangled_name : si->name);
            if (nested) oc_strbuf_push_cstr(out, "_E");
            break;
        }
        case OC_TY_ENUM: {
            const OcEnumInfo *ei = t->as.enum_info;
            bool nested = ei->generic_arg_count > 0;
            if (nested) oc_strbuf_push_cstr(out, "S_");
            if (ei->module_prefix.len > 0) oc_strbuf_push_str(out, ei->module_prefix);
            oc_strbuf_push_str(out, ei->mangled_name.len > 0 ? ei->mangled_name : ei->name);
            if (nested) oc_strbuf_push_cstr(out, "_E");
            break;
        }
        case OC_TY_ERROR_SET: {
            const OcErrorSetInfo *ei = t->as.error_set_info;
            if (ei->module_prefix.len > 0) oc_strbuf_push_str(out, ei->module_prefix);
            oc_strbuf_push_str(out, ei->name);
            break;
        }
        default:
            oc_strbuf_push_cstr(out, "unk");
            break;
    }
}

OcStr oc_sema_make_display_name(OcArena *arena, OcStr base, const OcGenericArgVal *args, size_t count) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_str(&buf, base);
    oc_strbuf_push_char(&buf, '[');
    for (size_t i = 0; i < count; i++) {
        if (i > 0) oc_strbuf_push_cstr(&buf, ", ");
        if (args[i].is_const) {
            format_const_arg_display(&args[i].const_val, &buf);
        } else {
            oc_type_format(args[i].type, &buf);
        }
    }
    oc_strbuf_push_char(&buf, ']');
    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&buf), buf.len);
    OcStr res = copy != NULL ? oc_str_from_parts(copy, buf.len) : base;
    oc_strbuf_free(&buf);
    return res;
}

OcStr oc_sema_make_mangled_name(OcArena *arena, OcStr base, const OcGenericArgVal *args, size_t count) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_str(&buf, base);
    for (size_t i = 0; i < count; i++) {
        oc_strbuf_push_cstr(&buf, "__");
        if (args[i].is_const) {
            format_const_arg_mangled(&args[i].const_val, &buf);
        } else {
            oc_sema_mangle_type(args[i].type, &buf);
        }
    }
    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&buf), buf.len);
    OcStr res = copy != NULL ? oc_str_from_parts(copy, buf.len) : base;
    oc_strbuf_free(&buf);
    return res;
}

/* --- Validation of Generic Parameter Lists --- */

void oc_sema_validate_generic_params(OcSemaCtx *ctx, const OcItem *item,
                                     const OcGenericParam *params, size_t count) {
    if (count == 0) return;

    if (item->kind == OC_ITEM_EXTERN_FN) {
        oc_sema_error(ctx, item->span, "generic 'extern' functions are not supported");
    } else if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.is_extern) {
        oc_sema_error(ctx, item->span, "generic 'extern struct' declarations are not supported");
    }

    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < i; j++) {
            if (oc_str_eq(params[i].name.name, params[j].name.name)) {
                oc_sema_error(ctx, params[i].name.span,
                              "duplicate generic parameter '" OC_STR_FMT "'",
                              OC_STR_ARG(params[i].name.name));
            }
        }
        if (params[i].kind == OC_GPARAM_TYPE) {
            /* Bounds are resolved in pass 2 (interfaces may be declared later in the module) */
        } else if (params[i].kind == OC_GPARAM_CONST) {
            OcType *vt = oc_sema_resolve_type(ctx, params[i].value_type);
            if (!oc_type_is_error(vt) && !oc_type_is_concrete_int(vt) && vt->kind != OC_TY_BOOL) {
                oc_sema_error(ctx, params[i].value_type != NULL ? params[i].value_type->span : params[i].span,
                              "const generic parameter '" OC_STR_FMT "' must have an integer or 'bool' type, found '%s'",
                              OC_STR_ARG(params[i].name.name),
                              oc_type_to_cstr(&ctx->env->res->arena, vt));
            }
        }
    }
}

/* --- Resolving Ambiguous Expression Nodes as Types --- */

OcType *oc_sema_resolve_expr_as_type(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (expr == NULL) return tt->ty_error;

    if (expr->kind == OC_EXPR_GROUP) {
        return oc_sema_resolve_expr_as_type(ctx, expr->as.group.inner);
    }

    if (expr->kind == OC_EXPR_IDENT) {
        OcSymbol *sym = oc_scope_lookup(ctx->scope, expr->as.ident.name);
        if (sym == NULL) {
            OcStr sug = oc_scope_find_closest(ctx->scope, expr->as.ident.name, true);
            if (sug.len > 0) {
                oc_sema_error(ctx, expr->span,
                              "unknown type '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                              OC_STR_ARG(expr->as.ident.name), OC_STR_ARG(sug));
            } else {
                oc_sema_error(ctx, expr->span, "unknown type '" OC_STR_FMT "'",
                              OC_STR_ARG(expr->as.ident.name));
            }
            return tt->ty_error;
        }
        if (sym->kind != OC_SYM_TYPE) {
            oc_sema_error(ctx, expr->span, "'" OC_STR_FMT "' is not a type",
                          OC_STR_ARG(expr->as.ident.name));
            return tt->ty_error;
        }
        if (sym->is_generic) {
            oc_sema_error(ctx, expr->span,
                          "generic type '" OC_STR_FMT "' requires type arguments",
                          OC_STR_ARG(sym->name));
            return tt->ty_error;
        }
        if (!sym->is_resolved && sym->item_decl != NULL &&
            sym->item_decl->kind == OC_ITEM_TYPE_ALIAS) {
            OcTypeNode tmp_node;
            memset(&tmp_node, 0, sizeof(tmp_node));
            tmp_node.kind = OC_TYPE_NAMED;
            tmp_node.span = expr->span;
            tmp_node.as.named.segments = (OcIdent *)&expr->as.ident;
            tmp_node.as.named.segment_count = 1u;
            return oc_sema_resolve_type(ctx, &tmp_node);
        }
        return sym->type != NULL ? sym->type : tt->ty_error;
    }

    if (expr->kind == OC_EXPR_FIELD) {
        if (expr->as.field.target != NULL && expr->as.field.target->kind == OC_EXPR_IDENT) {
            OcIdent mod_id = expr->as.field.target->as.ident;
            OcIdent mem_id = expr->as.field.field;
            OcSymbol *mod_sym = oc_scope_lookup(ctx->scope, mod_id.name);
            if (mod_sym != NULL && mod_sym->kind == OC_SYM_IMPORT && mod_sym->module_scope != NULL) {
                OcSymbol *msym = oc_scope_lookup_local(mod_sym->module_scope, mem_id.name);
                if (msym == NULL) {
                    oc_sema_error(ctx, mem_id.span,
                                  "module '" OC_STR_FMT "' has no type '" OC_STR_FMT "'",
                                  OC_STR_ARG(mod_id.name), OC_STR_ARG(mem_id.name));
                    return tt->ty_error;
                }
                if (!msym->is_pub) {
                    oc_sema_error(ctx, mem_id.span,
                                  "type '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                                  OC_STR_ARG(mem_id.name), OC_STR_ARG(mod_id.name));
                }
                if (msym->kind != OC_SYM_TYPE) {
                    oc_sema_error(ctx, mem_id.span,
                                  "'" OC_STR_FMT "." OC_STR_FMT "' is not a type",
                                  OC_STR_ARG(mod_id.name), OC_STR_ARG(mem_id.name));
                    return tt->ty_error;
                }
                if (msym->is_generic) {
                    oc_sema_error(ctx, expr->span,
                                  "generic type '" OC_STR_FMT "." OC_STR_FMT "' requires type arguments",
                                  OC_STR_ARG(mod_id.name), OC_STR_ARG(mem_id.name));
                    return tt->ty_error;
                }
                return msym->type != NULL ? msym->type : tt->ty_error;
            }
        }
        oc_sema_error(ctx, expr->span, "expected a type argument");
        return tt->ty_error;
    }

    if (expr->kind == OC_EXPR_INDEX || expr->kind == OC_EXPR_GENERIC_INST) {
        const OcExpr *target = expr->kind == OC_EXPR_INDEX
            ? expr->as.index.target
            : expr->as.generic_inst.target;
        OcGenericArg single_arg;
        const OcGenericArg *gargs = NULL;
        size_t garg_count = 0;
        if (expr->kind == OC_EXPR_INDEX) {
            single_arg = (OcGenericArg){
                .is_type = false,
                .type_node = NULL,
                .expr_node = expr->as.index.index,
                .span = expr->as.index.index != NULL ? expr->as.index.index->span : expr->span
            };
            gargs = &single_arg;
            garg_count = 1u;
        } else {
            gargs = expr->as.generic_inst.args;
            garg_count = expr->as.generic_inst.arg_count;
        }

        OcSymbol *tmpl_sym = NULL;
        if (target != NULL && target->kind == OC_EXPR_IDENT) {
            tmpl_sym = oc_scope_lookup(ctx->scope, target->as.ident.name);
        } else if (target != NULL && target->kind == OC_EXPR_FIELD &&
                   target->as.field.target != NULL && target->as.field.target->kind == OC_EXPR_IDENT) {
            OcSymbol *mod_sym = oc_scope_lookup(ctx->scope, target->as.field.target->as.ident.name);
            if (mod_sym != NULL && mod_sym->kind == OC_SYM_IMPORT && mod_sym->module_scope != NULL) {
                tmpl_sym = oc_scope_lookup_local(mod_sym->module_scope, target->as.field.field.name);
                if (tmpl_sym != NULL && !tmpl_sym->is_pub) {
                    oc_sema_error(ctx, target->as.field.field.span,
                                  "type '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                                  OC_STR_ARG(target->as.field.field.name),
                                  OC_STR_ARG(target->as.field.target->as.ident.name));
                }
            }
        }
        if (tmpl_sym == NULL || tmpl_sym->kind != OC_SYM_TYPE || !tmpl_sym->is_generic) {
            oc_sema_error(ctx, expr->span, "expected a generic type in type argument");
            return tt->ty_error;
        }
        return oc_sema_instantiate_type(ctx, tmpl_sym, gargs, garg_count, expr->span);
    }

    oc_sema_error(ctx, expr->span, "expected a type argument, found expression");
    return tt->ty_error;
}

/* --- Resolving Explicit Generic Arguments Against Generic Parameters --- */

static bool resolve_generic_args(OcSemaCtx *ctx, OcStr tmpl_name,
                                 const OcGenericParam *params, size_t param_count,
                                 OcScope *def_scope,
                                 const OcGenericArg *args, size_t arg_count,
                                 OcSpan use_span, OcGenericArgVal *out_vals) {
    if (arg_count != param_count) {
        oc_sema_error(ctx, use_span,
                      "'" OC_STR_FMT "' expects %zu generic argument%s, got %zu",
                      OC_STR_ARG(tmpl_name), param_count, param_count == 1u ? "" : "s", arg_count);
        return false;
    }

    bool ok = true;
    for (size_t i = 0; i < param_count; i++) {
        if (params[i].kind == OC_GPARAM_TYPE) {
            OcType *ty = args[i].is_type
                ? oc_sema_resolve_type(ctx, args[i].type_node)
                : oc_sema_resolve_expr_as_type(ctx, args[i].expr_node);
            if (oc_type_is_error(ty)) ok = false;
            out_vals[i] = (OcGenericArgVal){
                .is_const = false,
                .type = ty
            };
        } else {
            /* Resolve parameter's expected const value type in defining scope */
            OcScope *saved_scope = ctx->scope;
            if (def_scope != NULL) ctx->scope = def_scope;
            OcType *vty = oc_sema_resolve_type(ctx, params[i].value_type);
            ctx->scope = saved_scope;

            if (args[i].is_type) {
                oc_sema_error(ctx, args[i].span,
                              "generic parameter '" OC_STR_FMT "' expects a constant '%s' value, found a type",
                              OC_STR_ARG(params[i].name.name),
                              oc_type_to_cstr(&ctx->env->res->arena, vty));
                ok = false;
                out_vals[i] = (OcGenericArgVal){ .is_const = true, .type = vty };
                continue;
            }
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            OcType *actual_ty = NULL;
            if (!oc_sema_eval_const_expr(ctx, args[i].expr_node, vty, &cv, &actual_ty)) {
                oc_sema_error(ctx, args[i].span,
                              "const generic argument for '" OC_STR_FMT "' must be a compile-time constant",
                              OC_STR_ARG(params[i].name.name));
                ok = false;
                out_vals[i] = (OcGenericArgVal){ .is_const = true, .type = vty };
                continue;
            }
            if (!oc_type_is_error(vty) && actual_ty != NULL && !oc_type_is_error(actual_ty) &&
                !oc_sema_is_assignable(vty, actual_ty)) {
                oc_sema_report_type_mismatch(ctx, args[i].span, "const generic argument", vty, actual_ty);
                ok = false;
            }
            if (oc_type_is_concrete_int(vty) && cv.kind == OC_CONST_INT &&
                !oc_int_type_fits_u64(vty, cv.u64_val, cv.is_negative)) {
                oc_sema_error(ctx, args[i].span,
                              "const generic argument does not fit in '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, vty));
                ok = false;
            }
            out_vals[i] = (OcGenericArgVal){
                .is_const = true,
                .type = vty,
                .const_val = cv
            };
        }
    }
    return ok;
}

OcScope *oc_sema_build_inst_scope(OcSemaCtx *ctx, OcScope *parent_scope,
                                 const OcGenericParam *params, const OcGenericArgVal *vals,
                                 size_t count) {
    OcScope *sc = oc_scope_new(&ctx->env->res->arena, parent_scope, OC_SCOPE_BLOCK);
    for (size_t i = 0; i < count; i++) {
        if (vals[i].is_const) {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_CONST, params[i].name.name, params[i].name.span);
            sym->type = vals[i].type;
            sym->const_val = vals[i].const_val;
            sym->is_resolved = true;
            oc_scope_insert(sc, sym);
        } else {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, params[i].name.name, params[i].name.span);
            sym->type = vals[i].type;
            sym->is_resolved = true;
            oc_scope_insert(sc, sym);
        }
    }
    return sc;
}

/* --- Generic Type Instantiation (Struct / Enum) --- */

OcType *oc_sema_instantiate_type(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                 const OcGenericArg *args, size_t arg_count, OcSpan use_span) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcArena *arena = &ctx->env->res->arena;
    if (tmpl_sym == NULL || tmpl_sym->item_decl == NULL) {
        return tt->ty_error;
    }

    const OcItem *tmpl = tmpl_sym->item_decl;
    const OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    OcStr base_name = tmpl_sym->name;
    if (tmpl->kind == OC_ITEM_STRUCT) {
        gparams = tmpl->as.struct_decl.generic_params;
        gparam_count = tmpl->as.struct_decl.generic_param_count;
    } else if (tmpl->kind == OC_ITEM_ENUM) {
        gparams = tmpl->as.enum_decl.generic_params;
        gparam_count = tmpl->as.enum_decl.generic_param_count;
    } else if (tmpl->kind == OC_ITEM_INTERFACE) {
        gparams = tmpl->as.interface_decl.generic_params;
        gparam_count = tmpl->as.interface_decl.generic_param_count;
    } else {
        oc_sema_error(ctx, use_span, "'" OC_STR_FMT "' is not a generic type", OC_STR_ARG(base_name));
        return tt->ty_error;
    }

    OcScope *def_scope = tmpl_sym->def_module_scope != NULL
        ? tmpl_sym->def_module_scope
        : ctx->mod.scope;
    const OcSourceFile *def_source = tmpl_sym->def_source != NULL
        ? tmpl_sym->def_source
        : ctx->mod.source;

    OcGenericArgVal *vals = gparam_count > 0
        ? (OcGenericArgVal *)calloc(gparam_count, sizeof(OcGenericArgVal))
        : NULL;
    if (!resolve_generic_args(ctx, base_name, gparams, gparam_count, def_scope,
                              args, arg_count, use_span, vals)) {
        free(vals);
        return tt->ty_error;
    }

    OcGenericInstEntry *cached = oc_generic_cache_find(&ctx->env->generic_cache, tmpl, NULL, vals, gparam_count);
    if (cached != NULL) {
        free(vals);
        return cached->type != NULL ? cached->type : tt->ty_error;
    }

    OcStr disp_name = oc_sema_make_display_name(arena, base_name, vals, gparam_count);
    OcStr mangled_name = oc_sema_make_mangled_name(arena, base_name, vals, gparam_count);

    char *desc_cstr = oc_arena_strdup_n(arena, disp_name.data, disp_name.len);
    if (!oc_sema_inst_stack_push(ctx, use_span, desc_cstr != NULL ? desc_cstr : "generic")) {
        free(vals);
        return tt->ty_error;
    }

    OcItem *cloned = oc_ast_clone_item(arena, tmpl);
    OcGenericInstEntry *entry = oc_generic_cache_insert(&ctx->env->generic_cache, arena, tmpl, NULL, vals, gparam_count);
    entry->cloned_item = cloned;

    OcScope *inst_scope = oc_sema_build_inst_scope(ctx, def_scope, gparams, vals, gparam_count);
    if (!oc_sema_check_bounds(ctx, gparams, gparam_count, vals, inst_scope, def_source, use_span)) {
        entry->type = tt->ty_error;
        oc_sema_inst_stack_pop(ctx);
        free(vals);
        return tt->ty_error;
    }

    /* Save caller module view and switch into the defining module + generic scope */
    OcModCtx saved_mod = ctx->mod;
    OcScope *saved_scope = ctx->scope;

    ctx->mod.source = def_source;
    ctx->mod.scope = def_scope;
    ctx->mod.prefix = tmpl_sym->module_prefix;
    ctx->scope = inst_scope;

    OcType *result_ty = tt->ty_error;

    if (tmpl->kind == OC_ITEM_STRUCT) {
        cloned->as.struct_decl.generic_params = NULL;
        cloned->as.struct_decl.generic_param_count = 0;

        OcStructInfo *info = (OcStructInfo *)oc_arena_alloc_zero(arena, sizeof(OcStructInfo));
        OC_ASSERT(info != NULL);
        info->name = disp_name;
        info->base_name = base_name;
        info->mangled_name = mangled_name;
        info->module_prefix = tmpl_sym->module_prefix;
        info->span = cloned->as.struct_decl.name.span;
        info->item = cloned;
        info->def_source = def_source;
        info->def_module_scope = def_scope;
        info->type_scope = inst_scope;
        info->generic_template = tmpl;
        info->generic_args = entry->args;
        info->generic_arg_count = entry->arg_count;
        info->is_extern = cloned->as.struct_decl.is_extern;

        result_ty = oc_type_new_struct(tt, info);
        info->self_type = result_ty;
        entry->type = result_ty;
        oc_sema_item_res_mut(ctx->env->res, cloned)->type = result_ty;

        oc_sema_populate_struct_members(ctx, cloned, info);

        uint64_t sz = 0, al = 1;
        if (!oc_type_layout(result_ty, &sz, &al)) {
            oc_sema_error(ctx, cloned->as.struct_decl.name.span,
                          "recursive struct '" OC_STR_FMT "' has infinite size; "
                          "use a pointer or optional pointer to break the cycle",
                          OC_STR_ARG(disp_name));
        }
        oc_sema_check_field_defaults(ctx, cloned, info);
    } else if (tmpl->kind == OC_ITEM_ENUM) {
        cloned->as.enum_decl.generic_params = NULL;
        cloned->as.enum_decl.generic_param_count = 0;

        OcEnumInfo *info = (OcEnumInfo *)oc_arena_alloc_zero(arena, sizeof(OcEnumInfo));
        OC_ASSERT(info != NULL);
        info->name = disp_name;
        info->base_name = base_name;
        info->mangled_name = mangled_name;
        info->module_prefix = tmpl_sym->module_prefix;
        info->span = cloned->as.enum_decl.name.span;
        info->item = cloned;
        info->generic_template = tmpl;
        info->generic_args = entry->args;
        info->generic_arg_count = entry->arg_count;

        result_ty = oc_type_new_enum(tt, info);
        info->self_type = result_ty;
        entry->type = result_ty;
        oc_sema_item_res_mut(ctx->env->res, cloned)->type = result_ty;

        oc_sema_populate_enum_variants(ctx, cloned, info);

        uint64_t sz = 0, al = 1;
        if (!oc_type_layout(result_ty, &sz, &al)) {
            oc_sema_error(ctx, cloned->as.enum_decl.name.span,
                          "recursive enum '" OC_STR_FMT "' has infinite size; "
                          "use a pointer to break the cycle",
                          OC_STR_ARG(disp_name));
        }
    } else if (tmpl->kind == OC_ITEM_INTERFACE) {
        cloned->as.interface_decl.generic_params = NULL;
        cloned->as.interface_decl.generic_param_count = 0;
        result_ty = oc_sema_new_interface_type(ctx, cloned, tmpl, disp_name, base_name, mangled_name,
                                               tmpl_sym->module_prefix, tmpl_sym->is_pub,
                                               def_source, def_scope, inst_scope,
                                               entry->args, entry->arg_count);
        entry->type = result_ty;
    }

    ctx->mod = saved_mod;
    ctx->scope = saved_scope;
    oc_sema_inst_stack_pop(ctx);
    free(vals);

    return result_ty;
}

/* --- On-Demand Checking of Non-Generic Methods on Instantiated Generic Structs --- */

void oc_sema_ensure_inst_method_checked(OcSemaCtx *ctx, const OcStructInfo *si,
                                        const OcMethodInfo *m, OcSpan use_span) {
    if (si == NULL || m == NULL || m->is_generic || si->generic_template == NULL) {
        return;
    }
    if (m->item == NULL || m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) {
        return;
    }

    oc_sema_record_inst_fn(ctx, m->item, si, si->def_source, si->def_module_scope, si->module_prefix);

    OcStrBuf desc;
    oc_strbuf_init(&desc);
    oc_strbuf_push_str(&desc, si->name);
    oc_strbuf_push_char(&desc, '.');
    oc_strbuf_push_str(&desc, m->name);
    char *desc_cstr = oc_arena_strdup_n(&ctx->env->res->arena, oc_strbuf_cstr(&desc), desc.len);
    oc_strbuf_free(&desc);

    if (!oc_sema_inst_stack_push(ctx, use_span, desc_cstr != NULL ? desc_cstr : "method")) {
        return;
    }

    OcModCtx saved_mod = ctx->mod;
    OcScope *saved_scope = ctx->scope;

    ctx->mod.source = si->def_source != NULL ? si->def_source : saved_mod.source;
    ctx->mod.scope = si->def_module_scope != NULL ? si->def_module_scope : saved_mod.scope;
    ctx->mod.prefix = si->module_prefix;

    (void)oc_sema_ensure_fn_body_checked_in_scope(
        ctx, m->item, m->fn_type, (OcStructInfo *)si,
        si->type_scope != NULL ? si->type_scope : ctx->mod.scope);

    ctx->mod = saved_mod;
    ctx->scope = saved_scope;
    oc_sema_inst_stack_pop(ctx);
}

/* --- Generic Function & Method Instantiation Core --- */

static OcSymbol *instantiate_fn_with_vals(OcSemaCtx *ctx,
                                          const OcItem *tmpl_item,
                                          OcStr base_name,
                                          const OcStructInfo *owner_struct,
                                          const OcSourceFile *def_source,
                                          OcScope *def_mod_scope,
                                          OcScope *parent_type_scope,
                                          OcStr def_prefix,
                                          bool is_pub,
                                          const OcGenericArgVal *vals,
                                          size_t val_count,
                                          OcSpan use_span) {
    OcArena *arena = &ctx->env->res->arena;
    OcGenericInstEntry *cached = oc_generic_cache_find(&ctx->env->generic_cache, tmpl_item, owner_struct, vals, val_count);
    if (cached != NULL) {
        return cached->sym;
    }

    OcStr disp_name = oc_sema_make_display_name(arena, base_name, vals, val_count);
    OcStr mangled_name = oc_sema_make_mangled_name(arena, base_name, vals, val_count);

    OcStrBuf desc;
    oc_strbuf_init(&desc);
    if (owner_struct != NULL) {
        oc_strbuf_push_str(&desc, owner_struct->name);
        oc_strbuf_push_char(&desc, '.');
    }
    oc_strbuf_push_str(&desc, disp_name);
    char *desc_cstr = oc_arena_strdup_n(arena, oc_strbuf_cstr(&desc), desc.len);
    oc_strbuf_free(&desc);

    if (!oc_sema_inst_stack_push(ctx, use_span, desc_cstr != NULL ? desc_cstr : "generic fn")) {
        return NULL;
    }

    OcItem *cloned = oc_ast_clone_item(arena, tmpl_item);
    cloned->as.fn_decl.generic_params = NULL;
    cloned->as.fn_decl.generic_param_count = 0;
    cloned->as.fn_decl.name.name = mangled_name;

    OcGenericInstEntry *entry = oc_generic_cache_insert(&ctx->env->generic_cache, arena, tmpl_item, owner_struct, vals, val_count);
    entry->cloned_item = cloned;

    OcScope *inst_scope = oc_sema_build_inst_scope(ctx, parent_type_scope,
                                           tmpl_item->as.fn_decl.generic_params, vals, val_count);
    if (!oc_sema_check_bounds(ctx, tmpl_item->as.fn_decl.generic_params, val_count, vals,
                              inst_scope, def_source, use_span)) {
        oc_sema_inst_stack_pop(ctx);
        return NULL;
    }

    OcModCtx saved_mod = ctx->mod;
    OcScope *saved_scope = ctx->scope;

    ctx->mod.source = def_source;
    ctx->mod.scope = def_mod_scope;
    ctx->mod.prefix = def_prefix;
    ctx->scope = inst_scope;

    OcSelfKind self_kind = OC_SELF_NONE;
    OcType *fn_type = oc_sema_resolve_fn_signature(ctx, cloned, (OcStructInfo *)owner_struct,
                                                   &self_kind);
    oc_sema_item_res_mut(ctx->env->res, cloned)->type = fn_type;

    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_FN, mangled_name, cloned->as.fn_decl.name.span);
    sym->type = fn_type;
    sym->is_pub = is_pub;
    sym->is_mut = (self_kind == OC_SELF_MUT_REF);
    sym->is_self = (self_kind != OC_SELF_NONE);
    sym->self_kind = self_kind; /* carries receiver kind for method lowering */
    sym->is_resolved = true;
    sym->module_prefix = def_prefix;
    sym->def_source = def_source;
    sym->def_module_scope = def_mod_scope;
    sym->item_decl = cloned;

    entry->type = fn_type;
    entry->sym = sym;

    oc_sema_record_inst_fn(ctx, cloned, owner_struct, def_source, def_mod_scope, def_prefix);

    /* Check the body now (cache already holds `sym` so recursive generic calls terminate) */
    (void)oc_sema_ensure_fn_body_checked_in_scope(ctx, cloned, fn_type,
                                                  (OcStructInfo *)owner_struct, inst_scope);

    ctx->mod = saved_mod;
    ctx->scope = saved_scope;
    oc_sema_inst_stack_pop(ctx);

    return sym;
}

OcSymbol *oc_sema_instantiate_fn_explicit(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                          const OcGenericArg *args, size_t arg_count,
                                          OcSpan use_span) {
    if (tmpl_sym == NULL || tmpl_sym->item_decl == NULL ||
        tmpl_sym->item_decl->kind != OC_ITEM_FN) {
        return NULL;
    }
    const OcItem *tmpl = tmpl_sym->item_decl;
    const OcGenericParam *gparams = tmpl->as.fn_decl.generic_params;
    size_t gparam_count = tmpl->as.fn_decl.generic_param_count;
    OcScope *def_scope = tmpl_sym->def_module_scope != NULL
        ? tmpl_sym->def_module_scope : ctx->mod.scope;
    const OcSourceFile *def_source = tmpl_sym->def_source != NULL
        ? tmpl_sym->def_source : ctx->mod.source;

    OcGenericArgVal *vals = (OcGenericArgVal *)calloc(gparam_count, sizeof(OcGenericArgVal));
    OC_ASSERT(vals != NULL);
    if (!resolve_generic_args(ctx, tmpl_sym->name, gparams, gparam_count, def_scope,
                              args, arg_count, use_span, vals)) {
        free(vals);
        return NULL;
    }
    OcSymbol *sym = instantiate_fn_with_vals(ctx, tmpl, tmpl_sym->name, NULL,
                                             def_source, def_scope, def_scope,
                                             tmpl_sym->module_prefix, tmpl_sym->is_pub,
                                             vals, gparam_count, use_span);
    free(vals);
    return sym;
}

OcSymbol *oc_sema_instantiate_method_explicit(OcSemaCtx *ctx, const OcStructInfo *si,
                                              const OcMethodInfo *m,
                                              const OcGenericArg *args, size_t arg_count,
                                              OcSpan use_span) {
    if (si == NULL || m == NULL || m->item == NULL || m->item->kind != OC_ITEM_FN) {
        return NULL;
    }
    const OcItem *tmpl = m->item;
    const OcGenericParam *gparams = tmpl->as.fn_decl.generic_params;
    size_t gparam_count = tmpl->as.fn_decl.generic_param_count;
    OcScope *def_scope = si->def_module_scope != NULL ? si->def_module_scope : ctx->mod.scope;
    OcScope *parent_scope = si->type_scope != NULL ? si->type_scope : def_scope;
    const OcSourceFile *def_source = si->def_source != NULL ? si->def_source : ctx->mod.source;

    OcGenericArgVal *vals = (OcGenericArgVal *)calloc(gparam_count, sizeof(OcGenericArgVal));
    OC_ASSERT(vals != NULL);
    if (!resolve_generic_args(ctx, m->name, gparams, gparam_count, parent_scope,
                              args, arg_count, use_span, vals)) {
        free(vals);
        return NULL;
    }
    OcSymbol *sym = instantiate_fn_with_vals(ctx, tmpl, m->name, si,
                                             def_source, def_scope, parent_scope,
                                             si->module_prefix, m->is_pub,
                                             vals, gparam_count, use_span);
    free(vals);
    return sym;
}

/* --- Structural Type Argument Inference --- */

enum {
    INFER_UNBOUND = 0,
    INFER_WEAK    = 1, /* untyped int / untyped float */
    INFER_BOUND   = 2  /* concrete type or const value */
};

static size_t find_generic_param_idx(const OcGenericParam *params, size_t count, OcStr name) {
    for (size_t i = 0; i < count; i++) {
        if (oc_str_eq(params[i].name.name, name)) {
            return i;
        }
    }
    return SIZE_MAX;
}

static void bind_inferred_type(const OcGenericParam *params, size_t count, size_t idx,
                               OcType *actual, OcGenericArgVal *vals, uint8_t *states) {
    if (idx >= count || params[idx].kind != OC_GPARAM_TYPE) return;
    if (actual == NULL || oc_type_is_error(actual) || actual->kind == OC_TY_NULL) return;

    bool is_weak = (actual->kind == OC_TY_UNTYPED_INT || actual->kind == OC_TY_UNTYPED_FLOAT);
    if (states[idx] == INFER_BOUND) {
        return; /* First concrete binding wins */
    }
    if (is_weak) {
        if (states[idx] == INFER_UNBOUND) {
            vals[idx] = (OcGenericArgVal){ .is_const = false, .type = actual };
            states[idx] = INFER_WEAK;
        }
    } else {
        vals[idx] = (OcGenericArgVal){ .is_const = false, .type = actual };
        states[idx] = INFER_BOUND;
    }
}

static void bind_inferred_const_u64(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                                    size_t idx, uint64_t val, OcScope *def_scope,
                                    OcGenericArgVal *vals, uint8_t *states) {
    if (idx >= count || params[idx].kind != OC_GPARAM_CONST) return;
    if (states[idx] == INFER_BOUND) return;
    OcScope *saved = ctx->scope;
    if (def_scope != NULL) ctx->scope = def_scope;
    OcType *vty = oc_sema_resolve_type(ctx, params[idx].value_type);
    ctx->scope = saved;
    vals[idx] = (OcGenericArgVal){
        .is_const = true,
        .type = vty,
        .const_val = (OcConstVal){
            .kind = OC_CONST_INT,
            .u64_val = val,
            .i64_val = (int64_t)val,
            .is_negative = false
        }
    };
    states[idx] = INFER_BOUND;
}

static void unify_type_pattern(OcSemaCtx *ctx, const OcTypeNode *pat, OcType *actual,
                               const OcGenericParam *params, size_t param_count,
                               OcScope *def_scope, OcGenericArgVal *vals, uint8_t *states) {
    if (pat == NULL || actual == NULL || oc_type_is_error(actual)) return;

    switch (pat->kind) {
        case OC_TYPE_NAMED:
            if (pat->as.named.segment_count == 1u) {
                size_t idx = find_generic_param_idx(params, param_count, pat->as.named.segments[0].name);
                if (idx != SIZE_MAX) {
                    bind_inferred_type(params, param_count, idx, actual, vals, states);
                }
            }
            break;

        case OC_TYPE_PTR:
            if (actual->kind == OC_TY_PTR) {
                unify_type_pattern(ctx, pat->as.ptr.elem, actual->as.ptr.elem,
                                   params, param_count, def_scope, vals, states);
            }
            break;

        case OC_TYPE_MANY_PTR:
            if (actual->kind == OC_TY_MANY_PTR || actual->kind == OC_TY_PTR) {
                unify_type_pattern(ctx, pat->as.ptr.elem, actual->as.ptr.elem,
                                   params, param_count, def_scope, vals, states);
            }
            break;

        case OC_TYPE_SLICE:
            if (actual->kind == OC_TY_SLICE) {
                unify_type_pattern(ctx, pat->as.ptr.elem, actual->as.ptr.elem,
                                   params, param_count, def_scope, vals, states);
            } else if (actual->kind == OC_TY_ARRAY) {
                /* Fixed array [N]T coerces to []T */
                unify_type_pattern(ctx, pat->as.ptr.elem, actual->as.array.elem,
                                   params, param_count, def_scope, vals, states);
            }
            break;

        case OC_TYPE_ARRAY:
            if (actual->kind == OC_TY_ARRAY) {
                unify_type_pattern(ctx, pat->as.array.elem, actual->as.array.elem,
                                   params, param_count, def_scope, vals, states);
                if (pat->as.array.len_expr != NULL && pat->as.array.len_expr->kind == OC_EXPR_IDENT) {
                    size_t nidx = find_generic_param_idx(params, param_count,
                                                         pat->as.array.len_expr->as.ident.name);
                    if (nidx != SIZE_MAX) {
                        bind_inferred_const_u64(ctx, params, param_count, nidx,
                                                actual->as.array.len, def_scope, vals, states);
                    }
                }
            }
            break;

        case OC_TYPE_OPTIONAL:
            if (actual->kind == OC_TY_OPTIONAL) {
                unify_type_pattern(ctx, pat->as.optional.inner, actual->as.optional.inner,
                                   params, param_count, def_scope, vals, states);
            } else if (actual->kind != OC_TY_NULL) {
                /* Implicit T -> ?T lifting */
                unify_type_pattern(ctx, pat->as.optional.inner, actual,
                                   params, param_count, def_scope, vals, states);
            }
            break;

        case OC_TYPE_ERROR_UNION:
            if (actual->kind == OC_TY_ERROR_UNION) {
                unify_type_pattern(ctx, pat->as.error_union.ok_type, actual->as.error_union.ok_type,
                                   params, param_count, def_scope, vals, states);
                if (pat->as.error_union.err_type != NULL && actual->as.error_union.err_type != NULL) {
                    unify_type_pattern(ctx, pat->as.error_union.err_type, actual->as.error_union.err_type,
                                       params, param_count, def_scope, vals, states);
                }
            }
            break;

        case OC_TYPE_FN:
            if (actual->kind == OC_TY_FN &&
                pat->as.fn_type.param_count == actual->as.fn_type.param_count) {
                for (size_t i = 0; i < pat->as.fn_type.param_count; i++) {
                    unify_type_pattern(ctx, pat->as.fn_type.params[i], actual->as.fn_type.params[i],
                                       params, param_count, def_scope, vals, states);
                }
                if (pat->as.fn_type.ret_type != NULL) {
                    unify_type_pattern(ctx, pat->as.fn_type.ret_type, actual->as.fn_type.ret_type,
                                       params, param_count, def_scope, vals, states);
                }
            }
            break;

        case OC_TYPE_INSTANCE: {
            const OcGenericArgVal *actual_gargs = NULL;
            size_t actual_garg_count = 0;
            OcStr actual_base = OC_STR_LIT("");
            if (actual->kind == OC_TY_STRUCT && actual->as.struct_info->generic_arg_count > 0) {
                actual_gargs = actual->as.struct_info->generic_args;
                actual_garg_count = actual->as.struct_info->generic_arg_count;
                actual_base = actual->as.struct_info->base_name;
            } else if (actual->kind == OC_TY_ENUM && actual->as.enum_info->generic_arg_count > 0) {
                actual_gargs = actual->as.enum_info->generic_args;
                actual_garg_count = actual->as.enum_info->generic_arg_count;
                actual_base = actual->as.enum_info->base_name;
            }
            if (actual_gargs == NULL || actual_garg_count != pat->as.instance.arg_count) break;
            OcStr pat_base = pat->as.instance.segments[pat->as.instance.segment_count - 1u].name;
            if (!oc_str_eq(pat_base, actual_base)) break;

            for (size_t i = 0; i < actual_garg_count; i++) {
                const OcGenericArg *parg = &pat->as.instance.args[i];
                const OcGenericArgVal *aarg = &actual_gargs[i];
                if (aarg->is_const) {
                    if (!parg->is_type && parg->expr_node != NULL &&
                        parg->expr_node->kind == OC_EXPR_IDENT) {
                        size_t idx = find_generic_param_idx(params, param_count,
                                                            parg->expr_node->as.ident.name);
                        if (idx != SIZE_MAX && aarg->const_val.kind == OC_CONST_INT &&
                            !aarg->const_val.is_negative) {
                            bind_inferred_const_u64(ctx, params, param_count, idx,
                                                    aarg->const_val.u64_val, def_scope, vals, states);
                        }
                    }
                } else {
                    if (parg->is_type) {
                        unify_type_pattern(ctx, parg->type_node, aarg->type,
                                           params, param_count, def_scope, vals, states);
                    } else if (parg->expr_node != NULL && parg->expr_node->kind == OC_EXPR_IDENT) {
                        size_t idx = find_generic_param_idx(params, param_count,
                                                            parg->expr_node->as.ident.name);
                        if (idx != SIZE_MAX) {
                            bind_inferred_type(params, param_count, idx, aarg->type, vals, states);
                        }
                    }
                }
            }
            break;
        }

        case OC_TYPE_DYN:
            break;

        case OC_TYPE_TUPLE:
            if (actual->kind != OC_TY_STRUCT || !actual->as.struct_info->is_tuple ||
                actual->as.struct_info->field_count != pat->as.tuple.count) {
                break;
            }
            for (size_t i = 0; i < pat->as.tuple.count; i++) {
                unify_type_pattern(ctx, pat->as.tuple.elems[i], actual->as.struct_info->fields[i].type,
                                   params, param_count, def_scope, vals, states);
            }
            break;
    }
}

bool oc_sema_unify_type_pattern(OcSemaCtx *ctx, const OcTypeNode *pat, OcType *actual,
                                const OcGenericParam *params, size_t param_count,
                                OcScope *def_scope, OcGenericArgVal *vals) {
    uint8_t *states = param_count > 0 ? (uint8_t *)calloc(param_count, sizeof(uint8_t)) : NULL;
    OC_ASSERT(param_count == 0 || states != NULL);
    unify_type_pattern(ctx, pat, actual, params, param_count, def_scope, vals, states);
    bool all = true;
    for (size_t i = 0; i < param_count; i++) {
        if (states[i] != INFER_BOUND) all = false;
    }
    free(states);
    return all;
}

static OcSymbol *infer_and_instantiate_callable(OcSemaCtx *ctx,
                                                const OcItem *tmpl,
                                                OcStr base_name,
                                                const OcStructInfo *owner_struct,
                                                const OcSourceFile *def_source,
                                                OcScope *def_scope,
                                                OcScope *parent_scope,
                                                OcStr def_prefix,
                                                bool is_pub,
                                                const OcExpr *call_expr,
                                                OcExprInfo *out_arg_infos,
                                                bool *out_arg_checked) {
    const OcGenericParam *gparams = tmpl->as.fn_decl.generic_params;
    size_t gparam_count = tmpl->as.fn_decl.generic_param_count;
    size_t argc = call_expr->as.call.arg_count;

    /* Count non-self parameters */
    size_t first_non_self = 0;
    if (owner_struct != NULL && tmpl->as.fn_decl.param_count > 0 &&
        tmpl->as.fn_decl.params[0].is_self) {
        first_non_self = 1u;
    }
    size_t expected_argc = tmpl->as.fn_decl.param_count - first_non_self;

    /* Read before the arguments are checked: their own calls replace it while they run. */
    OcType *ret_hint = ctx->call_expected;

    OcGenericArgVal *vals = (OcGenericArgVal *)calloc(gparam_count, sizeof(OcGenericArgVal));
    uint8_t *states = (uint8_t *)calloc(gparam_count, sizeof(uint8_t));
    OC_ASSERT(vals != NULL && states != NULL);

    /* What the expected result type says about each parameter ("hint" bindings). */
    uint8_t *hstates = (uint8_t *)calloc(gparam_count, sizeof(uint8_t));
    OcGenericArgVal *hvals = (OcGenericArgVal *)calloc(gparam_count, sizeof(OcGenericArgVal));
    OC_ASSERT(hvals != NULL && hstates != NULL);
    if (ret_hint != NULL && tmpl->as.fn_decl.ret_type != NULL &&
        !oc_type_is_error(ret_hint) && ret_hint->kind != OC_TY_UNTYPED_INT &&
        ret_hint->kind != OC_TY_UNTYPED_FLOAT && ret_hint->kind != OC_TY_NULL) {
        unify_type_pattern(ctx, tmpl->as.fn_decl.ret_type, ret_hint,
                           gparams, gparam_count, parent_scope, hvals, hstates);
    }

    for (size_t i = 0; i < argc; i++) {
        const OcExpr *arg = call_expr->as.call.args[i];
        const OcParam *p = i < expected_argc ? &tmpl->as.fn_decl.params[first_non_self + i] : NULL;
        /* A call passed where a bare `T` is expected learns `T` from the hint, so
           `let q: Point = id(make())` infers both calls. Other arguments are checked as is. */
        OcType *arg_hint = NULL;
        if (p != NULL && arg->kind == OC_EXPR_CALL && p->type != NULL &&
            p->type->kind == OC_TYPE_NAMED && p->type->as.named.segment_count == 1u) {
            size_t idx = find_generic_param_idx(gparams, gparam_count,
                                                p->type->as.named.segments[0].name);
            if (idx != SIZE_MAX && hstates[idx] == INFER_BOUND) arg_hint = hvals[idx].type;
        }
        out_arg_infos[i] = oc_sema_check_expr_rvalue(ctx, arg, arg_hint);
        out_arg_checked[i] = true;
        if (p != NULL) {
            unify_type_pattern(ctx, p->type, out_arg_infos[i].type,
                               gparams, gparam_count, parent_scope, vals, states);
        }
    }

    /* Arguments come first. A parameter they leave open, or bind only to an untyped literal,
       is taken from the type the call's result is expected to have. */
    for (size_t i = 0; i < gparam_count; i++) {
        if (states[i] != INFER_BOUND && hstates[i] == INFER_BOUND) {
            vals[i] = hvals[i];
            states[i] = INFER_BOUND;
        }
    }
    free(hvals);
    free(hstates);

    bool all_bound = true;
    for (size_t i = 0; i < gparam_count; i++) {
        if (states[i] == INFER_UNBOUND) {
            oc_sema_error(ctx, call_expr->span,
                          "cannot infer generic argument '" OC_STR_FMT "' for '" OC_STR_FMT
                          "'; specify it explicitly with '" OC_STR_FMT "[...]'",
                          OC_STR_ARG(gparams[i].name.name), OC_STR_ARG(base_name),
                          OC_STR_ARG(base_name));
            if (all_bound && ret_hint == NULL && tmpl->as.fn_decl.ret_type != NULL) {
                oc_sema_note(ctx, call_expr->span,
                             "help: the type the result is used as also counts, for example "
                             "'let x: Type = " OC_STR_FMT "(...)'", OC_STR_ARG(base_name));
            }
            all_bound = false;
        } else if (states[i] == INFER_WEAK) {
            vals[i].type = oc_sema_default_type(ctx, vals[i].type);
            states[i] = INFER_BOUND;
        }
    }

    OcSymbol *sym = NULL;
    if (all_bound) {
        sym = instantiate_fn_with_vals(ctx, tmpl, base_name, owner_struct,
                                       def_source, def_scope, parent_scope,
                                       def_prefix, is_pub, vals, gparam_count,
                                       call_expr->span);
    }

    free(vals);
    free(states);
    return sym;
}

OcSymbol *oc_sema_instantiate_fn_inferred(OcSemaCtx *ctx, OcSymbol *tmpl_sym,
                                          const OcExpr *call_expr, OcExprInfo *out_arg_infos,
                                          bool *out_arg_checked) {
    if (tmpl_sym == NULL || tmpl_sym->item_decl == NULL ||
        tmpl_sym->item_decl->kind != OC_ITEM_FN) {
        return NULL;
    }
    OcScope *def_scope = tmpl_sym->def_module_scope != NULL
        ? tmpl_sym->def_module_scope : ctx->mod.scope;
    const OcSourceFile *def_source = tmpl_sym->def_source != NULL
        ? tmpl_sym->def_source : ctx->mod.source;
    return infer_and_instantiate_callable(ctx, tmpl_sym->item_decl, tmpl_sym->name, NULL,
                                          def_source, def_scope, def_scope,
                                          tmpl_sym->module_prefix, tmpl_sym->is_pub,
                                          call_expr, out_arg_infos, out_arg_checked);
}

OcSymbol *oc_sema_instantiate_method_inferred(OcSemaCtx *ctx, const OcStructInfo *si,
                                              const OcMethodInfo *m,
                                              const OcExpr *call_expr, OcExprInfo *out_arg_infos,
                                              bool *out_arg_checked) {
    if (si == NULL || m == NULL || m->item == NULL || m->item->kind != OC_ITEM_FN) {
        return NULL;
    }
    OcScope *def_scope = si->def_module_scope != NULL ? si->def_module_scope : ctx->mod.scope;
    OcScope *parent_scope = si->type_scope != NULL ? si->type_scope : def_scope;
    const OcSourceFile *def_source = si->def_source != NULL ? si->def_source : ctx->mod.source;
    return infer_and_instantiate_callable(ctx, m->item, m->name, si,
                                          def_source, def_scope, parent_scope,
                                          si->module_prefix, m->is_pub,
                                          call_expr, out_arg_infos, out_arg_checked);
}
