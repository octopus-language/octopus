#include "sema/sema_internal.h"

#include <inttypes.h>
#include <string.h>

/* Struct members without `pub` are visible only inside the struct's own module: the
 * module controls its invariants (e.g. a vector's length can't be set from outside). */
bool oc_sema_struct_member_visible(const OcSemaCtx *ctx, const OcStructInfo *si, bool is_pub) {
    return is_pub || oc_str_eq(si->module_prefix, ctx->mod.prefix);
}

static bool is_untyped_literal_type(const OcType *t) {
    return t != NULL && (t->kind == OC_TY_UNTYPED_INT ||
                         t->kind == OC_TY_UNTYPED_FLOAT ||
                         t->kind == OC_TY_NULL);
}

static void record_call_meta(OcSemaCtx *ctx, const OcExpr *call_expr,
                             const OcExpr *receiver, const OcType *fn_type,
                             OcSelfKind self_kind, bool eval_callee) {
    OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, call_expr);
    er->call_receiver = receiver;
    er->call_fn_type = fn_type;
    er->call_self_kind = self_kind;
    er->call_eval_callee = eval_callee;
}

/* A C variadic argument: untyped literals become `i32` / `f64` (C's `int` / `double`), and
 * only scalars and pointers can be passed (the lowering applies C's default promotions) */
static void check_variadic_arg(OcSemaCtx *ctx, const OcExpr *arg, OcExprInfo *ai) {
    OcTypeTable *tt = &ctx->env->res->types;
    const OcType *t = ai->type;
    if (oc_type_is_error(t)) return;
    if (t->kind == OC_TY_UNTYPED_INT) {
        oc_sema_check_coerce(ctx, arg, ai, tt->ty_i32, "variadic argument");
        return;
    }
    if (t->kind == OC_TY_UNTYPED_FLOAT) {
        oc_sema_check_coerce(ctx, arg, ai, tt->ty_f64, "variadic argument");
        return;
    }
    bool ok = oc_type_is_int(t) || oc_type_is_float(t) || t->kind == OC_TY_BOOL ||
              oc_type_is_pointer_like(t) || t->kind == OC_TY_FN ||
              (t->kind == OC_TY_OPTIONAL && (oc_type_is_pointer_like(t->as.optional.inner) ||
                                             t->as.optional.inner->kind == OC_TY_FN));
    if (!ok) {
        const char *hint = (t->kind == OC_TY_STR || t->kind == OC_TY_SLICE)
            ? "; pass a pointer such as its '.ptr' (C strings must end in a NUL byte)" : "";
        oc_sema_error(ctx, arg->span, "cannot pass a value of type '%s' as a C variadic argument%s",
                      oc_type_to_cstr(&ctx->env->res->arena, t), hint);
    }
}

static void check_inferred_call_args(OcSemaCtx *ctx, const OcExpr *expr, const OcType *fty,
                                     const char *arg_ctx, OcExprInfo *arg_infos,
                                     const bool *arg_checked) {
    size_t argc = expr->as.call.arg_count;
    size_t pc = fty->as.fn_type.param_count;
    for (size_t i = 0; i < argc; i++) {
        OcType *pt = i < pc ? fty->as.fn_type.params[i] : NULL;
        OcExprInfo ai;
        if (arg_checked != NULL && arg_checked[i] &&
            !(pt != NULL && is_untyped_literal_type(arg_infos[i].type))) {
            ai = arg_infos[i];
        } else {
            ai = oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], pt);
        }
        if (pt != NULL) {
            oc_sema_check_coerce(ctx, expr->as.call.args[i], &ai, pt, arg_ctx);
        } else if (fty->as.fn_type.is_variadic) {
            check_variadic_arg(ctx, expr->as.call.args[i], &ai);
        }
    }
}

/* Whether `argc` arguments suit `fty`: exactly its parameters, or at least them when variadic */
static bool call_arity_ok(const OcType *fty, size_t argc) {
    size_t pc = fty->as.fn_type.param_count;
    return fty->as.fn_type.is_variadic ? argc >= pc : argc == pc;
}

