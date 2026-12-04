#include "sema/sema_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- Type Node Resolution --- */

OcType *oc_sema_resolve_type_alias_sym(OcSemaCtx *ctx, OcSymbol *sym) {
    if (sym->is_resolved) {
        return sym->type;
    }
    if (sym->is_resolving) {
        oc_sema_error(ctx, sym->span, "cyclic type alias '" OC_STR_FMT "'", OC_STR_ARG(sym->name));
        sym->type = ctx->env->res->types.ty_error;
        sym->is_resolved = true;
        return sym->type;
    }
    sym->is_resolving = true;
    const OcItem *item = sym->item_decl;
    if (item != NULL && item->kind == OC_ITEM_TYPE_ALIAS && item->as.type_alias.target != NULL) {
        sym->type = oc_sema_resolve_type(ctx, item->as.type_alias.target);
    } else {
        sym->type = ctx->env->res->types.ty_error;
    }
    sym->is_resolving = false;
    sym->is_resolved = true;
    return sym->type;
}

static OcType *resolve_type_inner(OcSemaCtx *ctx, const OcTypeNode *node);

/* An interface names a set of types, not a type: it is only valid as a bound, in an `impl`
 * header (oc_sema_resolve_iface_ref) and behind `*dyn` */
OcType *oc_sema_tuple_type(OcSemaCtx *ctx, OcType *const *elems, size_t count) {
    OcSemaResult *res = ctx->env->res;
    for (size_t i = 0; i < res->tuple_type_count; i++) {
        const OcStructInfo *si = res->tuple_types[i]->as.struct_info;
        if (si->field_count != count) continue;
        bool same = true;
        for (size_t k = 0; k < count && same; k++) same = si->fields[k].type == elems[k];
        if (same) return res->tuple_types[i];
    }
    OcArena *ar = &res->arena;
    OcStructInfo *si = OC_ARENA_NEW(ar, OcStructInfo);
    OC_ASSERT(si != NULL);
    memset(si, 0, sizeof(*si));
    OcStrBuf name, mangled;
#define TUP_DUP(sv) oc_str_from_parts(oc_arena_strdup_n(ar, (sv).data, (sv).len), (sv).len)
    oc_strbuf_init(&name);
    oc_strbuf_init(&mangled);
    oc_strbuf_push_char(&name, '(');
    oc_strbuf_push_fmt(&mangled, "tup%zu", count);
    si->fields = count > 0 ? OC_ARENA_NEW_ARRAY(ar, OcStructFieldInfo, count) : NULL;
    for (size_t k = 0; k < count; k++) {
        if (k > 0) oc_strbuf_push_cstr(&name, ", ");
        oc_strbuf_push_cstr(&name, oc_type_to_cstr(ar, elems[k]));
        oc_strbuf_push_char(&mangled, '_');
        oc_sema_mangle_type(elems[k], &mangled);
        char idx[24];
        snprintf(idx, sizeof(idx), "%zu", k);
        OcStructFieldInfo *f = &si->fields[k];
        memset(f, 0, sizeof(*f));
        f->name = TUP_DUP(oc_str_from_cstr(idx));
        f->type = elems[k];
        f->is_pub = true;
    }
    oc_strbuf_push_cstr(&name, count == 1u ? ",)" : ")");
    oc_strbuf_push_cstr(&mangled, "_T");
    si->name = TUP_DUP(oc_strbuf_as_str(&name));
    si->base_name = si->name;
    si->mangled_name = TUP_DUP(oc_strbuf_as_str(&mangled));
#undef TUP_DUP
    si->field_count = count;
    si->is_tuple = true;
    si->members_ready = true;
    oc_strbuf_free(&name);
    oc_strbuf_free(&mangled);
    OcType *t = oc_type_new_struct(&res->types, si);
    si->self_type = t;
    uint64_t sz = 0, al = 0;
    (void)oc_type_layout(t, &sz, &al); /* fixes the field offsets now (elements are complete types) */
    if (res->tuple_type_count >= res->tuple_type_cap) {
        size_t nc = res->tuple_type_cap == 0u ? 8u : res->tuple_type_cap * 2u;
        OcType **nt = (OcType **)realloc((void *)res->tuple_types, nc * sizeof(*nt));
        OC_ASSERT(nt != NULL);
        res->tuple_types = nt;
        res->tuple_type_cap = nc;
    }
    res->tuple_types[res->tuple_type_count++] = t;
    return t;
}

OcType *oc_sema_resolve_type(OcSemaCtx *ctx, const OcTypeNode *node) {
    bool allow_iface = ctx->allow_iface_type;
    ctx->allow_iface_type = false;
    OcType *t = resolve_type_inner(ctx, node);
    if (!allow_iface && t != NULL && t->kind == OC_TY_INTERFACE) {
        oc_sema_error(ctx, node->span,
                      "interface '" OC_STR_FMT "' is not a type; use '*dyn " OC_STR_FMT "' or a generic bound",
                      OC_STR_ARG(t->as.iface_info->name), OC_STR_ARG(t->as.iface_info->name));
        return ctx->env->res->types.ty_error;
    }
    return t;
}

static OcType *resolve_type_inner(OcSemaCtx *ctx, const OcTypeNode *node) {
    OcTypeTable *tt = &ctx->env->res->types;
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
                return oc_sema_resolve_type_alias_sym(ctx, sym);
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

        case OC_TYPE_TUPLE: {
            size_t n = node->as.tuple.count;
            if (n == 0u) return oc_sema_tuple_type(ctx, NULL, 0u);
            OcType **elems = (OcType **)malloc(n * sizeof(OcType *));
            OC_ASSERT(elems != NULL);
            bool bad = false;
            for (size_t i = 0; i < n; i++) {
                elems[i] = oc_sema_resolve_type(ctx, node->as.tuple.elems[i]);
                if (oc_type_is_error(elems[i])) bad = true;
                else if (elems[i]->kind == OC_TY_VOID || elems[i]->kind == OC_TY_NORETURN) {
                    oc_sema_error(ctx, node->as.tuple.elems[i]->span,
                                  "a tuple element cannot have type '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, elems[i]));
                    bad = true;
                }
            }
            OcType *t = bad ? tt->ty_error : oc_sema_tuple_type(ctx, elems, n);
            free(elems);
            return t;
        }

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
                    const char *es = oc_type_to_cstr(&ctx->env->res->arena, err_ty);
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
                params = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcType *, pc);
                OC_ASSERT(params != NULL);
                for (size_t i = 0; i < pc; i++) {
                    params[i] = oc_sema_resolve_type(ctx, node->as.fn_type.params[i]);
                }
            }
            OcType *ret = node->as.fn_type.ret_type != NULL
                ? oc_sema_resolve_type(ctx, node->as.fn_type.ret_type)
                : tt->ty_void;
            return oc_type_fn_ex(tt, params, pc, ret, node->as.fn_type.is_c_abi, false);
        }
    }

    return tt->ty_error;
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
            if (!oc_sema_eval_const_expr(ctx, attr->args[0], ctx->env->res->types.ty_usize, &cv, &ct) ||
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
    OcArena *arena = &ctx->env->res->arena;
    OcTypeTable *tt = &ctx->env->res->types;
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

    /* An `extern "C"` declaration has a C function type: calling it, even through a pointer,
     * is unsafe. An `export fn` is an ordinary Octopus function whose symbol C can call. */
    return oc_type_fn_ex(tt, param_types, sig_param_count, ret_ty,
                         fn_item->kind == OC_ITEM_EXTERN_FN, fn_item->as.fn_decl.is_variadic);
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
                          oc_type_to_cstr(&ctx->env->res->arena, fty));
            continue;
        }
        OcExprInfo di = oc_sema_check_expr_rvalue(ctx, dv, fty);
        if (oc_sema_check_coerce(ctx, dv, &di, fty, "field default")) {
            (void)oc_sema_check_field_default_const(ctx, dv, info->fields[f].name);
        }
    }
}

void oc_sema_populate_struct_members(OcSemaCtx *ctx, const OcItem *item, OcStructInfo *info) {
    OcArena *arena = &ctx->env->res->arena;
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
            oc_sema_item_res_mut(ctx->env->res, mi)->type = mty;
        }
    }
}