/* Shared helper for both `target.method(...)` and `target.method[T](...)` calls. */
static bool try_check_struct_method_call(OcSemaCtx *ctx, const OcExpr *expr,
                                         const OcExpr *callee,
                                         const OcExpr *target, OcIdent member,
                                         const OcGenericArg *explicit_gargs, size_t explicit_garg_count,
                                         OcExprInfo *out_res) {
    OcTypeTable *tt = &ctx->env->res->types;
    size_t argc = expr->as.call.arg_count;
    bool has_explicit_gargs = (explicit_gargs != NULL && explicit_garg_count > 0);

    OcExprInfo tinfo = oc_sema_check_expr_impl(ctx, target, NULL, true);
    if (oc_type_is_error(tinfo.type)) {
        if (!has_explicit_gargs) {
            *out_res = oc_sema_make_expr_info(tt->ty_error);
            return true;
        }
        return false;
    }

    /* Static method on a struct type: `S.make[T](...)` or `S.new(...)` */
    if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE && tinfo.type->kind == OC_TY_STRUCT) {
        const OcStructInfo *si = tinfo.type->as.struct_info;
        const OcMethodInfo *m = oc_struct_find_method(si, member.name);
        if (m == NULL) {
            if (has_explicit_gargs) return false;
            oc_sema_report_unknown_struct_method(ctx, member.span, si, member.name);
            *out_res = oc_sema_make_expr_info(tt->ty_error);
            return true;
        }
        if (!oc_sema_struct_member_visible(ctx, si, m->is_pub)) {
            oc_sema_error(ctx, member.span,
                          "method '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                          OC_STR_ARG(member.name), OC_STR_ARG(si->name));
        }
        if (m->self_kind != OC_SELF_NONE) {
            oc_sema_error(ctx, expr->span,
                          "method '" OC_STR_FMT "." OC_STR_FMT "' requires a receiver instance",
                          OC_STR_ARG(si->name), OC_STR_ARG(m->name));
            *out_res = oc_sema_make_expr_info(tt->ty_error);
            return true;
        }

        const OcType *fty = NULL;
        OcExprInfo *arg_infos = NULL;
        bool *arg_checked = NULL;
        if (m->is_generic) {
            OcSymbol *inst_sym = NULL;
            if (has_explicit_gargs) {
                inst_sym = oc_sema_instantiate_method_explicit(ctx, si, m,
                                                               explicit_gargs, explicit_garg_count,
                                                               callee->span);
            } else {
                if (argc > 0) {
                    arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                    arg_checked = (bool *)calloc(argc, sizeof(bool));
                    OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
                }
                inst_sym = oc_sema_instantiate_method_inferred(ctx, si, m, expr, arg_infos, arg_checked);
            }
            if (inst_sym == NULL || inst_sym->type == NULL || inst_sym->type->kind != OC_TY_FN) {
                free(arg_infos);
                free(arg_checked);
                *out_res = oc_sema_make_expr_info(tt->ty_error);
                return true;
            }
            OcExprRes *cr = oc_sema_expr_res_mut(ctx->env->res, callee);
            cr->sym = inst_sym;
            cr->type = inst_sym->type;
            fty = inst_sym->type;
        } else {
            if (has_explicit_gargs) {
                oc_sema_error(ctx, callee->span,
                              "method '" OC_STR_FMT "." OC_STR_FMT "' is not generic and does not accept type arguments",
                              OC_STR_ARG(si->name), OC_STR_ARG(m->name));
                *out_res = oc_sema_make_expr_info(tt->ty_error);
                return true;
            }
            oc_sema_ensure_inst_method_checked(ctx, si, m, expr->span);
            fty = m->fn_type;
        }

        size_t pc = fty->as.fn_type.param_count;
        if (argc != pc) {
            oc_sema_error(ctx, expr->span,
                          "function '" OC_STR_FMT "." OC_STR_FMT "' expects %zu argument%s, got %zu",
                          OC_STR_ARG(si->name), OC_STR_ARG(m->name),
                          pc, pc == 1u ? "" : "s", argc);
        }
        check_inferred_call_args(ctx, expr, fty, "function argument", arg_infos, arg_checked);
        free(arg_infos);
        free(arg_checked);

        record_call_meta(ctx, expr, NULL, fty, OC_SELF_NONE, false);
        OcType *ret = fty->as.fn_type.ret_type;
        if (ret->kind == OC_TY_NORETURN) ctx->fn.narrow.terminated = true;
        *out_res = oc_sema_make_expr_info(ret);
        return true;
    }

    /* Instance method call on Struct, *Struct, or *mut Struct */
    OcType *recv_ty = tinfo.type;
    bool recv_mut = tinfo.is_lvalue && tinfo.is_mut_lvalue;
    bool auto_deref = false;
    bool is_dyn = false;
    if (recv_ty->kind == OC_TY_PTR || recv_ty->kind == OC_TY_DYN_PTR) {
        is_dyn = (recv_ty->kind == OC_TY_DYN_PTR);
        auto_deref = true;
        recv_mut = recv_ty->as.ptr.is_mut;
        recv_ty = recv_ty->as.ptr.elem;
    }

    /* Inherent methods first, then methods of the type's interface impls (or, through `*dyn`,
     * of the interface itself) */
    const OcStructInfo *si = recv_ty->kind == OC_TY_STRUCT ? recv_ty->as.struct_info : NULL;
    const OcMethodInfo *m = si != NULL ? oc_struct_find_method(si, member.name) : NULL;
    OcImplInfo *impl = NULL;
    uint32_t vt_index = 0;
    if (m == NULL) {
        if (is_dyn) {
            const OcInterfaceInfo *iface = recv_ty->as.iface_info;
            for (size_t i = 0; i < iface->dyn_method_count; i++) {
                if (oc_str_eq(iface->dyn_methods[i].name, member.name)) {
                    m = &iface->dyn_methods[i];
                    vt_index = (uint32_t)i;
                }
            }
            if (m == NULL) {
                oc_sema_error(ctx, member.span,
                              "interface '" OC_STR_FMT "' has no method '" OC_STR_FMT "'",
                              OC_STR_ARG(iface->name), OC_STR_ARG(member.name));
                *out_res = oc_sema_make_expr_info(tt->ty_error);
                return true;
            }
        } else if (has_explicit_gargs ||
                   !oc_sema_find_impl_method(ctx, recv_ty, member.name, member.span, &impl, &m)) {
            /* Might be a field (e.g. `s.arr[0](x)` or fn-ptr field `s.cb(x)`): let caller fall through */
            return false;
        }
    }
    bool via_iface = is_dyn || impl != NULL;
    OcStr owner_name = si != NULL ? si->name : oc_str_from_cstr(oc_type_to_cstr(&ctx->env->res->arena, recv_ty));
    if (has_explicit_gargs && !m->is_generic) {
        oc_sema_error(ctx, callee->span,
                      "method '" OC_STR_FMT "." OC_STR_FMT "' is not generic and does not accept type arguments",
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name));
        *out_res = oc_sema_make_expr_info(tt->ty_error);
        return true;
    }

    if (!via_iface && !oc_sema_struct_member_visible(ctx, si, m->is_pub)) {
        oc_sema_error(ctx, member.span,
                      "method '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                      OC_STR_ARG(member.name), OC_STR_ARG(si->name));
    }
    if (m->self_kind == OC_SELF_NONE) {
        oc_sema_error(ctx, expr->span,
                      "'" OC_STR_FMT "." OC_STR_FMT "' is a static function; call it as '" OC_STR_FMT "." OC_STR_FMT "(...)'",
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name),
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name));
    } else if (m->self_kind == OC_SELF_TAKE && auto_deref) {
        oc_sema_error(ctx, expr->span,
                      "cannot call consuming method '" OC_STR_FMT "' through pointer '%s'",
                      OC_STR_ARG(m->name),
                      oc_type_to_cstr(&ctx->env->res->arena, tinfo.type));
    } else if (m->self_kind == OC_SELF_MUT_REF && !recv_mut) {
        if (auto_deref) {
            const char *pfx = is_dyn ? "dyn " : "";
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' through immutable pointer '*%s%s'; "
                          "use '*mut %s%s'",
                          OC_STR_ARG(m->name), pfx,
                          oc_type_to_cstr(&ctx->env->res->arena, recv_ty), pfx,
                          oc_type_to_cstr(&ctx->env->res->arena, recv_ty));
        } else if (tinfo.lvalue_root != NULL && tinfo.lvalue_root->is_self) {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on immutable 'self'; "
                          "use 'mut self' in method signature",
                          OC_STR_ARG(m->name));
        } else if (tinfo.lvalue_root != NULL) {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on immutable variable '" OC_STR_FMT "'",
                          OC_STR_ARG(m->name), OC_STR_ARG(tinfo.lvalue_root->name));
            if (!tinfo.lvalue_root->is_param) {
                oc_sema_note(ctx, tinfo.lvalue_root->span,
                             "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                             OC_STR_ARG(tinfo.lvalue_root->name),
                             OC_STR_ARG(tinfo.lvalue_root->name));
            }
        } else {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on an immutable value",
                          OC_STR_ARG(m->name));
        }
    }

    const OcType *fty = NULL;
    OcExprInfo *arg_infos = NULL;
    bool *arg_checked = NULL;
    if (m->is_generic) {
        OcSymbol *inst_sym = NULL;
        if (has_explicit_gargs) {
            inst_sym = oc_sema_instantiate_method_explicit(ctx, si, m,
                                                           explicit_gargs, explicit_garg_count,
                                                           callee->span);
        } else {
            if (argc > 0) {
                arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                arg_checked = (bool *)calloc(argc, sizeof(bool));
                OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
            }
            inst_sym = oc_sema_instantiate_method_inferred(ctx, si, m, expr, arg_infos, arg_checked);
        }
        if (inst_sym == NULL || inst_sym->type == NULL || inst_sym->type->kind != OC_TY_FN) {
            free(arg_infos);
            free(arg_checked);
            *out_res = oc_sema_make_expr_info(tt->ty_error);
            return true;
        }
        OcExprRes *cr = oc_sema_expr_res_mut(ctx->env->res, callee);
        cr->sym = inst_sym;
        cr->type = inst_sym->type;
        fty = inst_sym->type;
    } else if (via_iface) {
        fty = m->fn_type;
        OcMethodCall *mc = OC_ARENA_NEW(&ctx->env->res->arena, OcMethodCall);
        OC_ASSERT(mc != NULL);
        if (impl != NULL) {
            oc_sema_use_impl_method(ctx, impl, m, expr->span);
            oc_sema_fill_method_call(ctx, mc, impl, m);
        } else {
            memset(mc, 0, sizeof(*mc));
            mc->kind = OC_MCALL_DYN;
            mc->self_kind = m->self_kind;
            mc->fn_type = m->fn_type;
            mc->self_type = recv_ty;
            mc->vtable_index = vt_index;
        }
        oc_sema_expr_res_mut(ctx->env->res, expr)->method_call = mc;
        if (fty == NULL || fty->kind != OC_TY_FN) {
            *out_res = oc_sema_make_expr_info(tt->ty_error);
            return true;
        }
    } else {
        oc_sema_ensure_inst_method_checked(ctx, si, m, expr->span);
        fty = m->fn_type;
    }

    size_t pc = fty->as.fn_type.param_count;
    if (argc != pc) {
        oc_sema_error(ctx, expr->span,
                      "method '" OC_STR_FMT "' expects %zu argument%s, got %zu",
                      OC_STR_ARG(m->name), pc, pc == 1u ? "" : "s", argc);
    }
    check_inferred_call_args(ctx, expr, fty, "method argument", arg_infos, arg_checked);
    free(arg_infos);
    free(arg_checked);

    record_call_meta(ctx, expr, target, fty, m->self_kind, false);
    OcType *ret = fty->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) ctx->fn.narrow.terminated = true;
    *out_res = oc_sema_make_expr_info(ret);
    return true;
}

/* `Type.f(...)` where `f` is a function of one of the type's interface impls (no receiver) */
static bool try_check_impl_static_call(OcSemaCtx *ctx, const OcExpr *expr, OcType *ty, OcIdent member,
                                       OcExprInfo *out_res) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcImplInfo *impl = NULL;
    const OcMethodInfo *m = NULL;
    if (!oc_sema_find_impl_method(ctx, ty, member.name, member.span, &impl, &m)) return false;
    const char *ty_s = oc_type_to_cstr(&ctx->env->res->arena, ty);
    if (m->self_kind != OC_SELF_NONE) {
        oc_sema_error(ctx, expr->span,
                      "method '%s." OC_STR_FMT "' requires a receiver instance", ty_s, OC_STR_ARG(m->name));
        *out_res = oc_sema_make_expr_info(tt->ty_error);
        return true;
    }
    if (m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) {
        *out_res = oc_sema_make_expr_info(tt->ty_error);
        return true;
    }
    oc_sema_use_impl_method(ctx, impl, m, expr->span);
    OcMethodCall *mc = OC_ARENA_NEW(&ctx->env->res->arena, OcMethodCall);
    OC_ASSERT(mc != NULL);
    oc_sema_fill_method_call(ctx, mc, impl, m);
    oc_sema_expr_res_mut(ctx->env->res, expr)->method_call = mc;

    const OcType *fty = m->fn_type;
    size_t argc = expr->as.call.arg_count;
    size_t pc = fty->as.fn_type.param_count;
    if (argc != pc) {
        oc_sema_error(ctx, expr->span, "function '%s." OC_STR_FMT "' expects %zu argument%s, got %zu",
                      ty_s, OC_STR_ARG(m->name), pc, pc == 1u ? "" : "s", argc);
    }
    check_inferred_call_args(ctx, expr, fty, "function argument", NULL, NULL);
    record_call_meta(ctx, expr, NULL, fty, OC_SELF_NONE, false);
    OcType *ret = fty->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) ctx->fn.narrow.terminated = true;
    *out_res = oc_sema_make_expr_info(ret);
    return true;
}