/* `enum E: u8 { A = 1, B, C = 10 }`: the tag's integer type and each variant's value (one
 * more than the previous variant's when not written). The tag is stored as the value's bit
 * pattern in the backing type's width. */
static void resolve_enum_tags(OcSemaCtx *ctx, const OcItem *item, OcEnumInfo *info) {
    OcTypeTable *tt = &ctx->env->res->types;
    bool any_value = false;
    for (size_t v = 0; v < item->as.enum_decl.variant_count; v++) {
        if (item->as.enum_decl.variants[v].value != NULL) any_value = true;
    }
    OcType *backing = NULL;
    if (item->as.enum_decl.backing_type != NULL) {
        backing = oc_sema_resolve_type(ctx, item->as.enum_decl.backing_type);
        if (oc_type_is_error(backing)) return;
        uint64_t bs = 0, ba = 0;
        if (!oc_type_is_int(backing) || !oc_type_layout(backing, &bs, &ba) || bs > 4u) {
            oc_sema_error(ctx, item->as.enum_decl.backing_type->span,
                          "an enum's backing type must be an integer type of at most 32 bits, not '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, backing));
            return;
        }
        info->tag_size = (uint32_t)bs;
    }
    if (info->has_payloads && (backing != NULL || any_value)) {
        oc_sema_error(ctx, item->as.enum_decl.name.span,
                      "an enum with payloads cannot have a backing type or explicit variant values");
        info->tag_size = 0;
        return;
    }
    if (backing == NULL && !any_value) return;
    info->backing_type = backing != NULL ? backing : tt->ty_u32;
    OcType *bt = info->backing_type;
    bool is_signed = oc_type_is_signed_int(bt);
    uint64_t bytes = info->tag_size != 0u ? info->tag_size : 4u;
    uint64_t mask = bytes >= 8u ? UINT64_MAX : ((1ull << (bytes * 8u)) - 1u);

    int64_t next = 0; /* as a signed number; the previous value + 1 */
    bool have_next = true;
    for (size_t v = 0; v < item->as.enum_decl.variant_count; v++) {
        const OcEnumVariant *av = &item->as.enum_decl.variants[v];
        int64_t val = next;
        if (av->value != NULL) {
            OcConstVal cv;
            OcType *cty = NULL;
            if (!oc_sema_eval_const_expr(ctx, av->value, bt, &cv, &cty) || cv.kind != OC_CONST_INT) {
                oc_sema_error(ctx, av->value->span, "an enum variant's value must be a constant integer");
                have_next = false;
                continue;
            }
            if (!oc_sema_check_int_const_range(ctx, av->value->span, &cv, bt)) {
                have_next = false;
                continue;
            }
            val = cv.is_negative ? -(int64_t)cv.u64_val : (int64_t)cv.u64_val;
        } else if (!have_next) {
            continue;
        } else {
            /* the implicit value must still fit */
            OcConstVal cv = { .kind = OC_CONST_INT, .is_negative = val < 0,
                              .u64_val = val < 0 ? (uint64_t)(-val) : (uint64_t)val };
            if (!oc_sema_check_int_const_range(ctx, av->name.span, &cv, bt)) {
                have_next = false;
                continue;
            }
        }
        (void)is_signed;
        info->variants[v].tag_value = (uint32_t)((uint64_t)val & mask);
        for (size_t prev = 0; prev < v; prev++) {
            if (info->variants[prev].tag_value == info->variants[v].tag_value) {
                oc_sema_error(ctx, av->span,
                              "variant '" OC_STR_FMT "' has the same value as '" OC_STR_FMT "'",
                              OC_STR_ARG(av->name.name), OC_STR_ARG(info->variants[prev].name));
                break;
            }
        }
        next = val + 1;
        have_next = true;
    }
}

void oc_sema_populate_enum_variants(OcSemaCtx *ctx, const OcItem *item, OcEnumInfo *info) {
    OcArena *arena = &ctx->env->res->arena;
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
    resolve_enum_tags(ctx, item, info);
    info->members_ready = true;
}