static OcExprInfo check_call_expr_impl(OcSemaCtx *ctx, const OcExpr *expr);

/* The expected type is kept in the context while the call is checked, so that generic
   arguments the call's arguments leave open can be inferred from the result type
   (`let p: Point = make()`). Nested calls set and restore their own. */
OcExprInfo oc_sema_check_call_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcType *saved = ctx->call_expected;
    ctx->call_expected = expected;
    OcExprInfo info = check_call_expr_impl(ctx, expr);
    ctx->call_expected = saved;
    if (!oc_type_is_error(info.type)) oc_sema_check_format_call(ctx, expr);
    return info;
}

static OcExprInfo check_call_expr_impl(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->env->res->types;
    const OcExpr *callee = expr->as.call.callee;
    size_t argc = expr->as.call.arg_count;

    /* Explicit generic method call: `recv.method[T](args...)` or `S.make[T](args...)` */
    if (callee != NULL &&
        (callee->kind == OC_EXPR_INDEX || callee->kind == OC_EXPR_GENERIC_INST)) {
        const OcExpr *inst_target = callee->kind == OC_EXPR_INDEX
            ? callee->as.index.target
            : callee->as.generic_inst.target;
        if (inst_target != NULL && inst_target->kind == OC_EXPR_FIELD) {
            OcGenericArg single_arg;
            const OcGenericArg *gargs = NULL;
            size_t garg_count = 0;
            if (callee->kind == OC_EXPR_INDEX) {
                single_arg = (OcGenericArg){
                    .is_type = false,
                    .type_node = NULL,
                    .expr_node = callee->as.index.index,
                    .span = callee->as.index.index != NULL ? callee->as.index.index->span : callee->span
                };
                gargs = &single_arg;
                garg_count = 1u;
            } else {
                gargs = callee->as.generic_inst.args;
                garg_count = callee->as.generic_inst.arg_count;
            }
            OcExprInfo mres;
            if (try_check_struct_method_call(ctx, expr, callee,
                                             inst_target->as.field.target,
                                             inst_target->as.field.field,
                                             gargs, garg_count, &mres)) {
                return mres;
            }
        }
    }

    /* Special handling for `target.member(args...)` (methods, static methods, enum constructors) */
    if (callee != NULL && callee->kind == OC_EXPR_FIELD) {
        const OcExpr *target = callee->as.field.target;
        OcIdent member = callee->as.field.field;
        OcExprInfo tinfo = oc_sema_check_expr_impl(ctx, target, NULL, true);
        if (oc_type_is_error(tinfo.type)) {
            return oc_sema_make_expr_info(tt->ty_error);
        }

        /* Imported module function call: `mod.fn(args...)` */
        if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_IMPORT && tinfo.sym->module_scope != NULL) {
            OcSymbol *msym = oc_scope_lookup_local(tinfo.sym->module_scope, member.name);
            if (msym == NULL) {
                OcStr sug = oc_scope_find_closest(tinfo.sym->module_scope, member.name, false);
                if (sug.len > 0) {
                    oc_sema_error(ctx, member.span,
                                  "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                  OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name), OC_STR_ARG(sug));
                } else {
                    oc_sema_error(ctx, member.span,
                                  "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'",
                                  OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                }
                return oc_sema_make_expr_info(tt->ty_error);
            }
            if (!msym->is_pub) {
                oc_sema_error(ctx, member.span,
                              "symbol '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                              OC_STR_ARG(member.name), OC_STR_ARG(tinfo.sym->name));
            }
            OcExprInfo *arg_infos = NULL;
            bool *arg_checked = NULL;
            if (msym->kind == OC_SYM_FN && msym->is_generic) {
                if (argc > 0) {
                    arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                    arg_checked = (bool *)calloc(argc, sizeof(bool));
                    OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
                }
                msym = oc_sema_instantiate_fn_inferred(ctx, msym, expr, arg_infos, arg_checked);
                if (msym == NULL) {
                    free(arg_infos);
                    free(arg_checked);
                    return oc_sema_make_expr_info(tt->ty_error);
                }
            }
            /* Record resolved symbol on the field callee so IR lowering gets exact module_prefix */
            OcExprRes *cr = oc_sema_expr_res_mut(ctx->env->res, callee);
            cr->sym = msym;
            cr->type = msym->type;

            if (msym->is_extern) {
                OcStrBuf desc;
                oc_strbuf_init(&desc);
                oc_strbuf_push_fmt(&desc, "calling extern function '" OC_STR_FMT "'", OC_STR_ARG(msym->name));
                oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_EXTERN_CALL, expr->span, oc_strbuf_cstr(&desc));
                oc_strbuf_free(&desc);
            }
            if (msym->type == NULL || msym->type->kind != OC_TY_FN) {
                free(arg_infos);
                free(arg_checked);
                oc_sema_error(ctx, callee->span, "cannot call non-function '" OC_STR_FMT "." OC_STR_FMT "'",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                return oc_sema_make_expr_info(tt->ty_error);
            }
            size_t pc = msym->type->as.fn_type.param_count;
            if (!call_arity_ok(msym->type, argc)) {
                oc_sema_error(ctx, expr->span,
                              "function '" OC_STR_FMT "." OC_STR_FMT "' expects %s%zu argument%s, got %zu",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name),
                              msym->type->as.fn_type.is_variadic ? "at least " : "",
                              pc, pc == 1u ? "" : "s", argc);
            }
            check_inferred_call_args(ctx, expr, msym->type, "function argument", arg_infos, arg_checked);
            free(arg_infos);
            free(arg_checked);
            record_call_meta(ctx, expr, NULL, msym->type, OC_SELF_NONE, false);
            OcType *ret = msym->type->as.fn_type.ret_type;
            if (ret->kind == OC_TY_NORETURN) ctx->fn.narrow.terminated = true;
            return oc_sema_make_expr_info(ret);
        }

        /* Type-qualified call: Enum.Variant(payload...) or Struct.static_method(...) */
        if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE) {
            if (tinfo.sym->is_generic) {
                oc_sema_error(ctx, target->span,
                              "generic type '" OC_STR_FMT "' requires explicit type arguments before '." OC_STR_FMT "'",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                return oc_sema_make_expr_info(tt->ty_error);
            }
            bool is_variant = tinfo.type->kind == OC_TY_ENUM &&
                              oc_enum_find_variant(tinfo.type->as.enum_info, member.name) != NULL;
            bool is_inherent = tinfo.type->kind == OC_TY_STRUCT &&
                               oc_struct_find_method(tinfo.type->as.struct_info, member.name) != NULL;
            if (!is_variant && !is_inherent) {
                OcExprInfo sres;
                if (try_check_impl_static_call(ctx, expr, tinfo.type, member, &sres)) {
                    return sres;
                }
            }
            if (tinfo.type->kind == OC_TY_ENUM) {
                const OcEnumInfo *ei = tinfo.type->as.enum_info;
                const OcEnumVariantInfo *v = oc_enum_find_variant(ei, member.name);
                if (v == NULL) {
                    oc_sema_report_unknown_enum_variant(ctx, member.span, ei, member.name);
                    return oc_sema_make_expr_info(tt->ty_error);
                }
                if (argc != v->payload_count) {
                    oc_sema_error(ctx, expr->span,
                                  "enum variant '" OC_STR_FMT "." OC_STR_FMT "' expects %zu payload argument%s, got %zu",
                                  OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                                  v->payload_count, v->payload_count == 1u ? "" : "s", argc);
                }
                size_t n = oc_min_size(argc, v->payload_count);
                for (size_t i = 0; i < argc; i++) {
                    OcType *pt = i < n ? v->payload_types[i] : NULL;
                    OcExprInfo ai = oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], pt);
                    if (pt != NULL) {
                        oc_sema_check_coerce(ctx, expr->as.call.args[i], &ai, pt, "enum variant payload");
                    }
                }
                record_call_meta(ctx, expr, NULL, NULL, OC_SELF_NONE, false);
                return oc_sema_make_expr_info(tinfo.type);
            }

            if (tinfo.type->kind == OC_TY_STRUCT) {
                OcExprInfo mres;
                if (try_check_struct_method_call(ctx, expr, callee, target, member, NULL, 0, &mres)) {
                    return mres;
                }
            }

            oc_sema_error(ctx, callee->span, "cannot call member '" OC_STR_FMT "' on type",
                          OC_STR_ARG(member.name));
            return oc_sema_make_expr_info(tt->ty_error);
        }

        /* Instance method call on Struct, *Struct, or *mut Struct */
        if (tinfo.type->kind == OC_TY_OPTIONAL) {
            oc_sema_error(ctx, callee->span,
                          "cannot call method '" OC_STR_FMT "' on optional type '%s'; "
                          "unwrap with 'if let', 'orelse', or a null check first",
                          OC_STR_ARG(member.name), oc_type_to_cstr(&ctx->env->res->arena, tinfo.type));
            return oc_sema_make_expr_info(tt->ty_error);
        }
        {
            OcExprInfo mres;
            if (try_check_struct_method_call(ctx, expr, callee, target, member, NULL, 0, &mres)) {
                return mres;
            }
        }
        OcType *recv_ty = tinfo.type->kind == OC_TY_PTR ? tinfo.type->as.ptr.elem : tinfo.type;
        if (recv_ty->kind == OC_TY_STRUCT &&
            oc_struct_find_field(recv_ty->as.struct_info, member.name) == NULL) {
            oc_sema_report_unknown_struct_method(ctx, member.span, recv_ty->as.struct_info, member.name);
            return oc_sema_make_expr_info(tt->ty_error);
        }
    }

    /* Regular function, generic function (inferred), or function-pointer call */
    OcExprInfo cinfo = oc_sema_check_expr_impl(ctx, callee, NULL, true);
    if (oc_type_is_error(cinfo.type)) {
        for (size_t i = 0; i < argc; i++) {
            oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], NULL);
        }
        return oc_sema_make_expr_info(tt->ty_error);
    }

    OcExprInfo *arg_infos = NULL;
    bool *arg_checked = NULL;
    if (cinfo.sym != NULL && cinfo.sym->kind == OC_SYM_FN && cinfo.sym->is_generic) {
        if (argc > 0) {
            arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
            arg_checked = (bool *)calloc(argc, sizeof(bool));
            OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
        }
        OcSymbol *inst_sym = oc_sema_instantiate_fn_inferred(ctx, (OcSymbol *)cinfo.sym,
                                                             expr, arg_infos, arg_checked);
        if (inst_sym == NULL || inst_sym->type == NULL) {
            free(arg_infos);
            free(arg_checked);
            return oc_sema_make_expr_info(tt->ty_error);
        }
        cinfo.sym = inst_sym;
        cinfo.type = inst_sym->type;
        OcExprRes *cr = oc_sema_expr_res_mut(ctx->env->res, callee);
        cr->sym = inst_sym;
        cr->type = inst_sym->type;
    }

    if (cinfo.sym != NULL && cinfo.sym->is_extern) {
        OcStrBuf desc;
        oc_strbuf_init(&desc);
        oc_strbuf_push_fmt(&desc, "calling extern function '" OC_STR_FMT "'",
                           OC_STR_ARG(cinfo.sym->name));
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_EXTERN_CALL, expr->span, oc_strbuf_cstr(&desc));
        oc_strbuf_free(&desc);
    }

    if (cinfo.type->kind != OC_TY_FN) {
        free(arg_infos);
        free(arg_checked);
        oc_sema_error(ctx, callee->span, "cannot call non-function type '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, cinfo.type));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    size_t pc = cinfo.type->as.fn_type.param_count;
    if (cinfo.type->as.fn_type.is_c_abi && (cinfo.sym == NULL || cinfo.sym->kind != OC_SYM_FN)) {
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_EXTERN_CALL, expr->span,
                                 "calling through an 'extern \"C\"' function pointer");
    }
    if (!call_arity_ok(cinfo.type, argc)) {
        if (cinfo.sym != NULL) {
            oc_sema_error(ctx, expr->span,
                          "function '" OC_STR_FMT "' expects %s%zu argument%s, got %zu",
                          OC_STR_ARG(cinfo.sym->name),
                          cinfo.type->as.fn_type.is_variadic ? "at least " : "",
                          pc, pc == 1u ? "" : "s", argc);
        } else {
            oc_sema_error(ctx, expr->span,
                          "expected %zu argument%s, got %zu",
                          pc, pc == 1u ? "" : "s", argc);
        }
    }

    check_inferred_call_args(ctx, expr, cinfo.type, "function argument", arg_infos, arg_checked);
    free(arg_infos);
    free(arg_checked);

    bool eval_callee = (cinfo.sym == NULL || cinfo.sym->kind != OC_SYM_FN);
    record_call_meta(ctx, expr, NULL, cinfo.type, OC_SELF_NONE, eval_callee);

    OcType *ret = cinfo.type->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) {
        ctx->fn.narrow.terminated = true;
    }
    return oc_sema_make_expr_info(ret);
}
